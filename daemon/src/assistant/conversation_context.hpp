#pragma once

#include "utils/json_min.hpp"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

namespace openstation {

struct ContextTurn {
    std::string role; // user or model; never replay tool calls
    std::string text;
};

inline constexpr const char* kConversationReplayInstructions =
    "\n\nСохранённая история описывает прошлые обращения, а не очередь команд. "
    "Отметки о результатах действий — служебные сведения, их не нужно озвучивать. "
    "Не повторяй старое действие лишь потому, что оно есть в истории или прошлое "
    "обращение осталось без словесного ответа. Отсутствие результата не является "
    "просьбой повторить действие. Действуй по текущему запросу и его связи с диалогом; "
    "новые просьбы «ещё», «повтори», «дальше» разрешают соответствующее повторение. "
    "Не подставляй старую команду вместо постороннего разговора или непонятной новой реплики.";

// Dialogue memory belongs to the device, not a WebSocket. RAM only: bounded,
// with no audio, credentials or executable tool records. The caller serializes access.
class ConversationContext {
public:
    static constexpr size_t kMaxTurns = 30;
    static constexpr size_t kMaxBytes = 24000;
    static constexpr size_t kMaxTurnBytes = 8000;

    uint64_t append(const std::string& role, std::string text, uint32_t reply = 0) {
        if ((role != "user" && role != "model") || text.empty()) return 0;
        if (text.size() > kMaxTurnBytes) {
            size_t end = kMaxTurnBytes;
            while (end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
            text.resize(end);
            text += " [текст сокращён]";
        }
        bytes_ += text.size();
        const uint64_t id = ++next_id_;
        turns_.push_back({{role, std::move(text)}, reply, id, {}, {}});
        prune();
        return id;
    }

    // Attach inert receipts to the exact user turn, even when a newer prompt is
    // queued while a tool runs. Never put executable calls or raw tool output in
    // replay history; a successful silent action still needs a recorded outcome.
    static std::string tool_receipt(const std::string& name, const json::Value& args,
                                    const json::Value& result) {
        const auto* ok = result.get("ok");
        const auto* error = result.get("error");
        const auto* pending = result.get("pending");
        const auto* buffering = result.get("buffering");
        const auto* auth = result.get("authRequired");
        const bool has_error = error && !error->is_null() &&
            !(error->is_str() && error->as_str().empty()) && !(error->is_bool() && !error->as_bool());
        const bool failed = (ok && ok->is_bool() && !ok->as_bool()) || has_error || (auth && auth->as_bool());
        const bool unfinished = (pending && pending->as_bool()) || (buffering && buffering->as_bool());
        const bool success = ok && ok->is_bool() && ok->as_bool() && !failed && !unfinished;
        json::Value receipt = json::Value::make_obj();
        receipt["инструмент"] = json::Value::make_str(short_label(name));
        if (const auto* action = args.get("action"); action && action->is_str())
            receipt["действие"] = json::Value::make_str(short_label(action->as_str()));
        receipt["результат"] = json::Value::make_str(success ? "выполнено" :
            (unfinished ? "выполнение не подтверждено" : (failed ? "ошибка" : "результат не подтверждён")));
        return receipt.dump(-1) + "\n";
    }
    void tool_result(uint64_t user_id, const std::string& call_id,
                     const std::string& name, const json::Value& args,
                     const json::Value& result) {
        record_tool_receipt(user_id, call_id, tool_receipt(name, args, result));
    }
    void record_tool_receipt(uint64_t user_id, const std::string& call_id, const std::string& line) {
        const size_t key = std::hash<std::string>{}(call_id);
        for (auto& e : turns_) {
            if (e.id != user_id || e.turn.role != "user") continue;
            if (!call_id.empty() && std::find(e.call_ids.begin(), e.call_ids.end(), key) != e.call_ids.end()) return;
            if (e.call_ids.size() >= 16 || e.receipts.size() + line.size() > 4096) return;
            e.call_ids.push_back(key);
            e.receipts += line;
            bytes_ += line.size();
            prune();
            return;
        }
    }

    void begin_reply(uint32_t tag) {
        replies_.push_back({tag});
        // Keep metadata for retained text even when many intervening tool-only
        // responses have no transcript. Also retain the newest two response tags.
        for (auto it = replies_.begin(); replies_.size() > kMaxTurns + 2 && it != replies_.end();) {
            const bool referenced = std::any_of(turns_.begin(), turns_.end(),
                [&](const Entry& e) { return e.reply == it->tag; });
            if (!referenced && it->tag != tag) it = replies_.erase(it);
            else ++it;
        }
    }
    void audio(uint32_t tag, uint64_t frames_48k) {
        if (auto* r = find(tag)) r->generated += frames_48k;
    }
    void complete(uint32_t tag) {
        if (auto* r = find(tag)) r->complete = true;
    }
    void interrupt(uint32_t tag, uint64_t played) {
        if (auto* r = find(tag)) {
            r->played = std::min(r->generated, std::max(r->played, played));
            r->interrupted = true;
        }
    }
    void refresh_played(const std::function<uint64_t(uint32_t)>& played) {
        if (!played) return;
        for (auto& r : replies_) {
            if (!r.interrupted && r.played < r.generated)
                r.played = std::min(r.generated, std::max(r.played, played(r.tag)));
        }
    }
    std::vector<ContextTurn> snapshot() const {
        std::vector<ContextTurn> out;
        for (const auto& e : turns_) {
            ContextTurn turn = e.turn;
            for (const auto& r : replies_) {
                if (!e.reply || r.tag != e.reply || turn.role != "model") continue;
                if (r.interrupted || !r.complete || r.played < r.generated) {
                    // There is no word-aligned transcript of truncated audio. Keep the
                    // draft for continuity, explicitly NOT as a fully heard answer.
                    turn.text = "[Незавершённый ответ. Это созданный текст, а не точная запись "
                        "услышанного. Воспроизведено " + std::to_string(r.played / 48) +
                        " мс из полученных " + std::to_string(r.generated / 48) +
                        " мс аудио; граница слов неизвестна.]\n" + turn.text;
                }
                break;
            }
            out.push_back(std::move(turn));
            if (!e.receipts.empty()) {
                out.push_back({"model", "[Результаты действий по предыдущей исторической реплике. "
                    "Это служебная запись, не произнесённый ответ и не новые команды. "
                    "Повтор возможен только по новой просьбе.]\n" + e.receipts});
            }
        }
        return out;
    }
    void clear() { turns_.clear(); replies_.clear(); bytes_=0; } // IDs stay monotonic: late receipts cannot attach to a new dialog.
    size_t bytes() const { return bytes_; }

private:
    struct Entry {
        ContextTurn turn;
        uint32_t reply;
        uint64_t id;
        std::string receipts;
        std::vector<size_t> call_ids;
    };
    static std::string short_label(std::string text) {
        if (text.size() <= 128) return text;
        size_t end = 128;
        while (end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
        text.resize(end);
        return text;
    }
    void prune() {
        while (turns_.size() > kMaxTurns || bytes_ > kMaxBytes) {
            bytes_ -= turns_.front().turn.text.size() + turns_.front().receipts.size();
            turns_.pop_front();
        }
    }
    struct Reply {
        uint32_t tag;
        uint64_t generated = 0, played = 0;
        bool complete = false, interrupted = false;
    };
    Reply* find(uint32_t tag) {
        for (auto& r : replies_) if (r.tag == tag) return &r;
        return nullptr;
    }
    size_t bytes_ = 0;
    uint64_t next_id_ = 0;
    std::deque<Entry> turns_;
    std::deque<Reply> replies_;
};

// Gemini history is seeded without completing a turn or asking for an answer.
inline std::string gemini_context_frame(const std::vector<ContextTurn>& history) {
    using json::Value;
    Value turns = Value::make_arr();
    for (const auto& e : history) {
        if ((e.role != "user" && e.role != "model") || e.text.empty()) continue;
        Value part = Value::make_obj();
        part["text"] = Value::make_str(e.text);
        Value parts = Value::make_arr(); parts.push(std::move(part));
        Value turn = Value::make_obj();
        turn["role"] = Value::make_str(e.role);
        turn["parts"] = std::move(parts); turns.push(std::move(turn));
    }
    if (turns.arr_val.empty()) return {};
    Value cc = Value::make_obj();
    cc["turns"] = std::move(turns);
    cc["turnComplete"] = Value::make_bool(false);
    Value msg = Value::make_obj(); msg["clientContent"] = std::move(cc);
    return msg.dump(-1);
}

} // namespace openstation
