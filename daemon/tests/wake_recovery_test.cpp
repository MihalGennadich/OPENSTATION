#include "assistant/wake_recovery_policy.hpp"
#include "assistant/wake_audio_buffer.hpp"
#include <cassert>
#include <vector>

int main() {
    using namespace openstation;
    // The recorded regression: correctly transcribed speech was discarded as
    // an unknown quick command. Recovery must not be tied to the name Alice.
    assert(recovery_wake_prefix("алиса сколько времени", "Алиса") == "алиса");
    assert(recovery_wake_prefix("Марвин, расскажи про космос!", "Марвин") == "марвин");
    assert(recovery_wake_prefix("Джарвис включи свет", "Jarvis") == "джарвис");
    assert(recovery_wake_prefix("Эй Марвин, привет", "эй марвин") == "эй марвин");
    assert(recovery_wake_prefix("Алиса", "Алиса") == "алиса");
    assert(recovery_wake_prefix("марвин сколько времени", "Алиса #0.18; Марвин :1.5 @custom") == "марвин");
    assert(recovery_wake_prefix("алиса сколько времени", "▁а ли са #0.22 @different_label") == "алиса");
    assert(recovery_wake_prefix("эй марвин привет", "▁эй ▁мар вин @label") == "эй марвин");
    assert(recovery_wake_prefix("Алиса привет", "Марвин").empty()); // renamed
    assert(recovery_wake_prefix("мне послышалось лысый", "Алиса").empty());
    assert(recovery_wake_prefix("в фильме алиса сказала привет", "Алиса").empty());
    assert(recovery_wake_prefix("алисандр пришёл", "Алиса").empty());
    assert(recovery_wake_prefix("не марвин", "Марвин").empty());
    assert(recovery_wake_prefix("стоп", "Марвин").empty());
    assert(recovery_wake_prefix("привет", "").empty());

    // Oversized input AND a nonempty backlog must retain the newest samples,
    // with an explicit discontinuity count for resetting recognition state.
    std::vector<float> queue;
    const std::vector<int16_t> first{1,2,3,4}, next{5,6,7}, big{8,9,10,11,12,13,14};
    assert(append_bounded_wake_audio(queue, first.data(), first.size(), 5) == 0);
    assert(append_bounded_wake_audio(queue, next.data(), next.size(), 5) == 2);
    assert(queue.size() == 5 && queue[0] * 32768 == 3 && queue[4] * 32768 == 7);
    assert(append_bounded_wake_audio(queue, big.data(), big.size(), 5) == 7);
    assert(queue.size() == 5 && queue[0] * 32768 == 10 && queue[4] * 32768 == 14);
    assert(append_bounded_wake_audio(queue, nullptr, 100, 5) == 0 && queue.size() == 5);

    // Ring contains samples 5..10, wrapped at index 4. ASR ended at sample 7:
    // add 8..10 exactly once, preserving everything said while ASR ran.
    const std::vector<int16_t> ring{7,8,9,10,5,6};
    std::vector<int16_t> audio{1,2,3,4,5,6,7};
    assert(append_wake_recovery_tail(audio, 7, 10, ring, 4, 6));
    assert((audio == std::vector<int16_t>{1,2,3,4,5,6,7,8,9,10}));
    const auto saved = audio;
    assert(!append_wake_recovery_tail(audio, 3, 10, ring, 4, 6)); // missing interval
    assert(!append_wake_recovery_tail(audio, 11, 10, ring, 4, 6)); // stale generation
    assert(audio == saved); // refusal must not partially mutate the audio
    assert(append_wake_recovery_tail(audio, 10, 10, {}, 0, 0));
}
