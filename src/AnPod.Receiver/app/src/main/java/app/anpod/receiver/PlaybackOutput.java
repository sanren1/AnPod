package app.anpod.receiver;

import java.io.IOException;

/** One session's output endpoint. All writes are called by its audio worker. */
interface PlaybackOutput extends AutoCloseable {
    String engine();
    int sampleRate();
    int channels();
    int formatCode();
    int capacityFrames();
    int effectiveBufferFrames();
    int startThresholdFrames();
    int framesPerBurst();
    int ringCapacityFrames();
    int underrunCount() throws IOException;
    int discontinuityCount() throws IOException;
    int oboeXrunCount() throws IOException;
    /** Unsigned 32-bit API/software frame position, or -1 when unavailable. */
    long playbackHeadPosition() throws IOException;
    long pendingFrames(long acceptedFrames, long playedFrames) throws IOException;
    int writePcm16(byte[] data, int offsetBytes, int lengthBytes) throws IOException;
    int writeFloatFrames(float[] samples, int offsetFrames, int frameCount, byte[] packedScratch)
            throws IOException;
    void play() throws IOException;
    void requestPause() throws IOException;
    void pauseAndFlush() throws IOException;
    void setVolume(float volume) throws IOException;
    default boolean supportsContinuousDriftResampling() { return false; }
    default void setDriftPpm(int ppm) throws IOException { }
    int[] info();
    int[] metrics() throws IOException;
    long[] timestamp() throws IOException;

    final class MetricsSnapshot {
        final long playbackHeadPosition;
        final int discontinuityCount;
        final int underrunCount;
        final int oboeXrunCount;
        final long pendingFrames;

        MetricsSnapshot(long playbackHeadPosition, int discontinuityCount,
                int underrunCount, int oboeXrunCount, long pendingFrames) {
            this.playbackHeadPosition = playbackHeadPosition;
            this.discontinuityCount = discontinuityCount;
            this.underrunCount = underrunCount;
            this.oboeXrunCount = oboeXrunCount;
            this.pendingFrames = pendingFrames;
        }
    }

    default MetricsSnapshot snapshotMetrics(long acceptedFrames, long playedFrames) throws IOException {
        long head = playbackHeadPosition();
        int discontinuity = discontinuityCount();
        int underrun = underrunCount();
        int xrun = oboeXrunCount();
        long pending = pendingFrames(acceptedFrames, playedFrames);
        return new MetricsSnapshot(head, discontinuity, underrun, xrun, pending);
    }

    @Override void close() throws IOException;
}
