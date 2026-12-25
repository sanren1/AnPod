package app.anpod.receiver;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import javax.crypto.AEADBadTagException;
import javax.crypto.Cipher;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;

/** Decoder for authenticated ANPD v1 and v2 host-to-receiver AES-GCM datagrams. */
final class UdpPacketDecoder {
    static final int HEADER_BYTES = 34;
    static final int TAG_BYTES = 16;
    static final int MAX_DATAGRAM_BYTES = 1200;
    static final int MAX_PLAINTEXT_BYTES = MAX_DATAGRAM_BYTES - HEADER_BYTES - TAG_BYTES;
    static final int MAX_STREAM_PLAINTEXT_BYTES = 8192;
    static final int MAX_STREAM_DATAGRAM_BYTES = MAX_STREAM_PLAINTEXT_BYTES + HEADER_BYTES + TAG_BYTES;
    static final int FORMAT = 1;
    static final int AUDIO = 2;
    static final int LOSS_LEDGER = 3;
    static final int TYPE_FEC_XOR = 4;
    static final int FEC_XOR_HEADER_BYTES = 13;
    static final int MAX_FEC_PAYLOAD_BYTES = MAX_PLAINTEXT_BYTES - FEC_XOR_HEADER_BYTES;
    private static final int NONCE_DOMAIN = 0x414e5048; // ANPH

    private final long expectedSessionId;
    private final byte[] key;
    private final AudioFormatV2 formatV2;
    private final byte[] encodedFormatV2;
    private final int maxDatagramBytes;
    private final int maxPlaintextBytes;
    private final byte[] nonceBuffer = new byte[12];
    private SecretKeySpec secretKeySpec;
    private Cipher cipher;
    private boolean destroyed;
    private boolean hasHighest;
    private long highestSequence;
    private long replayBits;

    UdpPacketDecoder(long expectedSessionId, byte[] key) {
        this(expectedSessionId, key, null, MAX_DATAGRAM_BYTES, MAX_PLAINTEXT_BYTES);
    }

    private UdpPacketDecoder(long expectedSessionId, byte[] key, AudioFormatV2 formatV2,
            int maxDatagramBytes, int maxPlaintextBytes) {
        if (key == null || key.length != 32) throw new IllegalArgumentException("AES-256 requires a 32-byte key");
        this.expectedSessionId = expectedSessionId;
        this.key = key.clone();
        this.secretKeySpec = new SecretKeySpec(this.key, "AES");
        this.formatV2 = formatV2;
        this.encodedFormatV2 = formatV2 == null ? null : formatV2.encode();
        this.maxDatagramBytes = maxDatagramBytes;
        this.maxPlaintextBytes = maxPlaintextBytes;
        nonceBuffer[0] = (byte) (NONCE_DOMAIN >>> 24);
        nonceBuffer[1] = (byte) (NONCE_DOMAIN >>> 16);
        nonceBuffer[2] = (byte) (NONCE_DOMAIN >>> 8);
        nonceBuffer[3] = (byte) NONCE_DOMAIN;
    }

    static UdpPacketDecoder newV2(long expectedSessionId, byte[] key, AudioFormatV2 format) {
        if (format == null) throw new IllegalArgumentException("v2 format is required");
        format.encode();
        return new UdpPacketDecoder(expectedSessionId, key, format, MAX_DATAGRAM_BYTES, MAX_PLAINTEXT_BYTES);
    }

    static UdpPacketDecoder newStreamV2(long expectedSessionId, byte[] key, AudioFormatV2 format) {
        if (format == null) throw new IllegalArgumentException("v2 format is required");
        format.encode();
        return new UdpPacketDecoder(expectedSessionId, key, format,
                MAX_STREAM_DATAGRAM_BYTES, MAX_STREAM_PLAINTEXT_BYTES);
    }

    synchronized Packet open(byte[] datagram, int length) throws ProtocolException {
        if (datagram == null || length < HEADER_BYTES + TAG_BYTES || length > maxDatagramBytes
                || length > datagram.length) throw new ProtocolException(ProtocolException.LENGTH);
        if (datagram[0] != 'A' || datagram[1] != 'N' || datagram[2] != 'P' || datagram[3] != 'D')
            throw new ProtocolException(ProtocolException.HEADER);
        int expectedVersion = formatV2 == null ? 1 : 2;
        if ((datagram[4] & 0xff) != expectedVersion) throw new ProtocolException(ProtocolException.VERSION);
        int type = datagram[5] & 0xff;
        if (type != FORMAT && type != AUDIO && type != LOSS_LEDGER && type != TYPE_FEC_XOR)
            throw new ProtocolException(ProtocolException.TYPE);
        if (datagram[6] != 0 || datagram[7] != 0) throw new ProtocolException(ProtocolException.FLAGS);

        long sessionId = readBigEndianLong(datagram, 8);
        long sequence = readBigEndianLong(datagram, 16);
        long sampleFrameIndex = readBigEndianLong(datagram, 24);
        int payloadLength = ((datagram[32] & 0xff) << 8) | (datagram[33] & 0xff);
        if (payloadLength > maxPlaintextBytes || length != HEADER_BYTES + payloadLength + TAG_BYTES)
            throw new ProtocolException(ProtocolException.LENGTH);
        if (sessionId != expectedSessionId) throw new ProtocolException(ProtocolException.IDENTITY);
        if (destroyed || secretKeySpec == null) throw new ProtocolException(ProtocolException.AUTHENTICATION);

        writeBigEndianLong(nonceBuffer, 4, sequence);
        byte[] plaintext;
        try {
            Cipher gcm = this.cipher;
            if (gcm == null) {
                gcm = Cipher.getInstance("AES/GCM/NoPadding");
                this.cipher = gcm;
            }
            gcm.init(Cipher.DECRYPT_MODE, secretKeySpec, new GCMParameterSpec(128, nonceBuffer));
            gcm.updateAAD(datagram, 0, HEADER_BYTES);
            plaintext = gcm.doFinal(datagram, HEADER_BYTES, length - HEADER_BYTES);
        } catch (AEADBadTagException error) {
            throw new ProtocolException(ProtocolException.AUTHENTICATION, error);
        } catch (Exception error) {
            this.cipher = null;
            throw new ProtocolException(ProtocolException.AUTHENTICATION, error);
        }
        if (type == LOSS_LEDGER) {
            if (sampleFrameIndex != 0) throw new ProtocolException(ProtocolException.FORMAT);
            AnpdLossLedger.decode(plaintext);
        } else if (type == TYPE_FEC_XOR) {
            validateFecXor(plaintext);
        } else if (formatV2 != null) {
            validateV2(type, sampleFrameIndex, plaintext);
        }
        if (!wouldAccept(sequence)) throw new ProtocolException(ProtocolException.REPLAY);
        return new Packet(type, sessionId, sequence, sampleFrameIndex, plaintext);
    }

    synchronized void commit(long sequence) {
        if (!hasHighest) {
            hasHighest = true;
            highestSequence = sequence;
            replayBits = 1;
            return;
        }
        if (Long.compareUnsigned(sequence, highestSequence) > 0) {
            long advance = sequence - highestSequence;
            replayBits = Long.compareUnsigned(advance, 64L) >= 0 ? 1 : (replayBits << (int) advance) | 1;
            highestSequence = sequence;
        } else {
            replayBits |= 1L << (int) (highestSequence - sequence);
        }
    }

    synchronized void destroy() {
        destroyed = true;
        Arrays.fill(key, (byte) 0);
        Arrays.fill(nonceBuffer, (byte) 0);
        secretKeySpec = null;
        cipher = null;
        replayBits = 0;
        hasHighest = false;
        highestSequence = 0;
    }

    private static long readBigEndianLong(byte[] bytes, int offset) {
        return ((long) (bytes[offset] & 0xff) << 56)
                | ((long) (bytes[offset + 1] & 0xff) << 48)
                | ((long) (bytes[offset + 2] & 0xff) << 40)
                | ((long) (bytes[offset + 3] & 0xff) << 32)
                | ((long) (bytes[offset + 4] & 0xff) << 24)
                | ((long) (bytes[offset + 5] & 0xff) << 16)
                | ((long) (bytes[offset + 6] & 0xff) << 8)
                | (bytes[offset + 7] & 0xff);
    }

    private static void writeBigEndianLong(byte[] bytes, int offset, long value) {
        bytes[offset] = (byte) (value >>> 56);
        bytes[offset + 1] = (byte) (value >>> 48);
        bytes[offset + 2] = (byte) (value >>> 40);
        bytes[offset + 3] = (byte) (value >>> 32);
        bytes[offset + 4] = (byte) (value >>> 24);
        bytes[offset + 5] = (byte) (value >>> 16);
        bytes[offset + 6] = (byte) (value >>> 8);
        bytes[offset + 7] = (byte) value;
    }

    private boolean wouldAccept(long sequence) {
        if (!hasHighest) return true;
        if (Long.compareUnsigned(sequence, highestSequence) > 0) return true;
        long behind = highestSequence - sequence;
        return Long.compareUnsigned(behind, 64L) < 0 && (replayBits & (1L << (int) behind)) == 0;
    }

    static Format decodeFormat(Packet packet) throws ProtocolException {
        byte[] payload = packet.payload;
        if (packet.type != FORMAT || packet.sampleFrameIndex != 0 || payload.length != 7 || payload[0] != 1)
            throw new ProtocolException(ProtocolException.FORMAT);
        int channels = ((payload[1] & 0xff) << 8) | (payload[2] & 0xff);
        long rate = ((long) (payload[3] & 0xff) << 24) | ((long) (payload[4] & 0xff) << 16)
                | ((long) (payload[5] & 0xff) << 8) | (payload[6] & 0xff);
        if ((channels != 1 && channels != 2) || rate < 8000 || rate > 192000)
            throw new ProtocolException(ProtocolException.FORMAT);
        return new Format((int) rate, channels);
    }

    private void validateFecXor(byte[] payload) throws ProtocolException {
        if (payload.length < FEC_XOR_HEADER_BYTES)
            throw new ProtocolException(ProtocolException.FORMAT);
        int packetFrames = ((payload[8] & 0xff) << 8) | (payload[9] & 0xff);
        int groupSize = payload[10] & 0xff;
        int xorLen = ((payload[11] & 0xff) << 8) | (payload[12] & 0xff);
        if (packetFrames <= 0 || groupSize < 2 || groupSize > 8
                || xorLen <= 0 || xorLen > MAX_FEC_PAYLOAD_BYTES
                || payload.length != FEC_XOR_HEADER_BYTES + xorLen)
            throw new ProtocolException(ProtocolException.FORMAT);
        if (formatV2 != null && xorLen != packetFrames * formatV2.frameBytes)
            throw new ProtocolException(ProtocolException.FORMAT);
    }

    private void validateV2(int type, long frameIndex, byte[] payload) throws ProtocolException {
        if (type == LOSS_LEDGER) {
            if (frameIndex != 0) throw new ProtocolException(ProtocolException.FORMAT);
            AnpdLossLedger.decode(payload);
        } else if (type == FORMAT) {
            if (frameIndex != 0 || !Arrays.equals(payload, encodedFormatV2))
                throw new ProtocolException(ProtocolException.FORMAT);
        } else if (payload.length == 0 || payload.length % formatV2.frameBytes != 0) {
            throw new ProtocolException(ProtocolException.FORMAT);
        }
    }

    static final class AudioFormatV2 {
        final int profile, sampleFormat, channels, validBits, bytesPerSample, mode, sampleRate, frameBytes;
        private AudioFormatV2(int profile, int sampleFormat, int channels, int validBits,
                int bytesPerSample, int mode, int sampleRate, int frameBytes) {
            this.profile = profile; this.sampleFormat = sampleFormat; this.channels = channels;
            this.validBits = validBits; this.bytesPerSample = bytesPerSample; this.mode = mode;
            this.sampleRate = sampleRate; this.frameBytes = frameBytes;
        }
        static AudioFormatV2 forProfile(int profile, int mode) {
            if (profile < 1 || profile > 5 || mode < 0 || mode > 1)
                throw new IllegalArgumentException("unsupported v2 audio profile");
            if (profile == 1) return new AudioFormatV2(profile, 1, 2, 16, 2, mode, 48000, 4);
            if (profile == 2 || profile == 3)
                return new AudioFormatV2(profile, 2, 2, 24, 3, mode,
                        profile == 3 ? 96000 : 48000, 6);
            return new AudioFormatV2(profile, 3, 2, 32, 4, mode,
                    profile == 5 ? 96000 : 48000, 8);
        }
        byte[] encode() {
            ByteBuffer b = ByteBuffer.allocate(16).order(ByteOrder.BIG_ENDIAN);
            b.put((byte) 2).put((byte) profile).put((byte) sampleFormat).put((byte) channels)
                    .put((byte) validBits).put((byte) bytesPerSample).put((byte) mode).put((byte) 0)
                    .putInt(sampleRate).putShort((short) frameBytes).putShort((short) 0);
            return b.array();
        }
        static AudioFormatV2 decode(byte[] bytes) {
            if (bytes.length != 16 || bytes[0] != 2 || bytes[7] != 0 || bytes[14] != 0 || bytes[15] != 0)
                throw new IllegalArgumentException("invalid v2 audio descriptor");
            try {
                AudioFormatV2 f = forProfile(bytes[1] & 0xff, bytes[6] & 0xff);
                if (!Arrays.equals(f.encode(), bytes)) throw new IllegalArgumentException("invalid v2 audio descriptor");
                return f;
            } catch (IllegalArgumentException error) { throw new IllegalArgumentException("invalid v2 audio descriptor", error); }
        }
    }

    static final class Packet {
        final int type;
        final long sessionId;
        final long sequence;
        final long sampleFrameIndex;
        final byte[] payload;

        Packet(int type, long sessionId, long sequence, long sampleFrameIndex, byte[] payload) {
            this.type = type;
            this.sessionId = sessionId;
            this.sequence = sequence;
            this.sampleFrameIndex = sampleFrameIndex;
            this.payload = payload;
        }
    }

    static final class Format {
        final int sampleRate;
        final int channels;

        Format(int sampleRate, int channels) {
            this.sampleRate = sampleRate;
            this.channels = channels;
        }
    }

    static final class ProtocolException extends IOException {
        static final int HEADER = 1;
        static final int VERSION = 2;
        static final int TYPE = 3;
        static final int FLAGS = 4;
        static final int IDENTITY = 5;
        static final int LENGTH = 6;
        static final int AUTHENTICATION = 7;
        static final int REPLAY = 8;
        static final int FORMAT = 9;
        static final int AUDIO = 10;
        final int reason;

        ProtocolException(int reason) { this.reason = reason; }
        ProtocolException(int reason, Throwable cause) { super(cause); this.reason = reason; }
    }
}
