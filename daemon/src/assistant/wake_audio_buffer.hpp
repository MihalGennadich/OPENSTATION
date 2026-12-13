#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace openstation {

// Caller holds the queue mutex. A discontinuity must reset BOTH VAD and KWS:
// otherwise the decoder can join syllables from opposite sides of a dropped gap.
inline size_t append_bounded_wake_audio(std::vector<float>& queue,
                                       const int16_t* samples, size_t count,
                                       size_t limit = 24000) {
    if (!samples || count == 0) return 0;
    const size_t kept_input = std::min(count, limit);
    const size_t kept_old = std::min(queue.size(), limit - kept_input);
    const size_t dropped = queue.size() - kept_old + count - kept_input;
    if (kept_old < queue.size()) queue.erase(queue.begin(), queue.end() - kept_old);
    samples += count - kept_input;
    queue.reserve(kept_old + kept_input);
    for (size_t i = 0; i < kept_input; ++i) queue.push_back(samples[i] / 32768.0f);
    return dropped;
}

// Recover the original audio, including speech spoken while local ASR ran.
// Refuse a stale/gapped result rather than silently dropping part of the request.
inline bool append_wake_recovery_tail(std::vector<int16_t>& recovered,
                                      uint64_t segment_end, uint64_t capture_end,
                                      const std::vector<int16_t>& ring,
                                      size_t head, size_t count) {
    if (segment_end > capture_end || count > ring.size()) return false;
    const uint64_t tail = capture_end - segment_end;
    if (tail > count || (tail && ring.empty())) return false;
    if (!tail) return true;
    const size_t start = (head + ring.size() - static_cast<size_t>(tail)) % ring.size();
    for (size_t i = 0; i < tail; ++i) recovered.push_back(ring[(start + i) % ring.size()]);
    return true;
}

} // namespace openstation
