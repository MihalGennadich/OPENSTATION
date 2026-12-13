#pragma once
#include "assistant/live_event.hpp"
#include "assistant/live_turn_policy.hpp"
#include <utility>

namespace openstation {

inline bool music_mutation_tool(const std::string& name, const json::Value& args) {
    if (name == "music_control") {
        const auto* action = args.get("action");
        return action && action->as_str() != "status";
    }
    for (const char* tool : {"play_default", "play_liked", "play_uri", "enqueue", "resume", "pause", "stop",
            "next", "previous", "like", "unlike", "dislike", "undislike", "clear_rating", "seek", "repeat", "shuffle", "queue_edit",
            "playlist_create", "playlist_add", "playlist_remove", "save_queue"}) {
        if (name == std::string("plugin_ma_") + tool) return true;
    }
    const auto* op = args.get("operation");
    return name == "plugin_ma_sleep_timer" && op && op->as_str() != "get";
}

// Native router results already carry verified silent. Non-routed MA extensions
// use the shell envelope; exitCode/outer ok alone never prove application success.
inline json::Value ma_reply_policy(const std::string& name, const json::Value& args, json::Value result) {
    if (name.rfind("plugin_ma_", 0) != 0 || !music_mutation_tool(name, args)) return result;
    const auto* nested = result.get("json");
    if (!nested || !nested->is_obj()) return result; // routed/validated result
    const auto& data = *nested;
    const auto truth = [](const json::Value& v, const char* k) {
        const auto* p=v.get(k); return p && p->is_bool() && p->as_bool();
    };
    const auto str = [](const json::Value& v, const char* k) {
        const auto* p=v.get(k); return p ? p->as_str() : std::string();
    };
    const std::string status = str(data,"status");
    const bool failed = !truth(result,"ok") || !truth(data,"ok") || !str(data,"error").empty() ||
        status=="failed" || status=="error" || status=="cancelled";
    // Synchronous mutation responses without a follow-up verification contract.
    const bool synchronous = name=="plugin_ma_unlike" || name=="plugin_ma_like" ||
        name=="plugin_ma_repeat" || name=="plugin_ma_shuffle" || name=="plugin_ma_enqueue" ||
        (name=="plugin_ma_queue_edit" && str(args,"operation")!="play") || name=="plugin_ma_sleep_timer";
    const bool confirmed = truth(data,"confirmed") || status=="success" ||
        (name=="plugin_ma_playlist_create" && data.get("created")) ||
        (synchronous && truth(data,"accepted") && !data.get("confirmed") &&
         str(data,"verify_with").empty() && status.empty());
    const bool acknowledge_dislike = name=="plugin_ma_dislike" && !failed && confirmed &&
        str(data,"confirmationText")=="Дизлайк поставлен";
    result["silent"] = json::Value::make_bool(!failed && confirmed && !acknowledge_dislike);
    if (acknowledge_dislike) result["confirmationText"] = json::Value::make_str("Дизлайк поставлен");
    result["stopSession"] = json::Value::make_bool(true);
    if (failed) {
        result["ok"] = json::Value::make_bool(false);
        result["error"] = json::Value::make_str(truth(data,"rating_confirmed") ?
            "Дизлайк сохранён, но переключение на следующий трек не подтверждено." :
            "Не удалось выполнить команду Music Assistant");
    } else if (!confirmed) {
        result["replyInstruction"] = json::Value::make_str("Скажи только: «Выполнение пока не подтверждено». Не повторяй команду.");
    }
    return result;
}

// Keep audio AND displayed text behind the same gate. Audio can arrive before
// the input transcript; guessing from an unfinished transcript leaks preambles.
class MusicSpeechGate {
    bool resolved_ = false, hold_ = true, tool_seen_ = false;
    std::vector<live::LiveEvent> held_;
    size_t bytes_ = 0;
public:
    static constexpr size_t kMaxBytes = 8 * 1024 * 1024;
    void reset() { resolved_=false; hold_=true; tool_seen_=false; discard(); }
    void discard() { held_.clear(); bytes_=0; }
    void allow_reply() { discard(); resolved_=true; hold_=false; tool_seen_=true; }
    void transcript(const std::string& text) {
        if (tool_seen_) return;
        const std::string s = ascii_and_ru_lower(text);
        // Questions/story requests can keep streaming once the transcript is final.
        // Unknown or imperative requests stay held until the chosen tool is known.
        bool conversational=false, command=false;
        for (const char* q : {"что ", "кто ", "почему ", "зачем ", "как ", "сколько ", "когда ",
                              "расскажи ", "объясни ", "придумай "})
            if (s.find(q)!=std::string::npos) conversational=true;
        for (const char* c : {"включи", "выключи", "переключи", "поставь", "добавь", "убери", "удали",
                              "создай", "сохрани", "перемотай", "останови", "продолжи", "лайк", "повтори"})
            if (s.find(c)!=std::string::npos) command=true;
        // Polite questions can still be commands: "Как насчёт следующего трека?".
        for (const char* m : {"музык", "трек", "песн", "плейлист", "очеред", "дальше", "следующ", "предыдущ"})
            if (s.find(m)!=std::string::npos) command=true;
        resolved_=true; hold_=!conversational || command;
    }
    bool holding() const { return !resolved_ || hold_; }
    bool stash(const live::LiveEvent& ev) {
        const auto n=ev.audio.size()+ev.text.size();
        if (bytes_+n>kMaxBytes) return false; // fail closed, never leak withheld speech
        bytes_+=n; held_.push_back(ev); return true;
    }
    std::vector<live::LiveEvent> release() {
        bytes_=0; std::vector<live::LiveEvent> out; out.swap(held_); return out;
    }
    void tools(const std::vector<live::ToolCall>& calls) {
        tool_seen_=true;
        bool musical=false;
        for (const auto& c:calls)
            if (c.name=="music_control" || c.name.rfind("plugin_ma_",0)==0) musical=true;
        if (musical) { discard(); hold_=true; resolved_=true; }
        // A preliminary non-musical lookup can still precede the music action.
        // Keep a command's preamble held through such a lookup; release at TurnDone
        // only if no music action ultimately consumes it.
        else { if (holding()) discard(); resolved_=true; }
    }
};
} // namespace openstation
