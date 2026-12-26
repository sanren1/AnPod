// OHAudio Float32 renderer: opens the negotiated rate / channels as F32LE (accepting PCM16 or Float32
// descriptors decoded into Float32), requesting AUDIOSTREAM_LATENCY_MODE_FAST for LowLatency (mode 1) with
// graceful fallback to NORMAL if FAST is unavailable. The session reader thread fills an SPSC ring that the
// OHAudio write callback drains.
#pragma once

#include "float_ring.h"
#include "stream_session.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct OH_AudioRendererStruct;

namespace anpod {

class OhAudioOutput final : public PlaybackSink {
public:
    // Called on an OHAudio thread: true when an audio interrupt paused the stream, false when it resumed.
    using InterruptListener = std::function<void(bool interrupted)>;

    explicit OhAudioOutput(InterruptListener onInterrupt = {});
    ~OhAudioOutput() override;
    OhAudioOutput(const OhAudioOutput&) = delete;
    OhAudioOutput& operator=(const OhAudioOutput&) = delete;

    bool open(const AudioFormatV2& format) override;
    bool write(const float* interleaved, size_t frames) override;
    void pause() override;
    bool resume() override;
    void close() override;
    PlaybackStats stats() const override;

    bool isOpen() const { return renderer_ != nullptr; }
    // The latency path the system actually granted (OH_AudioRenderer_GetFastStatus after start).
    std::optional<bool> fast() const override { return fast_; }
    bool outputLost() const override { return resumeFailed_; }
    std::string failureReason() const override { return failure_; }

    // OHAudio C callbacks (public so the .cpp can take their address).
    int32_t render(void* data, int32_t bytes);
    void interrupt(int32_t forceType, int32_t hint);
    void outputDeviceChange(int32_t reason);

private:
    bool applyBudget(const AudioFormatV2& format, int effectiveMode);
    bool openRenderer(const AudioFormatV2& format, int latencyMode);
    bool startMixedRenderer();
    void pauseLocked();
    void resetDriftState() noexcept;
    double updateDriftController(double pendingFrames, uint32_t frames) noexcept;
    void recordPassthroughHistory(const float* out, uint32_t produced) noexcept;
    uint32_t renderResampled(float* out, uint32_t frames, double step) noexcept;
    InterruptListener onInterrupt_;
    OH_AudioRendererStruct* renderer_ = nullptr;
    SpscFloatRing ring_;
    uint32_t sampleRate_ = 0, channels_ = 0, startThresholdFrames_ = 0, reprimeThresholdFrames_ = 0, fadeFrames_ = 64;
    std::atomic<uint32_t> activePrimeThresholdFrames_{0};
    std::vector<float> lastSample_;
    std::vector<float> hist_;
    std::vector<float> resampleScratch_;
    uint32_t resampleScratchFrames_ = 0;
    uint32_t histHead_ = 0;
    uint32_t histValidCount_ = 0;
    bool resamplerPrimed_ = false;
    double fracPos_ = 0.0;
    double targetFillFrames_ = 0.0;
    double driftDeadbandFrames_ = 0.0;
    double driftFullScaleFrames_ = 0.0;
    double ewmaFillFrames_ = 0.0;
    double driftRate_ = 0.0;
    double driftIntegral_ = 0.0;
    bool ewmaInitialized_ = false;
    bool underrunRecovering_ = false;
    uint32_t burstOverCeilingCallbacks_ = 0;
    int64_t lastUnderrunNanos_ = 0;
    std::atomic<bool> driftResetPending_{false};
    std::optional<bool> fast_;
    bool mixHeld_ = false;
    std::atomic<bool> paused_{false}, interrupted_{false}, primed_{false}, closing_{false}, resumeFailed_{false};
    std::mutex interruptMutex_;
    std::string failure_;
    std::atomic<uint32_t> underruns_{0};
    std::atomic<int64_t> lastAdvanceNanos_{0};
};

}  // namespace anpod
