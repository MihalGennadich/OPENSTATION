#pragma once

#include "assistant/wake_word.hpp"
#include "assistant/offline_asr.hpp"
#include "assistant/local_commands.hpp"
#include "assistant/quick_commands.hpp"
#include "assistant/live_turn_policy.hpp"
#include "assistant/barge_onset_buffer.hpp"
#include "assistant/live_event.hpp"
#include "assistant/conversation_context.hpp"
#include "assistant/speaker_classifier.hpp"
#include "config.hpp"
#include "hw/framebuffer_hw.hpp"
#include "plugins/plugin_host_types.hpp"
#include "utils/json_min.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace openstation {

enum class AssistantState {
    Idle,
    Connecting,
    Listening,
    Thinking,
    Speaking,
    Error
};

struct AssistantCallbacks {
    // hold_id tags the chunk with the model response it belongs to (0 = untagged);
    // the engine counts written frames per tag for conversation.item.truncate.
    std::function<void(const int16_t* samples, size_t frames, int rate, int channels, uint32_t hold_id)> play_pcm;
    std::function<void()> clear_playback;
    std::function<void(const QuickAction&)> quick_command;
    std::function<json::Value(const std::string&, bool, const std::atomic<bool>*)> short_music_command;
    std::function<void()> stop_remote_capture;
    std::function<bool()> is_playback_or_tail_active;
    std::function<uint64_t(uint32_t hold_id)> played_hold_frames_48k;   // per response tag
    std::function<uint64_t()> total_hold_written_48k;                  // engine total since start
    std::function<std::string(const local_voice::Intent&)> local_command;
    std::function<bool(uint64_t, const std::string&, bool)> speak_local;
    std::function<bool()> is_alarm_ringing;
    std::function<void()> play_wake_chime;
    std::function<void()> play_error_chime;
    std::function<void(VoiceVisualState)> set_visual_state;
    std::function<void(const std::string& text, uint8_t r, uint8_t g, uint8_t b, int duration_ms)> show_screen_text;
    std::function<void(const json::Value& evt)> broadcast_event;
    // abort_req: optional session-level cancellation (nullptr = only the global stop flag).
    std::function<json::Value(const std::string& name, const json::Value& args, const std::atomic<bool>* abort_req)> execute_tool;
    std::function<std::string()> get_runtime_context;
    std::function<json::Value()> get_plugin_tools;
    std::function<std::string()> get_plugin_instructions;
    // Final (non-partial) user transcript, used for plugin voiceCommands.
    std::function<void(const std::string& text)> on_final_user_text;
};

struct DialogEntry {
    std::string role; // "user", "model", "tool"
    std::string text;
    std::string ts;
};

class AssistantManager {
public:
    AssistantManager() = default;
    ~AssistantManager();

    AssistantManager(const AssistantManager&) = delete;
    AssistantManager& operator=(const AssistantManager&) = delete;

    bool start(const AssistantConfig& cfg, AssistantCallbacks cb);
    void stop();
    void update_config(const AssistantConfig& cfg);
    void set_mic_muted(bool muted);
    void set_mic_sensitivity(int sensitivity);

    // raw_rms: the frame's level before the AGC (0 = unknown); the barge-in gate compares it with
    // the echo predicted from the playback reference (see EchoTracker). raw_noise: that signal's
    // noise floor.
    void feed_audio_16k(const int16_t* samples, size_t count, float rms, float noise_rms, bool vqe_input = false,
                        float raw_rms = 0.0f, float raw_noise = 0.0f);

    void feed_playback_16k(const int16_t* samples, size_t count);
    bool trigger_session(const std::string& reason = "manual");
    bool trigger_wake_session(const std::string& keyword = "stock");
    bool toggle_session();
    bool begin_remote_turn();
    void feed_remote_audio_16k(const int16_t* samples, size_t count);
    void end_remote_turn(bool failed = false);
    // Push-to-talk released before any remote audio arrived (a quick tap): close quietly.
    bool cancel_empty_remote_turn();
    void stop_session(const std::string& reason = "stop");
    bool send_text_prompt(const std::string& text);
    void local_speech_done(uint64_t id) { speech_done_.store(id); tx_cv_.notify_all(); }
    void clear_dialog();
    bool announce_update(const std::string& text);

    // --- Host API v3: runtime profile override (never persisted to config.json) ---
    void set_profile_override(const AssistantProfile& profile);
    void clear_profile_override();
    bool has_profile_override() const;
    json::Value get_profile_override_json() const;

    // --- Host API v3: announcement queue / one-shot preview / persona greeting ---
    // mode: "alert" | "announcement". Queued, never interrupts a live dialog.
    bool announce_text(const std::string& text, const std::string& mode);
    bool preview_voice(const std::string& voice, const std::string& text);
    bool greet_persona(const std::string& greeting);

    bool is_active() const;
    AssistantState state() const { return state_.load(); }
    float last_mic_rms() const { return last_mic_rms_.load(); }
    static const char* state_str(AssistantState st);
    static bool is_male_voice_name(const std::string& voice_name);
    static std::string personalize_system_prompt(std::string custom_sp,
                                                 const std::string& raw_name,
                                                 bool is_male_voice);

    json::Value get_status_json();

private:
    enum class TriggerSource { WakeWord, Manual, Remote, Text };
    enum class SessionStyle { Normal = 0, Alert = 1, Announcement = 2, Preview = 3, Greet = 4, Home = 5 };

    struct RecoveredWake {
        std::vector<int16_t> pcm;
        uint64_t end_sample = 0;
        uint64_t epoch = 0;
    };

    bool start_session_internal(TriggerSource src,
                                const std::string& initial_text,
                                const std::string& wake_kw,
                                uint64_t interrupted_session = 0,
                                const RecoveredWake* recovered = nullptr,
                                SessionStyle style = SessionStyle::Normal);
    void session_worker(uint64_t sid,
                        TriggerSource src,
                        std::string initial_text,
                        AssistantConfig cfg_snap,
                        bool announcement,
                        std::vector<ContextTurn> replay_context,
                        SessionStyle style = SessionStyle::Normal);
    void run_turn(uint64_t sid, TriggerSource src, std::string initial_text,
                  AssistantConfig cfg_snap, bool announcement, std::vector<ContextTurn> replay_context, SessionStyle style);
    // A hybrid reply can be interrupted without streaming the next utterance to Gemini.
    std::atomic<bool> hybrid_reply_{false};
    std::atomic<bool> reroute_speech_{false};
    bool route_turn(uint64_t sid, TriggerSource& src, std::string& text,
                    AssistantConfig& cfg, bool announcement, SessionStyle style);
    std::string capture_local(TriggerSource src);
    std::string chat_completion(const AssistantConfig&, const std::string&);
    void abort_active_session_locked();
    void invalidate_full_barge();
    void start_quick_command_worker();
    void handle_voice_stop(bool bare_stop, uint64_t expected_epoch = UINT64_MAX);
    void start_announcement_worker();
    void announcement_worker_loop();

    void set_state(AssistantState st);
    uint64_t append_history(const std::string& role, const std::string& text, bool remember = true);
    std::vector<ContextTurn> snapshot_context();
    void interrupt_context();
    void emit_event(const std::string& kind, const std::string& role = "", const std::string& text = "");
    void set_error(const std::string& msg, bool play_chime = true);

    AssistantConfig apply_session_profile(AssistantConfig c, bool announcement, SessionStyle style) const;
    std::string build_session_prompt(const AssistantConfig& c, SessionStyle style) const;
    json::Value build_setup_json(const AssistantConfig& c, bool announcement = false, bool manual_activity = false,
                                 SessionStyle style = SessionStyle::Normal) const;
    static WakeWordSettings to_ww_settings(const AssistantConfig& c, int mic_sensitivity, bool stock_active);
    bool is_stock_wake_active(const AssistantConfig& c) const;

    AssistantConfig cfg_;
    int mic_sensitivity_ = 85;
    mutable std::mutex cfg_mu_;
    AssistantCallbacks cb_;
    WakeWordEngine wake_word_;
    OfflineAsr& local_asr_ = OfflineAsr::shared();
    std::atomic<bool> local_asr_ready_{false};
    std::mutex quick_worker_mu_;
    std::thread quick_worker_;
    std::mutex quick_pcm_mu_;
    std::condition_variable quick_pcm_cv_;
    std::vector<int16_t> quick_pending_pcm_;
    uint64_t quick_pending_end_sample_ = 0;
    uint64_t quick_pending_epoch_ = 0;
    int64_t quick_pending_at_ms_ = 0;
    std::mutex voice_stop_mu_; // serialize KWS and ASR consumption of the same utterance
    bool quick_stop_pending_ = false; // dispatched by the worker, never on the KWS thread
    std::atomic<uint64_t> quick_epoch_{0}; // invalidate ASR started before a consumed stop
    std::atomic<uint64_t> recovered_wakes_{0};

    std::atomic<bool> running_{false};
    std::atomic<bool> mic_muted_{false};
    std::atomic<AssistantState> state_{AssistantState::Idle};

    // Circular pre-roll PCM buffer (16 kHz mono) for wake and interruption.
    std::mutex pre_mu_;
    std::vector<int16_t> pre_ring_;
    size_t pre_head_ = 0;
    size_t pre_count_ = 0;
    uint64_t pre_end_sample_ = 0; // monotonic cursor for exact ASR recovery, under pre_mu_

    // Outgoing audio & prompt queue for active session
    std::mutex tx_mu_;
    std::condition_variable tx_cv_;
    std::vector<int16_t> tx_pcm_;
    std::deque<std::string> tx_texts_;
    std::atomic<float> last_mic_rms_{0.0f};
    std::atomic<float> last_noise_rms_{50.0f};
    std::atomic<bool> quiet_reply_active_{false};
    std::atomic<int64_t> last_speech_ms_{0};
    std::atomic<int64_t> last_voice_ms_{0};
    mutable std::mutex speaker_mu_;
    SpeakerClassifier speaker_classifier_;
    std::atomic<bool> remote_turn_{false};
    std::atomic<bool> remote_recording_{false};
    std::atomic<bool> remote_end_pending_{false};
    std::atomic<uint64_t> remote_samples_{0};

    // Session thread management
    std::mutex session_ctrl_mu_;
    std::thread session_thread_;
    std::atomic<uint64_t> session_seq_{0};
    std::atomic<bool> session_abort_{false};
    std::atomic<bool> preserve_dialogue_on_exit_{false}; // only a name-driven transport handoff
    std::mutex native_interrupt_mu_; // serialize accepting a name with transport shutdown
    bool native_session_open_ = false;
    std::atomic<bool> name_interrupt_pending_{false};
    std::atomic<bool> initial_wake_command_{false}; // idle wake awaiting its first resolved input
    std::mutex playback_mu_; // no late response chunk may undo a local name interruption
    std::atomic<uint64_t> speech_done_{0};
    std::string last_route_;

    // Transcript & telemetry state
    std::mutex hist_mu_;
    std::deque<DialogEntry> history_;
    ConversationContext conversation_; // guarded by hist_mu_, independent of transport
    std::string live_user_text_;
    std::string live_model_text_;
    std::string last_user_text_;
    std::string last_model_text_;
    std::string last_error_;
    std::string last_trigger_reason_;
    std::atomic<uint64_t> sessions_count_{0};
    std::atomic<uint64_t> stock_wake_detections_{0};
    std::atomic<bool> stock_ready_{false};
    std::atomic<bool> stock_fallback_to_kws_{false};
    std::mutex stock_mu_;
    StockSpotterHealth stock_health_;
    std::mutex barge_mu_;
    BargeInGate barge_in_;
    BargeOnsetWindow barge_onset_{320U * static_cast<size_t>(std::max(11, BargeInGate::kTriggerFrames))};
    std::atomic<uint64_t> full_capture_epoch_{1};
    // Protected by tx_mu_. Pending audio cannot bypass protocol-side interruption.
    struct PendingFullBarge {
        uint64_t sid = 0, epoch = 0;
        uint32_t sequence = 0;
        bool active = false, published = false;
        int64_t trigger_ms = 0;
        std::vector<int16_t> pcm;
    } pending_full_;
    std::atomic<uint64_t> tx_pcm_epoch_{1};
    std::atomic<uint64_t> full_protected_epoch_{0};
    // Echo level predictor fed from the playback thread (reference) and the mic thread (observe).
    std::mutex echo_mu_;
    EchoTracker echo_tracker_;
    std::atomic<bool> use_proxy_host_{false};
    std::atomic<bool> search_quota_unsupported_{false};

    // Voice barge-in is detected on the audio callback thread; the session thread
    // polls the sequence and performs the protocol-side interrupt (OpenAI manual
    // turn mode has no server-side interruption). Full-mode PCM is held in a
    // separate pending queue until protocol cancellation has been processed.
    std::atomic<uint32_t> barge_in_seq_{0};
    std::atomic<uint32_t> cur_hold_id_{0};        // response tag handed to play_pcm
    uint32_t hold_seq_ = 0;
    // Session-level tool cancellation (OpenAI: 10 s budget so WS keepalives survive).
    std::atomic<bool> tool_abort_{false};
    std::atomic<int64_t> tool_deadline_ms_{0};
    // Speech that reached the mic after the last user turn was committed (OpenAI
    // manual turn mode: it becomes the next turn once the reply is over).
    std::atomic<int> speech_run_frames_{0};
    std::atomic<bool> uncommitted_speech_{false};
    std::atomic<bool> wake_input_phase_{false};
    // Diagnostics of the last OpenAI session (counters, usage, keepalive pings) for
    // the status JSON; plain values so the header stays free of the adapter types.
    struct OpenAiDiagSnapshot {
        uint64_t responses = 0, tool_calls = 0, barges = 0, truncates = 0;
        uint64_t gated_turns = 0, dropped_echo = 0, dropped_empty = 0;
        int64_t last_usage_total = 0, last_usage_cached = 0;
        int64_t last_truncate_played_ms = 0, last_truncate_received_ms = 0, last_truncate_end_ms = 0;
        uint32_t ping_count = 0;
        int64_t last_ping_ms = 0;
        std::string last_rate_limits;
        std::string last_error_kind;
    };
    std::mutex diag_mu_;
    OpenAiDiagSnapshot last_openai_diag_;

    // Guard to avoid self-retriggering right after a session ends
    std::atomic<int64_t> wake_suppress_until_ms_{0};
    std::atomic<int64_t> named_reply_stop_until_ms_{0};
    std::atomic<bool> last_vqe_input_{false};

    // Host API v3: runtime profile override + announcement queue.
    mutable std::mutex profile_mu_;
    AssistantProfile profile_override_;
    bool profile_override_active_ = false;
    std::atomic<bool> affective_dialog_disabled_{false};
    std::string preview_voice_name_;
    // A profile change made from inside a tool call reconnects the current session
    // (like a voice change) instead of stopping it or starting a second one.
    std::atomic<bool> profile_reload_requested_{false};
    std::string pending_persona_greeting_; // guarded by profile_mu_

    std::mutex announce_mu_;
    std::condition_variable announce_cv_;
    std::deque<std::pair<std::string, std::string>> announce_queue_; // text, mode
    std::thread announce_thread_;
    std::atomic<bool> announce_stop_{false};
    std::string last_announce_text_;
    int64_t last_announce_ms_ = 0;
};

} // namespace openstation
