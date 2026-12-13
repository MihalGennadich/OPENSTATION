#include "assistant/wake_interrupt_policy.hpp"
#include "assistant/wake_word_tokens.hpp"
#include "assistant/voice_stop_policy.hpp"
#include <cassert>
#include <string>

int main() {
    using namespace openstation;
    // A reply freezes speech activity; a decoded, echo-checked name must still interrupt.
    assert(wake_keyword_action(false, true, true, false, true) == WakeKeywordAction::Interrupt);
    // Modes and active listening retain their existing contract.
    assert(wake_keyword_action(false, true, false, false, true) == WakeKeywordAction::Ignore);
    assert(wake_keyword_action(false, false, true, false, true) == WakeKeywordAction::Ignore);
    assert(wake_keyword_action(false, true, true, false, false) == WakeKeywordAction::Ignore);
    assert(wake_keyword_action(false, true, true, true, false) == WakeKeywordAction::Start);
    assert(wake_keyword_action(true, true, true, true, false) == WakeKeywordAction::Ignore);
    assert(wake_keyword_action(true, false, true, false, true) == WakeKeywordAction::Stop);
    assert(wake_keyword_action(true, true, false, false, true) == WakeKeywordAction::Ignore);

    // A provider can be idle while its buffered answer still plays. Keep the
    // microphone flowing, interrupt on the name, and stop on the stop command.
    assert(allow_voice_reply_tail(true, true, true, false));
    assert(!allow_voice_reply_tail(true, true, false, false)); // commands off
    assert(!allow_voice_reply_tail(true, true, true, true));   // explicit stop
    assert(!allow_voice_reply_tail(true, false, true, false)); // ordinary idle
    assert(wake_keyword_action(false, true, true, true, true) == WakeKeywordAction::Interrupt);
    assert(wake_keyword_action(true, true, true, true, true) == WakeKeywordAction::Stop);
    assert(wake_keyword_action(false, true, false, true, true) == WakeKeywordAction::Ignore);
    assert(wake_keyword_action(true, true, false, true, true) == WakeKeywordAction::Ignore);
    assert(voice_stop_target(false, true, false, true, true, true) == VoiceStopTarget::Assistant);

    // Regression: the first word of "Джарвис, стоп" used to consume the shared 1500ms cooldown.
    assert(!pause_wake_for_session_start(true, true));
    assert(pause_wake_for_session_start(false, true));
    assert(pause_wake_for_session_start(true, false));
    WakeKeywordCooldown cooldown;
    assert(cooldown.accept("джарвис", 10000));
    assert(cooldown.accept("стоп", 10320));
    assert(!cooldown.accept("джарвис", 10500));
    assert(!cooldown.accept("стоп", 10550));
    assert(cooldown.accept("джарвис", 11500));

    // Own speech is rejected nearby, but its name must not block a whole long reply.
    WakePlaybackKeywords reference;
    reference.record("алиса", 20000);
    assert(reference.contains("алиса", 20110));
    assert(!reference.contains("стоп", 20110));
    assert(!reference.contains("алиса", 22000));
    reference.record("стоп", 23000);
    reference.record("стоп", 24000);
    assert(reference.contains("стоп", 25000));
    reference.clear();
    assert(!reference.contains("стоп", 25000));

    auto keywords = with_voice_stop_keywords("Джарвис", 100);
    assert(keywords.find("Джарвис\nстоп :1.5 #0.1200") == 0);
    SentencePieceTokenizer tokenizer;
    assert(tokenizer.parse_tokens_text("▁дж 1\nар 2\nвис 3\n▁сто 4\nп 5\n▁за 6\nмол 7\nчи 8\n▁хва 9\nтит 10\n"));
    const auto encoded = tokenizer.format_keywords_buf(keywords);
    assert(encoded.find("▁дж ар вис @джарвис") != std::string::npos);
    assert(encoded.find("▁сто п :1.5 #0.1200 @стоп") != std::string::npos);
    const auto combined = named_stop_continuations("▁дж ар вис :0.5 #0.2 @джарвис\n▁а ли са @алиса\n", "▁сто п :1.5 #0.12 @стоп\n");
    assert(combined == "▁дж ар вис ▁сто п :1.5 #0.12 @стоп\n▁а ли са ▁сто п :1.5 #0.12 @стоп\n");
    assert(voice_stop_target(true, true, true, true, true, true) == VoiceStopTarget::Assistant);
    assert(voice_stop_target(false, false, false, true, true, true) == VoiceStopTarget::Music);
    // Live regression: name interrupts speech and switches to listening, then
    // stop arrives 1.25s later. Clearing speech must not retarget stop to music.
    assert(voice_stop_target(true, true, true, true, true, true, false) == VoiceStopTarget::Assistant);
    assert(voice_stop_target(false, false, true, true, true, true, true) == VoiceStopTarget::Assistant);
    assert(voice_stop_target(false, false, true, true, true, true, false) == VoiceStopTarget::Music);
    assert(voice_stop_target(false, false, false, true, true, true, true) == VoiceStopTarget::Music);
    assert(voice_stop_target(false, false, true, false, true, true, true) == VoiceStopTarget::Ignore);

    BargeInGate gate;
    for (int i=0;i<100;++i) {
        // The user selected commands mode: unrelated loud speech cannot interrupt.
        assert(gate.feed(4000, 40, true, true, true, false, false, 2000, 40) == BargeInGate::Result::Drop);
    }
}
