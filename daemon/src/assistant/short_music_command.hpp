#pragma once
#include "assistant/wake_recovery_policy.hpp"
#include "utils/json_min.hpp"
#include <string>
#include <vector>

namespace openstation {
enum class ShortMusicCommand { None, Next, Pause, Resume };
inline ShortMusicCommand short_music_command(const std::string& raw, const std::string& names) {
    SentencePieceTokenizer tokenizer;
    auto text = tokenizer.normalize_spoken_phrase(raw);
    const auto name = recovery_wake_prefix(text, names);
    if (!name.empty()) text = text.size() == name.size() ? "" : text.substr(name.size()+1);
    if (text == "дальше") return ShortMusicCommand::Next;
    if (text == "пауза" || text == "на паузу" || text == "поставь на паузу") return ShortMusicCommand::Pause;
    if (text == "продолжить" || text == "продолжи" || text == "продолжай" ||
        text == "возобнови" || text == "сними с паузы") return ShortMusicCommand::Resume;
    return ShortMusicCommand::None;
}
inline bool short_voice_stop(const std::string& raw,const std::string& names) {
    SentencePieceTokenizer tokenizer;
    auto text=tokenizer.normalize_spoken_phrase(raw);
    const auto name=recovery_wake_prefix(text,names);
    if(!name.empty())text=text.size()==name.size()?"":text.substr(name.size()+1);
    return text=="стоп";
}
inline const char* short_music_action(ShortMusicCommand command) {
    switch(command) {
    case ShortMusicCommand::Next: return "next";
    case ShortMusicCommand::Pause: return "pause";
    case ShortMusicCommand::Resume: return "play";
    default: return "";
    }
}
struct ShortMusicDecision {
    bool handled = true;
    std::string service, error;
};
// Select by the state required by THIS command, not the generic playing-first
// transport preference. Resume must never start an idle queue or a new track.
inline ShortMusicDecision choose_short_music(ShortMusicCommand command,
                                             const json::Value& catalog, bool dialogue_context) {
    if(command==ShortMusicCommand::None) return {false,{},{}};
    const auto* rows=catalog.get("services");
    if(!rows || !rows->is_arr()) return {true,{},"Не удалось проверить проигрыватель."};
    std::vector<std::string> candidates;
    bool unknown=false, paused=false;
    for(const auto& row:rows->arr_val) {
        const auto* s=row.get("status");
        const auto* ok=s?s->get("ok"):nullptr;
        const auto* state=s?s->get("state"):nullptr;
        const auto* id=row.get("id");
        if(!ok || !ok->as_bool() || !state || !id ||
           (state->as_str()!="playing" && state->as_str()!="paused" && state->as_str()!="idle")) {unknown=true;continue;}
        paused |= state->as_str()=="paused";
        const auto required=command==ShortMusicCommand::Resume?"paused":"playing";
        if(state->as_str()==required) candidates.push_back(id->as_str());
    }
    if(unknown) return {true,{},"Не удалось определить проигрыватель. Уточни сервис."};
    if(candidates.size()>1) return {true,{},"Есть несколько проигрывателей. Уточни сервис."};
    if(candidates.size()==1) return {true,candidates.front(),{}};
    if(command==ShortMusicCommand::Next) return dialogue_context?ShortMusicDecision{false,{},{}}:ShortMusicDecision{true,{},"Что продолжить?"};
    if(command==ShortMusicCommand::Resume) return {true,{},"Нет музыки на паузе."};
    return {true,{},paused?"Музыка уже на паузе.":"Сейчас ничего не играет."};
}
} // namespace openstation
