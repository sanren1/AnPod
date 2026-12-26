#include <jni.h>
#include <oboe/LatencyTuner.h>
#include <oboe/Oboe.h>

#include "AudioBufferBudget.h"
#include "SpscFloatRing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <time.h>
#include <unordered_map>

namespace {

constexpr jint kErrInvalidArgument = -1;
constexpr jint kErrInvalidHandle = -2;
constexpr jint kErrInvalidState = -3;
constexpr jint kErrUnsupportedFormat = -4;
constexpr jint kErrOpenFailed = -5;
constexpr jint kErrBudget = -6;
constexpr jint kErrStreamFailed = -7;
constexpr jint kErrJniArray = -8;

constexpr jint kInfoCount = 15;
constexpr jint kMetricCount = 11;
constexpr jint kTimestampCount = 2;

// info[3] and info[14] use this stable bridge enum, not Oboe's enum values.
constexpr jint kFormatUnknown = 0;
constexpr jint kFormatPcm16 = 1;
constexpr jint kFormatPackedPcm24 = 2;
constexpr jint kFormatFloat32 = 1;
constexpr jint kFormatPcm32 = 4;
constexpr jint kFormatOther = 5;
constexpr jint kHardwareFormatFloat32 = 3;

constexpr jint kApiUnknown = 0;
constexpr jint kApiOpenSles = 1;
constexpr jint kApiAAudio = 2;
constexpr jint kSharingUnknown = 0;
constexpr jint kSharingShared = 1;
constexpr jint kSharingExclusive = 2;
constexpr jint kPerformanceUnknown = 0;
constexpr jint kPerformanceNone = 1;
constexpr jint kPerformancePowerSaving = 2;
constexpr jint kPerformanceLowLatency = 3;
constexpr jint kPerformanceOffloaded = 4;

static_assert(std::atomic<uint32_t>::is_always_lock_free,
        "32-bit callback atomics must be lock-free on all packaged ABIs");

thread_local std::string gLastError;
std::mutex gSessionsMutex;
std::unordered_map<jlong, std::shared_ptr<struct AudioSession>> gSessions;
jlong gNextHandle = 1;
std::array<std::shared_ptr<struct AudioSession>, 8> gRetainedCloseFailures;

jfloat bitsToFloat(uint32_t bits) noexcept {
    jfloat value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t floatToBits(jfloat value) noexcept {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

jint mapAudioApi(oboe::AudioApi api) noexcept {
    switch (api) {
        case oboe::AudioApi::OpenSLES: return kApiOpenSles;
        case oboe::AudioApi::AAudio: return kApiAAudio;
        default: return kApiUnknown;
    }
}

jint mapSharing(oboe::SharingMode mode) noexcept {
    switch (mode) {
        case oboe::SharingMode::Shared: return kSharingShared;
        case oboe::SharingMode::Exclusive: return kSharingExclusive;
        default: return kSharingUnknown;
    }
}

jint mapPerformance(oboe::PerformanceMode mode) noexcept {
    switch (mode) {
        case oboe::PerformanceMode::None: return kPerformanceNone;
        case oboe::PerformanceMode::PowerSaving: return kPerformancePowerSaving;
        case oboe::PerformanceMode::LowLatency: return kPerformanceLowLatency;
        case oboe::PerformanceMode::PowerSavingOffloaded: return kPerformanceOffloaded;
        default: return kPerformanceUnknown;
    }
}

jint mapHardwareFormat(oboe::AudioFormat format) noexcept {
    switch (format) {
        case oboe::AudioFormat::I16: return kFormatPcm16;
        case oboe::AudioFormat::I24: return kFormatPackedPcm24;
        case oboe::AudioFormat::Float: return kHardwareFormatFloat32;
        case oboe::AudioFormat::I32: return kFormatPcm32;
        case oboe::AudioFormat::Unspecified: return kFormatUnknown;
        default: return kFormatOther;
    }
}

void setError(jint code, const std::string& message) {
    gLastError = message;
    if (gLastError.empty()) gLastError = "Native Oboe output error " + std::to_string(code);
}

constexpr uint32_t kMaxChannels = 8;
constexpr int32_t kMaxDriftPpm = 500;
constexpr int32_t kMaxFastDrainPpm = 2500;

struct HermiteResampler final {
    std::array<float, 4 * kMaxChannels> hist{};
    uint32_t histValid = 0;      // valid history frames in hist[4-histValid .. 3]
    uint32_t pendingFrames = 0;  // un-emitted lookahead frames in hist[4-pendingFrames .. 3]
    double phase = 0.0;
    bool active = false;

    void reset() noexcept {
        hist.fill(0.0f);
        histValid = 0;
        pendingFrames = 0;
        phase = 0.0;
        active = false;
    }

    void pushFrame(const float* frame, uint32_t channels) noexcept {
        std::memmove(hist.data(), hist.data() + channels,
                static_cast<size_t>(3) * channels * sizeof(float));
        std::memcpy(hist.data() + static_cast<size_t>(3) * channels, frame,
                static_cast<size_t>(channels) * sizeof(float));
        if (histValid < 4) histValid++;
    }

    void recordFastPathTail(const float* data, uint32_t count, uint32_t channels) noexcept {
        if (count == 0) return;
        if (count >= 4) {
            std::memcpy(hist.data(), data + static_cast<size_t>(count - 4) * channels,
                    static_cast<size_t>(4) * channels * sizeof(float));
            histValid = 4;
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                pushFrame(data + static_cast<size_t>(i) * channels, channels);
            }
        }
    }

    void emitCubic(float* out, float t, uint32_t channels) const noexcept {
        const float* p0 = hist.data();
        const float* p1 = hist.data() + channels;
        const float* p2 = hist.data() + static_cast<size_t>(2) * channels;
        const float* p3 = hist.data() + static_cast<size_t>(3) * channels;
        for (uint32_t c = 0; c < channels; ++c) {
            const float y0 = p0[c];
            const float y1 = p1[c];
            const float y2 = p2[c];
            const float y3 = p3[c];
            const float c0 = y1;
            const float c1 = 0.5f * (y2 - y0);
            const float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            const float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
            const float sample = ((c3 * t + c2) * t + c1) * t + c0;
            out[c] = std::max(-1.0f, std::min(1.0f, sample));
        }
    }

    void render(SpscFloatRing& ring, float* dest, uint32_t requestedFrames,
            int32_t targetPpm, bool muted, float gain,
            uint32_t& consumedOut, uint32_t& producedOut) noexcept {
        const uint32_t channels = ring.channels();
        if (muted && ring.shouldFastMute()) {
            std::memset(dest, 0,
                    static_cast<size_t>(requestedFrames) * channels * sizeof(float));
            consumedOut = 0;
            producedOut = 0;
            return;
        }

        const int32_t ppm = std::max(-kMaxDriftPpm, std::min(kMaxFastDrainPpm, targetPpm));
        uint32_t readCursor = 0;
        const uint32_t available = ring.beginReadBatch(readCursor);
        uint32_t consumed = 0;
        uint32_t produced = 0;

        // Zero-overhead passthrough when no drift correction is active and phase is aligned.
        if (!active && ppm == 0 && phase == 0.0) {
            const uint32_t take = std::min(requestedFrames, available);
            if (take > 0) {
                ring.popBatchFrames(dest, take);
                recordFastPathTail(dest, take, channels);
                consumed = take;
                produced = take;
            }
            if (produced < requestedFrames) {
                std::memset(dest + static_cast<size_t>(produced) * channels, 0,
                        static_cast<size_t>(requestedFrames - produced) * channels * sizeof(float));
            }
            ring.applyGainRamp(dest, requestedFrames, muted, gain);
            ring.endReadBatch(readCursor, consumed);
            consumedOut = consumed;
            producedOut = produced;
            return;
        }

        float tmp[kMaxChannels]{};

        // Flush any remaining partial exit lookahead frames before resuming interpolation or fast path.
        if (active && pendingFrames < 3) {
            while (pendingFrames > 0 && produced < requestedFrames) {
                const uint32_t slot = 4 - pendingFrames;
                std::memcpy(dest + static_cast<size_t>(produced) * channels,
                        hist.data() + static_cast<size_t>(slot) * channels,
                        static_cast<size_t>(channels) * sizeof(float));
                produced++;
                pendingFrames--;
            }
            if (pendingFrames == 0) {
                active = false;
                phase = 0.0;
                if (ppm == 0 && produced < requestedFrames) {
                    const uint32_t remTake = std::min(requestedFrames - produced, available - consumed);
                    if (remTake > 0) {
                        float* dstPtr = dest + static_cast<size_t>(produced) * channels;
                        ring.popBatchFrames(dstPtr, remTake);
                        recordFastPathTail(dstPtr, remTake, channels);
                        consumed += remTake;
                        produced += remTake;
                    }
                    goto finish;
                }
            }
        }

        if (!active) {
            if (available - consumed < 3) {
                // Not enough frames to prime cubic lookahead; pass through what is available.
                const uint32_t take = std::min(requestedFrames - produced, available - consumed);
                if (take > 0) {
                    float* dstPtr = dest + static_cast<size_t>(produced) * channels;
                    ring.popBatchFrames(dstPtr, take);
                    recordFastPathTail(dstPtr, take, channels);
                    consumed += take;
                    produced += take;
                }
                goto finish;
            }
            if (histValid == 0) {
                float x0[kMaxChannels]{};
                float x1[kMaxChannels]{};
                float x2[kMaxChannels]{};
                ring.popBatchFrames(x0, 1);
                ring.popBatchFrames(x1, 1);
                ring.popBatchFrames(x2, 1);
                std::memcpy(hist.data(), x0, static_cast<size_t>(channels) * sizeof(float));
                std::memcpy(hist.data() + channels, x0, static_cast<size_t>(channels) * sizeof(float));
                std::memcpy(hist.data() + static_cast<size_t>(2) * channels, x1,
                        static_cast<size_t>(channels) * sizeof(float));
                std::memcpy(hist.data() + static_cast<size_t>(3) * channels, x2,
                        static_cast<size_t>(channels) * sizeof(float));
                histValid = 4;
            } else {
                for (int i = 0; i < 3; ++i) {
                    ring.popBatchFrames(tmp, 1);
                    pushFrame(tmp, channels);
                }
            }
            consumed += 3;
            pendingFrames = 3;
            phase = 0.0;
            active = true;
        }

        while (active && produced < requestedFrames) {
            while (phase >= 1.0) {
                if (consumed >= available) goto finish;
                ring.popBatchFrames(tmp, 1);
                pushFrame(tmp, channels);
                consumed++;
                phase -= 1.0;
            }

            if (ppm == 0) {
                if (phase <= 1e-4) {
                    phase = 0.0;
                } else if (phase >= 1.0 - 1e-4) {
                    if (consumed >= available) goto finish;
                    ring.popBatchFrames(tmp, 1);
                    pushFrame(tmp, channels);
                    consumed++;
                    phase = 0.0;
                }
                if (phase == 0.0) {
                    while (pendingFrames > 0 && produced < requestedFrames) {
                        const uint32_t slot = 4 - pendingFrames;
                        std::memcpy(dest + static_cast<size_t>(produced) * channels,
                                hist.data() + static_cast<size_t>(slot) * channels,
                                static_cast<size_t>(channels) * sizeof(float));
                        produced++;
                        pendingFrames--;
                    }
                    if (pendingFrames == 0) {
                        active = false;
                        const uint32_t remTake = std::min(requestedFrames - produced, available - consumed);
                        if (remTake > 0) {
                            float* dstPtr = dest + static_cast<size_t>(produced) * channels;
                            ring.popBatchFrames(dstPtr, remTake);
                            recordFastPathTail(dstPtr, remTake, channels);
                            consumed += remTake;
                            produced += remTake;
                        }
                    }
                    break;
                }
            }

            const int32_t effectivePpm = ppm != 0 ? ppm : (phase < 0.5 ? -50 : 50);
            emitCubic(dest + static_cast<size_t>(produced) * channels,
                    static_cast<float>(phase), channels);
            produced++;
            phase += 1.0 + static_cast<double>(effectivePpm) * 1e-6;
        }

    finish:
        if (produced < requestedFrames) {
            std::memset(dest + static_cast<size_t>(produced) * channels, 0,
                    static_cast<size_t>(requestedFrames - produced) * channels * sizeof(float));
        }
        ring.applyGainRamp(dest, requestedFrames, muted, gain);
        ring.endReadBatch(readCursor, consumed);
        consumedOut = consumed;
        producedOut = produced;
    }
};

struct CallbackState final : oboe::AudioStreamDataCallback, oboe::AudioStreamErrorCallback {
    explicit CallbackState(std::shared_ptr<SpscFloatRing> ringValue)
            : ring(std::move(ringValue)) {}

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream*, void* audioData,
            int32_t numFrames) override {
        if (numFrames <= 0 || audioData == nullptr) {
            lastCallbackError.store(static_cast<uint32_t>(oboe::Result::ErrorIllegalArgument),
                    std::memory_order_relaxed);
            return oboe::DataCallbackResult::Stop;
        }
        const uint32_t frames = static_cast<uint32_t>(numFrames);
        const uint32_t channels = ring->channels();
        if (channels == 0 || channels > kMaxChannels || static_cast<size_t>(frames)
                > std::numeric_limits<size_t>::max() / channels) {
            lastCallbackError.store(static_cast<uint32_t>(oboe::Result::ErrorOutOfRange),
                    std::memory_order_relaxed);
            return oboe::DataCallbackResult::Stop;
        }
        const bool isMuted = mute.load(std::memory_order_relaxed) != 0;
        const float gain = bitsToFloat(volumeBits.load(std::memory_order_relaxed));
        float* out = static_cast<float*>(audioData);
        uint32_t consumed = 0;
        uint32_t produced = 0;
        const bool singleStage = singleStageEnabled.load(std::memory_order_acquire);
        if (singleStage) {
            const uint32_t gen = singleStageGeneration.load(std::memory_order_relaxed);
            if (gen != observedSingleStageGeneration) {
                observedSingleStageGeneration = gen;
                singleStagePrimed = false;
                piIntegralPpm = 0.0;
                ewmaPendingInitialized = false;
                hasLastValidFrame = false;
                needsFadeInFromSilence = true;
                burstOverCeilingCallbacks = 0;
            }
            if (isMuted) {
                piIntegralPpm = 0.0;
                ewmaPendingInitialized = false;
                driftPpm.store(0, std::memory_order_relaxed);
                singleStagePrimed = false;
                hasLastValidFrame = false;
                needsFadeInFromSilence = true;
                burstOverCeilingCallbacks = 0;
                resampler.render(*ring, out, frames, 0, true, gain, consumed, produced);
                callbackRequestedFrames.fetch_add(frames, std::memory_order_relaxed);
                ringConsumedFrames.fetch_add(consumed, std::memory_order_relaxed);
                zeroFilledFrames.fetch_add(frames - produced, std::memory_order_relaxed);
                return oboe::DataCallbackResult::Continue;
            }
            const uint32_t rate = sampleRate.load(std::memory_order_relaxed);
            const uint32_t minSafeFrames = frames + (rate > 0 ? (rate * 4 / 1000) : 0);
            const uint32_t ringCap = ring->capacityFrames();
            const uint32_t safeFloor = (ringCap > frames) ? std::min(minSafeFrames, ringCap - frames) : frames;
            const uint32_t configuredTarget = targetFillFrames.load(std::memory_order_relaxed);
            const uint32_t effectiveTarget = configuredTarget > 0 ? std::max(configuredTarget, safeFloor) : 0;
            if (!singleStagePrimed) {
                const uint32_t pending = ring->pendingFrames();
                const uint32_t configuredThreshold = startThresholdFrames.load(std::memory_order_relaxed);
                const uint32_t threshold = std::max(configuredThreshold, safeFloor);
                if (pending < threshold) {
                    std::memset(out, 0, static_cast<size_t>(frames) * channels * sizeof(float));
                    callbackRequestedFrames.fetch_add(frames, std::memory_order_relaxed);
                    zeroFilledFrames.fetch_add(frames, std::memory_order_relaxed);
                    return oboe::DataCallbackResult::Continue;
                }
                const uint32_t maxInitialPending = effectiveTarget > 0 ? effectiveTarget : threshold;
                if (pending > maxInitialPending + frames) {
                    const uint32_t discarded = ring->dropFrames(pending - maxInitialPending);
                    ringConsumedFrames.fetch_add(discarded, std::memory_order_relaxed);
                }
                singleStagePrimed = true;
                piIntegralPpm = 0.0;
                ewmaPendingInitialized = false;
                needsFadeInFromSilence = true;
                burstOverCeilingCallbacks = 0;
            }
            const uint32_t target = effectiveTarget;
            bool trimmedBurst = false;
            if (rate > 0 && target > 0) {
                const uint32_t ceilingMarginMs = (target <= rate * 20 / 1000) ? 20u : 35u;
                const uint32_t ringCap = ring->capacityFrames();
                const uint32_t maxReachableCeiling = ringCap > 2 * frames ? ringCap - 2 * frames : ringCap;
                const uint32_t hardCeilingFrames = std::min(
                        target + (rate * ceilingMarginMs / 1000), maxReachableCeiling);
                const uint32_t curPending = ring->pendingFrames();
                if (curPending > hardCeilingFrames + frames) {
                    burstOverCeilingCallbacks++;
                    if (burstOverCeilingCallbacks >= 6) {
                        const uint32_t recoverTo = target + (rate * 4 / 1000);
                        if (curPending > recoverTo) {
                            const uint32_t discarded = ring->dropFrames(curPending - recoverTo);
                            ringConsumedFrames.fetch_add(discarded, std::memory_order_relaxed);
                            resampler.reset();
                            ewmaPendingInitialized = false;
                            trimmedBurst = true;
                        }
                        burstOverCeilingCallbacks = 0;
                    }
                } else {
                    burstOverCeilingCallbacks = 0;
                }
            }
            int32_t computedPpm = 0;
            if (rate > 0 && target > 0) {
                const double dtSec = std::min(0.1,
                        static_cast<double>(frames) / static_cast<double>(rate));
                const double instPendingMs = static_cast<double>(ring->pendingFrames()) * 1000.0
                        / static_cast<double>(rate);
                if (!ewmaPendingInitialized) {
                    ewmaPendingMs = instPendingMs;
                    ewmaPendingInitialized = true;
                } else {
                    const double alpha = std::min(1.0, dtSec / 0.6);
                    ewmaPendingMs += alpha * (instPendingMs - ewmaPendingMs);
                }
                const double targetMs = static_cast<double>(target) * 1000.0
                        / static_cast<double>(rate);
                const double errorMs = ewmaPendingMs - targetMs;
                constexpr double kDeadbandMs = 2.0;
                constexpr double kKpPpmPerMs = 35.0;
                constexpr double kKiPpmPerMsSec = 10.0;
                constexpr double kMaxIntegralPpm = 300.0;
                const double maxHighPpm = errorMs > 6.0
                        ? static_cast<double>(kMaxFastDrainPpm)
                        : static_cast<double>(kMaxDriftPpm);
                const double minLowPpm = -static_cast<double>(kMaxDriftPpm);
                double excessMs = 0.0;
                if (errorMs > kDeadbandMs) excessMs = errorMs - kDeadbandMs;
                else if (errorMs < -kDeadbandMs) excessMs = errorMs + kDeadbandMs;
                if (excessMs != 0.0) {
                    const double pTerm = kKpPpmPerMs * excessMs;
                    const double candidate = pTerm + piIntegralPpm;
                    const bool saturatedHigh = candidate >= maxHighPpm && excessMs > 0.0;
                    const bool saturatedLow = candidate <= minLowPpm && excessMs < 0.0;
                    if (!saturatedHigh && !saturatedLow) {
                        piIntegralPpm += kKiPpmPerMsSec * excessMs * dtSec;
                        piIntegralPpm = std::max(-kMaxIntegralPpm,
                                std::min(kMaxIntegralPpm, piIntegralPpm));
                    }
                    const double rawPpm = std::max(minLowPpm,
                            std::min(maxHighPpm, pTerm + piIntegralPpm));
                    computedPpm = static_cast<int32_t>(std::llround(rawPpm));
                } else {
                    const double rawPpm = std::max(minLowPpm,
                            std::min(static_cast<double>(kMaxDriftPpm), piIntegralPpm));
                    computedPpm = static_cast<int32_t>(std::llround(rawPpm));
                }
            }
            driftPpm.store(computedPpm, std::memory_order_relaxed);
            resampler.render(*ring, out, frames, computedPpm, false, gain, consumed, produced);
            if (produced > 0 && rate > 0) {
                const uint32_t fadeFrames = std::min(produced, std::max<uint32_t>(1, rate * 4 / 1000));
                if (trimmedBurst && hasLastValidFrame) {
                    // Crossfade from the previous callback's last sample to eliminate any step pop.
                    for (uint32_t f = 0; f < fadeFrames; ++f) {
                        const float t = static_cast<float>(f + 1) / static_cast<float>(fadeFrames + 1);
                        const float inv = 1.0f - t;
                        float* framePtr = out + static_cast<size_t>(f) * channels;
                        for (uint32_t c = 0; c < channels; ++c) {
                            framePtr[c] = lastValidFrame[c] * inv + framePtr[c] * t;
                        }
                    }
                    needsFadeInFromSilence = false;
                } else if (trimmedBurst || needsFadeInFromSilence) {
                    for (uint32_t f = 0; f < fadeFrames; ++f) {
                        const float fadeGain = static_cast<float>(f + 1) / static_cast<float>(fadeFrames + 1);
                        float* framePtr = out + static_cast<size_t>(f) * channels;
                        for (uint32_t c = 0; c < channels; ++c) {
                            framePtr[c] *= fadeGain;
                        }
                    }
                    needsFadeInFromSilence = false;
                }
            }
            if (produced > 0) {
                std::memcpy(lastValidFrame.data(),
                        out + static_cast<size_t>(produced - 1) * channels,
                        static_cast<size_t>(channels) * sizeof(float));
                hasLastValidFrame = true;
            }
            if (produced < frames) {
                if (hasLastValidFrame) {
                    const uint32_t gapFrames = frames - produced;
                    const uint32_t maxFadeFrames = std::max<uint32_t>(1, rate * 4 / 1000);
                    const uint32_t fadeCount = std::min(gapFrames, maxFadeFrames);
                    for (uint32_t f = 0; f < fadeCount; ++f) {
                        const float fadeGain = static_cast<float>(fadeCount - 1 - f)
                                / static_cast<float>(fadeCount);
                        float* framePtr = out + static_cast<size_t>(produced + f) * channels;
                        for (uint32_t c = 0; c < channels; ++c) {
                            framePtr[c] = lastValidFrame[c] * fadeGain;
                        }
                    }
                    hasLastValidFrame = false;
                }
                needsFadeInFromSilence = true;
            }
        } else {
            const int32_t ppm = driftPpm.load(std::memory_order_relaxed);
            resampler.render(*ring, out, frames, ppm, isMuted, gain, consumed, produced);
        }
        callbackRequestedFrames.fetch_add(frames, std::memory_order_relaxed);
        ringConsumedFrames.fetch_add(consumed, std::memory_order_relaxed);
        zeroFilledFrames.fetch_add(frames - produced, std::memory_order_relaxed);
        oboe::LatencyTuner* tuner = latencyTuner.load(std::memory_order_acquire);
        if (tuner != nullptr) {
            tuner->tune();
        }
        return oboe::DataCallbackResult::Continue;
    }

    void onErrorBeforeClose(oboe::AudioStream*, oboe::Result error) override {
        if (error == oboe::Result::ErrorDisconnected) {
            disconnected.store(true, std::memory_order_release);
            mute.store(1, std::memory_order_relaxed);
            return;
        }
        lastCallbackError.store(static_cast<uint32_t>(error), std::memory_order_release);
        mute.store(1, std::memory_order_relaxed);
    }

    void onErrorAfterClose(oboe::AudioStream*, oboe::Result error) override {
        if (error == oboe::Result::ErrorDisconnected) {
            disconnected.store(true, std::memory_order_release);
            mute.store(1, std::memory_order_relaxed);
            return;
        }
        lastCallbackError.store(static_cast<uint32_t>(error), std::memory_order_release);
        mute.store(1, std::memory_order_relaxed);
    }

    void resetMetricsAfterQuiescence() noexcept {
        resampler.reset();
        singleStagePrimed = false;
        piIntegralPpm = 0.0;
        hasLastValidFrame = false;
        lastValidFrame.fill(0.0f);
        ringConsumedFrames.store(0, std::memory_order_relaxed);
        callbackRequestedFrames.store(0, std::memory_order_relaxed);
        zeroFilledFrames.store(0, std::memory_order_relaxed);
        lastCallbackError.store(0, std::memory_order_relaxed);
        disconnected.store(false, std::memory_order_relaxed);
    }

    void resetResamplerAfterQuiescence() noexcept {
        resampler.reset();
        singleStagePrimed = false;
        piIntegralPpm = 0.0;
        ewmaPendingInitialized = false;
        hasLastValidFrame = false;
        lastValidFrame.fill(0.0f);
    }

    std::shared_ptr<SpscFloatRing> ring;
    HermiteResampler resampler;
    std::atomic<oboe::LatencyTuner*> latencyTuner{nullptr};
    std::atomic<bool> singleStageEnabled{false};
    std::atomic<uint32_t> singleStageGeneration{0};
    std::atomic<uint32_t> startThresholdFrames{0};
    std::atomic<uint32_t> targetFillFrames{0};
    std::atomic<uint32_t> sampleRate{48000};
    uint32_t observedSingleStageGeneration = 0;
    bool singleStagePrimed = false;
    double piIntegralPpm = 0.0;
    double ewmaPendingMs = 0.0;
    bool ewmaPendingInitialized = false;
    std::array<float, kMaxChannels> lastValidFrame{};
    bool hasLastValidFrame = false;
    bool needsFadeInFromSilence = true;
    uint32_t burstOverCeilingCallbacks = 0;
    std::atomic<int32_t> driftPpm{0};
    std::atomic<uint32_t> mute{1};
    std::atomic<uint32_t> volumeBits{floatToBits(1.0f)};
    std::atomic<uint32_t> ringConsumedFrames{0};
    std::atomic<uint32_t> callbackRequestedFrames{0};
    std::atomic<uint32_t> zeroFilledFrames{0};
    std::atomic<uint32_t> lastCallbackError{0};
    std::atomic<bool> disconnected{false};
};

struct AudioSession final {
    AudioSession(int32_t rate, int32_t channelCount, int32_t budget, int32_t requestedRing)
            : sampleRate(rate), channels(channelCount), totalBudgetFrames(budget),
              effectiveBudgetFrames(budget), requestedRingFrames(requestedRing),
              lowLatencyBudget(static_cast<int64_t>(
                      (budget > requestedRing && requestedRing > 0) ? (budget - requestedRing) : budget) * 1000
                      <= static_cast<int64_t>(rate) * 25),
              ring(std::make_shared<SpscFloatRing>()),
              callback(std::make_shared<CallbackState>(ring)) {}

    void configureBuilder(oboe::AudioStreamBuilder& builder, bool allowConversion,
            oboe::SharingMode sharingMode) const {
        builder.setDirection(oboe::Direction::Output)
                ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
                ->setSharingMode(sharingMode)
                ->setUsage(oboe::Usage::Media)
                ->setContentType(oboe::ContentType::Music)
                ->setSampleRate(sampleRate)
                ->setChannelCount(channels)
                ->setFormat(oboe::AudioFormat::Float)
                ->setSampleRateConversionQuality(allowConversion
                        ? oboe::SampleRateConversionQuality::High
                        : oboe::SampleRateConversionQuality::None)
                ->setFormatConversionAllowed(allowConversion)
                ->setChannelConversionAllowed(allowConversion)
                ->setDataCallback(callback)
                ->setErrorCallback(callback);
    }

    bool tryOpenStrict(oboe::SharingMode sharingMode, oboe::Result& lastResult) {
        oboe::AudioStreamBuilder strictBuilder;
        configureBuilder(strictBuilder, false, sharingMode);
        lastResult = strictBuilder.openStream(stream);
        const bool matched = lastResult == oboe::Result::OK && stream
                && stream->getSampleRate() == sampleRate
                && stream->getChannelCount() == channels
                && stream->getFormat() == oboe::AudioFormat::Float
                && (!lowLatencyBudget
                        || stream->getPerformanceMode() == oboe::PerformanceMode::LowLatency);
        if (!matched && stream) {
            stream->close();
            stream.reset();
        }
        return matched;
    }

    jint openStreamAndFillInfo(jint* info) {
        if (stream) {
            return fillInfo(info);
        }

        // Try Exclusive first in low-latency mode, then degrade to Shared, then allow conversion.
        oboe::Result result = oboe::Result::ErrorInternal;
        bool strictMatched = false;
        if (lowLatencyBudget) {
            strictMatched = tryOpenStrict(oboe::SharingMode::Exclusive, result);
        }
        if (!strictMatched) {
            strictMatched = tryOpenStrict(oboe::SharingMode::Shared, result);
        }
        if (!strictMatched) {
            // Retry with Oboe SRC and format conversion (e.g. 96 kHz on 48 kHz HAL or Bluetooth A2DP).
            // In low-latency mode, try Exclusive first so Oboe can still use the 48 kHz MMAP fast path.
            bool convertedOpened = false;
            if (lowLatencyBudget) {
                oboe::AudioStreamBuilder exclusiveConverted;
                configureBuilder(exclusiveConverted, true, oboe::SharingMode::Exclusive);
                result = exclusiveConverted.openStream(stream);
                if (result == oboe::Result::OK && stream
                        && stream->getPerformanceMode() == oboe::PerformanceMode::LowLatency) {
                    convertedOpened = true;
                } else if (stream) {
                    stream->close();
                    stream.reset();
                }
            }
            if (!convertedOpened) {
                oboe::AudioStreamBuilder convertedBuilder;
                configureBuilder(convertedBuilder, true, oboe::SharingMode::Shared);
                result = convertedBuilder.openStream(stream);
                if (result != oboe::Result::OK || !stream) {
                    setError(kErrOpenFailed, std::string("Oboe openStream: ") + oboe::convertToText(result));
                    return kErrOpenFailed;
                }
            }
        }
        const jint status = validateAndSetBuffer();
        if (status != 0) {
            const jint closeResult = closeStream();
            return closeResult == 0 ? status : closeResult;
        }
        return fillInfo(info);
    }

    jint validateAndSetBuffer() {
        if (!stream || stream->getSampleRate() <= 0
                || stream->getChannelCount() != channels
                || stream->getFormat() != oboe::AudioFormat::Float) {
            setError(kErrUnsupportedFormat, "Oboe actual client format does not match requested Float32 format");
            return kErrUnsupportedFormat;
        }
        const int32_t capacity = stream->getBufferCapacityInFrames();
        const int32_t burst = stream->getFramesPerBurst();
        if (capacity <= 0 || burst <= 0 || totalBudgetFrames <= 0 || requestedRingFrames <= 0) {
            setError(kErrBudget, "Oboe did not report a usable buffer capacity, burst, or frame budget");
            return kErrBudget;
        }
        const uint32_t retainedRingCapacity = ring->capacityFrames();
        if (retainedRingCapacity > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
            setError(kErrBudget, "Existing bridge ring capacity exceeds supported frame range");
            return kErrBudget;
        }
        const int32_t retainedRingFrames = static_cast<int32_t>(retainedRingCapacity);
        int32_t requestedStreamFrames = requestedStreamBufferFrames(capacity, totalBudgetFrames,
                requestedRingFrames, retainedRingFrames);
        if (requestedStreamFrames <= 0) {
            requestedStreamFrames = std::min(capacity, std::max(burst * 2, totalBudgetFrames));
        }
        const int32_t maxBurstMultiple = lowLatencyBudget ? 2 : 3;
        const int32_t burstCap = burst <= std::numeric_limits<int32_t>::max() / maxBurstMultiple
                ? burst * maxBurstMultiple : capacity;
        requestedStreamFrames = std::min(requestedStreamFrames, std::min(capacity, burstCap));
        requestedStreamFrames = std::max(requestedStreamFrames, std::min(capacity, burst));
        oboe::ResultWithValue<int32_t> setSize = stream->setBufferSizeInFrames(requestedStreamFrames);
        actualStreamBufferFrames = setSize ? setSize.value() : stream->getBufferSizeInFrames();
        if (actualStreamBufferFrames <= 0) {
            setError(kErrBudget, std::string("Oboe actual stream buffer size unavailable: ")
                    + oboe::convertToText(setSize.error()));
            return kErrBudget;
        }
        int32_t actualRing = actualBridgeRingFrames(totalBudgetFrames, requestedRingFrames,
                retainedRingFrames, actualStreamBufferFrames, burst);
        bool reinitializeRing = (ring->capacityFrames() == 0);
        if (actualRing <= 0) {
            if (retainedRingFrames >= burst) {
                actualRing = retainedRingFrames;
            } else {
                actualRing = std::max(requestedRingFrames, burst);
                reinitializeRing = true;
            }
            effectiveBudgetFrames = std::max(totalBudgetFrames, actualStreamBufferFrames + actualRing);
        } else {
            effectiveBudgetFrames = totalBudgetFrames;
        }
        if (reinitializeRing) {
            const uint32_t rampFrames = std::max<uint32_t>(
                    1, static_cast<uint32_t>(stream->getSampleRate()) * 5 / 1000);
            if (!ring->initialize(static_cast<uint32_t>(actualRing), static_cast<uint32_t>(channels),
                    rampFrames)) {
                setError(kErrOpenFailed, "Could not allocate the Float32 bridge ring");
                return kErrOpenFailed;
            }
        }
        const int32_t tunerMaxMultiple = lowLatencyBudget ? 4 : 6;
        const int32_t tunerMaxCap = burst <= std::numeric_limits<int32_t>::max() / tunerMaxMultiple
                ? burst * tunerMaxMultiple : capacity;
        const int32_t tunerMaxFrames = std::min(capacity, std::max(actualStreamBufferFrames, tunerMaxCap));
        latencyTuner = std::make_unique<oboe::LatencyTuner>(*stream, tunerMaxFrames);
        latencyTuner->setMinimumBufferSize(actualStreamBufferFrames);
        latencyTuner->setBufferSizeIncrement(burst);
        callback->sampleRate.store(static_cast<uint32_t>(stream->getSampleRate()),
                std::memory_order_relaxed);
        callback->latencyTuner.store(latencyTuner.get(), std::memory_order_release);
        return 0;
    }

    jint fillInfo(jint* info) const {
        if (info == nullptr || !stream) return kErrInvalidState;
        const int32_t hardwareRate = stream->getHardwareSampleRate();
        const int32_t hardwareChannels = stream->getHardwareChannelCount();
        const oboe::AudioFormat hardwareFormat = stream->getHardwareFormat();
        const int32_t streamBuf = stream->getBufferSizeInFrames();
        const int32_t ringCap = static_cast<int32_t>(ring->capacityFrames());
        info[0] = 0;
        info[1] = stream->getSampleRate();
        info[2] = stream->getChannelCount();
        info[3] = kFormatFloat32;
        info[4] = stream->getFramesPerBurst() > 0 ? stream->getFramesPerBurst() : 0;
        info[5] = streamBuf;
        info[6] = stream->getBufferCapacityInFrames();
        info[7] = ringCap;
        info[8] = mapAudioApi(stream->getAudioApi());
        info[9] = mapSharing(stream->getSharingMode());
        info[10] = mapPerformance(stream->getPerformanceMode());
        info[11] = (streamBuf > 0 && ringCap > 0)
                ? std::max(effectiveBudgetFrames, streamBuf + ringCap)
                : effectiveBudgetFrames;
        info[12] = hardwareRate > 0 ? hardwareRate : 0;
        info[13] = hardwareChannels > 0 ? hardwareChannels : 0;
        info[14] = mapHardwareFormat(hardwareFormat);
        return 0;
    }

    // Reopen Oboe stream in-place after ErrorDisconnected (e.g. headset/BT route change).
    // Caller must hold controlMutex.
    jint reopenAfterDisconnectLocked() {
        if (!callback->disconnected.load(std::memory_order_acquire)) return 0;
        const bool wasStarted = started;
        const jint closeResult = closeStream();
        if (closeResult != 0) return closeResult;
        callback->disconnected.store(false, std::memory_order_release);
        callback->lastCallbackError.store(0, std::memory_order_release);
        ring->resetGainAfterQuiescence();
        callback->resetResamplerAfterQuiescence();
        jint info[kInfoCount]{};
        const jint openResult = openStreamAndFillInfo(info);
        if (openResult != 0) return openResult;
        if (wasStarted) {
            callback->mute.store(0, std::memory_order_relaxed);
            const oboe::Result result = stream->requestStart();
            if (result != oboe::Result::OK) {
                callback->mute.store(1, std::memory_order_relaxed);
                setError(kErrStreamFailed, std::string("Oboe reopen requestStart: ") + oboe::convertToText(result));
                closeStream();
                return kErrStreamFailed;
            }
            started = true;
        }
        return 0;
    }

    jint start(jint* info) {
        if (callback->disconnected.load(std::memory_order_acquire)) {
            const jint closeResult = closeStream();
            if (closeResult != 0) return closeResult;
            callback->disconnected.store(false, std::memory_order_release);
            callback->lastCallbackError.store(0, std::memory_order_release);
            ring->resetGainAfterQuiescence();
            callback->resetResamplerAfterQuiescence();
        }
        if (stream == nullptr) {
            const jint openResult = openStreamAndFillInfo(info);
            if (openResult != 0) return openResult;
        } else if (fillInfo(info) != 0) {
            setError(kErrInvalidState, "Could not refresh Oboe stream information");
            return kErrInvalidState;
        }
        callback->mute.store(0, std::memory_order_relaxed);
        const oboe::Result result = stream->requestStart();
        if (result != oboe::Result::OK) {
            callback->mute.store(1, std::memory_order_relaxed);
            setError(kErrStreamFailed, std::string("Oboe requestStart: ") + oboe::convertToText(result));
            closeStream();
            return kErrStreamFailed;
        }
        started = true;
        return 0;
    }

    jint closeStream() {
        if (!stream) return 0;
        callback->mute.store(1, std::memory_order_relaxed);
        callback->latencyTuner.store(nullptr, std::memory_order_release);
        const oboe::StreamState state = stream->getState();
        if (state != oboe::StreamState::Closed && started) stream->requestStop();
        oboe::Result result = oboe::Result::OK;
        if (state != oboe::StreamState::Closed) result = stream->close();
        if (result != oboe::Result::OK && stream->getState() != oboe::StreamState::Closed) {
            setError(kErrStreamFailed, std::string("Oboe close: ") + oboe::convertToText(result));
            return kErrStreamFailed;
        }
        latencyTuner.reset();
        stream.reset();
        started = false;
        actualStreamBufferFrames = 0;
        return 0;
    }

    int32_t sampleRate;
    int32_t channels;
    int32_t totalBudgetFrames;
    int32_t effectiveBudgetFrames;
    int32_t requestedRingFrames;
    bool lowLatencyBudget = false;
    int32_t actualStreamBufferFrames = 0;
    bool started = false;
    std::mutex controlMutex;
    std::shared_ptr<SpscFloatRing> ring;
    std::shared_ptr<CallbackState> callback;
    std::shared_ptr<oboe::AudioStream> stream;
    std::unique_ptr<oboe::LatencyTuner> latencyTuner;
    std::atomic<int32_t> driftPpm{0};
    std::atomic<uint32_t> acceptedFrames{0};
    std::atomic<uint32_t> producerFullRetries{0};
};

std::shared_ptr<AudioSession> lookup(jlong handle) {
    std::lock_guard<std::mutex> lock(gSessionsMutex);
    auto it = gSessions.find(handle);
    return it == gSessions.end() ? nullptr : it->second;
}

jlong registerSession(const std::shared_ptr<AudioSession>& session) {
    std::lock_guard<std::mutex> lock(gSessionsMutex);
    jlong handle = gNextHandle++;
    if (handle == 0) handle = gNextHandle++;
    gSessions.emplace(handle, session);
    return handle;
}

void retainCloseFailure(const std::shared_ptr<AudioSession>& session) noexcept {
    std::lock_guard<std::mutex> lock(gSessionsMutex);
    for (auto& retained : gRetainedCloseFailures) {
        if (!retained) {
            retained = session;
            return;
        }
    }
    // A failed native close must never free callback state. This only runs on
    // a control/error path; deliberately retain process-lifetime ownership.
    auto* retained = new (std::nothrow) std::shared_ptr<AudioSession>(session);
    (void) retained;
}

jint copyInfoToJava(JNIEnv* env, jintArray infoArray, jint* info) {
    if (infoArray == nullptr) {
        setError(kErrJniArray, "Info array is null");
        return kErrJniArray;
    }
    const jsize length = env->GetArrayLength(infoArray);
    if (length < kInfoCount) {
        if (length > 0) env->SetIntArrayRegion(infoArray, 0, 1, info);
        setError(kErrJniArray, "Info array must contain at least 15 integers");
        return kErrJniArray;
    }
    env->SetIntArrayRegion(infoArray, 0, kInfoCount, info);
    if (env->ExceptionCheck()) {
        setError(kErrJniArray, "Could not write stream info array");
        return kErrJniArray;
    }
    return 0;
}

jint fillInfoArrayError(JNIEnv* env, jintArray infoArray, jint status) {
    if (infoArray != nullptr && env->GetArrayLength(infoArray) > 0) {
        env->SetIntArrayRegion(infoArray, 0, 1, &status);
    }
    return status;
}

} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeOpen(JNIEnv* env, jclass, jint sampleRate,
        jint channels, jint totalBudgetFrames, jint requestedBridgeCapacityFrames, jintArray infoArray) {
    if (infoArray == nullptr) {
        setError(kErrJniArray, "Info array is null");
        return 0;
    }
    if (env->GetArrayLength(infoArray) < kInfoCount) {
        fillInfoArrayError(env, infoArray, kErrJniArray);
        setError(kErrJniArray, "Info array must contain at least 15 integers");
        return 0;
    }
    if (sampleRate <= 0 || channels <= 0 || channels > 8 || totalBudgetFrames <= 0
            || requestedBridgeCapacityFrames <= 0) {
        fillInfoArrayError(env, infoArray, kErrInvalidArgument);
        setError(kErrInvalidArgument, "Invalid output rate, channel count, or frame budget");
        return 0;
    }
    std::shared_ptr<AudioSession> session;
    try {
        session = std::make_shared<AudioSession>(sampleRate, channels,
                totalBudgetFrames, requestedBridgeCapacityFrames);
    } catch (const std::bad_alloc&) {
        fillInfoArrayError(env, infoArray, kErrOpenFailed);
        setError(kErrOpenFailed, "Could not allocate Oboe output session");
        return 0;
    }
    jint info[kInfoCount]{};
    jint status = session->openStreamAndFillInfo(info);
    if (status != 0) {
        fillInfoArrayError(env, infoArray, status);
        if (session->stream) return registerSession(session);
        return 0;
    }
    status = copyInfoToJava(env, infoArray, info);
    if (status != 0) {
        if (session->closeStream() != 0) retainCloseFailure(session);
        return 0;
    }
    const jlong handle = registerSession(session);
    gLastError.clear();
    return handle;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeWriteFloat(JNIEnv* env, jclass, jlong handle,
        jfloatArray samplesArray, jint offsetFrames, jint frameCount) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    if (session->callback->disconnected.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(session->controlMutex);
        const jint reopenStatus = session->reopenAfterDisconnectLocked();
        if (reopenStatus != 0) {
            return kErrStreamFailed;
        }
    }
    const uint32_t callbackError = session->callback->lastCallbackError.load(std::memory_order_acquire);
    if (callbackError != 0) {
        setError(kErrStreamFailed, "Oboe callback reported a stream error");
        return kErrStreamFailed;
    }
    if (samplesArray == nullptr || offsetFrames < 0 || frameCount < 0) {
        setError(kErrInvalidArgument, "Invalid Float32 array or frame range");
        return kErrInvalidArgument;
    }
    if (frameCount == 0) return 0;
    const uint64_t channels = static_cast<uint32_t>(session->channels);
    const uint64_t firstSample = static_cast<uint64_t>(static_cast<uint32_t>(offsetFrames)) * channels;
    const uint64_t requestedSamples = static_cast<uint64_t>(static_cast<uint32_t>(frameCount)) * channels;
    const jsize arrayLength = env->GetArrayLength(samplesArray);
    if (firstSample > static_cast<uint64_t>(arrayLength)
            || requestedSamples > static_cast<uint64_t>(arrayLength) - firstSample) {
        setError(kErrJniArray, "Float32 frame range exceeds the source array");
        return kErrJniArray;
    }
    const uint32_t available = session->ring->capacityFrames() - session->ring->pendingFrames();
    const uint32_t request = std::min(static_cast<uint32_t>(frameCount), available);
    if (request == 0) {
        session->producerFullRetries.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    jfloat* elements = env->GetFloatArrayElements(samplesArray, nullptr);
    if (elements == nullptr) {
        setError(kErrJniArray, "Could not access Float32 source array");
        return kErrJniArray;
    }
    const float* source = elements + firstSample;
    const uint32_t accepted = session->ring->write(source, request);
    env->ReleaseFloatArrayElements(samplesArray, elements, JNI_ABORT);
    session->acceptedFrames.fetch_add(accepted, std::memory_order_relaxed);
    if (accepted < static_cast<uint32_t>(frameCount)) {
        session->producerFullRetries.fetch_add(1, std::memory_order_relaxed);
    }
    gLastError.clear();
    return static_cast<jint>(accepted);
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeWriteFloatDirect(JNIEnv* env, jclass, jlong handle,
        jobject directBuffer, jint frameCount) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    if (session->callback->disconnected.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(session->controlMutex);
        const jint reopenStatus = session->reopenAfterDisconnectLocked();
        if (reopenStatus != 0) {
            return kErrStreamFailed;
        }
    }
    const uint32_t callbackError = session->callback->lastCallbackError.load(std::memory_order_acquire);
    if (callbackError != 0) {
        setError(kErrStreamFailed, "Oboe callback reported a stream error");
        return kErrStreamFailed;
    }
    if (directBuffer == nullptr || frameCount < 0) {
        setError(kErrInvalidArgument, "Invalid direct ByteBuffer or frame count");
        return kErrInvalidArgument;
    }
    if (frameCount == 0) return 0;
    void* address = env->GetDirectBufferAddress(directBuffer);
    const jlong capacityBytes = env->GetDirectBufferCapacity(directBuffer);
    if (address == nullptr || capacityBytes < 0) {
        setError(kErrJniArray, "Buffer must be a direct ByteBuffer");
        return kErrJniArray;
    }
    const uint64_t requiredBytes = static_cast<uint64_t>(static_cast<uint32_t>(frameCount))
            * static_cast<uint32_t>(session->channels) * sizeof(float);
    if (requiredBytes > static_cast<uint64_t>(capacityBytes)) {
        setError(kErrJniArray, "Float32 frame count exceeds direct ByteBuffer capacity");
        return kErrJniArray;
    }
    const uint32_t available = session->ring->capacityFrames() - session->ring->pendingFrames();
    const uint32_t request = std::min(static_cast<uint32_t>(frameCount), available);
    if (request == 0) {
        session->producerFullRetries.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const uint32_t accepted = session->ring->write(static_cast<const float*>(address), request);
    session->acceptedFrames.fetch_add(accepted, std::memory_order_relaxed);
    if (accepted < static_cast<uint32_t>(frameCount)) {
        session->producerFullRetries.fetch_add(1, std::memory_order_relaxed);
    }
    gLastError.clear();
    return static_cast<jint>(accepted);
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeRequestPause(JNIEnv*, jclass, jlong handle) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    session->callback->mute.store(1, std::memory_order_relaxed);
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativePauseAndFlush(JNIEnv*, jclass, jlong handle) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    std::lock_guard<std::mutex> lock(session->controlMutex);
    const jint closeResult = session->closeStream();
    if (closeResult != 0) return closeResult;
    session->ring->resetAfterQuiescence();
    session->callback->resetMetricsAfterQuiescence();
    session->driftPpm.store(0, std::memory_order_relaxed);
    session->callback->driftPpm.store(0, std::memory_order_relaxed);
    session->acceptedFrames.store(0, std::memory_order_relaxed);
    session->producerFullRetries.store(0, std::memory_order_relaxed);
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeStart(JNIEnv* env, jclass, jlong handle, jintArray infoArray) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    if (infoArray == nullptr || env->GetArrayLength(infoArray) < kInfoCount) {
        setError(kErrJniArray, "Info array must contain at least 15 integers");
        return kErrJniArray;
    }
    std::lock_guard<std::mutex> lock(session->controlMutex);
    jint info[kInfoCount]{};
    jint status = session->start(info);
    if (status == 0) status = copyInfoToJava(env, infoArray, info);
    else fillInfoArrayError(env, infoArray, status);
    if (status != 0) return status;
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeSetVolume(JNIEnv*, jclass, jlong handle, jfloat volume) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    if (!std::isfinite(volume) || volume < 0.0f || volume > 1.0f) {
        setError(kErrInvalidArgument, "Volume must be finite and in [0, 1]");
        return kErrInvalidArgument;
    }
    session->callback->volumeBits.store(floatToBits(volume), std::memory_order_relaxed);
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeSetDriftPpm(JNIEnv*, jclass, jlong handle, jint ppm) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    const int32_t clamped = std::max(-kMaxDriftPpm, std::min(kMaxDriftPpm, ppm));
    session->driftPpm.store(clamped, std::memory_order_relaxed);
    session->callback->driftPpm.store(clamped, std::memory_order_relaxed);
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeConfigureSingleStage(JNIEnv*, jclass,
        jlong handle, jint startThresholdFrames, jint targetFillFrames) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    if (startThresholdFrames < 0 || targetFillFrames < 0) {
        setError(kErrInvalidArgument, "Single-stage thresholds must be non-negative");
        return kErrInvalidArgument;
    }
    std::lock_guard<std::mutex> lock(session->controlMutex);
    const uint32_t capacity = session->ring->capacityFrames();
    if (static_cast<uint32_t>(startThresholdFrames) > capacity
            || static_cast<uint32_t>(targetFillFrames) > capacity) {
        setError(kErrInvalidArgument, "Single-stage thresholds exceed ring capacity");
        return kErrInvalidArgument;
    }
    const bool enable = startThresholdFrames > 0 || targetFillFrames > 0;
    session->callback->startThresholdFrames.store(
            static_cast<uint32_t>(startThresholdFrames), std::memory_order_relaxed);
    session->callback->targetFillFrames.store(
            static_cast<uint32_t>(targetFillFrames), std::memory_order_relaxed);
    session->callback->singleStageGeneration.fetch_add(1, std::memory_order_relaxed);
    session->callback->singleStageEnabled.store(enable, std::memory_order_release);
    session->driftPpm.store(0, std::memory_order_relaxed);
    session->callback->driftPpm.store(0, std::memory_order_relaxed);
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeGetMetrics(JNIEnv* env, jclass, jlong handle,
        jintArray metricsArray, jlongArray timestampArray) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    if (metricsArray == nullptr || timestampArray == nullptr
            || env->GetArrayLength(metricsArray) < kMetricCount
            || env->GetArrayLength(timestampArray) < kTimestampCount) {
        setError(kErrJniArray, "Metrics and timestamp arrays must have at least 11 and 2 elements");
        return kErrJniArray;
    }
    std::lock_guard<std::mutex> controlLock(session->controlMutex);
    jint metrics[kMetricCount]{};
    metrics[0] = static_cast<jint>(session->acceptedFrames.load(std::memory_order_relaxed));
    metrics[1] = static_cast<jint>(session->callback->ringConsumedFrames.load(std::memory_order_relaxed));
    metrics[2] = static_cast<jint>(session->callback->callbackRequestedFrames.load(std::memory_order_relaxed));
    metrics[3] = static_cast<jint>(session->callback->zeroFilledFrames.load(std::memory_order_relaxed));
    metrics[4] = static_cast<jint>(session->ring->pendingFrames());
    metrics[5] = -1;
    metrics[6] = 0;
    metrics[7] = 0;
    int64_t framesWritten = -1;
    int64_t framesRead = -1;
    auto xrun = session->stream ? session->stream->getXRunCount()
                                : oboe::ResultWithValue<int32_t>(oboe::Result::ErrorInvalidState);
    metrics[8] = xrun ? xrun.value() : -1;
    metrics[9] = static_cast<jint>(session->producerFullRetries.load(std::memory_order_relaxed));
    metrics[10] = static_cast<jint>(session->callback->lastCallbackError.load(std::memory_order_relaxed));
    jlong timestamp[kTimestampCount] = {-1, -1};
    if (session->stream) {
        framesWritten = session->stream->getFramesWritten();
        framesRead = session->stream->getFramesRead();
        metrics[6] = framesWritten >= 0 ? static_cast<jint>(static_cast<uint32_t>(framesWritten)) : -1;
        metrics[7] = framesRead >= 0 ? static_cast<jint>(static_cast<uint32_t>(framesRead)) : -1;
        int64_t framePosition = -1;
        int64_t timeNanos = -1;
        if (session->stream->getTimestamp(CLOCK_MONOTONIC, &framePosition, &timeNanos) == oboe::Result::OK) {
            timestamp[0] = framePosition;
            timestamp[1] = timeNanos;
        }
    }
    if (framesWritten >= 0 && framesRead >= 0) {
        const uint32_t streamPending = static_cast<uint32_t>(framesWritten)
                - static_cast<uint32_t>(framesRead);
        const int32_t streamLimit = session->stream
                ? std::max(session->effectiveBudgetFrames, session->stream->getBufferCapacityInFrames())
                : session->effectiveBudgetFrames;
        metrics[5] = streamPending <= static_cast<uint32_t>(streamLimit)
                ? static_cast<jint>(streamPending) : -1;
    }
    env->SetIntArrayRegion(metricsArray, 0, kMetricCount, metrics);
    env->SetLongArrayRegion(timestampArray, 0, kTimestampCount, timestamp);
    if (env->ExceptionCheck()) {
        setError(kErrJniArray, "Could not write Oboe metrics arrays");
        return kErrJniArray;
    }
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jint JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeClose(JNIEnv*, jclass, jlong handle) {
    auto session = lookup(handle);
    if (!session) {
        setError(kErrInvalidHandle, "Invalid Oboe output handle");
        return kErrInvalidHandle;
    }
    {
        std::lock_guard<std::mutex> lock(session->controlMutex);
        const jint closeResult = session->closeStream();
        if (closeResult != 0) return closeResult;
    }
    {
        std::lock_guard<std::mutex> lock(gSessionsMutex);
        auto it = gSessions.find(handle);
        if (it != gSessions.end() && it->second == session) {
            gSessions.erase(it);
        }
    }
    gLastError.clear();
    return 0;
}

extern "C" JNIEXPORT jstring JNICALL
Java_app_anpod_receiver_OboeNativeBridge_nativeGetLastErrorMessage(JNIEnv* env, jclass) {
    return env->NewStringUTF(gLastError.c_str());
}
