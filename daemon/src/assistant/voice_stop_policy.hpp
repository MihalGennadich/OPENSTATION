#pragma once

namespace openstation {

enum class VoiceStopTarget { Ignore, Assistant, Music };

// Preparing an answer and its audible tail belong to the same reply.
// An open follow-up listening window alone must not swallow a music stop.
inline VoiceStopTarget voice_stop_target(bool reply_pending, bool voice_playback,
                                         bool session_active, bool interrupt_enabled,
                                         bool music_enabled, bool bare_stop,
                                         bool name_interrupted_reply = false,
                                         bool initial_wake_command = false) {
    // The name has already cleared speech: its following stop still targets
    // that reply, not the music underneath the new listening window.
    // Connecting/Thinking also cover the first utterance after an idle wake.
    // "name, stop" is still a music command until that utterance is resolved.
    // Playback at this point can be the wake chime; real response output clears
    // initial_wake_command before becoming audible.
    if (((reply_pending || voice_playback) && !initial_wake_command) ||
        (session_active && name_interrupted_reply))
        return interrupt_enabled ? VoiceStopTarget::Assistant : VoiceStopTarget::Ignore;
    if (bare_stop && music_enabled) return VoiceStopTarget::Music;
    if (session_active && interrupt_enabled) return VoiceStopTarget::Assistant;
    return VoiceStopTarget::Ignore;
}

} // namespace openstation
