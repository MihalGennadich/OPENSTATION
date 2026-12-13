#pragma once

#include "hw/voice_gain_policy.hpp"
#include "utils/text.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>

namespace openstation {

// Adaptive voice-activity check for closing a Gemini Live audio stream.
// Uses the tracked noise floor so quiet speech / whispers still trigger
// audioStreamEnd while steady room noise does not hold turns open forever.
inline bool should_update_live_voice_ms(float rms, float noise_rms, bool playback_active) {
    if (playback_active) return false;
    return rms >= dialogue_activity_threshold(noise_rms);
}

// Client-side end of speech. The server runs its own VAD with
// silenceDurationMs == vad_silence_ms, so this end must lead it comfortably
// across proxy RTT (~180-300 ms): an audioStreamEnd arriving after the server
// already started the reply is taken as a new turn and cuts generation short.
// model_audio_ms: when the model last produced audio; no end is sent unless the
// user spoke after that, so room noise after a reply never opens a turn.
inline bool should_send_audio_stream_end(bool audio_sent_since_end,
                                         bool listening_state,
                                         bool playback_active,
                                         int64_t activity_ms,
                                         int64_t last_audio_end_ms,
                                         int64_t model_audio_ms,
                                         int64_t now_ms,
                                         int vad_silence_ms) {
    if (!audio_sent_since_end || !listening_state || playback_active) return false;
    if (activity_ms <= last_audio_end_ms) return false;
    if (activity_ms <= model_audio_ms) return false;
    const int silence_ms = std::clamp(vad_silence_ms, 600, 2000);
    return (now_ms - activity_ms) >= std::max(600, silence_ms - 500);
}

// Hold Echo Guard across both active audio playback/tail AND Thinking (e.g.
// during synchronous tool calls) so ambient noise or background music never
// streams into Gemini mid-turn and triggers START_OF_ACTIVITY_INTERRUPTS.
inline bool is_playback_or_reply_guard_active(bool playback_or_tail_active, bool reply_active) {
    return playback_or_tail_active || reply_active;
}

// Health & automatic Sherpa KWS fallback tracker for the chroot stock spotter.
struct StockSpotterHealth {
    static constexpr int64_t kFailoverDelayMs = 5000;

    bool healthy = false;
    bool fallback_to_kws = false;
    int64_t unhealthy_since_ms = 0;

    // Returns true if fallback_to_kws state changed and KWS settings must refresh.
    bool record_write_ok() {
        healthy = true;
        unhealthy_since_ms = 0;
        if (fallback_to_kws) {
            fallback_to_kws = false;
            return true;
        }
        return false;
    }

    // Returns true if fallback_to_kws state changed and KWS settings must refresh.
    bool record_unavailable(int64_t now_ms) {
        healthy = false;
        if (unhealthy_since_ms <= 0) {
            unhealthy_since_ms = now_ms;
            return false;
        }
        if (!fallback_to_kws && (now_ms - unhealthy_since_ms) >= kFailoverDelayMs) {
            fallback_to_kws = true;
            return true;
        }
        return false;
    }

    void reset() {
        healthy = false;
        fallback_to_kws = false;
        unhealthy_since_ms = 0;
    }
};

// Predicts the level of the station's own voice at the microphone from what is being played,
// so the barge-in gate can tell a user talking over the reply from the echo of the reply
// itself. The hardware AEC leaves a residual that a level threshold cannot separate from
// speech; but that residual is a stable fraction of the played signal (speaker, volume and
// room do not change within a reply), so the lower envelope of mic/reference over the last
// seconds is the echo gain, and a microphone clearly louder than gain x reference is near-end
// speech. The reference is what the engine writes to the output, which leads the acoustic
// echo by the output buffering (tens of ms): the loudest reference frame of the last 300 ms
// is the echo source of the current microphone frame.
struct EchoTracker {
    static constexpr size_t kRefFrames = 15;        // 300 ms of 20 ms reference frames
    static constexpr size_t kRefFrameSamples = 320; // 20 ms at 16 kHz
    static constexpr float kRefActiveRms = 40.0f;   // below this the reference is silence
    static constexpr float kExcess = 1.7f;          // near-end = this multiple of the predicted echo
    static constexpr int kLearnFrames = 25;         // 500 ms of echo before the prediction is trusted
    static constexpr int kTailFrames = 10;          // after the last reference frame the echo is
                                                    // still fading: never near-end proof (200 ms)
    static constexpr float kMicActive = 2.0f;       // a frame under this multiple of the raw noise
                                                    // floor carries no echo to learn from (pauses)

    std::array<float, kRefFrames> ref_rms{};
    size_t ref_pos = 0;
    size_t ref_count = 0;
    double ref_acc_sq = 0.0;
    size_t ref_acc_n = 0;
    int frames_since_active = 1000; // mic frames since the last non-silent reference frame
    float gain = 0.0f; // mic rms per reference rms (lower envelope); 0 before the first echo
    int learned = 0;

    void reset() {
        ref_rms.fill(0.0f);
        ref_pos = ref_count = 0;
        ref_acc_sq = 0.0;
        ref_acc_n = 0;
        frames_since_active = 1000;
        gain = 0.0f;
        learned = 0;
    }

    // Reference: 16 kHz mono PCM as written to the output, any chunk size.
    void feed_reference(const int16_t* pcm, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const double v = static_cast<double>(pcm[i]);
            ref_acc_sq += v * v;
            if (++ref_acc_n == kRefFrameSamples) {
                push(std::sqrt(ref_acc_sq / static_cast<double>(kRefFrameSamples)));
                ref_acc_sq = 0.0;
                ref_acc_n = 0;
            }
        }
    }

    // One 20 ms microphone frame (level before the AGC, with the noise floor of that signal).
    // True: the level is explained by the echo alone (or the echo is not characterised yet) and
    // is no evidence of near-end speech.
    bool observe(float mic_rms, float noise_floor = 0.0f) {
        if (++frames_since_active > kTailFrames) return false; // nothing played for 200 ms
        const float peak = reference_peak();
        if (peak < kRefActiveRms) return false;
        if (mic_rms < kMicActive * std::max(noise_floor, 10.0f)) return true; // a pause: nothing to hear
        // Playback writes are batched: microphone callbacks commonly see age=2..4
        // even DURING continuous playback. A missing write is not proof of echo!
        // Keep classifying against the held reference throughout the acoustic tail;
        // only update the gain when a fresh reference is available.
        if (frames_since_active <= 1) {
            const float ratio = mic_rms / peak;
            if (gain <= 0.0f || ratio <= gain) gain = ratio;
            else gain *= 1.002f;
            if (learned < kLearnFrames) ++learned;
        }
        return learned < kLearnFrames || mic_rms < kExcess * gain * peak;
    }

    // Predicted echo level of the current frame (diagnostics; 0 while nothing is played).
    float predicted() const {
        return (frames_since_active <= kTailFrames && gain > 0.0f) ? gain * reference_peak() : 0.0f;
    }
    // Loudest reference frame of the last 300 ms (diagnostics).
    float reference_peak() const {
        float peak = 0.0f;
        for (size_t i = 0; i < ref_count; ++i) peak = std::max(peak, ref_rms[i]);
        return peak;
    }

private:
    void push(float v) {
        ref_rms[ref_pos] = v;
        ref_pos = (ref_pos + 1) % kRefFrames;
        if (ref_count < kRefFrames) ++ref_count;
        if (v >= kRefActiveRms) frames_since_active = 0;
    }
};

// Voice-interruption gate; local wake-name/stop commands are handled before it.
// playback_active is the caller's playback-or-reply guard, including Thinking.
// - Off / commands always block provider audio while that guard is active.
// - Full mode with Echo Guard requires VQE and rejects predicted speaker echo.
// - Turning Echo Guard off does not bypass the mode check or the local
//   TriggerBargeIn edge needed to cancel an OpenAI response.
struct BargeInGate {
    // ~200 ms of sustained speech above threshold: TV/voice-chat voices and
    // residual echo must not trip the gate, a real user talking over the reply does.
    static constexpr int kTriggerFrames = 10;
    enum class Result { Drop, Pass, TriggerBargeIn };

    int speech_frames = 0;
    bool latched = false;
    // Classification of the last feed; read under the same lock as the gate.
    bool frame_candidate = false;
    bool frame_echo_rejected = false;

    void reset() {
        speech_frames = 0;
        latched = false;
        frame_candidate = false;
        frame_echo_rejected = false;
    }

    Result feed(float rms,
                float noise_rms,
                bool playback_active,
                bool vqe_input,
                bool echo_guard,
                bool voice_barge_in,
                bool echo_explained = false,
                float raw_rms = -1.0f,
                float raw_noise = 0.0f) {
        frame_candidate = false;
        frame_echo_rejected = echo_guard && echo_explained;
        if (!playback_active) {
            reset();
            return Result::Pass;
        }
        if (!voice_barge_in || (!vqe_input && echo_guard)) {
            reset();
            return Result::Drop;
        }
        if (latched) {
            return Result::Pass;
        }
        // Decide in pre-AGC units: the playback gain cap must not make a real
        // short command quieter than an unrelated post-AGC fixed threshold.
        const bool have_raw = raw_rms >= 0.0f;
        const float level = have_raw ? raw_rms : rms;
        const float thresh = have_raw ? std::max(100.0f, raw_noise * 2.2f)
            : std::max(dialogue_activity_threshold(noise_rms) * 1.8f, noise_rms + 320.0f);
        if ((!echo_guard || !echo_explained) && level >= thresh) {
            frame_candidate = true;
            if (++speech_frames >= kTriggerFrames) {
                latched = true;
                return Result::TriggerBargeIn;
            }
        } else if (speech_frames > 0) {
            --speech_frames;
        }
        return Result::Drop;
    }
};

inline int wake_capture_preroll_ms(int configured_ms) {
    return std::max(1500, configured_ms);
}

inline bool is_voice_stop_keyword(const std::string& keyword) {
    const auto word = ascii_and_ru_lower(keyword);
    return word == "стоп" || word == "замолчи" || word == "хватит";
}

inline bool contains_word_ascii(const std::string& hay, const std::string& word) {
    size_t pos = 0;
    while ((pos = hay.find(word, pos)) != std::string::npos) {
        const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(hay[pos - 1]));
        const size_t end = pos + word.size();
        const bool right_ok = (end >= hay.size()) || !std::isalnum(static_cast<unsigned char>(hay[end]));
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

// Guard against the model spontaneously calling set_mic_mute(true) on background noise
// or "хватит/потише"; unmuting is always allowed, muting requires explicit mic-off phrasing.
inline bool should_allow_ai_mic_mute(bool requested_mute,
                                     const std::string& turn_user_text,
                                     const std::string& last_user_text) {
    if (!requested_mute) return true;
    auto has_explicit_mic = [](const std::string& raw) -> bool {
        if (raw.empty()) return false;
        const std::string lo = ascii_and_ru_lower(raw);
        return lo.find("микрофон") != std::string::npos ||
               lo.find("мьют") != std::string::npos ||
               lo.find("замут") != std::string::npos ||
               contains_word_ascii(lo, "mic") ||
               contains_word_ascii(lo, "mute");
    };
    return has_explicit_mic(turn_user_text) || has_explicit_mic(last_user_text);
}

// Wake-word interruption during Speaking/Thinking runs on the VQE-cleaned
// stream (with Sherpa playback-echo suppression) and must not be gated by
// !playback_active on raw energy, while staying disabled without hardware VQE.
inline bool should_allow_wake_interrupt(bool active_reply_state, bool vqe_input) {
    return active_reply_state && vqe_input;
}

} // namespace openstation
