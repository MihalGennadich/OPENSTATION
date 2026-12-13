#include "assistant/music_speech_gate.hpp"
#include <cassert>
using namespace openstation;
using json::Value;
live::LiveEvent speech() { live::LiveEvent e; e.kind=live::LiveEvent::Kind::ModelAudio; e.audio={1,2}; return e; }
Value parse(const char* s) { Value v; assert(json::Parser::parse(s,v)); return v; }
int main() {
    for (const char* request : {"Алиса, дальше.", "Включи музыку", "Создай плейлист Вечер", "Алиса, назад", "Можешь поставить Rammstein?", "Как насчёт следующего трека?"}) {
        MusicSpeechGate g;
        assert(g.holding()); assert(g.stash(speech())); // audio before ASR
        g.transcript(request); assert(g.holding());
        live::LiveEvent text; text.kind=live::LiveEvent::Kind::ModelTextDelta; text.text="Сейчас переключу";
        assert(g.stash(text));
        g.tools({{"id","plugin_ma_next",Value::make_obj()}});
        assert(g.release().empty()); // neither sound nor transcript leaks
        g.allow_reply(); assert(!g.holding()); // an error response can be heard
        g.reset(); assert(g.holding());
    }
    MusicSpeechGate q;
    q.stash(speech()); q.transcript("Алиса, что играет?");
    assert(!q.holding()); assert(q.release().size()==1);
    q.reset(); q.transcript("Расскажи сказку"); assert(!q.holding());
    q.reset(); q.stash(speech()); q.tools({{"id","set_volume",Value::make_obj()}});
    assert(q.holding()); // an app lookup must not leak a musical preamble
    q.tools({{"id","plugin_ma_next",Value::make_obj()}});
    assert(q.release().empty());
    auto args=Value::make_obj();
    const auto status=parse(R"({"ok":true,"json":{"ok":true,"state":"playing"}})");
    assert(ma_reply_policy("plugin_ma_status",args,status).dump()==status.dump());
    const auto good=parse(R"({"ok":true,"json":{"ok":true,"accepted":true}})");
    assert(ma_reply_policy("plugin_ma_unlike",args,good).get("silent")->as_bool());
    const auto rated=parse(R"({"ok":true,"json":{"ok":true,"confirmed":true,"confirmationText":"Дизлайк поставлен"}})");
    auto ack=ma_reply_policy("plugin_ma_dislike",args,rated);
    assert(music_mutation_tool("plugin_ma_dislike",args));
    assert(!ack.get("silent")->as_bool()&&ack.get("confirmationText")->as_str()=="Дизлайк поставлен");
    auto partial=ma_reply_policy("plugin_ma_dislike",args,parse(R"({"ok":true,"json":{"ok":false,"confirmed":false,"rating_confirmed":true}})"));
    assert(!partial.get("ok")->as_bool()&&!partial.get("silent")->as_bool()&&!partial.get("confirmationText"));
    assert(partial.get("error")->as_str().find("Дизлайк сохранён")!=std::string::npos);
    for (const char* name : {"plugin_ma_undislike","plugin_ma_clear_rating"}) {
        assert(music_mutation_tool(name,args));
        assert(ma_reply_policy(name,args,rated).get("silent")->as_bool());
    }
    for (const char* raw : {R"({"ok":true,"json":{"ok":false,"error":"http_500"}})",
            R"({"ok":false,"json":{"ok":true,"confirmed":true}})",
            R"({"ok":true,"json":{"ok":true,"accepted":true,"confirmed":false}})",
            R"({"ok":true,"json":{"ok":true,"accepted":true,"status":"running"}})",
            R"({"ok":true,"json":{"ok":true,"status":"failed"}})"}) {
        assert(!ma_reply_policy("plugin_ma_playlist_add",args,parse(raw)).get("silent")->as_bool());
    }
    assert(ma_reply_policy("plugin_ma_playlist_add",args,
        parse(R"({"ok":true,"json":{"ok":true,"status":"success"}})")).get("silent")->as_bool());
    auto play_args=parse(R"({"operation":"play"})");
    assert(!ma_reply_policy("plugin_ma_queue_edit",play_args,good).get("silent")->as_bool());
    MusicSpeechGate bounded;
    auto huge=speech(); huge.audio.resize(MusicSpeechGate::kMaxBytes+1);
    assert(!bounded.stash(huge)); assert(bounded.release().empty());
}
