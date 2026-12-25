package app.anpod.receiver;

import com.anpod.server.Pcm16FrameStream;
import com.anpod.server.SourceFrameRanges;

import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.util.ArrayList;

/** Short-lock packet queue and byte-stream adapter for the existing AudioTrack worker. */
final class UdpPcmQueue {
    static final int CAPACITY_PACKETS = 32;
    private static final int LOW_LATENCY_INITIAL_MS = 20;
    private static final int BALANCED_INITIAL_MS = 40;
    private static final int LOW_LATENCY_MAX_MS = 60;
    private static final int BALANCED_MAX_MS = 150;
    private static final int QUEUE_HEADROOM_MS = 10;
    private static final int STEP_MS = 5;
    private static final int GROWTH_STEP_MS = 10;
    private static final int FADE_MS = 3;
    private static final long STABLE_DECAY_NS = 3_000_000_000L;
    private static final long JITTER_HYSTERESIS_NS = 2_000_000L;

    interface NanoClock { long nowNanos(); }
    private static final NanoClock SYSTEM_CLOCK = System::nanoTime;

    private final ArrayList<AudioPacket> packets = new ArrayList<>(CAPACITY_PACKETS);
    private final PairingProtocol.AudioParameters expectedParameters;
    private final boolean lowLatency;
    private final int initialTargetOverrideMs;
    private final NanoClock clock;
    private UdpPacketDecoder.Format format;
    private volatile boolean hasAuthenticatedAudio;
    private volatile long lastAuthenticatedAudioAtNanos;
    private boolean paused;
    private boolean stopped;
    private IOException failure;
    private boolean hasPlayoutFrame;
    private long playoutFrame;
    private long payloadGeneration;
    private long droppedFrames;
    private final SourceFrameRanges receiverDropRanges = new SourceFrameRanges();
    private long acceptedAudioFrames;
    private long audioPayloadBytes;
    private long expiredFrames;
    private long queuedFrames;
    private QueueInputStream activePayloadStream;
    private long trackUnderruns = -1;
    private long stableSinceNanos;
    private long jitterArrivalNanos;
    private long jitterSequence;
    private long jitterFrameIndex;
    private long jitterEstimateNanos;
    private boolean hasJitterSample;
    private int initialTargetFrames;
    private int targetFrames;
    private int maxTargetFrames;
    private int maxQueuedFrames;
    private long maxPacketAgeNanos;
    private long waitBudgetNanos;
    private boolean rebuffering = true;
    private long rebufferDeadlineNanos;
    private boolean gapWaitActive;
    private long gapWaitFrame;
    private long gapDeadlineNanos;
    private boolean fadeNext;
    private final byte[] lastRealTail = new byte[UdpPacketDecoder.MAX_PLAINTEXT_BYTES];
    private int lastRealFrameCount;
    private long plcEvents;
    private long plcRepeatedFrames;
    private long plcSilentFrames;
    private long plcOversizedGapSkips;

    UdpPcmQueue() { this(null, "balanced"); }

    UdpPcmQueue(PairingProtocol.AudioParameters expectedParameters) {
        this(expectedParameters, expectedParameters != null && expectedParameters.mode == 1
                ? "lowlatency" : "balanced");
    }

    UdpPcmQueue(PairingProtocol.AudioParameters expectedParameters, String playbackMode) {
        this(expectedParameters, playbackMode, SYSTEM_CLOCK);
    }

    UdpPcmQueue(PairingProtocol.AudioParameters expectedParameters, String playbackMode, NanoClock clock) {
        this.expectedParameters = expectedParameters;
        lowLatency = "lowlatency".equalsIgnoreCase(playbackMode);
        initialTargetOverrideMs = 0;
        this.clock = clock;
        if (expectedParameters != null) {
            format = new UdpPacketDecoder.Format(expectedParameters.sampleRate, expectedParameters.channels);
            updateBudget(expectedParameters.sampleRate);
        }
    }

    UdpPcmQueue(int sampleRate, int channels, String playbackMode) {
        this(sampleRate, channels, playbackMode, 0);
    }

    UdpPcmQueue(int sampleRate, int channels, String playbackMode, int initialTargetMs) {
        expectedParameters = null;
        lowLatency = "lowlatency".equalsIgnoreCase(playbackMode);
        initialTargetOverrideMs = initialTargetMs;
        clock = SYSTEM_CLOCK;
        format = new UdpPacketDecoder.Format(sampleRate, channels);
        updateBudget(sampleRate);
    }

    synchronized void configureAudioTrack(int preRollFrames) {
        if (format == null) return;
        // AudioTrack pre-roll is a separate device buffer, not part of this network jitter budget.
        updateBudget(format.sampleRate);
        updateWaitBudget();
        stableSinceNanos = clock.nowNanos();
        rebufferDeadlineNanos = packets.isEmpty() ? 0 : packets.get(0).enqueuedAtNanos + waitBudgetNanos;
        notifyAll();
    }

    synchronized void reportTrackUnderruns(int currentCount) {
        if (currentCount < 0) return;
        long now = clock.nowNanos();
        if (trackUnderruns < 0) {
            trackUnderruns = currentCount;
            stableSinceNanos = now;
            return;
        }
        long increase = Math.max(0, (long) currentCount - trackUnderruns);
        trackUnderruns = currentCount;
        if (increase > 0) {
            int stepFrames = framesForMillis(GROWTH_STEP_MS);
            targetFrames = (int) Math.min(maxTargetFrames,
                    targetFrames + Math.min(increase, CAPACITY_PACKETS) * stepFrames);
            updateWaitBudget();
            stableSinceNanos = now;
            notifyAll();
        }
    }

    synchronized void accept(UdpPacketDecoder.Packet packet, UdpPacketDecoder decoder)
            throws UdpPacketDecoder.ProtocolException {
        acceptAt(packet, decoder, clock.nowNanos());
    }

    synchronized void acceptAt(UdpPacketDecoder.Packet packet, UdpPacketDecoder decoder, long now)
            throws UdpPacketDecoder.ProtocolException {
        acceptAt(packet, decoder, now, false);
    }

    synchronized void acceptV2Pcm16(UdpPacketDecoder.Packet packet, UdpPacketDecoder decoder)
            throws UdpPacketDecoder.ProtocolException {
        acceptAt(packet, decoder, clock.nowNanos(), true);
    }

    synchronized boolean acceptRecovered(long frameIndex, byte[] payload) {
        return acceptRecoveredAt(frameIndex, payload, clock.nowNanos());
    }

    synchronized boolean acceptRecoveredAt(long frameIndex, byte[] payload, long now) {
        if (stopped || paused || format == null || payload == null || payload.length == 0) return false;
        int frameBytes = format.channels * 2;
        if (payload.length % frameBytes != 0) return false;
        int frameCount = payload.length / frameBytes;
        long frameEnd = frameIndex + frameCount;
        if (Long.compareUnsigned(frameEnd, frameIndex) <= 0) return false;
        return enqueueAudio(0L, frameIndex, frameCount, frameEnd, payload, now, false);
    }

    private void acceptAt(UdpPacketDecoder.Packet packet, UdpPacketDecoder decoder, long now, boolean lockedV2)
            throws UdpPacketDecoder.ProtocolException {
        if (stopped) throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.AUDIO);
        if (packet.type == UdpPacketDecoder.FORMAT) {
            if (packet.sequence != 0 || packet.sampleFrameIndex != 0)
                throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
            if (lockedV2) {
                if (format == null) throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
                decoder.commit(packet.sequence);
                return;
            }
            UdpPacketDecoder.Format acceptedFormat = UdpPacketDecoder.decodeFormat(packet);
            if (expectedParameters != null && (acceptedFormat.sampleRate != expectedParameters.sampleRate
                    || acceptedFormat.channels != expectedParameters.channels))
                throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
            if (format != null && (acceptedFormat.sampleRate != format.sampleRate
                    || acceptedFormat.channels != format.channels))
                throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
            decoder.commit(packet.sequence);
            if (format != null) return;
            format = acceptedFormat;
            updateBudget(format.sampleRate);
            stableSinceNanos = now;
            notifyAll();
            return;
        }

        if (packet.type != UdpPacketDecoder.AUDIO || packet.sequence == 0 || format == null || packet.payload.length == 0)
            throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
        int frameBytes = format.channels * 2;
        if (packet.payload.length % frameBytes != 0)
            throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);
        int frameCount = packet.payload.length / frameBytes;
        long frameEnd = packet.sampleFrameIndex + frameCount;
        if (Long.compareUnsigned(frameEnd, packet.sampleFrameIndex) <= 0)
            throw new UdpPacketDecoder.ProtocolException(UdpPacketDecoder.ProtocolException.FORMAT);

        decoder.commit(packet.sequence);
        enqueueAudio(packet.sequence, packet.sampleFrameIndex, frameCount, frameEnd, packet.payload, now, true);
    }

    private boolean enqueueAudio(long sequence, long frameIndex, int frameCount, long frameEnd,
            byte[] payload, long now, boolean updateJitter) {
        acceptedAudioFrames += frameCount;
        audioPayloadBytes += payload.length;
        lastAuthenticatedAudioAtNanos = now;
        hasAuthenticatedAudio = true;
        if (paused) {
            droppedFrames += frameCount;
            advancePlayoutFrame(frameEnd);
            return false;
        }
        if (hasPlayoutFrame && Long.compareUnsigned(frameIndex, playoutFrame) < 0) {
            droppedFrames += frameCount;
            if (Long.compareUnsigned(frameEnd, playoutFrame) > 0) {
                noteReceiverDrop(playoutFrame, (int) (frameEnd - playoutFrame));
                advancePlayoutFrame(frameEnd);
                markDiscontinuity();
            }
            return false;
        }

        expireStalePackets(now);
        discardBehindWatermark();
        AudioPacket audio = new AudioPacket(sequence, frameIndex, frameCount, payload, now);
        int insertAt = 0;
        while (insertAt < packets.size()
                && Long.compareUnsigned(packets.get(insertAt).frameIndex, audio.frameIndex) < 0) insertAt++;
        if (insertAt < packets.size()
                && packets.get(insertAt).frameIndex == audio.frameIndex) {
            droppedFrames += frameCount;
            AudioPacket existing = packets.get(insertAt);
            long existingEnd = existing.frameIndex + existing.frameCount;
            if (Long.compareUnsigned(frameEnd, existingEnd) > 0)
                noteReceiverDropUncovered(existingEnd, frameEnd);
            return false;
        }
        int evictions = 0;
        long remainingFrames = queuedFrames;
        int remainingPackets = packets.size();
        boolean predictedWatermarkSet = hasPlayoutFrame;
        long predictedWatermark = playoutFrame;
        boolean needsEviction = packets.size() >= CAPACITY_PACKETS
                || queuedFrames + frameCount > maxQueuedFrames;
        if (needsEviction && insertAt == 0 && !packets.isEmpty()) {
            droppedFrames += frameCount;
            noteReceiverDrop(frameIndex, frameCount);
            expiredFrames += frameCount;
            return false;
        }
        while (remainingPackets > 0 && (remainingPackets >= CAPACITY_PACKETS
                || remainingFrames + frameCount > maxQueuedFrames)) {
            AudioPacket stale = packets.get(evictions++);
            remainingFrames -= stale.frameCount;
            remainingPackets--;
            long end = stale.frameIndex + stale.frameCount;
            if (!predictedWatermarkSet || Long.compareUnsigned(end, predictedWatermark) > 0) {
                predictedWatermark = end;
                predictedWatermarkSet = true;
            }
        }
        if (frameCount > maxQueuedFrames || remainingFrames + frameCount > maxQueuedFrames
                || (evictions > 0 && predictedWatermarkSet
                        && Long.compareUnsigned(audio.frameIndex, predictedWatermark) < 0)) {
            droppedFrames += frameCount;
            noteReceiverDrop(frameIndex, frameCount);
            expiredFrames += frameCount;
            return false;
        }
        int insertionAfterEvictions = Math.max(0, insertAt - evictions);
        int previousIndex = evictions + insertionAfterEvictions - 1;
        int nextIndex = evictions + insertionAfterEvictions;
        if ((previousIndex >= evictions && Long.compareUnsigned(audio.frameIndex,
                        packets.get(previousIndex).frameIndex + packets.get(previousIndex).frameCount) < 0)
                || (nextIndex < packets.size() && Long.compareUnsigned(audio.frameIndex + frameCount,
                        packets.get(nextIndex).frameIndex) > 0)) {
            droppedFrames += frameCount;
            noteReceiverDropUncovered(audio.frameIndex, frameEnd);
            return false;
        }
        for (int i = 0; i < evictions; i++) {
            AudioPacket stale = packets.remove(0);
            queuedFrames -= stale.frameCount;
            dropQueuedPacket(stale, true);
        }
        discardBehindWatermark();
        insertAt = 0;
        while (insertAt < packets.size()
                && Long.compareUnsigned(packets.get(insertAt).frameIndex, audio.frameIndex) < 0) insertAt++;
        if ((hasPlayoutFrame && Long.compareUnsigned(audio.frameIndex, playoutFrame) < 0)
                || queuedFrames + frameCount > maxQueuedFrames) {
            droppedFrames += frameCount;
            noteReceiverDrop(frameIndex, frameCount);
            expiredFrames += frameCount;
            long end = audio.frameIndex + frameCount;
            boolean future = !hasPlayoutFrame || Long.compareUnsigned(end, playoutFrame) > 0;
            advancePlayoutFrame(end);
            if (future) markDiscontinuity();
            return false;
        }
        boolean wasEmpty = packets.isEmpty();
        packets.add(insertAt, audio);
        queuedFrames += frameCount;
        if (updateJitter) updateJitterTarget(audio, now);
        if (rebuffering && wasEmpty) rebufferDeadlineNanos = now + waitBudgetNanos;
        notifyAll();
        return true;
    }

    synchronized UdpPacketDecoder.Format awaitFormat() throws IOException {
        while (format == null && !stopped) waitForChange();
        if (format == null && failure != null) throw failure;
        return format;
    }

    synchronized AudioPacket take() throws IOException {
        discardBehindWatermark();
        while ((packets.isEmpty() || paused) && !stopped) {
            waitForChange();
            discardBehindWatermark();
        }
        if (packets.isEmpty() && failure != null) throw failure;
        if (stopped) return null;
        AudioPacket packet = packets.remove(0);
        queuedFrames -= packet.frameCount;
        playoutFrame = packet.frameIndex + packet.frameCount;
        hasPlayoutFrame = true;
        discardBehindWatermark();
        return packet;
    }

    synchronized void setPaused(boolean value) {
        if (paused == value) return;
        paused = value;
        payloadGeneration++;
        gapWaitActive = false;
        rebuffering = true;
        rebufferDeadlineNanos = 0;
        if (paused) {
            clearPlcHistory();
            for (AudioPacket packet : packets) {
                droppedFrames += packet.frameCount;
                advancePlayoutFrame(packet.frameIndex + packet.frameCount);
            }
            packets.clear();
            queuedFrames = 0;
            if (activePayloadStream != null && activePayloadStream.currentPayload != null) {
                droppedFrames += (activePayloadStream.currentPayload.length
                        - activePayloadStream.payloadOffset) / (format.channels * 2);
                activePayloadStream.currentPayload = null;
                activePayloadStream.payloadOffset = 0;
                activePayloadStream.enqueuedAtNanos = 0;
                activePayloadStream.currentPayloadIsReal = false;
            }
            activePayloadStream = null;
        } else {
            fadeNext = true;
            stableSinceNanos = clock.nowNanos();
        }
        notifyAll();
    }

    private void updateBudget(int sampleRate) {
        if (sampleRate <= 0) return;
        int maxMs = lowLatency ? LOW_LATENCY_MAX_MS : BALANCED_MAX_MS;
        int initialMs = initialTargetOverrideMs > 0
                ? Math.min(initialTargetOverrideMs, maxMs)
                : (lowLatency ? LOW_LATENCY_INITIAL_MS : BALANCED_INITIAL_MS);
        initialTargetFrames = Math.max(1, sampleRate * initialMs / 1000);
        maxTargetFrames = Math.max(initialTargetFrames, sampleRate * maxMs / 1000);
        targetFrames = Math.min(Math.max(targetFrames, initialTargetFrames), maxTargetFrames);
        maxQueuedFrames = framesForMillis(maxMs + QUEUE_HEADROOM_MS);
        maxPacketAgeNanos = (maxMs + QUEUE_HEADROOM_MS) * 1_000_000L;
        updateWaitBudget();
    }

    private void updateJitterTarget(AudioPacket audio, long now) {
        boolean newerSample = hasJitterSample
                && Long.compareUnsigned(audio.sequence, jitterSequence) > 0
                && Long.compareUnsigned(audio.frameIndex, jitterFrameIndex) > 0;
        long arrivalDelta = now - jitterArrivalNanos;
        if (newerSample && arrivalDelta >= 0) {
            long frameDelta = audio.frameIndex - jitterFrameIndex;
            long expectedDelta = frameDeltaNanos(frameDelta, format.sampleRate);
            long deviation = Math.abs(arrivalDelta - expectedDelta);
            jitterEstimateNanos += (deviation - jitterEstimateNanos) / 16;
            long currentMarginNanos = frameDeltaNanos(
                    Math.max(0, targetFrames - initialTargetFrames), format.sampleRate);
            long stableDeviationThresholdNanos = Math.max(JITTER_HYSTERESIS_NS, currentMarginNanos / 2);
            if (deviation > JITTER_HYSTERESIS_NS) {
                int jitterFrames = jitterFrames(jitterEstimateNanos, format.sampleRate);
                int desired = (int) Math.min(maxTargetFrames,
                        (long) initialTargetFrames + 2L * jitterFrames);
                if (desired > targetFrames) {
                    targetFrames = Math.min(maxTargetFrames,
                            Math.max(desired, targetFrames + framesForMillis(GROWTH_STEP_MS)));
                    updateWaitBudget();
                    stableSinceNanos = now;
                } else if (deviation > stableDeviationThresholdNanos) {
                    stableSinceNanos = now;
                }
            }
        }
        if (!hasJitterSample || newerSample) {
            jitterArrivalNanos = now;
            jitterSequence = audio.sequence;
            jitterFrameIndex = audio.frameIndex;
            hasJitterSample = true;
        }
    }

    private static long frameDeltaNanos(long unsignedFrames, int sampleRate) {
        long wholeSeconds = Long.divideUnsigned(unsignedFrames, sampleRate);
        long remainderFrames = Long.remainderUnsigned(unsignedFrames, sampleRate);
        if (Long.compareUnsigned(wholeSeconds, Long.MAX_VALUE / 1_000_000_000L) > 0)
            return Long.MAX_VALUE;
        long wholeNanos = wholeSeconds * 1_000_000_000L;
        long remainderNanos = remainderFrames * 1_000_000_000L / sampleRate;
        return wholeNanos > Long.MAX_VALUE - remainderNanos
                ? Long.MAX_VALUE : wholeNanos + remainderNanos;
    }

    private static int jitterFrames(long jitterNanos, int sampleRate) {
        long maximumNanos = (long) Integer.MAX_VALUE * 1_000_000_000L / sampleRate;
        if (jitterNanos >= maximumNanos) return Integer.MAX_VALUE;
        long wholeSeconds = jitterNanos / 1_000_000_000L;
        long remainderNanos = jitterNanos % 1_000_000_000L;
        long frames = wholeSeconds * sampleRate + remainderNanos * sampleRate / 1_000_000_000L;
        return (int) Math.min(Integer.MAX_VALUE, frames);
    }

    private void updateWaitBudget() {
        int sampleRate = format != null ? format.sampleRate
                : expectedParameters != null ? expectedParameters.sampleRate : 0;
        waitBudgetNanos = sampleRate <= 0 ? 0 : (long) targetFrames * 1_000_000_000L / sampleRate;
    }

    private int framesForMillis(int millis) {
        int sampleRate = format != null ? format.sampleRate
                : expectedParameters != null ? expectedParameters.sampleRate : 0;
        return sampleRate <= 0 ? 1 : Math.max(1, sampleRate * millis / 1000);
    }

    synchronized void decayTarget(long now) {
        if (targetFrames <= initialTargetFrames || now - stableSinceNanos < STABLE_DECAY_NS) return;
        targetFrames = Math.max(initialTargetFrames, targetFrames - framesForMillis(STEP_MS));
        updateWaitBudget();
        stableSinceNanos = now;
    }

    synchronized void expireStalePackets(long nowNanos) {
        boolean changed = false;
        for (int index = packets.size() - 1; index >= 0; index--) {
            AudioPacket packet = packets.get(index);
            if (nowNanos - packet.enqueuedAtNanos > maxPacketAgeNanos) {
                packets.remove(index);
                queuedFrames -= packet.frameCount;
                dropQueuedPacket(packet, true);
                changed = true;
            }
        }
        if (changed) {
            discardBehindWatermark();
            rebuffering = true;
            rebufferDeadlineNanos = packets.isEmpty() ? 0 : nowNanos + waitBudgetNanos;
        }
    }

    private void discardBehindWatermark() {
        while (hasPlayoutFrame && !packets.isEmpty()
                && Long.compareUnsigned(packets.get(0).frameIndex, playoutFrame) < 0) {
            AudioPacket stale = packets.remove(0);
            queuedFrames -= stale.frameCount;
            droppedFrames += stale.frameCount;
            noteReceiverDrop(stale.frameIndex, stale.frameCount);
            expiredFrames += stale.frameCount;
            long end = stale.frameIndex + stale.frameCount;
            if (Long.compareUnsigned(end, playoutFrame) > 0) {
                advancePlayoutFrame(end);
                markDiscontinuity();
            }
        }
    }

    private void dropQueuedPacket(AudioPacket packet, boolean expired) {
        droppedFrames += packet.frameCount;
        noteReceiverDrop(packet.frameIndex, packet.frameCount);
        if (expired) expiredFrames += packet.frameCount;
        long end = packet.frameIndex + packet.frameCount;
        boolean future = !hasPlayoutFrame || Long.compareUnsigned(end, playoutFrame) > 0;
        advancePlayoutFrame(end);
        if (future) markDiscontinuity();
    }

    private void advancePlayoutFrame(long frame) {
        if (!hasPlayoutFrame || Long.compareUnsigned(frame, playoutFrame) > 0) {
            playoutFrame = frame;
            hasPlayoutFrame = true;
        }
    }

    private void markDiscontinuity() {
        clearPlcHistory();
        payloadGeneration++;
        fadeNext = true;
        gapWaitActive = false;
    }

    private synchronized int readPayload(QueueInputStream stream, byte[] target, int offset, int length)
            throws IOException {
        while (true) {
            if (stream.payloadGeneration != payloadGeneration) {
                if (stream.currentPayload != null) {
                    clearPlcHistory();
                    int frameBytes = format.channels * 2;
                    droppedFrames += (stream.currentPayload.length - stream.payloadOffset) / frameBytes;
                    if (stream.currentPayloadIsReal) noteReceiverDrop(
                            stream.currentPayloadFrameIndex + stream.payloadOffset / frameBytes,
                            (stream.currentPayload.length - stream.payloadOffset) / frameBytes);
                    stream.currentPayload = null;
                    stream.payloadOffset = 0;
                    stream.enqueuedAtNanos = 0;
                    stream.currentPayloadIsReal = false;
                    if (activePayloadStream == stream) {
                        activePayloadStream = null;
                    }
                }
                stream.payloadGeneration = payloadGeneration;
            }
            if (failure != null) throw failure;
            if (stopped) return -1;
            if (paused) {
                waitForChange();
                continue;
            }

            long now = clock.nowNanos();
            decayTarget(now);
            int frameBytes = format.channels * 2;
            if (stream.currentPayload != null) {
                if (expireCurrentPayload(stream, now)) {
                    stream.payloadGeneration = payloadGeneration;
                    continue;
                }
                int count = Math.min(length, stream.currentPayload.length - stream.payloadOffset);
                stream.recordSourceBytes(stream.currentPayloadFrameIndex, !stream.currentPayloadIsReal,
                        stream.payloadOffset, count, frameBytes);
                System.arraycopy(stream.currentPayload, stream.payloadOffset, target, offset, count);
                stream.payloadOffset += count;
                if (stream.currentPayloadIsReal) stream.sourceBytesDelivered += count;
                else stream.syntheticBytesDelivered += count;
                if (stream.payloadOffset == stream.currentPayload.length) {
                    if (stream.currentPayloadIsReal) {
                        int tailBytes = Math.min(stream.currentPayload.length, lastRealTail.length);
                        tailBytes -= tailBytes % frameBytes;
                        if (tailBytes > 0) {
                            System.arraycopy(stream.currentPayload,
                                    stream.currentPayload.length - tailBytes,
                                    lastRealTail, 0, tailBytes);
                        }
                        lastRealFrameCount = tailBytes / frameBytes;
                    }
                    stream.currentPayload = null;
                    stream.payloadOffset = 0;
                    stream.enqueuedAtNanos = 0;
                    stream.currentPayloadIsReal = false;
                    if (activePayloadStream == stream) {
                        activePayloadStream = null;
                    }
                }
                return count;
            }

            expireStalePackets(now);
            if (packets.isEmpty()) {
                rebuffering = true;
                rebufferDeadlineNanos = 0;
                waitForChange();
                continue;
            }

            long packetWaitDeadline = rebufferDeadlineNanos;
            if (rebuffering && targetFrames > 0 && queuedFrames < targetFrames) {
                if (rebufferDeadlineNanos == 0)
                    rebufferDeadlineNanos = packets.get(0).enqueuedAtNanos + waitBudgetNanos;
                long remaining = rebufferDeadlineNanos - now;
                if (remaining > 0) {
                    waitForChange(remaining);
                    continue;
                }
            }
            packetWaitDeadline = rebufferDeadlineNanos;
            rebuffering = false;
            rebufferDeadlineNanos = 0;

            AudioPacket next = packets.get(0);
            if (hasPlayoutFrame && Long.compareUnsigned(next.frameIndex, playoutFrame) > 0) {
                if (!gapWaitActive || gapWaitFrame != playoutFrame) {
                    gapWaitActive = true;
                    gapWaitFrame = playoutFrame;
                    gapDeadlineNanos = packetWaitDeadline > 0
                            ? packetWaitDeadline : next.enqueuedAtNanos + waitBudgetNanos;
                }
                long remaining = gapDeadlineNanos - now;
                if (remaining > 0 && queuedFrames < targetFrames) {
                    waitForChange(remaining);
                    continue;
                }
                long gapFrames = next.frameIndex - playoutFrame;
                if (Long.compareUnsigned(gapFrames, targetFrames) <= 0) {
                    int boundedGapFrames = (int) gapFrames;
                    int repeatedFrames = Math.min(boundedGapFrames, lastRealFrameCount);
                    byte[] concealment = new byte[boundedGapFrames * frameBytes];
                    if (repeatedFrames > 0) {
                        for (int frame = 0; frame < repeatedFrames; frame++) {
                            int srcOffset = (lastRealFrameCount - 1 - frame) * frameBytes;
                            int dstOffset = frame * frameBytes;
                            System.arraycopy(lastRealTail, srcOffset, concealment, dstOffset, frameBytes);
                        }
                        fadeOut(concealment, repeatedFrames, format.channels);
                    }
                    plcEvents++;
                    plcRepeatedFrames += repeatedFrames;
                    plcSilentFrames += boundedGapFrames - repeatedFrames;
                    markDiscontinuity();
                    stream.currentPayload = concealment;
                    stream.currentPayloadFrameIndex = playoutFrame;
                    stream.payloadOffset = 0;
                    stream.enqueuedAtNanos = now;
                    stream.currentPayloadIsReal = false;
                    stream.payloadGeneration = payloadGeneration;
                    activePayloadStream = stream;
                    playoutFrame = next.frameIndex;
                    hasPlayoutFrame = true;
                    gapWaitActive = false;
                    continue;
                }
                plcOversizedGapSkips++;
                clearPlcHistory();
                markDiscontinuity();
            }

            next = packets.remove(0);
            queuedFrames -= next.frameCount;
            if (hasPlayoutFrame && Long.compareUnsigned(next.frameIndex, playoutFrame) > 0) fadeNext = true;
            if (fadeNext) {
                fadeIn(next.payload, format.channels, format.sampleRate);
                fadeNext = false;
            }
            playoutFrame = next.frameIndex + next.frameCount;
            hasPlayoutFrame = true;
            discardBehindWatermark();
            gapWaitActive = false;
            stream.currentPayload = next.payload;
            stream.currentPayloadFrameIndex = next.frameIndex;
            stream.payloadOffset = 0;
            stream.enqueuedAtNanos = next.enqueuedAtNanos;
            stream.currentPayloadIsReal = true;
            stream.payloadGeneration = payloadGeneration;
            activePayloadStream = stream;
        }
    }

    synchronized boolean expireCurrentPayload(QueueInputStream stream, long nowNanos) {
        if (stream.currentPayload == null || nowNanos - stream.enqueuedAtNanos <= maxPacketAgeNanos) return false;
        int frameBytes = format.channels * 2;
        int remainingFrames = (stream.currentPayload.length - stream.payloadOffset) / frameBytes;
        droppedFrames += remainingFrames;
        if (stream.currentPayloadIsReal) noteReceiverDrop(
                stream.currentPayloadFrameIndex + stream.payloadOffset / frameBytes, remainingFrames);
        expiredFrames += remainingFrames;
        stream.currentPayload = null;
        stream.payloadOffset = 0;
        stream.enqueuedAtNanos = 0;
        stream.currentPayloadIsReal = false;
        clearPlcHistory();
        if (activePayloadStream == stream) {
            activePayloadStream = null;
        }
        markDiscontinuity();
        return true;
    }

    private void fadeIn(byte[] payload, int channels, int sampleRate) {
        int frameBytes = channels * 2;
        int frames = payload.length / frameBytes;
        int fadeFrames = Math.min(frames, Math.max(1, sampleRate * FADE_MS / 1000));
        for (int frame = 0; frame < fadeFrames; frame++) {
            int gainNumerator = frame + 1;
            for (int channel = 0; channel < channels; channel++) {
                int index = frame * frameBytes + channel * 2;
                short sample = (short) ((payload[index] & 0xff) | (payload[index + 1] << 8));
                int faded = sample * gainNumerator / fadeFrames;
                payload[index] = (byte) faded;
                payload[index + 1] = (byte) (faded >>> 8);
            }
        }
    }

    private static void fadeOut(byte[] payload, int frames, int channels) {
        int frameBytes = channels * 2;
        for (int frame = 0; frame < frames; frame++) {
            int gainNumerator = frames - frame - 1;
            for (int channel = 0; channel < channels; channel++) {
                int index = frame * frameBytes + channel * 2;
                short sample = (short) ((payload[index] & 0xff) | (payload[index + 1] << 8));
                int faded = sample * gainNumerator / frames;
                payload[index] = (byte) faded;
                payload[index + 1] = (byte) (faded >>> 8);
            }
        }
    }

    private void clearPlcHistory() {
        lastRealFrameCount = 0;
    }

    synchronized void stop() {
        if (stopped) return;
        stopped = true;
        packets.clear();
        queuedFrames = 0;
        activePayloadStream = null;
        clearPlcHistory();
        payloadGeneration++;
        notifyAll();
    }

    synchronized void fail(IOException error) {
        if (stopped) return;
        failure = error;
        stopped = true;
        packets.clear();
        queuedFrames = 0;
        activePayloadStream = null;
        clearPlcHistory();
        payloadGeneration++;
        notifyAll();
    }

    private void noteReceiverDrop(long start, int frameCount) {
        if (frameCount > 0) receiverDropRanges.add(start, frameCount);
    }

    private void noteReceiverDropUncovered(long start, long end) {
        long cursor = start;
        for (AudioPacket packet : packets) {
            long packetEnd = packet.frameIndex + packet.frameCount;
            if (Long.compareUnsigned(packetEnd, cursor) <= 0) continue;
            if (Long.compareUnsigned(packet.frameIndex, end) >= 0) break;
            if (Long.compareUnsigned(packet.frameIndex, cursor) > 0) {
                long gapEnd = Long.compareUnsigned(packet.frameIndex, end) < 0 ? packet.frameIndex : end;
                noteReceiverDrop(cursor, (int) (gapEnd - cursor));
            }
            if (Long.compareUnsigned(packetEnd, cursor) > 0) cursor = packetEnd;
            if (Long.compareUnsigned(cursor, end) >= 0) return;
        }
        if (Long.compareUnsigned(cursor, end) < 0) noteReceiverDrop(cursor, (int) (end - cursor));
    }

    synchronized void resetReceiverDropTrackingForPeriod() { receiverDropRanges.clear(); }
    synchronized SourceFrameRanges.Range[] receiverDropRanges() { return receiverDropRanges.snapshot(); }
    synchronized long receiverDropRevision() { return receiverDropRanges.revision(); }
    synchronized boolean receiverDropTrackingComplete() { return receiverDropRanges.complete(); }
    synchronized int size() { return packets.size(); }
    synchronized long droppedFrames() { return droppedFrames; }
    synchronized long expiredFrames() { return expiredFrames; }
    synchronized int targetFrames() { return targetFrames; }
    synchronized long queuedFrames() { return queuedFrames; }
    synchronized long sourceBufferedFrames() {
        long buffered = queuedFrames;
        if (activePayloadStream != null
                && activePayloadStream.payloadGeneration == payloadGeneration
                && activePayloadStream.currentPayloadIsReal) {
            buffered += (activePayloadStream.currentPayload.length - activePayloadStream.payloadOffset)
                    / (format.channels * 2);
        }
        return buffered;
    }
    synchronized long payloadGeneration() { return payloadGeneration; }
    synchronized long acceptedAudioFrames() { return acceptedAudioFrames; }

    synchronized long audioPayloadBytes() { return audioPayloadBytes; }

    synchronized long concealedFrames() { return plcRepeatedFrames + plcSilentFrames; }

    synchronized long plcEvents() { return plcEvents; }
    synchronized long plcRepeatedFrames() { return plcRepeatedFrames; }
    synchronized long plcSilentFrames() { return plcSilentFrames; }
    synchronized long plcOversizedGapSkips() { return plcOversizedGapSkips; }
    synchronized UdpPacketDecoder.Format format() { return format; }
    boolean hasAuthenticatedAudio() { return hasAuthenticatedAudio; }
    long lastAuthenticatedAudioAtNanos() { return lastAuthenticatedAudioAtNanos; }

    InputStream asPcmInputStream() { return new QueueInputStream(this); }

    private void waitForChange() throws InterruptedIOException {
        try {
            wait();
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            InterruptedIOException error = new InterruptedIOException("UDP playback interrupted");
            error.initCause(interrupted);
            throw error;
        }
    }

    private void waitForChange(long nanos) throws InterruptedIOException {
        try {
            long millis = nanos / 1_000_000L;
            int extraNanos = (int) (nanos % 1_000_000L);
            wait(millis, extraNanos);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            InterruptedIOException error = new InterruptedIOException("UDP playback interrupted");
            error.initCause(interrupted);
            throw error;
        }
    }

    static final class AudioPacket {
        final long sequence;
        final long frameIndex;
        final int frameCount;
        final byte[] payload;
        final long enqueuedAtNanos;

        AudioPacket(long sequence, long frameIndex, int frameCount, byte[] payload, long enqueuedAtNanos) {
            this.sequence = sequence;
            this.frameIndex = frameIndex;
            this.frameCount = frameCount;
            this.payload = payload;
            this.enqueuedAtNanos = enqueuedAtNanos;
        }
    }

    static final class QueueInputStream extends InputStream {
        private final UdpPcmQueue queue;
        private final byte[] formatHeader = new byte[8];
        private boolean headerReady;
        private boolean closed;
        private int headerOffset;
        private byte[] currentPayload;
        private int payloadOffset;
        private long payloadGeneration = -1;
        private long enqueuedAtNanos;
        private boolean currentPayloadIsReal;
        private long currentPayloadFrameIndex;
        private long sourceBytesDelivered;
        private long syntheticBytesDelivered;
        private static final int MAX_SOURCE_RANGES = 64;
        private final long[] rangeStarts = new long[MAX_SOURCE_RANGES];
        private final int[] rangeCounts = new int[MAX_SOURCE_RANGES];
        private final boolean[] rangeSynthetic = new boolean[MAX_SOURCE_RANGES];
        private int rangeCount;
        private boolean rangeBatchComplete = true;
        private int partialFrameBytes;
        private long partialFrameIndex;
        private boolean partialFrameSynthetic;

        QueueInputStream(UdpPcmQueue queue) { this.queue = queue; }

        @Override
        public int read() throws IOException {
            byte[] one = new byte[1];
            int count = read(one, 0, 1);
            return count < 0 ? -1 : one[0] & 0xff;
        }

        @Override
        public int read(byte[] target, int offset, int length) throws IOException {
            if (target == null) throw new NullPointerException("target");
            if (offset < 0 || length < 0 || length > target.length - offset)
                throw new IndexOutOfBoundsException();
            if (length == 0) return 0;
            if (closed) return -1;
            if (!headerReady) {
                UdpPacketDecoder.Format format = queue.awaitFormat();
                if (format == null) return -1;
                writeLittleInt(formatHeader, 0, format.sampleRate);
                writeLittleShort(formatHeader, 4, format.channels);
                writeLittleShort(formatHeader, 6, 16);
                headerReady = true;
            }
            if (headerOffset < formatHeader.length) {
                int count = Math.min(length, formatHeader.length - headerOffset);
                System.arraycopy(formatHeader, headerOffset, target, offset, count);
                headerOffset += count;
                return count;
            }
            return queue.readPayload(this, target, offset, length);
        }

        @Override
        public void close() {
            closed = true;
            queue.stop();
        }

        void beginSourceRangeBatch() {
            synchronized (queue) {
                rangeCount = 0;
                rangeBatchComplete = true;
            }
        }

        int sourceRangeCount() { synchronized (queue) { return rangeCount; } }
        long sourceRangeFramesTotal() {
            synchronized (queue) {
                long total = 0;
                for (int i = 0; i < rangeCount; i++) total += rangeCounts[i];
                return total;
            }
        }
        boolean sourceRangeBatchComplete() { synchronized (queue) { return rangeBatchComplete; } }
        long sourceRangeStart(int index) { synchronized (queue) { return rangeStarts[index]; } }
        int sourceRangeFrames(int index) { synchronized (queue) { return rangeCounts[index]; } }
        boolean sourceRangeSynthetic(int index) { synchronized (queue) { return rangeSynthetic[index]; } }

        private void recordSourceBytes(long payloadStartFrame, boolean isSynthetic, int byteOffset,
                int byteCount, int frameBytes) {
            int consumed = 0;
            int byteInFrame = byteOffset % frameBytes;
            long sourceFrame = payloadStartFrame + byteOffset / frameBytes;
            if (partialFrameBytes != byteInFrame) {
                rangeBatchComplete = false;
                partialFrameBytes = byteInFrame;
                partialFrameIndex = sourceFrame;
                partialFrameSynthetic = isSynthetic;
            }
            if (partialFrameBytes > 0) {
                int take = Math.min(byteCount, frameBytes - partialFrameBytes);
                partialFrameBytes += take;
                consumed += take;
                if (partialFrameBytes == frameBytes) {
                    appendSourceRange(partialFrameIndex, 1, partialFrameSynthetic);
                    partialFrameBytes = 0;
                }
            }
            int fullFrames = (byteCount - consumed) / frameBytes;
            if (fullFrames > 0) {
                appendSourceRange(payloadStartFrame + (byteOffset + consumed) / frameBytes,
                        fullFrames, isSynthetic);
                consumed += fullFrames * frameBytes;
            }
            if (consumed < byteCount) {
                partialFrameBytes = byteCount - consumed;
                partialFrameIndex = payloadStartFrame + (byteOffset + consumed) / frameBytes;
                partialFrameSynthetic = isSynthetic;
            }
        }

        private void appendSourceRange(long start, int frames, boolean isSynthetic) {
            if (frames <= 0) return;
            if (rangeCount > 0) {
                int last = rangeCount - 1;
                if (rangeStarts[last] + rangeCounts[last] == start
                        && rangeSynthetic[last] == isSynthetic) {
                    if (Integer.MAX_VALUE - rangeCounts[last] < frames) rangeBatchComplete = false;
                    else rangeCounts[last] += frames;
                    return;
                }
            }
            if (rangeCount == MAX_SOURCE_RANGES) {
                rangeBatchComplete = false;
                return;
            }
            rangeStarts[rangeCount] = start;
            rangeCounts[rangeCount] = frames;
            rangeSynthetic[rangeCount] = isSynthetic;
            rangeCount++;
        }
        long sourceBytesDelivered() {
            synchronized (queue) { return sourceBytesDelivered; }
        }

        long syntheticBytesDelivered() {
            synchronized (queue) { return syntheticBytesDelivered; }
        }

        private static void writeLittleInt(byte[] target, int offset, int value) {
            target[offset] = (byte) value;
            target[offset + 1] = (byte) (value >>> 8);
            target[offset + 2] = (byte) (value >>> 16);
            target[offset + 3] = (byte) (value >>> 24);
        }

        private static void writeLittleShort(byte[] target, int offset, int value) {
            target[offset] = (byte) value;
            target[offset + 1] = (byte) (value >>> 8);
        }
    }
}

/** Per-session evidence that AudioTrack is consuming recently received and written PCM. */
final class UdpPlaybackActivity {
    private static final long ACTIVE_WINDOW_NANOS = 2_000_000_000L;

    private final Pcm16FrameStream.PlaybackHeadTracker playbackHead = new Pcm16FrameStream.PlaybackHeadTracker();
    private final UdpPcmQueue.NanoClock clock;
    private long lastPlayedFrames;
    private boolean hasHeadAdvance;
    private long lastHeadAdvanceAtNanos;
    private volatile boolean hasSuccessfulWrite;
    private volatile long lastSuccessfulWriteAtNanos;

    UdpPlaybackActivity() { this(System::nanoTime); }

    UdpPlaybackActivity(UdpPcmQueue.NanoClock clock) { this.clock = clock; }

    synchronized void resetPlaybackHead(int position) {
        playbackHead.reset(position, clock.nowNanos());
        resetActivityEvidence();
    }

    synchronized void resetPlaybackHeadUnavailable() {
        playbackHead.reset();
        resetActivityEvidence();
    }

    private void resetActivityEvidence() {
        lastPlayedFrames = 0;
        hasHeadAdvance = false;
        lastHeadAdvanceAtNanos = 0;
        lastSuccessfulWriteAtNanos = 0;
        hasSuccessfulWrite = false;
    }

    synchronized long playedFrames(int position) {
        return updatePlaybackHead(position, clock.nowNanos());
    }

    synchronized void noteSuccessfulWrite(long nowNanos) {
        lastSuccessfulWriteAtNanos = nowNanos;
        hasSuccessfulWrite = true;
    }

    synchronized boolean isActive(long nowNanos, int playbackHeadPosition,
            boolean hasReceivedAudio, long lastReceivedAudioAtNanos, boolean paused) {
        boolean receivedAudio = hasReceivedAudio;
        long receivedAudioAtNanos = lastReceivedAudioAtNanos;
        boolean successfulWrite = hasSuccessfulWrite;
        long successfulWriteAtNanos = lastSuccessfulWriteAtNanos;
        long observedAtNanos = Math.max(nowNanos, clock.nowNanos());
        updatePlaybackHead(playbackHeadPosition, observedAtNanos);
        return !paused && receivedAudio && successfulWrite && hasHeadAdvance
                && isRecent(observedAtNanos, receivedAudioAtNanos)
                && isRecent(observedAtNanos, successfulWriteAtNanos)
                && isRecent(observedAtNanos, lastHeadAdvanceAtNanos);
    }

    synchronized boolean recentlyAdvanced(long nowNanos, int playbackHeadPosition) {
        long observedAtNanos = Math.max(nowNanos, clock.nowNanos());
        updatePlaybackHead(playbackHeadPosition, observedAtNanos);
        return hasHeadAdvance && isRecent(observedAtNanos, lastHeadAdvanceAtNanos);
    }

    private long updatePlaybackHead(int position, long nowNanos) {
        long played = playbackHead.update(position, nowNanos);
        if (played > lastPlayedFrames) {
            lastHeadAdvanceAtNanos = nowNanos;
            hasHeadAdvance = true;
        }
        lastPlayedFrames = played;
        return played;
    }

    private static boolean isRecent(long nowNanos, long activityAtNanos) {
        long age = nowNanos - activityAtNanos;
        return age >= 0 && age <= ACTIVE_WINDOW_NANOS;
    }
}
