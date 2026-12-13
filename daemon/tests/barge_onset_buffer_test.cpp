#include "assistant/barge_onset_buffer.hpp"
#include "assistant/live_turn_policy.hpp"
#include <cassert>
#include <algorithm>
#include <vector>
using namespace openstation;

int main() {
    constexpr size_t frame = BargeOnsetWindow::kFrameSamples;
    BargeOnsetWindow onset(frame * static_cast<size_t>(std::max(11, BargeInGate::kTriggerFrames)));
    BargeInGate gate;
    // The trigger frame belongs to the prefix exactly once; no arbitrary KWS history.
    for (int n = 0; n < BargeInGate::kTriggerFrames; ++n) {
        std::vector<int16_t> pcm(frame, static_cast<int16_t>(n + 1));
        if (onset.begin_frame(7, 3, n * 20, frame)) gate.reset();
        const auto result = gate.feed(400, 40, true, true, true, true, false, 400, 40);
        onset.observe(pcm.data(), pcm.size(), gate.frame_candidate, gate.frame_echo_rejected, gate.speech_frames);
        assert(result == (n + 1 == BargeInGate::kTriggerFrames ? BargeInGate::Result::TriggerBargeIn : BargeInGate::Result::Drop));
    }
    auto pcm = onset.take();
    assert(pcm.size() == frame * BargeInGate::kTriggerFrames);
    for (int n = 0; n < BargeInGate::kTriggerFrames; ++n)
        assert(std::all_of(pcm.begin() + n * frame, pcm.begin() + (n + 1) * frame, [n](int16_t v) { return v == n + 1; }));
    assert(onset.size() == 0 && onset.take().empty());

    std::vector<int16_t> voiced(frame, 7), weak(frame, 2);
    onset.reset();
    assert(onset.begin_frame(1, 1, 0, frame));
    onset.observe(weak.data(), frame, false, false, 3);
    assert(onset.size() == 0); // positive score alone cannot start arbitrary pre-roll
    onset.observe(voiced.data(), frame, true, false, 4);
    assert(!onset.begin_frame(1, 1, 20, frame));
    onset.observe(weak.data(), frame, false, false, 3);
    pcm = onset.take();
    assert(pcm.size() == 2 * frame && pcm.front() == 7 && pcm.back() == 2);

    onset.observe(voiced.data(), frame, true, false, 5);
    onset.observe(weak.data(), frame, false, true, 4);
    assert(onset.size() == 0); // explicit echo cuts the episode despite surviving score
    onset.observe(weak.data(), frame, false, false, 3);
    assert(onset.size() == 0);
    onset.observe(voiced.data(), frame, true, false, 4);
    onset.observe(weak.data(), frame, false, false, 0);
    assert(onset.size() == 0);

    // Continuity is wall-clock and epoch based, including a frame timestamp of zero.
    onset.reset();
    onset.begin_frame(1, 1, 0, frame);
    onset.observe(voiced.data(), frame, true, false, 1);
    assert(!onset.begin_frame(1, 1, 100, frame));
    assert(onset.size() == frame);
    assert(onset.begin_frame(1, 1, 201, frame));
    assert(onset.size() == 0);
    onset.observe(voiced.data(), frame, true, false, 1);
    assert(onset.begin_frame(1, 2, 220, frame) && onset.size() == 0);
    onset.observe(voiced.data(), frame, true, false, 1);
    assert(onset.begin_frame(2, 2, 240, frame) && onset.size() == 0);
    onset.observe(voiced.data(), frame, true, false, 1);
    assert(onset.begin_frame(2, 2, 239, frame) && onset.size() == 0);
    onset.observe(voiced.data(), frame, true, false, 1);
    assert(onset.begin_frame(2, 2, 260, frame - 1) && onset.size() == 0);
    onset.observe(voiced.data(), frame - 1, true, false, 4);
    assert(onset.size() == 0);

    // Bounded trimming retains chronological samples and reports shortened onset.
    BargeOnsetWindow short_window(frame * 2);
    short_window.observe(voiced.data(), frame, true, false, 1);
    short_window.observe(weak.data(), frame, false, false, 1);
    std::vector<int16_t> last(frame, 9);
    short_window.observe(last.data(), frame, true, false, 2);
    assert(short_window.trimmed());
    pcm = short_window.take();
    assert(pcm.size() == 2 * frame && pcm.front() == 2 && pcm.back() == 9);
    assert(!short_window.trimmed());
    short_window.observe(last.data(), frame, true, false, 1);
    short_window.clear_window();
    assert(short_window.size() == 0);

    // commands/off stay blocked even with Echo Guard disabled: no onset candidate.
    for (bool vqe : {false, true}) {
        gate.reset(); onset.reset();
        const auto result = gate.feed(3000, 40, true, vqe, false, false, false, 3000, 40);
        onset.observe(voiced.data(), frame, gate.frame_candidate, gate.frame_echo_rejected, gate.speech_frames);
        assert(result == BargeInGate::Result::Drop && onset.size() == 0 && !gate.frame_candidate);
    }
}
