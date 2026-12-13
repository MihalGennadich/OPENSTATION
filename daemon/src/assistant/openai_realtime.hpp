#pragma once

// OpenAI Realtime (GA, wss://api.openai.com/v1/realtime) wire protocol adapter.
// The AssistantManager session loop stays the owner of the dialogue policy
// (turn end, hold, barge-in, playback, tools); this module only translates
// host commands into Realtime client events and server events into the
// provider-neutral openstation::live::LiveEvent stream, and keeps the
// per-connection protocol state (response ids, deferred response.create,
// pending tool calls, received-ms ledger for conversation.item.truncate).
//
// Every outgoing frame is RETURNED to the host (never sent from inside), so
// the host sends them in order through TlsWsClient and stops at the first
// failed send; the adapter is unit-testable without a socket.

#include "assistant/live_event.hpp"
#include "assistant/conversation_context.hpp"
#include "assistant/resampler_16_24.hpp"
#include "assistant/tls_ws_client.hpp"
#include "config.hpp"
#include "utils/json_min.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace openstation {
namespace openai_rt {

constexpr const char* kHost = "api.openai.com";
constexpr int kPort = 443;
constexpr const char* kWsPathPrefix = "/v1/realtime?model=";
constexpr const char* kDefaultModel = "gpt-realtime-2.1-mini";
constexpr const char* kDefaultVoice = "marin";
// Wait for the user transcript before handing tool calls to the host: the
// host's guards (mic mute, power tools) read the recognised user text.
constexpr int kToolCallsTranscriptWaitMs = 400;
// No response.done{cancelled} after a client cancel for this long: resync.
constexpr int kCancelWatchdogMs = 2000;
// A response that never completes: cancel it and let the host recover.
constexpr int kResponseWatchdogMs = 30000;
constexpr int kMaxToolCallsPerSession = 24;
constexpr size_t kMaxToolOutputBytes = 16 * 1024;
// Barge-in turn: response.create waits for the server transcript of the committed item. When it
// does not arrive in time (slow, disabled) the response is created anyway.
constexpr int kTranscriptGateMs = 5000;

bool model_allowed(const std::string& model);
// Strips a pasted "Bearer " prefix and every byte outside 0x21..0x7E (the key
// travels in an HTTP header), caps at 256 chars.
std::string sanitize_api_key(const std::string& raw);
// Replaces OpenAI key fragments (sk-...) in any text before it is logged or broadcast.
std::string scrub_secrets(const std::string& text);
bool valid_header_name(const std::string& name);
bool valid_header_value(const std::string& value);
// Converts Gemini functionDeclarations ({name,description,behavior,parameters{type:"OBJECT",
// properties with UPPERCASE types}}) into Realtime tools ({type:"function",name,description,
// parameters with lower-case JSON Schema types}); plugin declarations pass through unchanged.
json::Value convert_tool_decls(const json::Value& gemini_decls);
std::string ws_path(const AssistantConfig& c);
std::vector<std::pair<std::string, std::string>> handshake_headers(const AssistantConfig& c);
// ASCII-only keyword list without '<', '>' CR, LF (Realtime rejects the whole session update otherwise).
std::vector<std::string> clean_keywords(const std::vector<std::string>& raw);

struct ErrorInfo {
    live::ErrorKind kind = live::ErrorKind::None;
    bool fatal = false;
    std::string text;        // user-facing (Russian), already scrubbed
    std::string detail;      // for the log
};

// Non-101 upgrade: classify by the error.code in the JSON body first, then by status.
ErrorInfo classify_upgrade_failure(const WsUpgradeInfo& info, const std::string& err);
// In-band {"type":"error","error":{...}}. before_ready=true makes every error fatal.
ErrorInfo classify_inband_error(const json::Value& err, bool before_ready);
// WebSocket close: code + reason (session_expired / keepalive are prod-experience strings).
ErrorInfo classify_close(uint16_t code, const std::string& reason, bool before_ready);
std::string user_text_for(const ErrorInfo& info);

struct SessionParams {
    std::string instructions;
    std::string voice = kDefaultVoice;
    bool announcement = false;          // tools:[] + tool_choice:"none"
    bool transcription = true;          // audio.input.transcription
    std::string turn_mode = "manual";   // "manual" (turn_detection:null) | "server_vad" (hybrid, no auto response)
    int vad_silence_ms = 900;
    json::Value tools;                  // already converted Realtime tools
    std::vector<std::string> keywords;  // transcription keywords (cleaned inside)
    std::string event_id_prefix = "evt";
};

struct ItemLedger {
    std::string item_id;
    int64_t received_ms = 0;    // sum of delta bytes / 48
    int64_t queued_48k = 0;     // sum of 2 x 24 kHz frames the host will hand to play_pcm
};

struct Diag {
    uint64_t responses = 0, tool_calls = 0, barges = 0, truncates = 0;
    uint64_t gated_turns = 0, dropped_echo = 0, dropped_empty = 0;   // transcript gate (barge-in turns)
    int64_t last_usage_total = 0, last_usage_cached = 0;
    std::string last_rate_limits;
    std::string last_error_kind;
    int64_t last_truncate_played_ms = 0, last_truncate_received_ms = 0, last_truncate_end_ms = 0;
};

// One object per WebSocket connection (recreate after every reconnect).
class Session {
public:
    explicit Session(const SessionParams& params);

    // Parses one server text frame. Appends outgoing frames to tx (session.update
    // after session.created) and returns the LiveEvents for the host in wire order.
    std::vector<live::LiveEvent> on_server_frame(const std::string& raw, int64_t now_ms,
                                                 std::vector<std::string>& tx);
    // Timer-driven work: ToolCalls after the transcript wait, the cancel watchdog
    // (2 s) and the response watchdog (30 s). Call once per loop iteration.
    std::vector<live::LiveEvent> take_due(int64_t now_ms, std::vector<std::string>& tx);

    // 16 kHz mono PCM in -> exactly one input_audio_buffer.append frame appended
    // to tx (nothing when the chunk yields no samples). Marks the buffer non-empty.
    void on_audio_16k(const int16_t* pcm, size_t n, std::vector<std::string>& tx);
    // Client end of the user turn: input_audio_buffer.commit, then response.create
    // (or defer_create while a response is active). Appends nothing when the buffer is empty
    // or holds under 100 ms (the server refuses such a commit).
    // gate_on_transcript (a turn that followed a voice barge-in): the commit goes out, but the
    // response is only created once the server transcript proves the item is the user — an
    // empty transcript or the model's own last words is the station hearing itself; that item
    // is deleted and the host gets TurnDropped instead of a response. Needs params.transcription.
    void end_turn(std::vector<std::string>& tx, bool gate_on_transcript = false);
    // Text user turn: conversation.item.create(message) + response.create. Clears defer_create_.
    void send_text(const std::string& text, std::vector<std::string>& tx);
    // Seed a new connection once, without response.create or replaying tools.
    void restore_context(const std::vector<ContextTurn>& history, std::vector<std::string>& tx);
    // function_call_output per call (output is a JSON string, capped) + exactly one
    // response.create when continue_turn. Marks the pending calls as handled.
    void send_tool_results(const std::vector<std::pair<std::string, json::Value>>& results,
                           bool continue_turn, std::vector<std::string>& tx);
    // Local barge-in. response.cancel when a response is active (cancel_pending_),
    // then conversation.item.truncate/delete per the ledger: written_total_48k is the
    // AudioEngine's total of hold frames the device had accepted when playback was
    // cleared; cur_start/prev_start are the engine totals at the first chunk of the
    // current / previous response. has_prev tells whether the previous response's
    // ledger is pending (prev_start may legitimately be 0 right after daemon start);
    // without it a non-zero prev_start counts as "pending" too.
    // Deltas of the cancelled response are dropped until done{cancelled} / response.created.
    void on_local_barge_in(uint64_t written_total_48k, uint64_t cur_start_48k, uint64_t prev_start_48k,
                           std::vector<std::string>& tx, bool has_prev = false);
    // Hygiene: input_audio_buffer.clear (noise appended while the model was speaking).
    void clear_input_buffer(std::vector<std::string>& tx);
    // Watchdog path: cancel without touching the ledger.
    void cancel_response(std::vector<std::string>& tx);

    bool ready() const { return ready_; }
    bool response_active() const { return response_active_; }
    bool cancel_pending() const { return cancel_pending_; }
    bool tools_pending() const { return !pending_calls_.empty() || tools_running_; }
    bool appended() const { return appended_; }
    int64_t appended_ms() const { return appended_ms_; }
    bool transcript_gate_pending() const { return transcript_gate_; }
    void mark_tools_running(bool on) { tools_running_ = on; }
    int64_t expires_at() const { return expires_at_; }
    const std::string& last_error_detail() const { return last_error_detail_; }
    const Diag& diag() const { return diag_; }
    void reset_resampler() { resampler_.reset(); }

private:
    struct PendingCall {
        std::string call_id, name;
        json::Value args;
        bool valid_args = true;
    };

    std::string next_event_id();
    void append(json::Value msg, std::vector<std::string>& tx);
    void send_create(std::vector<std::string>& tx);
    // response.create now, or deferred to response.done / tool outputs while the conversation
    // is busy (the server rejects a second concurrent response).
    void request_response(std::vector<std::string>& tx);
    // Transcript gate decision for the committed item: answer it, or delete it and hand the
    // turn back to the host (TurnDropped).
    std::vector<live::LiveEvent> resolve_transcript_gate(const std::string& transcript, int64_t now_ms,
                                                         std::vector<std::string>& tx);
    json::Value build_session_update() const;
    std::vector<live::LiveEvent> emit_tool_calls(int64_t now_ms, std::vector<std::string>& tx);
    std::vector<live::LiveEvent> finish_response(const json::Value& response, int64_t now_ms,
                                                 std::vector<std::string>& tx);
    std::vector<std::string> truncate_ledger(uint64_t written_r, const std::vector<ItemLedger>& ledger);
    void roll_ledger();

    SessionParams params_;
    Resampler16kTo24k resampler_;

    bool ready_ = false;
    bool context_restored_ = false;
    bool response_active_ = false;
    bool cancel_pending_ = false;
    bool defer_create_ = false;
    bool drop_until_done_ = false;
    bool appended_ = false;
    int64_t appended_ms_ = 0;   // audio appended since the last commit/clear
    bool tools_running_ = false;
    bool awaiting_created_ = false;   // response.create sent, response.created not seen yet
    std::string response_id_;
    std::string cancelled_id_;
    std::string committed_user_item_id_;
    std::string last_cancel_evt_;
    std::string last_create_evt_;
    uint64_t create_seq_ = 0;
    uint64_t cancel_seq_ = 0;
    uint64_t evt_seq_ = 0;

    std::vector<PendingCall> pending_calls_;
    std::vector<ItemLedger> ledger_;        // current response
    std::vector<ItemLedger> prev_ledger_;   // previous response, until fully played or truncated
    std::string current_item_id_;
    int64_t done_with_calls_ms_ = 0;
    bool transcript_done_ = false;
    // Transcript gate of a barge-in turn: commit sent, response.create withheld.
    bool transcript_gate_ = false;
    std::string dropped_user_item_id_; // ignore late transcription of a deleted turn
    std::string gated_item_id_;
    std::string gated_text_;       // streamed deltas of the gated item, withheld until accepted
    int64_t gate_commit_ms_ = 0;
    // Transcripts of the current and the previous response: an echo of the reply transcribes
    // to these words.
    std::string output_text_;
    std::string prev_output_text_;
    int64_t cancel_ms_ = 0;
    int64_t created_ms_ = 0;
    int64_t expires_at_ = 0;
    int recoverable_errors_ = 0;
    std::string last_error_detail_;
    Diag diag_;
};

} // namespace openai_rt
} // namespace openstation
