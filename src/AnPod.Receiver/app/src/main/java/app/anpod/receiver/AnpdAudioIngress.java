package app.anpod.receiver;

import com.anpod.server.FloatPcmFrameQueue;
import com.anpod.server.Float32LeCodec;
import com.anpod.server.Pcm24PackedCodec;

import java.io.IOException;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicLong;

/** Shared authenticated ANPD decoder and bounded queue ingress for UDP and AOA transports. */
final class AnpdAudioIngress implements AutoCloseable {
    enum Result { FORMAT, AUDIO, LOSS_LEDGER, FEC, IDENTITY, AUTHENTICATION, REPLAY, FORMAT_REJECTED, HEADER_REJECTED }

    private final UdpPacketDecoder decoder;
    private final UdpPacketDecoder.AudioFormatV2 formatV2;
    private final UdpPcmQueue pcmQueue;
    private final FloatPcmFrameQueue floatQueue;
    private final boolean requireFormatBeforeAudio;
    private final XorFecRecoverer fecRecoverer;
    private final AnpdLossLedger.Store lossLedger = new AnpdLossLedger.Store();
    private boolean formatSeen;
    private volatile boolean hasAuthenticatedAudio;
    private volatile long lastAuthenticatedAudioAtNanos;
    private volatile long droppedFloatFrames;
    private final AtomicLong authenticatedAudioPayloadBytes = new AtomicLong();
    private final AtomicLong authenticatedAudioFrames = new AtomicLong();
    private final AtomicLong fecRecoveredPackets = new AtomicLong();
    private final AtomicLong fecRecoveredFrames = new AtomicLong();

    private AnpdAudioIngress(long sessionId, byte[] key, UdpPacketDecoder.AudioFormatV2 formatV2,
            UdpPcmQueue pcmQueue, FloatPcmFrameQueue floatQueue, boolean requireFormatBeforeAudio,
            boolean streamTransport) {
        if (key == null || (pcmQueue == null) == (floatQueue == null)
                || (formatV2 == null && floatQueue != null)
                || (formatV2 != null && (formatV2.profile == 1) != (pcmQueue != null)))
            throw new IllegalArgumentException("ANPD ingress queue does not match its locked format");
        this.formatV2 = formatV2;
        this.pcmQueue = pcmQueue;
        this.floatQueue = floatQueue;
        this.requireFormatBeforeAudio = requireFormatBeforeAudio;
        this.fecRecoverer = streamTransport ? null : new XorFecRecoverer();
        decoder = formatV2 == null ? new UdpPacketDecoder(sessionId, key)
                : (streamTransport ? UdpPacketDecoder.newStreamV2(sessionId, key, formatV2)
                        : UdpPacketDecoder.newV2(sessionId, key, formatV2));
    }

    static AnpdAudioIngress udp(UdpSessionContext context, UdpPcmQueue pcmQueue,
            FloatPcmFrameQueue floatQueue) {
        if (context == null) throw new NullPointerException("context");
        byte[] key = context.copyKey();
        try { return new AnpdAudioIngress(context.sessionId, key, context.formatV2, pcmQueue, floatQueue, false, false); }
        finally { Arrays.fill(key, (byte) 0); }
    }

    static AnpdAudioIngress record(long sessionId, byte[] key, UdpPacketDecoder.AudioFormatV2 format,
            UdpPcmQueue pcmQueue, FloatPcmFrameQueue floatQueue) {
        if (format == null) throw new IllegalArgumentException("record stream requires a locked v2 format");
        return new AnpdAudioIngress(sessionId, key, format, pcmQueue, floatQueue, true, true);
    }

    static AnpdAudioIngress aoa(long sessionId, byte[] key, UdpPacketDecoder.AudioFormatV2 format,
            UdpPcmQueue pcmQueue, FloatPcmFrameQueue floatQueue) {
        return record(sessionId, key, format, pcmQueue, floatQueue);
    }

    Result accept(byte[] bytes, int length) {
        try {
            UdpPacketDecoder.Packet packet = decoder.open(bytes, length);
            if (requireFormatBeforeAudio && packet.type != UdpPacketDecoder.FORMAT && !formatSeen)
                throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
            if (packet.type == UdpPacketDecoder.LOSS_LEDGER && formatV2 == null && !formatSeen)
                throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
            if (packet.type == UdpPacketDecoder.LOSS_LEDGER) {
                lossLedger.apply(AnpdLossLedger.decode(packet.payload));
                decoder.commit(packet.sequence);
                return Result.LOSS_LEDGER;
            }
            if (packet.type == UdpPacketDecoder.TYPE_FEC_XOR) {
                if (fecRecoverer == null)
                    throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
                if (formatV2 == null && !formatSeen && pcmQueue.format() == null)
                    throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
                if (formatV2 == null) {
                    UdpPacketDecoder.Format fmt = pcmQueue.format();
                    int packetFrames = ((packet.payload[8] & 0xff) << 8) | (packet.payload[9] & 0xff);
                    int xorLen = ((packet.payload[11] & 0xff) << 8) | (packet.payload[12] & 0xff);
                    if (fmt != null && xorLen != packetFrames * fmt.channels * 2)
                        throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
                }
                decoder.commit(packet.sequence);
                fecRecoverer.onFecPacket(packet.payload, this::deliverRecovered);
                return Result.FEC;
            }
            if (formatV2 == null) {
                pcmQueue.accept(packet, decoder);
            } else if (pcmQueue != null) {
                pcmQueue.acceptV2Pcm16(packet, decoder);
            } else {
                acceptFloat(packet);
            }
            if (packet.type == UdpPacketDecoder.FORMAT) {
                formatSeen = true;
            } else {
                authenticatedAudioPayloadBytes.addAndGet(packet.payload.length);
                if (fecRecoverer != null) {
                    fecRecoverer.onAudioPacket(packet.sampleFrameIndex, packet.payload, this::deliverRecovered);
                }
            }
            return packet.type == UdpPacketDecoder.FORMAT ? Result.FORMAT : Result.AUDIO;
        } catch (UdpPacketDecoder.ProtocolException error) {
            return resultFor(error.reason);
        }
    }

    UdpPcmQueue pcmQueue() { return pcmQueue; }
    FloatPcmFrameQueue floatQueue() { return floatQueue; }
    boolean hasAuthenticatedAudio() { return pcmQueue == null ? hasAuthenticatedAudio : pcmQueue.hasAuthenticatedAudio(); }
    long lastAuthenticatedAudioAtNanos() {
        return pcmQueue == null ? lastAuthenticatedAudioAtNanos : pcmQueue.lastAuthenticatedAudioAtNanos();
    }
    long droppedFrames() { return pcmQueue == null ? droppedFloatFrames : pcmQueue.droppedFrames(); }
    long authenticatedAudioPayloadBytes() { return authenticatedAudioPayloadBytes.get(); }
    long authenticatedAudioFrames() { return authenticatedAudioFrames.get(); }
    long fecRecoveredPackets() { return fecRecoveredPackets.get(); }
    long fecRecoveredFrames() { return fecRecoveredFrames.get(); }
    void resetReceiverDropTrackingForPeriod() {
        if (pcmQueue != null) pcmQueue.resetReceiverDropTrackingForPeriod();
        if (floatQueue != null) floatQueue.resetReceiverDropTrackingForPeriod();
    }
    long lossLedgerPeriodEpoch() { return lossLedger.periodEpoch(); }
    long appliedLossLedgerRevision() { return lossLedger.appliedRevision(); }
    long lossCaptureTail() { return lossLedger.captureTail(); }
    long lossSettledThrough() { return lossLedger.settledThrough(); }
    long lossSourceSegmentGeneration() { return lossLedger.sourceSegmentGeneration(); }
    long lossSourceSegmentStart() { return lossLedger.sourceSegmentStart(); }
    boolean lossLedgerComplete() { return lossLedger.complete(); }
    AnpdLossLedger.Interval[] lossLedgerIntervals() { return lossLedger.intervals(); }
    com.anpod.server.SourceFrameRanges.Range[] receiverDropRanges() {
        return pcmQueue != null ? pcmQueue.receiverDropRanges() : floatQueue.receiverDropRanges();
    }
    long receiverDropRevision() {
        return pcmQueue != null ? pcmQueue.receiverDropRevision() : floatQueue.receiverDropRevision();
    }
    boolean receiverDropTrackingComplete() {
        return pcmQueue != null ? pcmQueue.receiverDropTrackingComplete() : floatQueue.receiverDropTrackingComplete();
    }

    void fail(IOException error) {
        if (pcmQueue != null) pcmQueue.fail(error); else floatQueue.fail(error);
    }

    void stopQueue() {
        if (pcmQueue != null) pcmQueue.stop(); else floatQueue.stop();
    }

    @Override public void close() {
        decoder.destroy();
        if (fecRecoverer != null) fecRecoverer.clear();
    }

    private void deliverRecovered(long frameIndex, byte[] payload, int payloadLen) {
        if (pcmQueue != null) {
            byte[] copy = Arrays.copyOf(payload, payloadLen);
            int frameBytes = formatV2 != null ? formatV2.frameBytes
                    : (pcmQueue.format() == null ? 0 : pcmQueue.format().channels * 2);
            if (frameBytes <= 0 || payloadLen % frameBytes != 0) return;
            int frameCount = payloadLen / frameBytes;
            if (pcmQueue.acceptRecovered(frameIndex, copy)) {
                authenticatedAudioPayloadBytes.addAndGet(payloadLen);
                fecRecoveredPackets.incrementAndGet();
                fecRecoveredFrames.addAndGet(frameCount);
            }
            return;
        }
        int frameBytes = formatV2.frameBytes;
        if (payloadLen <= 0 || payloadLen % frameBytes != 0) return;
        int frameCount = payloadLen / frameBytes;
        long frameEnd = frameIndex + frameCount;
        if (Long.compareUnsigned(frameEnd, frameIndex) <= 0) return;
        float[] samples = new float[frameCount * formatV2.channels];
        try {
            if (formatV2.sampleFormat == 3)
                Float32LeCodec.decode(payload, 0, samples.length, samples, 0);
            else
                Pcm24PackedCodec.decodeToFloat(payload, 0, samples.length, samples, 0);
        } catch (IllegalArgumentException invalidSample) {
            return;
        }
        hasAuthenticatedAudio = true;
        lastAuthenticatedAudioAtNanos = System.nanoTime();
        authenticatedAudioPayloadBytes.addAndGet(payloadLen);
        authenticatedAudioFrames.addAndGet(frameCount);
        fecRecoveredPackets.incrementAndGet();
        fecRecoveredFrames.addAndGet(frameCount);
        if (!floatQueue.offer(frameIndex, samples, frameCount)) droppedFloatFrames += frameCount;
    }

    private void acceptFloat(UdpPacketDecoder.Packet packet) throws UdpPacketDecoder.ProtocolException {
        if (packet.type == UdpPacketDecoder.FORMAT) {
            if (packet.sequence != 0) throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
            decoder.commit(packet.sequence);
            return;
        }
        if (packet.type != UdpPacketDecoder.AUDIO || packet.sequence == 0)
            throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
        int frameCount = packet.payload.length / formatV2.frameBytes;
        long frameEnd = packet.sampleFrameIndex + frameCount;
        if (Long.compareUnsigned(frameEnd, packet.sampleFrameIndex) <= 0)
            throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
        hasAuthenticatedAudio = true;
        lastAuthenticatedAudioAtNanos = System.nanoTime();
        float[] samples = new float[frameCount * formatV2.channels];
        try {
            if (formatV2.sampleFormat == 3)
                Float32LeCodec.decode(packet.payload, 0, samples.length, samples, 0);
            else
                Pcm24PackedCodec.decodeToFloat(packet.payload, 0, samples.length, samples, 0);
        } catch (IllegalArgumentException invalidSample) {
            throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT, invalidSample);
        }
        decoder.commit(packet.sequence);
        authenticatedAudioFrames.addAndGet(frameCount);
        if (!floatQueue.offer(packet.sampleFrameIndex, samples, frameCount)) droppedFloatFrames += frameCount;
    }

    private static Result resultFor(int reason) {
        switch (reason) {
            case UdpPacketDecoder.ProtocolException.AUTHENTICATION: return Result.AUTHENTICATION;
            case UdpPacketDecoder.ProtocolException.REPLAY: return Result.REPLAY;
            case UdpPacketDecoder.ProtocolException.IDENTITY: return Result.IDENTITY;
            case UdpPacketDecoder.ProtocolException.FORMAT: return Result.FORMAT_REJECTED;
            default: return Result.HEADER_REJECTED;
        }
    }

    /** Fixed-slot zero-allocation single-loss XOR FEC recoverer for UDP audio groups (2..=8). */
    static final class XorFecRecoverer {
        private static final int RECENT_AUDIO_SLOTS = 24;
        private static final int FEC_GROUP_SLOTS = 3;
        private static final int MAX_PAYLOAD = UdpPacketDecoder.MAX_FEC_PAYLOAD_BYTES;

        interface RecoverySink {
            void onRecovered(long frameIndex, byte[] payload, int payloadLen);
        }

        private static final class AudioSlot {
            boolean valid;
            long frameIndex;
            int payloadLen;
            final byte[] data = new byte[MAX_PAYLOAD];
        }

        private static final class FecGroup {
            boolean active;
            boolean recovered;
            long baseFrameIndex;
            int packetFrames;
            int groupSize;
            int payloadLen;
            long stamp;
            final byte[] xorData = new byte[MAX_PAYLOAD];
        }

        private final AudioSlot[] audioSlots = new AudioSlot[RECENT_AUDIO_SLOTS];
        private final FecGroup[] groups = new FecGroup[FEC_GROUP_SLOTS];
        private final byte[] scratch = new byte[MAX_PAYLOAD];
        private int audioCursor;
        private long groupStamp;

        XorFecRecoverer() {
            for (int i = 0; i < RECENT_AUDIO_SLOTS; i++) audioSlots[i] = new AudioSlot();
            for (int i = 0; i < FEC_GROUP_SLOTS; i++) groups[i] = new FecGroup();
        }

        void onAudioPacket(long frameIndex, byte[] payload, RecoverySink sink) {
            if (payload == null || payload.length == 0 || payload.length > MAX_PAYLOAD) return;
            AudioSlot slot = audioSlots[audioCursor];
            audioCursor = (audioCursor + 1) % RECENT_AUDIO_SLOTS;
            slot.valid = true;
            slot.frameIndex = frameIndex;
            slot.payloadLen = payload.length;
            System.arraycopy(payload, 0, slot.data, 0, payload.length);

            for (int i = 0; i < FEC_GROUP_SLOTS; i++) {
                FecGroup group = groups[i];
                if (!group.active || group.recovered || group.payloadLen != payload.length) continue;
                if (slotFor(frameIndex, group.baseFrameIndex, group.packetFrames, group.groupSize) >= 0) {
                    tryRecover(group, sink);
                }
            }
        }

        void onFecPacket(byte[] fecPayload, RecoverySink sink) {
            if (fecPayload == null || fecPayload.length < UdpPacketDecoder.FEC_XOR_HEADER_BYTES) return;
            long baseFrameIndex = readLongBe(fecPayload, 0);
            int packetFrames = ((fecPayload[8] & 0xff) << 8) | (fecPayload[9] & 0xff);
            int groupSize = fecPayload[10] & 0xff;
            int xorLen = ((fecPayload[11] & 0xff) << 8) | (fecPayload[12] & 0xff);
            if (packetFrames <= 0 || groupSize < 2 || groupSize > 8
                    || xorLen <= 0 || xorLen > MAX_PAYLOAD
                    || fecPayload.length != UdpPacketDecoder.FEC_XOR_HEADER_BYTES + xorLen) return;

            FecGroup target = null;
            for (int i = 0; i < FEC_GROUP_SLOTS; i++) {
                FecGroup g = groups[i];
                if ((g.active || g.recovered) && g.baseFrameIndex == baseFrameIndex
                        && g.packetFrames == packetFrames && g.groupSize == groupSize
                        && g.payloadLen == xorLen) {
                    if (g.recovered) return;
                    target = g;
                    break;
                }
            }
            if (target == null) {
                for (int i = 0; i < FEC_GROUP_SLOTS; i++) {
                    FecGroup g = groups[i];
                    if (!g.active && !g.recovered) {
                        target = g;
                        break;
                    }
                }
            }
            if (target == null) {
                target = groups[0];
                for (int i = 1; i < FEC_GROUP_SLOTS; i++) {
                    if (groups[i].stamp < target.stamp) target = groups[i];
                }
            }
            target.active = true;
            target.recovered = false;
            target.baseFrameIndex = baseFrameIndex;
            target.packetFrames = packetFrames;
            target.groupSize = groupSize;
            target.payloadLen = xorLen;
            target.stamp = ++groupStamp;
            System.arraycopy(fecPayload, UdpPacketDecoder.FEC_XOR_HEADER_BYTES,
                    target.xorData, 0, xorLen);
            tryRecover(target, sink);
        }

        void clear() {
            for (AudioSlot s : audioSlots) {
                s.valid = false;
                Arrays.fill(s.data, (byte) 0);
            }
            for (FecGroup g : groups) {
                g.active = false;
                g.recovered = false;
                Arrays.fill(g.xorData, (byte) 0);
            }
            Arrays.fill(scratch, (byte) 0);
            audioCursor = 0;
        }

        private void tryRecover(FecGroup group, RecoverySink sink) {
            int presentMask = 0;
            int presentCount = 0;
            for (int i = 0; i < RECENT_AUDIO_SLOTS; i++) {
                AudioSlot s = audioSlots[i];
                if (!s.valid || s.payloadLen != group.payloadLen) continue;
                int member = slotFor(s.frameIndex, group.baseFrameIndex, group.packetFrames, group.groupSize);
                if (member < 0) continue;
                int bit = 1 << member;
                if ((presentMask & bit) == 0) {
                    presentMask |= bit;
                    presentCount++;
                }
            }
            if (presentCount == group.groupSize) {
                group.active = false;
                group.recovered = true;
                return;
            }
            if (presentCount != group.groupSize - 1) return;

            int missingSlot = -1;
            for (int m = 0; m < group.groupSize; m++) {
                if ((presentMask & (1 << m)) == 0) {
                    missingSlot = m;
                    break;
                }
            }
            if (missingSlot < 0) return;

            System.arraycopy(group.xorData, 0, scratch, 0, group.payloadLen);
            int xoredMask = 0;
            for (int i = 0; i < RECENT_AUDIO_SLOTS; i++) {
                AudioSlot s = audioSlots[i];
                if (!s.valid || s.payloadLen != group.payloadLen) continue;
                int member = slotFor(s.frameIndex, group.baseFrameIndex, group.packetFrames, group.groupSize);
                if (member < 0) continue;
                int bit = 1 << member;
                if ((xoredMask & bit) != 0) continue;
                xoredMask |= bit;
                for (int b = 0; b < group.payloadLen; b++) {
                    scratch[b] ^= s.data[b];
                }
            }
            long missingFrameIndex = group.baseFrameIndex + (long) missingSlot * group.packetFrames;
            group.active = false;
            group.recovered = true;
            // Record recovered packet into recent audio ring? No need, group is already recovered.
            sink.onRecovered(missingFrameIndex, scratch, group.payloadLen);
        }

        private static int slotFor(long frameIndex, long baseFrameIndex, int packetFrames, int groupSize) {
            if (Long.compareUnsigned(frameIndex, baseFrameIndex) < 0) return -1;
            long delta = frameIndex - baseFrameIndex;
            long span = (long) packetFrames * groupSize;
            if (Long.compareUnsigned(delta, span) >= 0) return -1;
            if (delta % packetFrames != 0) return -1;
            return (int) (delta / packetFrames);
        }

        private static long readLongBe(byte[] bytes, int offset) {
            return ((long) (bytes[offset] & 0xff) << 56)
                    | ((long) (bytes[offset + 1] & 0xff) << 48)
                    | ((long) (bytes[offset + 2] & 0xff) << 40)
                    | ((long) (bytes[offset + 3] & 0xff) << 32)
                    | ((long) (bytes[offset + 4] & 0xff) << 24)
                    | ((long) (bytes[offset + 5] & 0xff) << 16)
                    | ((long) (bytes[offset + 6] & 0xff) << 8)
                    | (bytes[offset + 7] & 0xff);
        }
    }
}
