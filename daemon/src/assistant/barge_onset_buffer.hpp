#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace openstation {

// A bounded chronological window of the current gate evidence episode.
// This type does not decide the speech threshold or the interruption mode.
class BargeOnsetWindow {
public:
    static constexpr size_t kFrameSamples = 320; // AudioEngine emits 20 ms at 16 kHz.
    static constexpr int64_t kMaxCallbackGapMs = 100; // Explicit expiry, not a speech threshold.

    explicit BargeOnsetWindow(size_t capacity_samples)
        : capacity_(std::max(kFrameSamples, capacity_samples)) {
        pcm_.reserve(capacity_);
    }

    // Call before feeding the gate. If true, reset the gate's temporal score too.
    // Lifecycle invalidation supplies a new epoch; it must not change KWS state.
    bool begin_frame(uint64_t sid, uint64_t epoch, int64_t now_ms, size_t count) {
        const bool changed = sid_ != sid || epoch_ != epoch;
        const bool gap = have_frame_ &&
            (now_ms < last_ms_ || now_ms - last_ms_ > kMaxCallbackGapMs);
        if (changed || gap || count != kFrameSamples) {
            reset(sid, epoch);
        }
        if (count == kFrameSamples) { last_ms_ = now_ms; have_frame_ = true; }
        return changed || gap || count != kFrameSamples;
    }

    // candidate: exactly the positive predicate used by BargeInGate this frame.
    // echo_rejected: echo_guard && echo_explained, not a second heuristic.
    // score: the existing speech_frames AFTER feed(), including its existing decay.
    void observe(const int16_t* samples, size_t count,
                 bool candidate, bool echo_rejected, int score) {
        if (!samples || count != kFrameSamples || echo_rejected || score <= 0) {
            clear_window();
            return;
        }
        // Do not prepend arbitrary PCM before the first positive frame.
        if (pcm_.empty() && !candidate) return;
        // Retain chronological weak phonemes/gaps while the same evidence episode lives.
        if (pcm_.size() + count > capacity_) {
            const size_t trim = pcm_.size() + count - capacity_;
            pcm_.erase(pcm_.begin(), pcm_.begin() + static_cast<ptrdiff_t>(trim));
            trimmed_ = true;
        }
        pcm_.insert(pcm_.end(), samples, samples + count);
    }

    std::vector<int16_t> take() {
        std::vector<int16_t> out;
        out.swap(pcm_);
        pcm_.reserve(capacity_);
        trimmed_ = false;
        return out; // Includes the triggering frame exactly once.
    }
    void clear_window() { pcm_.clear(); trimmed_ = false; }
    void reset(uint64_t sid = 0, uint64_t epoch = 0) {
        clear_window(); sid_ = sid; epoch_ = epoch; last_ms_ = 0; have_frame_ = false;
    }
    bool trimmed() const { return trimmed_; }
    size_t size() const { return pcm_.size(); }

private:
    size_t capacity_;
    std::vector<int16_t> pcm_;
    uint64_t sid_ = 0, epoch_ = 0;
    int64_t last_ms_ = 0;
    bool trimmed_ = false;
    bool have_frame_ = false;
};

} // namespace openstation
