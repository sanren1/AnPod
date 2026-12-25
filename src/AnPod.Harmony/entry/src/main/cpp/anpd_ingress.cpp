#include "anpd_ingress.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace anpod {
namespace {

constexpr size_t kV2LedgerHeader = 36;
constexpr size_t kV3LedgerHeader = 52;
constexpr uint32_t kNonceDomain = 0x414e5048;  // "ANPH"

uint16_t getU16(std::span<const uint8_t> b, size_t at) {
    return static_cast<uint16_t>((static_cast<uint16_t>(b[at]) << 8) | b[at + 1]);
}
uint64_t getU64(std::span<const uint8_t> b, size_t at) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | b[at + i];
    return v;
}
void putU64(Bytes& b, uint64_t v) {
    for (int i = 7; i >= 0; i--) b.push_back(static_cast<uint8_t>(v >> (i * 8)));
}

bool coversInterval(const std::vector<LossInterval>& snapshot, const LossInterval& wanted) {
    uint64_t wantedEnd = wanted.start + wanted.frameCount;
    for (const LossInterval& i : snapshot) {
        if (i.start <= wanted.start && i.start + i.frameCount >= wantedEnd) return true;
        if (i.start > wanted.start) return false;
    }
    return false;
}

bool sameIntervals(const std::vector<LossInterval>& a, const std::vector<LossInterval>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].start != b[i].start || a[i].frameCount != b[i].frameCount) return false;
    return true;
}

}  // namespace

std::optional<LossLedger> LossLedger::decode(std::span<const uint8_t> p) {
    if (p.size() < kV2LedgerHeader) return std::nullopt;
    int version = p[0];
    int flags = p[1];
    size_t count = p[2];
    if (version != 2 && version != kVersion) return std::nullopt;
    size_t headerBytes = version == 2 ? kV2LedgerHeader : kV3LedgerHeader;
    if ((flags & ~1) != 0 || count > kMaxIntervals || p[3] != 0 || p.size() != headerBytes + count * 16)
        return std::nullopt;
    LossLedger l;
    l.periodEpoch = getU64(p, 4);
    l.revision = getU64(p, 12);
    l.captureTail = getU64(p, 20);
    l.settledThrough = getU64(p, 28);
    if (l.settledThrough > l.captureTail) return std::nullopt;
    if (version == kVersion) {
        l.sourceSegmentGeneration = getU64(p, 36);
        l.sourceSegmentStart = getU64(p, 44);
        l.hasSourceSegmentStart = true;
        if (l.sourceSegmentStart > l.settledThrough || l.sourceSegmentStart > l.captureTail) return std::nullopt;
    }
    l.complete = (flags & 1) != 0;
    uint64_t previousEnd = 0;
    for (size_t i = 0; i < count; i++) {
        uint64_t start = getU64(p, headerBytes + i * 16);
        uint64_t frames = getU64(p, headerBytes + i * 16 + 8);
        uint64_t end = start + frames;
        if (frames == 0 || end <= start || end > l.captureTail || (i > 0 && start <= previousEnd))
            return std::nullopt;
        l.intervals.push_back({start, frames});
        previousEnd = end;
    }
    return l;
}

Bytes LossLedger::encode() const {
    Bytes out = {static_cast<uint8_t>(kVersion), static_cast<uint8_t>(complete ? 1 : 0),
                 static_cast<uint8_t>(intervals.size()), 0};
    for (uint64_t v : {periodEpoch, revision, captureTail, settledThrough, sourceSegmentGeneration, sourceSegmentStart})
        putU64(out, v);
    for (const LossInterval& i : intervals) {
        putU64(out, i.start);
        putU64(out, i.frameCount);
    }
    return out;
}

void LossLedgerStore::take(const LossLedger& next) {
    current_ = next;
    lastSnapshotComplete_ = next.complete;
}

LedgerApply LossLedgerStore::apply(const LossLedger& next) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasRevision_) {
        take(next);
        complete_ = next.complete;
        hasRevision_ = true;
        return LedgerApply::Applied;
    }
    const LossLedger& cur = current_;
    if (next.periodEpoch < cur.periodEpoch) return LedgerApply::Ignored;
    if (next.periodEpoch > cur.periodEpoch) {
        if (next.revision <= cur.revision || next.captureTail < cur.captureTail ||
            next.settledThrough < cur.settledThrough)
            return LedgerApply::Invalid;
        take(next);
        complete_ = next.complete;
        return LedgerApply::EpochChanged;
    }
    if (next.revision < cur.revision) return LedgerApply::Ignored;
    if (next.revision == cur.revision) {
        if (next.captureTail != cur.captureTail || next.settledThrough != cur.settledThrough ||
            next.sourceSegmentGeneration != cur.sourceSegmentGeneration ||
            next.sourceSegmentStart != cur.sourceSegmentStart ||
            next.hasSourceSegmentStart != cur.hasSourceSegmentStart || next.complete != lastSnapshotComplete_ ||
            !sameIntervals(next.intervals, cur.intervals))
            return LedgerApply::Invalid;
        return LedgerApply::Ignored;
    }
    if (next.captureTail < cur.captureTail || next.settledThrough < cur.settledThrough) return LedgerApply::Invalid;
    if (cur.hasSourceSegmentStart && next.hasSourceSegmentStart) {
        if (next.sourceSegmentGeneration < cur.sourceSegmentGeneration ||
            (next.sourceSegmentGeneration == cur.sourceSegmentGeneration &&
             next.sourceSegmentStart != cur.sourceSegmentStart) ||
            (next.sourceSegmentGeneration > cur.sourceSegmentGeneration &&
             next.sourceSegmentStart < cur.settledThrough))
            return LedgerApply::Invalid;
    }
    for (const LossInterval& previous : cur.intervals)
        if (!coversInterval(next.intervals, previous)) return LedgerApply::Invalid;
    take(next);
    complete_ = complete_ && next.complete;
    return LedgerApply::Applied;
}

std::optional<uint64_t> LossLedgerStore::periodEpoch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ ? std::optional(current_.periodEpoch) : std::nullopt;
}
std::optional<uint64_t> LossLedgerStore::appliedRevision() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ ? std::optional(current_.revision) : std::nullopt;
}
std::optional<uint64_t> LossLedgerStore::captureTail() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ ? std::optional(current_.captureTail) : std::nullopt;
}
std::optional<uint64_t> LossLedgerStore::settledThrough() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ ? std::optional(current_.settledThrough) : std::nullopt;
}
std::optional<uint64_t> LossLedgerStore::sourceSegmentGeneration() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ ? std::optional(current_.sourceSegmentGeneration) : std::nullopt;
}
std::optional<uint64_t> LossLedgerStore::sourceSegmentStart() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ && current_.hasSourceSegmentStart ? std::optional(current_.sourceSegmentStart) : std::nullopt;
}
bool LossLedgerStore::complete() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return hasRevision_ && complete_;
}
std::vector<LossInterval> LossLedgerStore::intervals() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_.intervals;
}

AnpdIngress::AnpdIngress(uint64_t sessionId, const Key32& key, const AudioFormatV2& format, FloatSink sink)
    : sessionId_(sessionId), key_(key), format_(format), sink_(std::move(sink)), lastFrameSamples_(format.channels, 0.0f) {
    plain_.reserve(kAnpdMaxPlaintextBytes);
    decodeSamples_.reserve(kAnpdMaxPlaintextBytes / sizeof(int16_t));
    fecDecodeSamples_.reserve(kAnpdFecMaxPayloadBytes / sizeof(int16_t));
    reorderBuffer_.reserve(kMaxReorderPackets);
    reorderSamplePool_.reserve(kMaxReorderPackets);
    plcSamples_.reserve(static_cast<size_t>(reorderWindowFrames()) * format_.channels);
}

void AnpdIngress::setMaxPayloadBytes(size_t maxPayloadBytes) {
    maxPlaintextBytes_ = std::clamp<size_t>(maxPayloadBytes, kAnpdMaxPlaintextBytes, kMaxStreamPayloadBytes);
    maxDatagramBytes_ = maxPlaintextBytes_ + kAnpdHeaderBytes + kAnpdTagBytes;
    plain_.reserve(maxPlaintextBytes_);
    decodeSamples_.reserve(maxPlaintextBytes_ / sizeof(int16_t));
}

AnpdIngress::~AnpdIngress() {
    secureZero(key_.data(), key_.size());
    if (!plain_.empty()) secureZero(plain_.data(), plain_.size());
}

std::unique_ptr<AnpdIngress> AnpdIngress::create(uint64_t sessionId, const Key32& key, const AudioFormatV2& format,
                                                 FloatSink sink) {
    if ((format.sampleFormat != 1 && format.sampleFormat != 3) || !sink) return nullptr;
    return std::unique_ptr<AnpdIngress>(new AnpdIngress(sessionId, key, format, std::move(sink)));
}

bool AnpdIngress::wouldAccept(uint64_t sequence) const {
    if (!hasHighest_ || sequence > highest_) return true;
    uint64_t behind = highest_ - sequence;
    return behind < 64 && (replayBits_ & (uint64_t{1} << behind)) == 0;
}

void AnpdIngress::commit(uint64_t sequence) {
    if (!hasHighest_) {
        hasHighest_ = true;
        highest_ = sequence;
        replayBits_ = 1;
    } else if (sequence > highest_) {
        uint64_t advance = sequence - highest_;
        replayBits_ = advance >= 64 ? 1 : (replayBits_ << advance) | 1;
        highest_ = sequence;
    } else if (highest_ - sequence < 64) {
        replayBits_ |= uint64_t{1} << (highest_ - sequence);
    }
}

uint64_t AnpdIngress::reorderWindowFrames() const {
    return std::max<uint64_t>(1, (static_cast<uint64_t>(format_.sampleRate) * kReorderBudgetMs) / 1000);
}

AnpdIngress::Result AnpdIngress::accept(std::span<const uint8_t> d) {
    if (d.size() < kAnpdHeaderBytes + kAnpdTagBytes || d.size() > maxDatagramBytes_) return Result::HeaderRejected;
    if (d[0] != 'A' || d[1] != 'N' || d[2] != 'P' || d[3] != 'D' || d[4] != 2) return Result::HeaderRejected;
    uint8_t type = d[5];
    if (type != kAnpdFormat && type != kAnpdAudio && type != kAnpdLossLedger && type != kAnpdFecXor)
        return Result::HeaderRejected;
    if (d[6] != 0 || d[7] != 0) return Result::HeaderRejected;
    if (type == kAnpdFecXor && d.size() > kAnpdMaxDatagramBytes) return Result::HeaderRejected;
    uint64_t sessionId = getU64(d, 8);
    uint64_t sequence = getU64(d, 16);
    uint64_t frameIndex = getU64(d, 24);
    size_t payloadLength = getU16(d, 32);
    if (payloadLength > maxPlaintextBytes_ || d.size() != kAnpdHeaderBytes + payloadLength + kAnpdTagBytes)
        return Result::HeaderRejected;
    if (sessionId != sessionId_) return Result::Identity;
    // Read-only replay/stale pre-check before AES-GCM decryption to drop obvious duplicates cheaply.
    if (!wouldAccept(sequence)) return Result::Replay;

    std::array<uint8_t, 12> nonce;
    for (int i = 0; i < 4; i++) nonce[i] = static_cast<uint8_t>(kNonceDomain >> (24 - i * 8));
    for (int i = 0; i < 8; i++) nonce[4 + i] = static_cast<uint8_t>(sequence >> (56 - i * 8));
    plain_.clear();
    if (!aes256GcmOpen(key_, nonce, d.first(kAnpdHeaderBytes), d.subspan(kAnpdHeaderBytes), plain_))
        return Result::Authentication;

    std::optional<LossLedger> ledger;
    if (type == kAnpdFecXor) {
        return acceptFecXor(sequence, frameIndex, plain_);
    } else if (type == kAnpdLossLedger) {
        if (frameIndex != 0) return Result::FormatRejected;
        ledger = LossLedger::decode(plain_);
        if (!ledger) return Result::FormatRejected;
    } else if (type == kAnpdFormat) {
        auto want = format_.encode();
        if (frameIndex != 0 || plain_.size() != want.size() || std::memcmp(plain_.data(), want.data(), want.size()) != 0)
            return Result::FormatRejected;
    } else if (plain_.empty() || plain_.size() % format_.frameBytes != 0) {
        return Result::FormatRejected;
    }

    // P5-A already locked format_, so allow kAnpdAudio directly even if the unreliable UDP kAnpdFormat packet was lost.
    if (type == kAnpdLossLedger && !formatSeen_) return Result::FormatRejected;
    if (ledger) {
        auto applied = ledger_.apply(*ledger);
        if (applied == LedgerApply::Invalid) return Result::FormatRejected;
        if (applied != LedgerApply::Ignored)
            sampler_.settlement(ledger->sourceSegmentStart, ledger->settledThrough, format_.sampleRate,
                                ledger->hasSourceSegmentStart && ledger_.complete());
        commit(sequence);
        return Result::LossLedger;
    }
    return acceptFloat(type, sequence, frameIndex, plain_);
}

void AnpdIngress::emitPlc(uint64_t gapFrames) {
    if (gapFrames == 0 || format_.channels == 0) return;
    const uint64_t maxPlcFrames = reorderWindowFrames();
    const uint32_t plcFrames = static_cast<uint32_t>(std::min<uint64_t>(gapFrames, maxPlcFrames));
    const uint32_t fadeTarget = std::clamp<uint32_t>(format_.sampleRate / 500, 16u, 128u);
    const uint32_t fadeFrames = std::min<uint32_t>(plcFrames, fadeTarget);
    const size_t channels = format_.channels;
    const size_t totalSamples = static_cast<size_t>(plcFrames) * channels;
    plcSamples_.assign(totalSamples, 0.0f);
    for (uint32_t f = 0; f < fadeFrames; ++f) {
        float gain = static_cast<float>(fadeFrames - 1 - f) / static_cast<float>(fadeFrames);
        for (size_t c = 0; c < channels; ++c) {
            plcSamples_[static_cast<size_t>(f) * channels + c] = lastFrameSamples_[c] * gain;
        }
    }
    std::fill(lastFrameSamples_.begin(), lastFrameSamples_.end(), 0.0f);
    sink_(expectedFrameIndex_, std::span<const float>(plcSamples_.data(), totalSamples), plcFrames);
}

void AnpdIngress::emitToSink(uint64_t frameIndex, std::span<const float> pcm, uint32_t frames, int64_t arrivedAtNanos) {
    if (hasExpectedFrame_ && frameIndex > expectedFrameIndex_) {
        emitPlc(frameIndex - expectedFrameIndex_);
    }
    bool accepted = sink_(frameIndex, pcm, frames);
    if (!accepted) droppedFrames_ += frames;
    sampler_.audio(frameIndex, pcm, format_.channels, accepted, arrivedAtNanos);
    if (frames > 0 && pcm.size() >= format_.channels) {
        const size_t offset = static_cast<size_t>(frames - 1) * format_.channels;
        if (offset + format_.channels <= pcm.size()) {
            std::copy_n(pcm.data() + offset, format_.channels, lastFrameSamples_.begin());
        }
    }
    expectedFrameIndex_ = frameIndex + frames;
    hasExpectedFrame_ = true;
}

void AnpdIngress::recycleSamples(std::vector<float>& samples) {
    if (reorderSamplePool_.size() < kMaxReorderPackets) {
        samples.clear();
        reorderSamplePool_.push_back(std::move(samples));
    }
}

void AnpdIngress::drainContiguousReorder() {
    while (!reorderBuffer_.empty()) {
        auto& front = reorderBuffer_.front();
        if (front.frameIndex > expectedFrameIndex_) break;
        if (front.frameIndex == expectedFrameIndex_) {
            emitToSink(front.frameIndex, front.samples, front.frames, front.arrivedAtNanos);
        } else {
            droppedFrames_ += front.frames;
            sampler_.audio(front.frameIndex, front.samples, format_.channels, false, front.arrivedAtNanos);
        }
        recycleSamples(front.samples);
        reorderBuffer_.erase(reorderBuffer_.begin());
    }
}

void AnpdIngress::flushExpiredReorder(int64_t nowNanos) {
    while (!reorderBuffer_.empty()) {
        auto& front = reorderBuffer_.front();
        if (nowNanos - front.arrivedAtNanos < kReorderHoldTimeoutNanos) break;
        if (!hasExpectedFrame_ || front.frameIndex >= expectedFrameIndex_) {
            emitToSink(front.frameIndex, front.samples, front.frames, front.arrivedAtNanos);
        } else {
            droppedFrames_ += front.frames;
            sampler_.audio(front.frameIndex, front.samples, format_.channels, false, front.arrivedAtNanos);
        }
        recycleSamples(front.samples);
        reorderBuffer_.erase(reorderBuffer_.begin());
        drainContiguousReorder();
    }
}

void AnpdIngress::flushAllReorder() {
    for (auto& entry : reorderBuffer_) {
        if (!hasExpectedFrame_ || entry.frameIndex >= expectedFrameIndex_) {
            emitToSink(entry.frameIndex, entry.samples, entry.frames, entry.arrivedAtNanos);
        } else {
            droppedFrames_ += entry.frames;
            sampler_.audio(entry.frameIndex, entry.samples, format_.channels, false, entry.arrivedAtNanos);
        }
        recycleSamples(entry.samples);
    }
    reorderBuffer_.clear();
}

void AnpdIngress::deliverOrdered(uint64_t frameIndex, std::span<const float> pcm, uint32_t frames,
                                 int64_t arrivedAtNanos) {
    flushExpiredReorder(arrivedAtNanos);
    if (!hasExpectedFrame_ || frameIndex == expectedFrameIndex_) {
        emitToSink(frameIndex, pcm, frames, arrivedAtNanos);
        drainContiguousReorder();
        return;
    }
    if (frameIndex < expectedFrameIndex_) {
        // Stale late packet whose audio timeline has already passed: drop from playback sink.
        droppedFrames_ += frames;
        sampler_.audio(frameIndex, pcm, format_.channels, false, arrivedAtNanos);
        return;
    }
    const uint64_t maxReorderGapFrames =
        std::max<uint64_t>(reorderWindowFrames(), static_cast<uint64_t>(frames) * 4);
    uint64_t gap = frameIndex - expectedFrameIndex_;
    if (gap > maxReorderGapFrames) {
        flushAllReorder();
        emitToSink(frameIndex, pcm, frames, arrivedAtNanos);
        return;
    }
    auto it = std::lower_bound(reorderBuffer_.begin(), reorderBuffer_.end(), frameIndex,
                               [](const ReorderEntry& e, uint64_t idx) { return e.frameIndex < idx; });
    if (it != reorderBuffer_.end() && it->frameIndex == frameIndex) {
        droppedFrames_ += frames;
        sampler_.audio(frameIndex, pcm, format_.channels, false, arrivedAtNanos);
        return;
    }
    std::vector<float> buf;
    if (!reorderSamplePool_.empty()) {
        buf = std::move(reorderSamplePool_.back());
        reorderSamplePool_.pop_back();
    }
    buf.assign(pcm.begin(), pcm.end());
    reorderBuffer_.insert(it, ReorderEntry{frameIndex, frames, arrivedAtNanos, std::move(buf)});
    while (reorderBuffer_.size() >= kMaxReorderPackets ||
           (!reorderBuffer_.empty() &&
            reorderBuffer_.back().frameIndex - reorderBuffer_.front().frameIndex >= maxReorderGapFrames)) {
        auto& earliest = reorderBuffer_.front();
        emitToSink(earliest.frameIndex, earliest.samples, earliest.frames, earliest.arrivedAtNanos);
        recycleSamples(earliest.samples);
        reorderBuffer_.erase(reorderBuffer_.begin());
        drainContiguousReorder();
    }
}

bool AnpdIngress::decodePcm(std::span<const uint8_t> payload, uint32_t frames, std::vector<float>& out) {
    const size_t count = static_cast<size_t>(frames) * format_.channels;
    out.resize(count);
    if (format_.sampleFormat == 1) {
        for (size_t i = 0; i < count; i++) {
            uint16_t raw = static_cast<uint16_t>(payload[i * 2]) |
                           (static_cast<uint16_t>(payload[i * 2 + 1]) << 8);
            int16_t sample = static_cast<int16_t>(raw);
            out[i] = static_cast<float>(sample) / 32768.0f;
        }
    } else {
        for (size_t i = 0; i < count; i++) {
            uint32_t bits = static_cast<uint32_t>(payload[i * 4]) |
                            (static_cast<uint32_t>(payload[i * 4 + 1]) << 8) |
                            (static_cast<uint32_t>(payload[i * 4 + 2]) << 16) |
                            (static_cast<uint32_t>(payload[i * 4 + 3]) << 24);
            if ((bits & 0x7f800000u) == 0x7f800000u) return false;  // Float32 PCM must be finite
            std::memcpy(&out[i], &bits, sizeof bits);
        }
    }
    return true;
}

void AnpdIngress::cacheAudioForFec(uint64_t frameIndex, std::span<const uint8_t> payload) {
    if (payload.empty() || payload.size() > kAnpdFecMaxPayloadBytes) return;
    FecAudioSlot& slot = fecAudioCache_[fecAudioWriteIndex_];
    slot.valid = true;
    slot.frameIndex = frameIndex;
    slot.payloadLen = static_cast<uint16_t>(payload.size());
    std::memcpy(slot.bytes.data(), payload.data(), payload.size());
    fecAudioWriteIndex_ = (fecAudioWriteIndex_ + 1) % kFecAudioCacheSlots;
}

void AnpdIngress::tryRecoverFecGroup(FecGroup& g, int64_t arrivedAtNanos) {
    const uint8_t fullMask = static_cast<uint8_t>((1u << g.groupSize) - 1u);
    const uint8_t missingMask = static_cast<uint8_t>(fullMask & ~g.presentMask);
    if (missingMask == 0) {
        g.active = false;
        return;
    }
    if ((missingMask & (missingMask - 1u)) != 0) return;
    uint8_t missingSlot = 0;
    while (((missingMask >> missingSlot) & 1u) == 0) missingSlot++;
    g.active = false;
    const uint64_t missingFrameIndex = g.baseFrameIndex + static_cast<uint64_t>(missingSlot) * g.packetFrames;
    if (hasExpectedFrame_ && missingFrameIndex < expectedFrameIndex_) return;
    if (missingFrameIndex + g.packetFrames <= missingFrameIndex) return;
    const std::span<const uint8_t> recovered(g.xorBytes.data(), g.payloadLen);
    if (!decodePcm(recovered, g.packetFrames, fecDecodeSamples_)) return;
    hasAuthenticatedAudio_ = true;
    lastAuthenticatedAudioAtNanos_ = arrivedAtNanos;
    authenticatedAudioFrames_ += g.packetFrames;
    authenticatedAudioPayloadBytes_ += g.payloadLen;
    deliverOrdered(missingFrameIndex, fecDecodeSamples_, g.packetFrames, arrivedAtNanos);
}

void AnpdIngress::updateFecGroupsWithAudio(uint64_t frameIndex, std::span<const uint8_t> payload,
                                           int64_t arrivedAtNanos) {
    if (payload.empty() || payload.size() > kAnpdFecMaxPayloadBytes) return;
    cacheAudioForFec(frameIndex, payload);
    for (FecGroup& g : fecGroups_) {
        if (!g.active || payload.size() != g.payloadLen || frameIndex < g.baseFrameIndex) continue;
        const uint64_t offset = frameIndex - g.baseFrameIndex;
        if (offset % g.packetFrames != 0) continue;
        const uint64_t slot = offset / g.packetFrames;
        if (slot >= g.groupSize) continue;
        const uint8_t bit = static_cast<uint8_t>(1u << slot);
        if ((g.presentMask & bit) != 0) continue;
        for (size_t i = 0; i < g.payloadLen; ++i) g.xorBytes[i] ^= payload[i];
        g.presentMask |= bit;
        tryRecoverFecGroup(g, arrivedAtNanos);
    }
}

AnpdIngress::Result AnpdIngress::acceptFecXor(uint64_t sequence, uint64_t frameIndex,
                                              std::span<const uint8_t> payload) {
    if (sequence == 0 || payload.size() < kAnpdFecHeaderBytes) return Result::FormatRejected;
    const uint64_t baseFrameIndex = getU64(payload, 0);
    const uint16_t packetFrames = getU16(payload, 8);
    const uint8_t groupSize = payload[10];
    const uint16_t payloadLen = getU16(payload, 11);
    if (frameIndex != 0 && frameIndex != baseFrameIndex) return Result::FormatRejected;
    if (groupSize < kAnpdFecMinGroupSize || groupSize > kAnpdFecMaxGroupSize) return Result::FormatRejected;
    if (payloadLen == 0 || payloadLen > kAnpdFecMaxPayloadBytes) return Result::FormatRejected;
    if (payload.size() != kAnpdFecHeaderBytes + payloadLen) return Result::FormatRejected;
    if (format_.frameBytes == 0 || payloadLen % format_.frameBytes != 0) return Result::FormatRejected;
    if (packetFrames == 0 || payloadLen / format_.frameBytes != packetFrames) return Result::FormatRejected;
    const uint64_t groupSpan = static_cast<uint64_t>(groupSize) * static_cast<uint64_t>(packetFrames);
    if (baseFrameIndex + groupSpan <= baseFrameIndex) return Result::FormatRejected;

    commit(sequence);
    formatSeen_ = true;

    for (const FecGroup& existing : fecGroups_) {
        if (existing.active && existing.baseFrameIndex == baseFrameIndex &&
            existing.packetFrames == packetFrames && existing.groupSize == groupSize) {
            return Result::Fec;
        }
    }

    FecGroup* target = nullptr;
    for (FecGroup& g : fecGroups_) {
        if (!g.active) {
            target = &g;
            break;
        }
        if (!target || g.baseFrameIndex < target->baseFrameIndex) target = &g;
    }

    FecGroup& g = *target;
    g.active = true;
    g.baseFrameIndex = baseFrameIndex;
    g.packetFrames = packetFrames;
    g.groupSize = groupSize;
    g.payloadLen = payloadLen;
    g.presentMask = 0;
    std::memcpy(g.xorBytes.data(), payload.data() + kAnpdFecHeaderBytes, payloadLen);

    for (uint8_t slot = 0; slot < groupSize; ++slot) {
        const uint64_t slotFrame = baseFrameIndex + static_cast<uint64_t>(slot) * packetFrames;
        for (const FecAudioSlot& cached : fecAudioCache_) {
            if (cached.valid && cached.frameIndex == slotFrame && cached.payloadLen == payloadLen) {
                for (size_t i = 0; i < payloadLen; ++i) g.xorBytes[i] ^= cached.bytes[i];
                g.presentMask |= static_cast<uint8_t>(1u << slot);
                break;
            }
        }
    }

    const int64_t arrivedAtNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    tryRecoverFecGroup(g, arrivedAtNanos);
    return Result::Fec;
}

AnpdIngress::Result AnpdIngress::acceptFloat(uint8_t type, uint64_t sequence, uint64_t frameIndex,
                                             std::span<const uint8_t> payload) {
    if (type == kAnpdFormat) {
        if (sequence != 0) return Result::FormatRejected;
        commit(sequence);
        formatSeen_ = true;
        return Result::Format;
    }
    if (sequence == 0) return Result::FormatRejected;
    uint32_t frames = static_cast<uint32_t>(payload.size() / format_.frameBytes);
    if (frameIndex + frames <= frameIndex) return Result::FormatRejected;
    if (!decodePcm(payload, frames, decodeSamples_)) return Result::FormatRejected;
    formatSeen_ = true;
    hasAuthenticatedAudio_ = true;
    int64_t arrivedAtNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    lastAuthenticatedAudioAtNanos_ = arrivedAtNanos;
    commit(sequence);
    authenticatedAudioFrames_ += frames;
    authenticatedAudioPayloadBytes_ += payload.size();
    updateFecGroupsWithAudio(frameIndex, payload, arrivedAtNanos);
    deliverOrdered(frameIndex, decodeSamples_, frames, arrivedAtNanos);
    return Result::Audio;
}

}  // namespace anpod
