use aes_gcm::{
    aead::{Aead, AeadInOut, KeyInit, Payload},
    Aes256Gcm, Nonce,
};
use std::fmt;

pub const HEADER_LEN: usize = 34;
pub const TAG_LEN: usize = 16;
pub const MAX_DATAGRAM_LEN: usize = 1200;
pub const MAX_PAYLOAD_LEN: usize = MAX_DATAGRAM_LEN - HEADER_LEN - TAG_LEN;
pub const MAX_STREAM_PAYLOAD_LEN: usize = 8192;
pub const MAX_STREAM_DATAGRAM_LEN: usize = MAX_STREAM_PAYLOAD_LEN + HEADER_LEN + TAG_LEN;
pub const FEC_XOR_HEADER_LEN: usize = 13;
pub const FEC_XOR_DEFAULT_GROUP_SIZE: u8 = 4;
pub const FEC_XOR_MIN_GROUP_SIZE: u8 = 2;
pub const FEC_XOR_MAX_GROUP_SIZE: u8 = 8;
pub const MAX_FEC_AUDIO_PAYLOAD_LEN: usize = MAX_PAYLOAD_LEN - FEC_XOR_HEADER_LEN;
pub const HOST_TO_RECEIVER: u32 = 0x414e_5048; // ANPH
pub const RECEIVER_TO_HOST: u32 = 0x414e_5052; // ANPR

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(u8)]
pub enum PacketType {
    Format = 1,
    Audio = 2,
    LossLedger = 3,
    FecXor = 4,
}

impl TryFrom<u8> for PacketType {
    type Error = ProtocolError;

    fn try_from(value: u8) -> Result<Self, Self::Error> {
        match value {
            1 => Ok(Self::Format),
            2 => Ok(Self::Audio),
            3 => Ok(Self::LossLedger),
            4 => Ok(Self::FecXor),
            _ => Err(ProtocolError::UnsupportedType),
        }
    }
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct FecXorPacket {
    pub base_frame_index: u64,
    pub packet_frames: u16,
    pub group_size: u8,
    pub payload_len: u16,
    pub xor_payload: Vec<u8>,
}

impl FecXorPacket {
    pub fn encode(&self) -> Result<Vec<u8>, ProtocolError> {
        let mut out = Vec::with_capacity(FEC_XOR_HEADER_LEN + self.xor_payload.len());
        self.encode_into(&mut out)?;
        Ok(out)
    }

    pub fn encode_into(&self, out: &mut Vec<u8>) -> Result<(), ProtocolError> {
        if self.packet_frames == 0
            || !(FEC_XOR_MIN_GROUP_SIZE..=FEC_XOR_MAX_GROUP_SIZE).contains(&self.group_size)
            || self.payload_len == 0
            || self.payload_len as usize > MAX_FEC_AUDIO_PAYLOAD_LEN
            || self.xor_payload.len() != self.payload_len as usize
        {
            return Err(ProtocolError::InvalidFormat);
        }
        out.clear();
        out.reserve(FEC_XOR_HEADER_LEN + self.xor_payload.len());
        out.extend_from_slice(&self.base_frame_index.to_be_bytes());
        out.extend_from_slice(&self.packet_frames.to_be_bytes());
        out.push(self.group_size);
        out.extend_from_slice(&self.payload_len.to_be_bytes());
        out.extend_from_slice(&self.xor_payload);
        Ok(())
    }

    pub fn decode(payload: &[u8]) -> Result<Self, ProtocolError> {
        if payload.len() < FEC_XOR_HEADER_LEN {
            return Err(ProtocolError::InvalidFormat);
        }
        let base_frame_index = u64::from_be_bytes(payload[0..8].try_into().unwrap());
        let packet_frames = u16::from_be_bytes([payload[8], payload[9]]);
        let group_size = payload[10];
        let payload_len = u16::from_be_bytes([payload[11], payload[12]]);
        if packet_frames == 0
            || !(FEC_XOR_MIN_GROUP_SIZE..=FEC_XOR_MAX_GROUP_SIZE).contains(&group_size)
            || payload_len == 0
            || payload_len as usize > MAX_FEC_AUDIO_PAYLOAD_LEN
            || payload.len() != FEC_XOR_HEADER_LEN + payload_len as usize
        {
            return Err(ProtocolError::InvalidFormat);
        }
        Ok(Self {
            base_frame_index,
            packet_frames,
            group_size,
            payload_len,
            xor_payload: payload[FEC_XOR_HEADER_LEN..].to_vec(),
        })
    }
}

const LOSS_LEDGER_VERSION: u8 = 2;
pub const MAX_LOSS_INTERVALS: usize = 64;
const LOSS_LEDGER_V2_HEADER_BYTES: usize = 36;
const LOSS_LEDGER_V3_HEADER_BYTES: usize = 52;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct LossInterval {
    pub start: u64,
    pub frame_count: u64,
}

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct LossLedger {
    pub period_epoch: u64,
    pub revision: u64,
    pub capture_tail: u64,
    pub settled_through: u64,
    pub source_segment_generation: u64,
    pub source_segment_start: Option<u64>,
    pub complete: bool,
    pub intervals: Vec<LossInterval>,
}

impl LossLedger {
    pub fn encode(&self) -> Result<Vec<u8>, ProtocolError> {
        self.validate()?;
        let mut payload = vec![0; LOSS_LEDGER_V3_HEADER_BYTES + self.intervals.len() * 16];
        payload[0] = 3;
        payload[1] = u8::from(self.complete);
        payload[2] = self.intervals.len() as u8;
        payload[4..12].copy_from_slice(&self.period_epoch.to_be_bytes());
        payload[12..20].copy_from_slice(&self.revision.to_be_bytes());
        payload[20..28].copy_from_slice(&self.capture_tail.to_be_bytes());
        payload[28..36].copy_from_slice(&self.settled_through.to_be_bytes());
        payload[36..44].copy_from_slice(&self.source_segment_generation.to_be_bytes());
        payload[44..52].copy_from_slice(
            &self
                .source_segment_start
                .ok_or(ProtocolError::InvalidFormat)?
                .to_be_bytes(),
        );
        for (index, interval) in self.intervals.iter().enumerate() {
            let offset = LOSS_LEDGER_V3_HEADER_BYTES + index * 16;
            payload[offset..offset + 8].copy_from_slice(&interval.start.to_be_bytes());
            payload[offset + 8..offset + 16].copy_from_slice(&interval.frame_count.to_be_bytes());
        }
        Ok(payload)
    }

    pub fn decode(payload: &[u8]) -> Result<Self, ProtocolError> {
        if payload.len() < LOSS_LEDGER_V2_HEADER_BYTES
            || !matches!(payload[0], LOSS_LEDGER_VERSION | 3)
            || payload[1] & !1 != 0
            || payload[2] as usize > MAX_LOSS_INTERVALS
            || payload[3] != 0
        {
            return Err(ProtocolError::InvalidFormat);
        }
        let header_bytes = if payload[0] == 3 {
            LOSS_LEDGER_V3_HEADER_BYTES
        } else {
            LOSS_LEDGER_V2_HEADER_BYTES
        };
        if payload.len() != header_bytes + payload[2] as usize * 16 {
            return Err(ProtocolError::InvalidFormat);
        }
        let read_u64 = |offset| u64::from_be_bytes(payload[offset..offset + 8].try_into().unwrap());
        let mut intervals = Vec::with_capacity(payload[2] as usize);
        for index in 0..payload[2] as usize {
            let offset = header_bytes + index * 16;
            intervals.push(LossInterval {
                start: read_u64(offset),
                frame_count: read_u64(offset + 8),
            });
        }
        let ledger = Self {
            period_epoch: read_u64(4),
            revision: read_u64(12),
            capture_tail: read_u64(20),
            settled_through: read_u64(28),
            source_segment_generation: if payload[0] == 3 { read_u64(36) } else { 0 },
            source_segment_start: (payload[0] == 3).then(|| read_u64(44)),
            complete: payload[1] & 1 != 0,
            intervals,
        };
        ledger.validate()?;
        Ok(ledger)
    }

    fn validate(&self) -> Result<(), ProtocolError> {
        if self.intervals.len() > MAX_LOSS_INTERVALS || self.settled_through > self.capture_tail {
            return Err(ProtocolError::InvalidFormat);
        }
        if self
            .source_segment_start
            .is_some_and(|start| start > self.settled_through || start > self.capture_tail)
        {
            return Err(ProtocolError::InvalidFormat);
        }
        let mut previous_end = None;
        for interval in &self.intervals {
            let Some(end) = interval.start.checked_add(interval.frame_count) else {
                return Err(ProtocolError::InvalidFormat);
            };
            if interval.frame_count == 0
                || end > self.capture_tail
                || previous_end.is_some_and(|previous| interval.start <= previous)
            {
                return Err(ProtocolError::InvalidFormat);
            }
            previous_end = Some(end);
        }
        Ok(())
    }
}
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Header {
    pub packet_type: PacketType,
    pub session_id: u64,
    pub sequence: u64,
    pub sample_frame_index: u64,
    pub payload_len: u16,
}

impl Header {
    fn encode(self) -> [u8; HEADER_LEN] {
        self.encode_version(1)
    }

    fn encode_version(self, version: u8) -> [u8; HEADER_LEN] {
        let mut bytes = [0; HEADER_LEN];
        bytes[0..4].copy_from_slice(b"ANPD");
        bytes[4] = version;
        bytes[5] = self.packet_type as u8;
        bytes[6..8].copy_from_slice(&0u16.to_be_bytes());
        bytes[8..16].copy_from_slice(&self.session_id.to_be_bytes());
        bytes[16..24].copy_from_slice(&self.sequence.to_be_bytes());
        bytes[24..32].copy_from_slice(&self.sample_frame_index.to_be_bytes());
        bytes[32..34].copy_from_slice(&self.payload_len.to_be_bytes());
        bytes
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct PcmFormat {
    pub sample_rate: u32,
    pub channels: u16,
}

impl PcmFormat {
    pub fn encode(self) -> Result<[u8; 7], ProtocolError> {
        if self.sample_rate == 0 || self.channels == 0 {
            return Err(ProtocolError::InvalidFormat);
        }
        let mut payload = [0; 7];
        payload[0] = 1; // interleaved PCM16 little-endian
        payload[1..3].copy_from_slice(&self.channels.to_be_bytes());
        payload[3..7].copy_from_slice(&self.sample_rate.to_be_bytes());
        Ok(payload)
    }

    pub fn decode(payload: &[u8]) -> Result<Self, ProtocolError> {
        if payload.len() != 7 || payload[0] != 1 {
            return Err(ProtocolError::InvalidFormat);
        }
        let channels = u16::from_be_bytes([payload[1], payload[2]]);
        let sample_rate =
            u32::from_be_bytes(payload[3..7].try_into().expect("fixed format payload"));
        if sample_rate == 0 || channels == 0 {
            return Err(ProtocolError::InvalidFormat);
        }
        Ok(Self {
            sample_rate,
            channels,
        })
    }
}

/// Phase 1 descriptor; constructing it does not enable a product audio path.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct AudioFormatV2 {
    pub profile: u8,
    pub sample_format: u8,
    pub channels: u8,
    pub valid_bits: u8,
    pub bytes_per_sample: u8,
    pub mode: u8,
    pub sample_rate: u32,
    pub frame_bytes: u16,
}

impl AudioFormatV2 {
    pub fn for_profile(profile: u8, mode: u8) -> Result<Self, ProtocolError> {
        if !(1..=5).contains(&profile) || mode > 1 {
            return Err(ProtocolError::InvalidFormat);
        }
        let float = profile >= 4;
        let high = profile != 1;
        let sample_rate = if matches!(profile, 3 | 5) {
            96_000
        } else {
            48_000
        };
        let bytes_per_sample = if float {
            4
        } else if high {
            3
        } else {
            2
        };
        Ok(Self {
            profile,
            sample_format: if float {
                3
            } else if high {
                2
            } else {
                1
            },
            channels: 2,
            valid_bits: if float {
                32
            } else if high {
                24
            } else {
                16
            },
            bytes_per_sample,
            mode,
            sample_rate,
            frame_bytes: 2 * bytes_per_sample as u16,
        })
    }

    pub fn encode(self) -> Result<[u8; 16], ProtocolError> {
        if Self::for_profile(self.profile, self.mode)? != self {
            return Err(ProtocolError::InvalidFormat);
        }
        let mut bytes = [0; 16];
        bytes[..7].copy_from_slice(&[
            2,
            self.profile,
            self.sample_format,
            self.channels,
            self.valid_bits,
            self.bytes_per_sample,
            self.mode,
        ]);
        bytes[8..12].copy_from_slice(&self.sample_rate.to_be_bytes());
        bytes[12..14].copy_from_slice(&self.frame_bytes.to_be_bytes());
        Ok(bytes)
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, ProtocolError> {
        if bytes.len() != 16 || bytes[0] != 2 || bytes[7] != 0 || bytes[14..] != [0, 0] {
            return Err(ProtocolError::InvalidFormat);
        }
        let expected = Self::for_profile(bytes[1], bytes[6])?;
        if expected.encode()?.as_slice() != bytes {
            return Err(ProtocolError::InvalidFormat);
        }
        Ok(expected)
    }

    fn validate_packet(
        self,
        kind: PacketType,
        index: u64,
        payload: &[u8],
    ) -> Result<(), ProtocolError> {
        match kind {
            PacketType::Format if index == 0 && payload == self.encode()? => Ok(()),
            PacketType::Audio
                if !payload.is_empty()
                    && payload.len().is_multiple_of(self.frame_bytes as usize) =>
            {
                Ok(())
            }
            PacketType::LossLedger if index == 0 => LossLedger::decode(payload).map(|_| ()),
            PacketType::FecXor => {
                let fec = FecXorPacket::decode(payload)?;
                if index != fec.base_frame_index
                    || !(fec.payload_len as usize).is_multiple_of(self.frame_bytes as usize)
                {
                    return Err(ProtocolError::InvalidFormat);
                }
                Ok(())
            }
            _ => Err(ProtocolError::InvalidFormat),
        }
    }
}

#[derive(Debug, Eq, PartialEq)]
pub enum ProtocolError {
    BadHeader,
    UnsupportedVersion,
    UnsupportedType,
    UnsupportedFlags,
    WrongSession,
    Oversize,
    BadLength,
    Authentication,
    Replay,
    InvalidFormat,
    SequenceExhausted,
}

impl fmt::Display for ProtocolError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "{}",
            match self {
                Self::BadHeader => "invalid ANPD header",
                Self::UnsupportedVersion => "unsupported ANPD version",
                Self::UnsupportedType => "unsupported ANPD packet type",
                Self::UnsupportedFlags => "unsupported ANPD flags",
                Self::WrongSession => "unexpected ANPD session identity",
                Self::Oversize => "ANPD datagram exceeds the limit",
                Self::BadLength => "ANPD payload length does not match the datagram",
                Self::Authentication => "ANPD authentication failed",
                Self::Replay => "ANPD sequence is outside the replay window or duplicated",
                Self::InvalidFormat => "invalid PCM format or payload",
                Self::SequenceExhausted => "ANPD sequence space exhausted",
            }
        )
    }
}

impl std::error::Error for ProtocolError {}

pub struct PacketEncoder {
    cipher: Aes256Gcm,
    session_id: u64,
    direction: u32,
    next_sequence: Option<u64>,
    format_v2: Option<AudioFormatV2>,
}

impl PacketEncoder {
    pub fn new(key: &[u8; 32], session_id: u64, direction: u32) -> Self {
        Self::with_sequence(key, session_id, direction, 0)
    }

    pub fn with_sequence(key: &[u8; 32], session_id: u64, direction: u32, sequence: u64) -> Self {
        Self {
            cipher: Aes256Gcm::new_from_slice(key).expect("AES-256 key has fixed length"),
            session_id,
            direction,
            next_sequence: Some(sequence),
            format_v2: None,
        }
    }

    pub fn new_v2(
        key: &[u8; 32],
        session_id: u64,
        direction: u32,
        format: AudioFormatV2,
    ) -> Result<Self, ProtocolError> {
        format.encode()?;
        let mut encoder = Self::new(key, session_id, direction);
        encoder.format_v2 = Some(format);
        Ok(encoder)
    }

    pub fn encode_next(
        &mut self,
        packet_type: PacketType,
        sample_frame_index: u64,
        payload: &[u8],
    ) -> Result<Vec<u8>, ProtocolError> {
        let sequence = self.next_sequence.ok_or(ProtocolError::SequenceExhausted)?;
        self.next_sequence = sequence.checked_add(1);
        self.encode_at(sequence, packet_type, sample_frame_index, payload)
    }

    pub fn encode_next_into(
        &mut self,
        packet_type: PacketType,
        sample_frame_index: u64,
        payload: &[u8],
        out: &mut Vec<u8>,
    ) -> Result<(), ProtocolError> {
        let sequence = self.next_sequence.ok_or(ProtocolError::SequenceExhausted)?;
        self.next_sequence = sequence.checked_add(1);
        self.encode_at_into(sequence, packet_type, sample_frame_index, payload, out)
    }

    pub fn encode_next_stream_into(
        &mut self,
        packet_type: PacketType,
        sample_frame_index: u64,
        payload: &[u8],
        max_payload_len: usize,
        out: &mut Vec<u8>,
    ) -> Result<(), ProtocolError> {
        let sequence = self.next_sequence.ok_or(ProtocolError::SequenceExhausted)?;
        self.next_sequence = sequence.checked_add(1);
        self.encode_at_into_with_limit(
            sequence,
            packet_type,
            sample_frame_index,
            payload,
            max_payload_len,
            out,
        )
    }

    pub(crate) fn encode_at(
        &self,
        sequence: u64,
        packet_type: PacketType,
        sample_frame_index: u64,
        payload: &[u8],
    ) -> Result<Vec<u8>, ProtocolError> {
        let mut datagram = Vec::with_capacity(HEADER_LEN + payload.len() + TAG_LEN);
        self.encode_at_into(
            sequence,
            packet_type,
            sample_frame_index,
            payload,
            &mut datagram,
        )?;
        Ok(datagram)
    }

    pub(crate) fn encode_at_into(
        &self,
        sequence: u64,
        packet_type: PacketType,
        sample_frame_index: u64,
        payload: &[u8],
        out: &mut Vec<u8>,
    ) -> Result<(), ProtocolError> {
        self.encode_at_into_with_limit(
            sequence,
            packet_type,
            sample_frame_index,
            payload,
            MAX_PAYLOAD_LEN,
            out,
        )
    }

    fn encode_at_into_with_limit(
        &self,
        sequence: u64,
        packet_type: PacketType,
        sample_frame_index: u64,
        payload: &[u8],
        max_payload_len: usize,
        out: &mut Vec<u8>,
    ) -> Result<(), ProtocolError> {
        let effective_limit = if matches!(packet_type, PacketType::Audio) {
            max_payload_len.min(MAX_STREAM_PAYLOAD_LEN)
        } else {
            max_payload_len.min(MAX_PAYLOAD_LEN)
        };
        if max_payload_len > MAX_STREAM_PAYLOAD_LEN
            || payload.len() > effective_limit
            || payload.len() > u16::MAX as usize
        {
            return Err(ProtocolError::Oversize);
        }
        if packet_type == PacketType::LossLedger {
            if sample_frame_index != 0 {
                return Err(ProtocolError::InvalidFormat);
            }
            LossLedger::decode(payload)?;
        } else if packet_type == PacketType::FecXor && self.format_v2.is_none() {
            let fec = FecXorPacket::decode(payload)?;
            if sample_frame_index != fec.base_frame_index {
                return Err(ProtocolError::InvalidFormat);
            }
        } else if let Some(format) = self.format_v2 {
            format.validate_packet(packet_type, sample_frame_index, payload)?;
        }
        let header = Header {
            packet_type,
            session_id: self.session_id,
            sequence,
            sample_frame_index,
            payload_len: payload.len() as u16,
        }
        .encode_version(if self.format_v2.is_some() { 2 } else { 1 });
        let nonce = nonce(self.direction, sequence);
        let nonce = Nonce::try_from(nonce.as_slice()).expect("nonce has fixed length");
        out.clear();
        let total_len = HEADER_LEN + payload.len() + TAG_LEN;
        out.reserve(total_len);
        out.extend_from_slice(&header);
        out.extend_from_slice(payload);
        let tag = self
            .cipher
            .encrypt_inout_detached(&nonce, &header, (&mut out[HEADER_LEN..]).into())
            .map_err(|_| ProtocolError::Authentication)?;
        out.extend_from_slice(tag.as_slice());
        debug_assert_eq!(out.len(), total_len);
        debug_assert!(out.len() <= effective_limit + HEADER_LEN + TAG_LEN);
        Ok(())
    }
}

#[derive(Debug)]
pub struct DecodedPacket {
    pub header: Header,
    pub payload: Vec<u8>,
}

pub struct PacketDecoder {
    cipher: Aes256Gcm,
    session_id: u64,
    direction: u32,
    replay: ReplayWindow,
    format_v2: Option<AudioFormatV2>,
}

impl PacketDecoder {
    pub fn new(key: &[u8; 32], session_id: u64, direction: u32) -> Self {
        Self {
            cipher: Aes256Gcm::new_from_slice(key).expect("AES-256 key has fixed length"),
            session_id,
            direction,
            replay: ReplayWindow::default(),
            format_v2: None,
        }
    }

    pub fn new_v2(
        key: &[u8; 32],
        session_id: u64,
        direction: u32,
        format: AudioFormatV2,
    ) -> Result<Self, ProtocolError> {
        format.encode()?;
        let mut decoder = Self::new(key, session_id, direction);
        decoder.format_v2 = Some(format);
        Ok(decoder)
    }

    pub fn open(&self, datagram: &[u8]) -> Result<DecodedPacket, ProtocolError> {
        self.open_with_max_payload(datagram, MAX_PAYLOAD_LEN)
    }

    #[cfg(test)]
    pub(crate) fn open_stream(&self, datagram: &[u8]) -> Result<DecodedPacket, ProtocolError> {
        self.open_with_max_payload(datagram, MAX_STREAM_PAYLOAD_LEN)
    }

    fn open_with_max_payload(
        &self,
        datagram: &[u8],
        max_payload_len: usize,
    ) -> Result<DecodedPacket, ProtocolError> {
        let (header, header_bytes, encrypted) = parse_header_version_with_limit(
            datagram,
            if self.format_v2.is_some() { 2 } else { 1 },
            max_payload_len,
        )?;
        if header.session_id != self.session_id {
            return Err(ProtocolError::WrongSession);
        }
        if !self.replay.would_accept(header.sequence) {
            return Err(ProtocolError::Replay);
        }
        let nonce = nonce(self.direction, header.sequence);
        let nonce = Nonce::try_from(nonce.as_slice()).expect("nonce has fixed length");
        let payload = self
            .cipher
            .decrypt(
                &nonce,
                Payload {
                    msg: encrypted,
                    aad: header_bytes,
                },
            )
            .map_err(|_| ProtocolError::Authentication)?;
        if header.packet_type == PacketType::LossLedger {
            if header.sample_frame_index != 0 {
                return Err(ProtocolError::InvalidFormat);
            }
            LossLedger::decode(&payload)?;
        } else if header.packet_type == PacketType::FecXor && self.format_v2.is_none() {
            let fec = FecXorPacket::decode(&payload)?;
            if header.sample_frame_index != fec.base_frame_index {
                return Err(ProtocolError::InvalidFormat);
            }
        } else if let Some(format) = self.format_v2 {
            format.validate_packet(header.packet_type, header.sample_frame_index, &payload)?;
        }
        Ok(DecodedPacket { header, payload })
    }

    pub fn commit(&mut self, sequence: u64) {
        self.replay.commit(sequence);
    }
}

#[derive(Default)]
struct ReplayWindow {
    highest: Option<u64>,
    bitmap: u64,
}

impl ReplayWindow {
    fn would_accept(&self, sequence: u64) -> bool {
        let Some(highest) = self.highest else {
            return true;
        };
        if sequence > highest {
            return true;
        }
        let behind = highest - sequence;
        behind < 64 && self.bitmap & (1u64 << behind) == 0
    }

    fn commit(&mut self, sequence: u64) {
        match self.highest {
            None => {
                self.highest = Some(sequence);
                self.bitmap = 1;
            }
            Some(highest) if sequence > highest => {
                let advance = sequence - highest;
                self.bitmap = if advance >= 64 {
                    1
                } else {
                    (self.bitmap << advance) | 1
                };
                self.highest = Some(sequence);
            }
            Some(highest) => self.bitmap |= 1u64 << (highest - sequence),
        }
    }
}

fn parse_header(datagram: &[u8]) -> Result<(Header, &[u8], &[u8]), ProtocolError> {
    parse_header_version(datagram, 1)
}

fn parse_header_version_with_limit(
    datagram: &[u8],
    version: u8,
    max_payload_len: usize,
) -> Result<(Header, &[u8], &[u8]), ProtocolError> {
    let max_datagram_len = max_payload_len + HEADER_LEN + TAG_LEN;
    if datagram.len() > max_datagram_len {
        return Err(ProtocolError::Oversize);
    }
    if datagram.len() < HEADER_LEN + TAG_LEN {
        return Err(ProtocolError::BadLength);
    }
    if &datagram[0..4] != b"ANPD" {
        return Err(ProtocolError::BadHeader);
    }
    if datagram[4] != version {
        return Err(ProtocolError::UnsupportedVersion);
    }
    let packet_type = PacketType::try_from(datagram[5])?;
    if datagram[6..8] != [0, 0] {
        return Err(ProtocolError::UnsupportedFlags);
    }
    let header = Header {
        packet_type,
        session_id: u64::from_be_bytes(datagram[8..16].try_into().expect("fixed header")),
        sequence: u64::from_be_bytes(datagram[16..24].try_into().expect("fixed header")),
        sample_frame_index: u64::from_be_bytes(datagram[24..32].try_into().expect("fixed header")),
        payload_len: u16::from_be_bytes([datagram[32], datagram[33]]),
    };
    let effective_limit = if matches!(packet_type, PacketType::Audio) {
        max_payload_len
    } else {
        max_payload_len.min(MAX_PAYLOAD_LEN)
    };
    if header.payload_len as usize > effective_limit {
        return Err(ProtocolError::Oversize);
    }
    let expected = HEADER_LEN + header.payload_len as usize + TAG_LEN;
    if datagram.len() != expected {
        return Err(ProtocolError::BadLength);
    }
    Ok((header, &datagram[..HEADER_LEN], &datagram[HEADER_LEN..]))
}

fn parse_header_version(
    datagram: &[u8],
    version: u8,
) -> Result<(Header, &[u8], &[u8]), ProtocolError> {
    parse_header_version_with_limit(datagram, version, MAX_PAYLOAD_LEN)
}

fn nonce(direction: u32, sequence: u64) -> [u8; 12] {
    let mut nonce = [0; 12];
    nonce[..4].copy_from_slice(&direction.to_be_bytes());
    nonce[4..].copy_from_slice(&sequence.to_be_bytes());
    nonce
}

#[cfg(test)]
#[path = "protocol_tests.rs"]
mod tests;
