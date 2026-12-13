#pragma once

#include "utils/json_min.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace openstation::live {

// Why a Live session reported an error or ended. Lets the UI pick a
// user-facing message and lets the session worker decide on automatic retries
// (route fallback for GeoBlocked, dropping googleSearch for Quota).
enum class ErrorKind {
    None,
    GeoBlocked,
    Auth,
    Quota,
    RateLimit,
    SessionExpired,
    InvalidRequest,
    Server,
    Transport
};

// One function call requested by the model in a server frame.
struct ToolCall {
    std::string id;
    std::string name;
    json::Value args;
};

// Provider-neutral event produced by parsing a single server frame (or a
// socket close) of a realtime session. Only the fields relevant to `kind`
// are filled; everything else keeps its default.
struct LiveEvent {
    enum class Kind {
        Ready,          // setup accepted; the session is live
        UserTextDelta,  // recognised user speech chunk (text)
        ModelTurnBegin, // the model started answering this turn
        ModelTextDelta, // recognised/assistant text chunk (text)
        ModelAudio,     // raw PCM bytes (audio, audio_rate)
        TurnDone,       // the model finished the turn
        TurnDropped,    // OpenAI only: the committed turn gets no response (echo of the station's
                        // own reply or silence, text = reason); the microphone stays open
        ToolCalls,      // calls to execute (calls)
        Interrupted,    // server-side barge-in: drop pending playback
        GoingAway,      // server will close soon (text = timeLeft)
        Error,          // error frame (text, error_kind; fatal decided by host)
        Closed          // transport closed (close_code, close_reason, error_kind)
    } kind = Kind::Ready;
    std::string text;
    std::vector<uint8_t> audio;
    int audio_rate = 24000;
    std::string item_id;
    std::vector<ToolCall> calls;
    bool user_text_is_late = false;
    bool user_text_finished = false; // final append-only chunk (Gemini)
    bool user_text_final = false; // UserTextDelta carries the final transcript of the item (replaces, never appends)
    ErrorKind error_kind = ErrorKind::None;
    bool fatal = false;
    bool before_ready = false;
    uint16_t close_code = 0;
    std::string close_reason;
    int64_t expires_at_unix = 0;
};

inline const char* kind_name(LiveEvent::Kind k) {
    switch (k) {
        case LiveEvent::Kind::Ready: return "ready";
        case LiveEvent::Kind::UserTextDelta: return "user_text_delta";
        case LiveEvent::Kind::ModelTurnBegin: return "model_turn_begin";
        case LiveEvent::Kind::ModelTextDelta: return "model_text_delta";
        case LiveEvent::Kind::ModelAudio: return "model_audio";
        case LiveEvent::Kind::TurnDone: return "turn_done";
        case LiveEvent::Kind::TurnDropped: return "turn_dropped";
        case LiveEvent::Kind::ToolCalls: return "tool_calls";
        case LiveEvent::Kind::Interrupted: return "interrupted";
        case LiveEvent::Kind::GoingAway: return "going_away";
        case LiveEvent::Kind::Error: return "error";
        case LiveEvent::Kind::Closed: return "closed";
    }
    return "?";
}

inline const char* error_kind_name(ErrorKind k) {
    switch (k) {
        case ErrorKind::None: return "none";
        case ErrorKind::GeoBlocked: return "geo_blocked";
        case ErrorKind::Auth: return "auth";
        case ErrorKind::Quota: return "quota";
        case ErrorKind::RateLimit: return "rate_limit";
        case ErrorKind::SessionExpired: return "session_expired";
        case ErrorKind::InvalidRequest: return "invalid_request";
        case ErrorKind::Server: return "server";
        case ErrorKind::Transport: return "transport";
    }
    return "?";
}

} // namespace openstation::live
