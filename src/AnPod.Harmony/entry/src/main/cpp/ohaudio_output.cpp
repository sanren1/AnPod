#include "ohaudio_output.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <hilog/log.h>
#include <ohaudio/native_audio_session_manager.h>
#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostreambuilder.h>

namespace anpod {
namespace {

// Same targets as the Android Float32 path, indexed by the descriptor mode ([0] Balanced, [1] LowLatency):
// FloatPcmFrameQueue start 40 / 20 ms (also the re-prime target after an underrun) and queue max 150 / 60 ms
// plus the output budget 50 / 15 ms (Pcm16FrameStream.*_AUDIO_TRACK_BUFFER_MS) as the ring capacity.
constexpr uint32_t kStartMs[2] = {40, 20};
constexpr uint32_t kReprimeMs[2] = {30, 15};
constexpr uint32_t kCapacityMs[2] = {200, 75};
constexpr int64_t kAdvancingWindowNanos = 200'000'000;
constexpr int64_t kRepeatedUnderrunWindowNanos = 5'000'000'000;
constexpr uint32_t kDriftDeadbandMs = 3;
constexpr uint32_t kDriftFullScaleMs = 10;
constexpr double kDriftEwmaTauSec = 1.5;
constexpr double kMaxDriftRate = 500.0e-6;              // steady-state ±500 ppm
constexpr double kUnderrunRecoveryDriftRate = 1000.0e-6; // ±1000 ppm while rebuilding fill after underrun
constexpr double kDriftKi = 0.00125;                    // ~critically damped with Kp = 500ppm / 10ms = 0.05 s^-1
constexpr double kDriftSlewRatePerSec = 2000.0e-6;      // max 2000 ppm/s rate change for click-free pitch slew

// AudioSession belongs to the process. A replaced renderer may close after its successor starts.
std::mutex mixMutex;
OH_AudioSessionManager* mixManager = nullptr;
unsigned mixUsers = 0;

int activateMix(bool& held) {
    std::lock_guard lock(mixMutex);
    if (!mixManager) {
        auto result = OH_AudioManager_GetAudioSessionManager(&mixManager);
        if (result != AUDIOCOMMON_RESULT_SUCCESS) return result;
    }
    OH_AudioSession_Strategy strategy{CONCURRENCY_MIX_WITH_OTHERS};
    auto result = OH_AudioSessionManager_IsAudioSessionActivated(mixManager) && mixUsers
        ? AUDIOCOMMON_RESULT_SUCCESS : OH_AudioSessionManager_ActivateAudioSession(mixManager, &strategy);
    if (result == AUDIOCOMMON_RESULT_SUCCESS && !held) {
        held = true;
        ++mixUsers;
    }
    return result;
}

int64_t nowNanos() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

OH_AudioData_Callback_Result onWrite(OH_AudioRenderer*, void* self, void* data, int32_t bytes) {
    static_cast<OhAudioOutput*>(self)->render(data, bytes);
    return AUDIO_DATA_CALLBACK_RESULT_VALID;
}

void onInterrupt(OH_AudioRenderer*, void* self, OH_AudioInterrupt_ForceType type, OH_AudioInterrupt_Hint hint) {
    static_cast<OhAudioOutput*>(self)->interrupt(type, hint);
}

void onOutputDeviceChange(OH_AudioRenderer*, void* self, OH_AudioStream_DeviceChangeReason reason) {
    static_cast<OhAudioOutput*>(self)->outputDeviceChange(reason);
}

void logFailure(const char* step, int result, uint32_t rate, int mode) {
    OH_LOG_Print(LOG_APP, LOG_ERROR, 0xA0D0, "AnPod", "OHAudio %{public}s failed (%{public}d) for %{public}u Hz F32 %{public}s",
                 step, result, rate, mode == 1 ? "fast" : "normal");
}

}  // namespace

OhAudioOutput::OhAudioOutput(InterruptListener onInterrupt) : onInterrupt_(std::move(onInterrupt)) {}

OhAudioOutput::~OhAudioOutput() { close(); }

bool OhAudioOutput::startMixedRenderer() {
    // The system can deactivate the process session while a renderer remains paused.
    int result = activateMix(mixHeld_);
    if (result != AUDIOCOMMON_RESULT_SUCCESS) {
        logFailure("activate concurrent playback", result, sampleRate_, fast_.value_or(false));
        return false;
    }
    result = OH_AudioRenderer_Start(renderer_);
    if (result != AUDIOSTREAM_SUCCESS) logFailure("start", result, sampleRate_, fast_.value_or(false));
    return result == AUDIOSTREAM_SUCCESS;
}

bool OhAudioOutput::openRenderer(const AudioFormatV2& format, int latencyMode) {
    const int mode = latencyMode == AUDIOSTREAM_LATENCY_MODE_FAST ? 1 : 0;
    closing_ = false;
    OH_AudioStreamBuilder* builder = nullptr;
    int result = OH_AudioStreamBuilder_Create(&builder, AUDIOSTREAM_TYPE_RENDERER);
    if (result != AUDIOSTREAM_SUCCESS) {
        logFailure("builder", result, format.sampleRate, mode);
        return false;
    }
    const char* step = "configure";
    const OH_AudioStream_Usage usage =
        latencyMode == AUDIOSTREAM_LATENCY_MODE_FAST ? AUDIOSTREAM_USAGE_GAME : AUDIOSTREAM_USAGE_MUSIC;
    if ((result = OH_AudioStreamBuilder_SetSamplingRate(builder, static_cast<int32_t>(format.sampleRate))) ==
            AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetChannelCount(builder, format.channels)) == AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetSampleFormat(builder, AUDIOSTREAM_SAMPLE_F32LE)) == AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetEncodingType(builder, AUDIOSTREAM_ENCODING_TYPE_RAW)) ==
            AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetRendererInfo(builder, usage)) == AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetLatencyMode(
             builder, static_cast<OH_AudioStream_LatencyMode>(latencyMode))) == AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetRendererWriteDataCallback(builder, onWrite, this)) ==
            AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetRendererInterruptCallback(builder, onInterrupt, this)) ==
            AUDIOSTREAM_SUCCESS &&
        (result = OH_AudioStreamBuilder_SetRendererOutputDeviceChangeCallback(builder, onOutputDeviceChange, this)) ==
            AUDIOSTREAM_SUCCESS) {
        if (latencyMode == AUDIOSTREAM_LATENCY_MODE_FAST) {
            const int32_t callbackFrames = static_cast<int32_t>(std::max<uint32_t>(1, format.sampleRate / 250));
            const OH_AudioStream_Result frameRes =
                OH_AudioStreamBuilder_SetFrameSizeInCallback(builder, callbackFrames);
            if (frameRes != AUDIOSTREAM_SUCCESS) {
                OH_LOG_Print(LOG_APP, LOG_WARN, 0xA0D0, "AnPod",
                             "OHAudio SetFrameSizeInCallback(%{public}d) failed (%{public}d); using default",
                             callbackFrames, frameRes);
            }
        }
        step = "generate";
        OH_AudioRenderer* renderer = nullptr;
        result = OH_AudioStreamBuilder_GenerateRenderer(builder, &renderer);
        renderer_ = renderer;
    }
    OH_AudioStreamBuilder_Destroy(builder);
    if (!renderer_) {
        logFailure(step, result, format.sampleRate, mode);
        return false;
    }
    // Never play a stream the system silently changed: the opened format must be the negotiated one.
    int32_t rate = 0, channels = 0;
    OH_AudioStream_SampleFormat sampleFormat = AUDIOSTREAM_SAMPLE_U8;
    if (OH_AudioRenderer_GetSamplingRate(renderer_, &rate) != AUDIOSTREAM_SUCCESS ||
        OH_AudioRenderer_GetChannelCount(renderer_, &channels) != AUDIOSTREAM_SUCCESS ||
        OH_AudioRenderer_GetSampleFormat(renderer_, &sampleFormat) != AUDIOSTREAM_SUCCESS ||
        rate != static_cast<int32_t>(format.sampleRate) || channels != format.channels ||
        sampleFormat != AUDIOSTREAM_SAMPLE_F32LE) {
        logFailure("format check", rate, format.sampleRate, mode);
        close();
        return false;
    }
    if (!startMixedRenderer()) {
        close();
        return false;
    }
    OH_AudioStream_FastStatus status = AUDIOSTREAM_FASTSTATUS_NORMAL;
    fast_.reset();
    if (OH_AudioRenderer_GetFastStatus(renderer_, &status) == AUDIOSTREAM_SUCCESS)
        fast_ = status == AUDIOSTREAM_FASTSTATUS_FAST;
    return true;
}

bool OhAudioOutput::applyBudget(const AudioFormatV2& format, int effectiveMode) {
    const int mode = effectiveMode == 1 ? 1 : 0;
    if (!ring_.initialize(format.sampleRate * kCapacityMs[mode] / 1000, format.channels)) return false;
    startThresholdFrames_ = format.sampleRate * kStartMs[mode] / 1000;
    reprimeThresholdFrames_ = std::min(startThresholdFrames_, format.sampleRate * kReprimeMs[mode] / 1000);
    targetFillFrames_ = static_cast<double>(startThresholdFrames_);
    driftDeadbandFrames_ = static_cast<double>(format.sampleRate * kDriftDeadbandMs / 1000);
    driftFullScaleFrames_ = static_cast<double>(format.sampleRate * kDriftFullScaleMs / 1000);
    resetDriftState();
    driftResetPending_.store(false, std::memory_order_relaxed);
    activePrimeThresholdFrames_.store(startThresholdFrames_, std::memory_order_relaxed);
    return true;
}

bool OhAudioOutput::open(const AudioFormatV2& format) {
    if (renderer_ || (format.sampleFormat != 1 && format.sampleFormat != 3) || format.channels == 0 || format.mode > 1)
        return false;
    sampleRate_ = format.sampleRate;
    channels_ = format.channels;
    fadeFrames_ = std::clamp(format.sampleRate / 750, uint32_t{64}, uint32_t{128});
    lastSample_.assign(format.channels, 0.0f);
    hist_.assign(static_cast<size_t>(4) * format.channels, 0.0f);
    resampleScratchFrames_ = std::max(uint32_t{1024}, format.sampleRate * 40 / 1000);
    resampleScratch_.assign(static_cast<size_t>(resampleScratchFrames_) * format.channels, 0.0f);
    if (!applyBudget(format, 1)) return false;
    paused_ = interrupted_ = primed_ = closing_ = resumeFailed_ = false;
    underrunRecovering_ = false;
    lastUnderrunNanos_ = 0;
    failure_.clear();
    underruns_ = 0;
    lastAdvanceNanos_ = 0;

    if (openRenderer(format, AUDIOSTREAM_LATENCY_MODE_FAST)) {
        if (!fast_.value_or(false)) {
            OH_LOG_Print(LOG_APP, LOG_WARN, 0xA0D0, "AnPod",
                         "OHAudio FAST latency not granted for %{public}u Hz F32; switching to safe NORMAL budget",
                         format.sampleRate);
            OH_AudioRenderer_Stop(renderer_);
            if (!applyBudget(format, 0) || !startMixedRenderer()) {
                close();
                return false;
            }
        }
        return true;
    }
    OH_LOG_Print(LOG_APP, LOG_WARN, 0xA0D0, "AnPod",
                 "OHAudio FAST latency open failed for %{public}u Hz F32; falling back to NORMAL latency",
                 format.sampleRate);
    if (!applyBudget(format, 0)) return false;
    return openRenderer(format, AUDIOSTREAM_LATENCY_MODE_NORMAL);
}

bool OhAudioOutput::write(const float* interleaved, size_t frames) {
    if (!renderer_ || paused_ || interrupted_) return false;
    // All or nothing, so a dropped packet is counted whole; free space only grows while we are the producer.
    if (frames > ring_.capacityFrames() - ring_.pendingFrames()) return false;
    return ring_.write(interleaved, static_cast<uint32_t>(frames)) == frames;
}

void OhAudioOutput::resetDriftState() noexcept {
    ewmaFillFrames_ = targetFillFrames_;
    driftRate_ = 0.0;
    driftIntegral_ = 0.0;
    fracPos_ = 0.0;
    histHead_ = 0;
    histValidCount_ = 0;
    resamplerPrimed_ = false;
    ewmaInitialized_ = false;
    std::fill(hist_.begin(), hist_.end(), 0.0f);
}

double OhAudioOutput::updateDriftController(double pendingFrames, uint32_t frames) noexcept {
    if (sampleRate_ == 0 || frames == 0) return driftRate_;
    if (!ewmaInitialized_) {
        ewmaFillFrames_ = pendingFrames;
        ewmaInitialized_ = true;
        driftIntegral_ = 0.0;
        driftRate_ = 0.0;
        return 0.0;
    }
    const double dtSec = static_cast<double>(frames) / static_cast<double>(sampleRate_);
    const double alpha = std::min(1.0, dtSec / kDriftEwmaTauSec);
    ewmaFillFrames_ += alpha * (pendingFrames - ewmaFillFrames_);

    const double error = ewmaFillFrames_ - targetFillFrames_;
    if (error >= -driftDeadbandFrames_) {
        underrunRecovering_ = false;
    }
    const double errorMs = error * 1000.0 / static_cast<double>(sampleRate_);
    const double maxPosRate = errorMs > 8.0 ? (1.0 / 555.0) : kMaxDriftRate;  // up to +1800 ppm to smoothly drain bursts
    const double maxNegRate = (underrunRecovering_ && error < 0.0) ? kUnderrunRecoveryDriftRate : kMaxDriftRate;

    double shapedError = 0.0;
    if (std::abs(error) > driftDeadbandFrames_) {
        shapedError = (error > 0.0) ? (error - driftDeadbandFrames_) : (error + driftDeadbandFrames_);
    }

    const double fullScaleFrames = std::max(1.0, driftFullScaleFrames_);
    const double errorSec = shapedError / static_cast<double>(sampleRate_);
    const double scaleRate = error > 0.0 ? maxPosRate : maxNegRate;
    const double uP = std::clamp((shapedError / fullScaleFrames) * scaleRate, -maxNegRate, maxPosRate);

    // Hold integral inside deadband to retain learned crystal skew; conditional anti-windup outside.
    const double tentative = uP + driftIntegral_;
    const bool saturatingHigh = tentative >= maxPosRate && errorSec > 0.0;
    const bool saturatingLow = tentative <= -maxNegRate && errorSec < 0.0;
    if (!saturatingHigh && !saturatingLow && errorSec != 0.0) {
        driftIntegral_ += kDriftKi * errorSec * dtSec;
    }
    driftIntegral_ = std::clamp(driftIntegral_, -kMaxDriftRate, kMaxDriftRate);

    const double targetRate = std::clamp(uP + driftIntegral_, -maxNegRate, maxPosRate);
    if (targetRate == 0.0 && driftRate_ == 0.0) {
        return 0.0;
    }
    const double maxDelta = kDriftSlewRatePerSec * dtSec;
    driftRate_ += std::clamp(targetRate - driftRate_, -maxDelta, maxDelta);
    return driftRate_;
}

void OhAudioOutput::recordPassthroughHistory(const float* out, uint32_t produced) noexcept {
    if (channels_ == 0 || produced == 0 || hist_.size() < static_cast<size_t>(4) * channels_) return;
    const size_t ch = channels_;
    if (produced >= 2) {
        std::memcpy(hist_.data(), out + static_cast<size_t>(produced - 2) * ch, ch * sizeof(float));
        std::memcpy(hist_.data() + ch, out + static_cast<size_t>(produced - 1) * ch, ch * sizeof(float));
    } else {
        if (histValidCount_ > 0) {
            std::memcpy(hist_.data(), hist_.data() + ch, ch * sizeof(float));
        } else {
            std::memcpy(hist_.data(), out, ch * sizeof(float));
        }
        std::memcpy(hist_.data() + ch, out, ch * sizeof(float));
    }
    histHead_ = 0;
    histValidCount_ = 2;
}

uint32_t OhAudioOutput::renderResampled(float* out, uint32_t frames, double step) noexcept {
    if (frames == 0 || channels_ == 0 || resampleScratchFrames_ == 0) return 0;
    const size_t ch = channels_;
    float* const hist = hist_.data();
    float* const scratch = resampleScratch_.data();

    uint32_t produced = 0;
    while (produced < frames) {
        const uint32_t remaining = frames - produced;
        const uint32_t primeNeed = resamplerPrimed_ ? 0u : 2u;
        const uint32_t slack = primeNeed + 4u + (resampleScratchFrames_ / 500u);
        const uint32_t maxChunk = resampleScratchFrames_ > slack ? (resampleScratchFrames_ - slack) : 1u;
        const uint32_t chunkFrames = std::min(remaining, maxChunk);

        double simPos = resamplerPrimed_ ? fracPos_ : step;
        uint32_t advanceNeed = 0;
        for (uint32_t i = 0; i < chunkFrames; ++i) {
            while (simPos >= 1.0) {
                ++advanceNeed;
                simPos -= 1.0;
            }
            simPos += step;
        }

        const uint32_t totalNeed = primeNeed + advanceNeed;
        uint32_t got = 0;
        if (totalNeed > 0) {
            if (totalNeed > resampleScratchFrames_) break;
            got = ring_.render(scratch, totalNeed, false, 1.0f);
        }

        uint32_t scratchIdx = 0;
        if (!resamplerPrimed_) {
            if (got < 2) break;
            if (histValidCount_ == 0) {
                std::memcpy(hist, scratch, ch * sizeof(float));
                std::memcpy(hist + ch, scratch, ch * sizeof(float));
            }
            std::memcpy(hist + 2 * ch, scratch, ch * sizeof(float));
            std::memcpy(hist + 3 * ch, scratch + ch, ch * sizeof(float));
            histHead_ = 0;
            histValidCount_ = 4;
            resamplerPrimed_ = true;
            fracPos_ = step;
            scratchIdx = 2;
        }

        bool underrun = false;
        for (uint32_t i = 0; i < chunkFrames; ++i) {
            while (fracPos_ >= 1.0) {
                if (scratchIdx >= got) {
                    underrun = true;
                    break;
                }
                std::memcpy(hist + static_cast<size_t>(histHead_) * ch,
                            scratch + static_cast<size_t>(scratchIdx++) * ch,
                            ch * sizeof(float));
                histHead_ = (histHead_ + 1u) & 3u;
                fracPos_ -= 1.0;
            }
            if (underrun) break;

            const float* y0p = hist + static_cast<size_t>((histHead_ + 0u) & 3u) * ch;
            const float* y1p = hist + static_cast<size_t>((histHead_ + 1u) & 3u) * ch;
            const float* y2p = hist + static_cast<size_t>((histHead_ + 2u) & 3u) * ch;
            const float* y3p = hist + static_cast<size_t>((histHead_ + 3u) & 3u) * ch;

            const float t = static_cast<float>(fracPos_);
            float* dst = out + static_cast<size_t>(produced) * ch;
            for (size_t c = 0; c < ch; ++c) {
                const float y0 = y0p[c];
                const float y1 = y1p[c];
                const float y2 = y2p[c];
                const float y3 = y3p[c];
                const float c0 = 2.0f * y1;
                const float c1 = -y0 + y2;
                const float c2 = 2.0f * y0 - 5.0f * y1 + 4.0f * y2 - y3;
                const float c3 = -y0 + 3.0f * y1 - 3.0f * y2 + y3;
                const float sample = 0.5f * (c0 + (c1 + (c2 + c3 * t) * t) * t);
                dst[c] = std::clamp(sample, -1.0f, 1.0f);
            }
            ++produced;
            fracPos_ += step;
        }
        if (underrun) break;
    }

    if (produced < frames) {
        std::memset(out + static_cast<size_t>(produced) * ch, 0,
                    static_cast<size_t>(frames - produced) * ch * sizeof(float));
    }
    return produced;
}

int32_t OhAudioOutput::render(void* data, int32_t bytes) {
    float* out = static_cast<float*>(data);
    uint32_t frames = static_cast<uint32_t>(bytes) / (channels_ * sizeof(float));
    const uint32_t minSafeTarget = frames + (sampleRate_ > 0 ? (sampleRate_ * 4 / 1000) : 0);
    if (static_cast<double>(minSafeTarget) > targetFillFrames_
            && minSafeTarget + frames < ring_.capacityFrames()) {
        targetFillFrames_ = static_cast<double>(minSafeTarget);
        if (startThresholdFrames_ < minSafeTarget) {
            startThresholdFrames_ = minSafeTarget;
            activePrimeThresholdFrames_.store(minSafeTarget, std::memory_order_relaxed);
        }
    }
    bool justPrimed = false;
    bool trimmedBurst = false;
    if (!primed_) {
        uint32_t threshold = activePrimeThresholdFrames_.load(std::memory_order_relaxed);
        uint32_t curPending = ring_.pendingFrames();
        if (curPending < threshold) {
            std::memset(data, 0, static_cast<size_t>(bytes));
            return 0;
        }
        const uint32_t targetOnPrime = static_cast<uint32_t>(std::max(1.0, targetFillFrames_));
        if (curPending > targetOnPrime + frames) {
            ring_.dropFrames(curPending - targetOnPrime);
        }
        primed_ = true;
        justPrimed = true;
    }
    if (justPrimed || driftResetPending_.exchange(false, std::memory_order_acquire)) {
        resetDriftState();
        burstOverCeilingCallbacks_ = 0;
    }
    if (sampleRate_ > 0 && targetFillFrames_ > 0.0) {
        const uint32_t targetU32 = static_cast<uint32_t>(targetFillFrames_);
        const uint32_t ceilingMarginMs = (startThresholdFrames_ <= sampleRate_ * 25 / 1000) ? 25u : 45u;
        const uint32_t hardCeiling = targetU32 + (sampleRate_ * ceilingMarginMs / 1000);
        const uint32_t curPending = ring_.pendingFrames();
        if (curPending > hardCeiling + frames) {
            burstOverCeilingCallbacks_++;
            if (burstOverCeilingCallbacks_ >= 6) {
                const uint32_t recoverTo = targetU32 + (sampleRate_ * 8 / 1000);
                if (curPending > recoverTo) {
                    ring_.dropFrames(curPending - recoverTo);
                    resetDriftState();
                    trimmedBurst = true;
                }
                burstOverCeilingCallbacks_ = 0;
            }
        } else {
            burstOverCeilingCallbacks_ = 0;
        }
    }
    const double lookahead = resamplerPrimed_ ? std::max(0.0, 2.0 - fracPos_) : 0.0;
    const double pendingBefore = static_cast<double>(ring_.pendingFrames()) + lookahead;
    const double driftRate = updateDriftController(pendingBefore, frames);
    uint32_t produced = 0;
    if (!resamplerPrimed_ && driftRate == 0.0 && fracPos_ == 0.0) {
        produced = ring_.render(out, frames, false, 1.0f);
        if (produced > 0) recordPassthroughHistory(out, produced);
    } else {
        produced = renderResampled(out, frames, 1.0 + driftRate);
    }
    if (produced > 0) {
        lastAdvanceNanos_ = nowNanos();
        if (trimmedBurst && !justPrimed) {
            uint32_t fadeLen = std::min(produced, fadeFrames_);
            for (uint32_t f = 0; f < fadeLen; ++f) {
                float t = static_cast<float>(f + 1) / static_cast<float>(fadeLen + 1);
                float inv = 1.0f - t;
                for (uint32_t c = 0; c < channels_; ++c) {
                    float& dst = out[static_cast<size_t>(f) * channels_ + c];
                    dst = lastSample_[c] * inv + dst * t;
                }
            }
        } else if (justPrimed) {
            uint32_t fadeLen = std::min(produced, fadeFrames_);
            for (uint32_t f = 0; f < fadeLen; ++f) {
                float gain = static_cast<float>(f + 1) / static_cast<float>(fadeLen + 1);
                for (uint32_t c = 0; c < channels_; ++c) {
                    out[static_cast<size_t>(f) * channels_ + c] *= gain;
                }
            }
        }
    }
    if (produced < frames) {
        if (produced > 0) {
            uint32_t fadeLen = std::min(produced, fadeFrames_);
            uint32_t fadeStart = produced - fadeLen;
            for (uint32_t f = 0; f < fadeLen; ++f) {
                float gain = static_cast<float>(fadeLen - f) / static_cast<float>(fadeLen + 1);
                for (uint32_t c = 0; c < channels_; ++c) {
                    out[static_cast<size_t>(fadeStart + f) * channels_ + c] *= gain;
                }
            }
        } else if (!justPrimed && frames > 0) {
            uint32_t fadeLen = std::min(frames, fadeFrames_);
            for (uint32_t f = 0; f < fadeLen; ++f) {
                float gain = static_cast<float>(fadeLen - f) / static_cast<float>(fadeLen + 1);
                for (uint32_t c = 0; c < channels_; ++c) {
                    out[static_cast<size_t>(f) * channels_ + c] = lastSample_[c] * gain;
                }
            }
        }
        std::fill(lastSample_.begin(), lastSample_.end(), 0.0f);
        const int64_t now = nowNanos();
        const bool repeatedUnderrun = lastUnderrunNanos_ > 0 && (now - lastUnderrunNanos_) < kRepeatedUnderrunWindowNanos;
        if (!closing_ && !paused_) {
            underruns_++;  // the drained read while stopping is not an underrun
            lastUnderrunNanos_ = now;
        }
        const uint32_t nextPrime = repeatedUnderrun ? startThresholdFrames_ : reprimeThresholdFrames_;
        activePrimeThresholdFrames_.store(nextPrime, std::memory_order_relaxed);
        resetDriftState();
        underrunRecovering_ = nextPrime < startThresholdFrames_;
        primed_ = false;
    } else if (produced > 0) {
        const float* last = out + static_cast<size_t>(produced - 1) * channels_;
        for (uint32_t c = 0; c < channels_; ++c) lastSample_[c] = last[c];
    }
    return static_cast<int32_t>(produced);
}

void OhAudioOutput::interrupt(int32_t forceType, int32_t hint) {
    // Held across the Start below so close() cannot release the renderer under it.
    std::lock_guard<std::mutex> lock(interruptMutex_);
    if (closing_ || !renderer_) return;
    if (forceType == AUDIOSTREAM_INTERRUPT_FORCE &&
        (hint == AUDIOSTREAM_INTERRUPT_HINT_PAUSE || hint == AUDIOSTREAM_INTERRUPT_HINT_STOP)) {
        interrupted_ = true;
        if (onInterrupt_) onInterrupt_(true);
    } else if (hint == AUDIOSTREAM_INTERRUPT_HINT_RESUME && interrupted_) {
        activePrimeThresholdFrames_.store(startThresholdFrames_, std::memory_order_relaxed);
        driftResetPending_.store(true, std::memory_order_release);
        primed_ = false;
        if (!paused_ && !startMixedRenderer()) {
            resumeFailed_ = true;  // the session ends with kOutputResumeError at the next HEARTBEAT / progress query
            return;
        }
        interrupted_ = false;
        if (onInterrupt_) onInterrupt_(false);
    }
}

void OhAudioOutput::outputDeviceChange(int32_t reason) {
    // Held across pauseLocked() so close() cannot release the renderer under it.
    std::lock_guard<std::mutex> lock(interruptMutex_);
    if (closing_ || !renderer_) return;
    if (reason == REASON_OLD_DEVICE_UNAVAILABLE && !paused_) {
        OH_LOG_Print(LOG_APP, LOG_INFO, 0xA0D0, "AnPod",
                     "OHAudio output device unavailable; pausing playback");
        pauseLocked();
        if (onInterrupt_) onInterrupt_(true);
    }
}

void OhAudioOutput::pauseLocked() {
    paused_ = true;
    if (!closing_ && renderer_) OH_AudioRenderer_Pause(renderer_);
}

void OhAudioOutput::pause() {
    std::lock_guard<std::mutex> lock(interruptMutex_);
    pauseLocked();
}

bool OhAudioOutput::resume() {
    std::lock_guard<std::mutex> lock(interruptMutex_);
    activePrimeThresholdFrames_.store(startThresholdFrames_, std::memory_order_relaxed);
    driftResetPending_.store(true, std::memory_order_release);
    primed_ = false;
    if (closing_ || !renderer_ || (!interrupted_ && !startMixedRenderer())) return false;
    paused_ = false;
    if (!interrupted_ && onInterrupt_) onInterrupt_(false);
    return true;
}

void OhAudioOutput::close() {
    OH_AudioRendererStruct* renderer = nullptr;
    {
        std::lock_guard<std::mutex> lock(interruptMutex_);
        if (!renderer_) return;
        closing_ = true;
        renderer = renderer_;
    }
    OH_AudioRenderer_Stop(renderer);
    OH_AudioRenderer_Release(renderer);
    {
        std::lock_guard<std::mutex> lock(interruptMutex_);
        renderer_ = nullptr;
    }
    {
        std::lock_guard lock(mixMutex);
        if (mixHeld_ && --mixUsers == 0) {
            auto result = OH_AudioSessionManager_DeactivateAudioSession(mixManager);
            if (result != AUDIOCOMMON_RESULT_SUCCESS) logFailure("release audio session", result, sampleRate_, fast_.value_or(false));
        }
        mixHeld_ = false;
    }
    ring_.resetAfterQuiescence();
}

PlaybackStats OhAudioOutput::stats() const {
    PlaybackStats s;
    if (!renderer_) return s;
    s.sampleRate = sampleRate_;
    s.channels = static_cast<uint8_t>(channels_);
    s.pendingFrames = ring_.pendingFrames();
    s.capacityFrames = ring_.capacityFrames();
    s.startThresholdFrames = startThresholdFrames_;
    s.underrunCount = underruns_;
    s.playbackAdvancing = !paused_ && !interrupted_ && nowNanos() - lastAdvanceNanos_ < kAdvancingWindowNanos;
    return s;
}

}  // namespace anpod
