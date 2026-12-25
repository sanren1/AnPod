package app.anpod.receiver;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.net.SocketTimeoutException;
import java.util.Arrays;
import java.util.concurrent.TimeUnit;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

/** Fixed P5-C authenticated control frame shared with the Rust host. */
final class P5cControlProtocol {
    static final int HOST_TO_RECEIVER = 0x414e5048;
    static final int RECEIVER_TO_HOST = 0x414e5052;
    static final int HEADER_BYTES = 30;
    static final int TAG_BYTES = 32;
    static final int MAX_FRAME_BYTES = 1200;
    static final int BIND = 1;
    static final int SELECT_MODE = 2;
    static final int START = 3;
    static final int PAUSE = 4;
    static final int RESUME = 5;
    static final int STOP = 6;
    static final int HEARTBEAT = 7;
    static final int CAPABILITIES_QUERY = 8;
    static final int CAPABILITIES_INFO = 9;
    static final int PLAYBACK_PROGRESS_QUERY = 16;
    static final int CONNECTION_INTENT = 17;
    static final int BACKGROUND_START_REQUEST = 18;
    static final int BACKGROUND_START_STATUS = 19;
    static final int BACKGROUND_START_CANCEL = 20;
    static final int BACKGROUND_TRUST_QUERY = 21;
    static final int BACKGROUND_TRUST_REVOKE = 22;
    static final int ACK = 127;
    static final int MANAGEMENT_CONTROL_MAJOR = 3;
    static final int AUDIO_PROTOCOL_MAJOR = 1;
    static final int CAP_RECEIVER_UI = 0x00000001;
    static final int CAP_AUTHENTICATED_STATUS = 0x00000002;
    static final int CAP_PLAYBACK_PROGRESS = 0x00000008;
    static final int CAP_CONNECTION_INTENT = 0x00000010;
    static final int CAP_BACKGROUND_START_AUTH = 0x00000020;
    static final int CAP_BACKGROUND_TRUST_MANAGEMENT = 0x00000040;
    static final int CAP_AUDIO_V2 = 0x00000080;
    static final int CAP_TERMINAL_CAUSE = 0x00000100;
    static final int CAP_AOA_SESSION_RESTART = 0x00000200;
    static final int CAP_AUDIO_FLOAT32 = 0x00000400;
    static final int CAP_PROGRESS_EXT = 0x00000800;
    static final int CAP_AUDIO_ADB_STREAM = 0x00001000;
    static final int CAP_BUFFER_METRICS = 0x00002000;
    static final int CAP_SOURCE_FRAME_LOSS = 0x00004000;
    static final int CAP_SOURCE_LOSS_DETAILS = 0x00008000;
    static final int CAP_SOURCE_SEGMENT_START = 0x00010000;
    static final int CAP_STREAM_LARGE_FRAMES = 0x00020000;
    static final int CAP_UDP_XOR_FEC = 0x00040000;
    static final int IMPLEMENTED_CAPABILITIES = CAP_RECEIVER_UI | CAP_AUTHENTICATED_STATUS
            | CAP_TERMINAL_CAUSE;
    static final int AUTH_PENDING = 0;
    static final int AUTH_ONCE = 1;
    static final int AUTH_EIGHT_HOURS = 2;
    static final int AUTH_UNTIL_REVOKED = 3;
    static final int AUTH_DENIED = 4;
    static final int AUTH_EXPIRED = 5;
    static final int AUTH_CANCELLED = 6;
    private static final long FRAME_READ_TIMEOUT_NANOS = TimeUnit.SECONDS.toNanos(3);

    private P5cControlProtocol() {}

    static byte[] encode(byte[] key, int direction, long sessionId, long sequence, int type, byte[] payload)
            throws IOException {
        if (key == null || key.length != 32 || payload.length > MAX_FRAME_BYTES - HEADER_BYTES - TAG_BYTES)
            throw new IOException("invalid P5-C control frame");
        byte[] frame = new byte[HEADER_BYTES + payload.length + TAG_BYTES];
        frame[0] = 'A'; frame[1] = 'N'; frame[2] = 'P'; frame[3] = 'C';
        frame[4] = 1; frame[5] = (byte) type;
        frame[6] = 0; frame[7] = 0;
        putInt(frame, 8, direction);
        putLong(frame, 12, sessionId);
        putLong(frame, 20, sequence);
        frame[28] = (byte) (payload.length >>> 8);
        frame[29] = (byte) payload.length;
        System.arraycopy(payload, 0, frame, HEADER_BYTES, payload.length);
        byte[] tag = mac(key, frame, HEADER_BYTES + payload.length);
        System.arraycopy(tag, 0, frame, HEADER_BYTES + payload.length, TAG_BYTES);
        Arrays.fill(tag, (byte) 0);
        return frame;
    }

    static Frame read(DataInputStream input, byte[] key, int direction, long sessionId) throws IOException {
        int high;
        try { high = input.read(); }
        catch (SocketTimeoutException idle) { throw new IdleTimeoutException(); }
        if (high < 0) throw new EOFException();
        long frameStartedAt = System.nanoTime();
        int low = readFrameByte(input, frameStartedAt);
        ensureFrameDeadline(frameStartedAt);
        int length = (high << 8) | low;
        if (length < HEADER_BYTES + TAG_BYTES || length > MAX_FRAME_BYTES)
            throw new IOException("invalid P5-C control length");
        byte[] frame = new byte[length];
        int offset = 0;
        while (offset < frame.length) {
            try {
                int count = input.read(frame, offset, frame.length - offset);
                if (count < 0) throw new EOFException();
                if (count > 0) offset += count;
                ensureFrameDeadline(frameStartedAt);
            } catch (SocketTimeoutException partialFrameTimeout) {
                if (System.nanoTime() - frameStartedAt >= FRAME_READ_TIMEOUT_NANOS)
                    throw new SocketTimeoutException("P5-C control frame read deadline expired");
            }
        }
        return decodeRaw(frame, key, direction, sessionId);
    }

    /** Authenticates one raw ANPC frame; byte-stream transports must apply their own record framing. */
    static Frame decodeRaw(byte[] frame, byte[] key, int direction, long sessionId) throws IOException {
        if (frame == null || key == null || key.length != 32
                || frame.length < HEADER_BYTES + TAG_BYTES || frame.length > MAX_FRAME_BYTES)
            throw new IOException("invalid P5-C control frame");
        int payloadLength = ((frame[28] & 0xff) << 8) | (frame[29] & 0xff);
        if (frame[0] != 'A' || frame[1] != 'N' || frame[2] != 'P' || frame[3] != 'C'
                || frame[4] != 1 || frame[6] != 0 || frame[7] != 0
                || getInt(frame, 8) != direction || getLong(frame, 12) != sessionId
                || frame.length != HEADER_BYTES + payloadLength + TAG_BYTES)
            throw new IOException("invalid P5-C control identity or length");
        byte[] expected = mac(key, frame, HEADER_BYTES + payloadLength);
        boolean authenticated = MessageDigest.isEqual(expected,
                Arrays.copyOfRange(frame, HEADER_BYTES + payloadLength, frame.length));
        Arrays.fill(expected, (byte) 0);
        if (!authenticated) throw new IOException("P5-C control authentication failed");
        return new Frame(frame, frame[5] & 0xff, getLong(frame, 20),
                Arrays.copyOfRange(frame, HEADER_BYTES, HEADER_BYTES + payloadLength));
    }

    private static int readFrameByte(DataInputStream input, long frameStartedAt) throws IOException {
        while (true) {
            try {
                int value = input.read();
                if (value < 0) throw new EOFException();
                ensureFrameDeadline(frameStartedAt);
                return value;
            } catch (SocketTimeoutException partialFrameTimeout) {
                if (System.nanoTime() - frameStartedAt >= FRAME_READ_TIMEOUT_NANOS)
                    throw new SocketTimeoutException("P5-C control frame read deadline expired");
            }
        }
    }

    private static void ensureFrameDeadline(long frameStartedAt) throws SocketTimeoutException {
        if (System.nanoTime() - frameStartedAt >= FRAME_READ_TIMEOUT_NANOS)
            throw new SocketTimeoutException("P5-C control frame read deadline expired");
    }

    static final class IdleTimeoutException extends SocketTimeoutException {
        private static final long serialVersionUID = 1L;
    }

    static void write(DataOutputStream output, byte[] frame) throws IOException {
        if (frame.length < HEADER_BYTES + TAG_BYTES || frame.length > MAX_FRAME_BYTES)
            throw new IOException("invalid P5-C control length");
        output.writeShort(frame.length);
        output.write(frame);
        output.flush();
    }

    static byte[] ackPayload(int commandType, long commandSequence, int result, int state, int udpPort) {
        return ackPayload(commandType, commandSequence, result, state, udpPort, new byte[0]);
    }

    static byte[] ackPayload(int commandType, long commandSequence, int result, int state, int udpPort, byte[] extra) {
        byte[] payload = new byte[13];
        payload[0] = (byte) commandType;
        putLong(payload, 1, commandSequence);
        payload[9] = (byte) result;
        payload[10] = (byte) state;
        payload[11] = (byte) (udpPort >>> 8);
        payload[12] = (byte) udpPort;
        byte[] combined = Arrays.copyOf(payload, payload.length + extra.length);
        System.arraycopy(extra, 0, combined, payload.length, extra.length);
        return combined;
    }

    static byte[] backgroundAuthorizationAckExtra(byte[] requestId, int status) {
        if (requestId == null || requestId.length != 16 || status < AUTH_PENDING || status > AUTH_CANCELLED)
            throw new IllegalArgumentException("invalid background authorization ACK");
        byte[] extra = Arrays.copyOf(requestId, 17);
        extra[16] = (byte) status;
        return extra;
    }

    static byte[] backgroundTrustAckExtra(byte[] commitment, int kind, int persistence, long remainingMs) {
        if (commitment == null || commitment.length != 32 || !validBackgroundTrust(kind, persistence, remainingMs))
            throw new IllegalArgumentException("invalid background trust ACK");
        byte[] extra = Arrays.copyOf(commitment, 42);
        extra[32] = (byte) kind;
        extra[33] = (byte) persistence;
        putLong(extra, 34, remainingMs);
        return extra;
    }

    static boolean validBackgroundTrust(int kind, int persistence, long remainingMs) {
        return switch (kind) {
            case 0 -> persistence == 0 && remainingMs == 0;
            case 1 -> persistence == 1 && (remainingMs >= 0 && remainingMs <= 30_000 || remainingMs == -1L);
            case 2 -> persistence == 1 && remainingMs >= 0 && remainingMs <= TimeUnit.HOURS.toMillis(8);
            case 3 -> persistence == 2 && remainingMs == -1L;
            default -> false;
        };
    }

    static byte[] playbackProgressPayload(int sampleRate, int channels, int jitterTargetFrames,
            long expiredFrames, long queuedFrames, long pendingFrames, int underrunCount,
            long tcpDroppedFrames, Boolean playbackAdvancing, int requestedFrames,
            int acceptedFrames, int effectiveFrames, int capacityFrames, int startThresholdFrames,
            int preRollFrames) {
        byte[] payload = new byte[70];
        putInt(payload, 0, sampleRate);
        payload[4] = (byte) channels;
        putInt(payload, 5, jitterTargetFrames);
        putLong(payload, 9, expiredFrames);
        putLong(payload, 17, queuedFrames);
        putLong(payload, 25, pendingFrames);
        putInt(payload, 33, underrunCount);
        putLong(payload, 37, tcpDroppedFrames);
        payload[45] = playbackAdvancing == null ? (byte) 0xff : (byte) (playbackAdvancing ? 1 : 0);
        putInt(payload, 46, requestedFrames);
        putInt(payload, 50, acceptedFrames);
        putInt(payload, 54, effectiveFrames);
        putInt(payload, 58, capacityFrames);
        putInt(payload, 62, startThresholdFrames);
        putInt(payload, 66, preRollFrames);
        return payload;
    }

    static byte[] playbackProgressPayloadV2(byte[] legacyPayload, int openedTrackFormat,
            int openedTrackChannels, int openedTrackSampleRate) {
        if (legacyPayload == null || legacyPayload.length != 70
                || openedTrackFormat < 0 || openedTrackFormat > 3
                || openedTrackChannels < 0 || openedTrackChannels > 2
                || openedTrackSampleRate < 0)
            throw new IllegalArgumentException("invalid v2 playback progress fields");
        byte[] payload = Arrays.copyOf(legacyPayload, 78);
        payload[70] = 1; // schema
        payload[71] = (byte) openedTrackFormat;
        payload[72] = (byte) openedTrackChannels;
        payload[73] = 0; // reserved
        putInt(payload, 74, openedTrackSampleRate);
        return payload;
    }

    static byte[] playbackProgressPayloadExtended(byte[] basePayload, long monotonicNanos,
            long receiverGeneration, int outputEpoch, int outputEngine, long[] counters,
            int ringPendingFrames, int streamPendingFrames) {
        if (basePayload == null || (basePayload.length != 70 && basePayload.length != 78)
                || counters == null || counters.length != 12 || outputEngine < 0 || outputEngine > 2)
            throw new IllegalArgumentException("invalid extended playback progress fields");
        byte[] payload = Arrays.copyOf(basePayload, basePayload.length + 126);
        int offset = basePayload.length;
        payload[offset] = 2;
        putLong(payload, offset + 1, monotonicNanos);
        putLong(payload, offset + 9, receiverGeneration);
        putInt(payload, offset + 17, outputEpoch);
        payload[offset + 21] = (byte) outputEngine;
        for (int i = 0; i < counters.length; i++) putLong(payload, offset + 22 + i * 8, counters[i]);
        putInt(payload, offset + 118, ringPendingFrames);
        putInt(payload, offset + 122, streamPendingFrames);
        return payload;
    }

    static byte[] playbackProgressPayloadSchema3(byte[] schema2Payload, long targetFrames,
            long observedFrames, int errorFrames, int correctionPpm, int resetReason) {
        if (schema2Payload == null || (schema2Payload.length != 196 && schema2Payload.length != 204)
                || targetFrames < -1 || targetFrames > 0xffff_ffffL
                || observedFrames < -1 || observedFrames > 0xffff_ffffL
                || (resetReason & ~0xff) != 0)
            throw new IllegalArgumentException("invalid schema3 playback progress fields");
        byte[] payload = Arrays.copyOf(schema2Payload, schema2Payload.length + 17);
        int tail = schema2Payload.length - 126;
        payload[tail] = 3;
        putInt(payload, schema2Payload.length, targetFrames < 0 ? -1 : (int) targetFrames);
        putInt(payload, schema2Payload.length + 4, observedFrames < 0 ? -1 : (int) observedFrames);
        putInt(payload, schema2Payload.length + 8, errorFrames);
        putInt(payload, schema2Payload.length + 12, correctionPpm);
        payload[schema2Payload.length + 16] = (byte) resetReason;
        return payload;
    }

    static byte[] playbackProgressPayloadSchema4(byte[] schema3Payload, long appliedLedgerRevision) {
        if (schema3Payload == null || (schema3Payload.length != 213 && schema3Payload.length != 221))
            throw new IllegalArgumentException("invalid schema4 playback progress fields");
        int extensionStart = schema3Payload.length - 143;
        if ((schema3Payload[extensionStart] & 0xff) != 3)
            throw new IllegalArgumentException("schema3 playback progress required");
        byte[] payload = Arrays.copyOf(schema3Payload, schema3Payload.length + 8);
        payload[extensionStart] = 4;
        putLong(payload, schema3Payload.length, appliedLedgerRevision);
        return payload;
    }

    static byte[] playbackProgressPayloadSchema5(byte[] schema4Payload,
            AodMetricsSampler.LossWindow tenSeconds, AodMetricsSampler.LossWindow sixtySeconds,
            AodMetricsSampler.LossWindow cumulative) {
        if (schema4Payload == null || (schema4Payload.length != 221 && schema4Payload.length != 229))
            throw new IllegalArgumentException("invalid schema5 playback progress fields");
        int extensionStart = schema4Payload.length - 151;
        if ((schema4Payload[extensionStart] & 0xff) != 4)
            throw new IllegalArgumentException("schema4 playback progress required");
        byte[] payload = Arrays.copyOf(schema4Payload, schema4Payload.length + 48);
        payload[extensionStart] = 5;
        putLossWindow(payload, schema4Payload.length, tenSeconds);
        putLossWindow(payload, schema4Payload.length + 16, sixtySeconds);
        putLossWindow(payload, schema4Payload.length + 32, cumulative);
        return payload;
    }

    static byte[] playbackProgressPayloadSchema6(byte[] schema5Payload, long pcDropFrames,
            long receiverDropFrames, long transportMissingFrames, long outputDropFrames,
            long recoveryCount, long recoveryDurationMs) {
        if (schema5Payload == null || (schema5Payload.length != 269 && schema5Payload.length != 277))
            throw new IllegalArgumentException("invalid schema6 playback progress fields");
        int extensionStart = schema5Payload.length - 199;
        if ((schema5Payload[extensionStart] & 0xff) != 5)
            throw new IllegalArgumentException("schema5 playback progress required");
        byte[] payload = Arrays.copyOf(schema5Payload, schema5Payload.length + 48);
        payload[extensionStart] = 6;
        putLong(payload, schema5Payload.length, pcDropFrames);
        putLong(payload, schema5Payload.length + 8, receiverDropFrames);
        putLong(payload, schema5Payload.length + 16, transportMissingFrames);
        putLong(payload, schema5Payload.length + 24, outputDropFrames);
        putLong(payload, schema5Payload.length + 32, recoveryCount);
        putLong(payload, schema5Payload.length + 40, recoveryDurationMs);
        return payload;
    }

    private static void putLossWindow(byte[] payload, int offset, AodMetricsSampler.LossWindow window) {
        putLong(payload, offset, window == null ? -1L : window.lossFrames);
        putLong(payload, offset + 8, window == null ? -1L : window.eligibleFrames);
    }
    static byte[] capabilitiesQueryPayload(int controlMajor, int audioMajor, int requiredCapabilities) {
        byte[] payload = new byte[8];
        payload[0] = (byte) (controlMajor >>> 8); payload[1] = (byte) controlMajor;
        payload[2] = (byte) audioMajor;
        putInt(payload, 4, requiredCapabilities);
        return payload;
    }

    static byte[] capabilitiesInfoPayload(long querySequence, int controlMajor, int audioMajor,
            int result, int capabilities, int versionCode) {
        byte[] payload = new byte[20];
        putLong(payload, 0, querySequence);
        payload[8] = (byte) (controlMajor >>> 8); payload[9] = (byte) controlMajor;
        payload[10] = (byte) audioMajor; payload[11] = (byte) result;
        putInt(payload, 12, capabilities); putInt(payload, 16, versionCode);
        return payload;
    }

    static int getUnsignedShort(byte[] bytes, int offset) { return ((bytes[offset] & 0xff) << 8) | (bytes[offset + 1] & 0xff); }
    static long getLong(byte[] bytes, int offset) {
        long value = 0;
        for (int i = 0; i < 8; i++) value = (value << 8) | (bytes[offset + i] & 0xffL);
        return value;
    }
    private static int getInt(byte[] bytes, int offset) {
        return ((bytes[offset] & 0xff) << 24) | ((bytes[offset + 1] & 0xff) << 16)
                | ((bytes[offset + 2] & 0xff) << 8) | (bytes[offset + 3] & 0xff);
    }
    static int getUnsignedInt(byte[] bytes, int offset) {
        return getInt(bytes, offset);
    }
    static long getUnsignedLong(byte[] bytes, int offset) {
        long value = getLong(bytes, offset);
        if (value < 0) throw new IllegalArgumentException("unsigned value exceeds supported range");
        return value;
    }
    private static void putInt(byte[] bytes, int offset, int value) {
        for (int i = 3; i >= 0; i--) { bytes[offset + i] = (byte) value; value >>>= 8; }
    }
    private static void putLong(byte[] bytes, int offset, long value) {
        for (int i = 7; i >= 0; i--) { bytes[offset + i] = (byte) value; value >>>= 8; }
    }
    private static byte[] mac(byte[] key, byte[] frame, int length) throws IOException {
        try {
            Mac mac = Mac.getInstance("HmacSHA256");
            mac.init(new SecretKeySpec(key, "HmacSHA256"));
            mac.update(frame, 0, length);
            return mac.doFinal();
        } catch (GeneralSecurityException error) {
            throw new IOException("P5-C HMAC unavailable", error);
        }
    }

    static final class Frame {
        final byte[] raw;
        final int type;
        final long sequence;
        final byte[] payload;
        Frame(byte[] raw, int type, long sequence, byte[] payload) {
            this.raw = raw; this.type = type; this.sequence = sequence; this.payload = payload;
        }
    }
}
