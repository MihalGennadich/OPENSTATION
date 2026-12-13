#include "assistant/music_router.hpp"
#include "assistant/command_transcript_gate.hpp"
#include "assistant/conversation_context.hpp"
#include "assistant/gemini_live_parser.hpp"
#include <cassert>
#include <iostream>
using namespace openstation;
using namespace openstation::music;
int main(){
 using C=ShortMusicCommand;using K=live::LiveEvent::Kind;
 for(const auto& text:{"дальше","Алиса, дальше!","алиса дальше"})assert(short_music_command(text,"алиса")==C::Next);
 assert(short_music_command("Джарвис пауза","джарвис")==C::Pause);
 assert(short_music_command("Макс продолжить","макс")==C::Resume);
 for(const auto& text:{"продолжи сказку","Алиса продолжи сказку","что значит дальше","не ставь на паузу","Алиса который час","дальше расскажи","включи музыку","Алиса стоп"})assert(short_music_command(text,"алиса")==C::None);
 assert(short_music_command("Алиса пауза","макс")==C::None);
 assert(short_voice_stop("Алиса, стоп.","алиса"));
 assert(short_voice_stop("Джарвис стоп","джарвис"));
 assert(short_voice_stop("Стоп!","макс"));
 for(const auto& text:{"не стоп","скажи слово стоп","Алиса стоп музыку","Алиса"})assert(!short_voice_stop(text,"алиса"));
 std::vector<std::string> states={"idle","idle"};std::vector<int> calls(2);int stale=-1;
 std::vector<Service> services(2);
 for(int i=0;i<2;++i){auto& s=services[i];s.id=std::to_string(i);s.actions={"next","pause","play"};
  s.status=[&,i](auto){auto v=Value::make_obj();v["ok"]=Value::make_bool(states[i]!="unknown");v["state"]=Value::make_str(states[i]);
    if(stale==i){states[i]="idle";stale=-1;}return v;};
  s.execute=[&,i](const std::string& action,const Value&,auto){++calls[i];states[i]=action=="pause"?"paused":"playing";auto v=Value::make_obj();v["ok"]=Value::make_bool(true);v["confirmed"]=Value::make_bool(true);return v;};
 }
 Router r("/tmp/short-command-nonexistent.json","0",[&]{return services;});
 auto result=r.short_command("next",false,nullptr);assert(!success(result)&&str(result,"shortReply")=="Что продолжить?");
 result=r.short_command("next",true,nullptr);assert(!field(result,"handled").as_bool());
 result=r.short_command("play",false,nullptr);assert(!success(result)&&calls[0]==0&&calls[1]==0);
 states[0]="playing";result=r.short_command("next",true,nullptr);assert(success(result)&&calls[0]==1&&field(result,"silent").as_bool());
 result=r.short_command("pause",false,nullptr);assert(success(result)&&states[0]=="paused");
 result=r.short_command("pause",false,nullptr);assert(!success(result)&&calls[0]==2);
 states[1]="playing";result=r.short_command("play",false,nullptr);assert(success(result)&&states[0]=="playing"&&calls[0]==3&&calls[1]==0);
 result=r.short_command("next",false,nullptr);assert(!success(result)&&calls[0]==3&&calls[1]==0);
 states[1]="unknown";result=r.short_command("pause",false,nullptr);assert(!success(result)&&calls[0]==3);
 states[1]="idle";stale=0;result=r.short_command("pause",false,nullptr);assert(!success(result)&&calls[0]==3&&str(result,"code")=="player_state_changed");
 std::atomic<bool> abort{true};result=r.short_command("play",false,&abort);assert(!success(result)&&calls[0]==3);
 CommandTranscriptGate g;live::LiveEvent ev;ev.kind=K::ToolCalls;
 assert(g.stash(ev,100));assert(!g.ready(true,200));
 ev.kind=K::UserTextDelta;ev.text="продолжи";g.input(ev,200);assert(!g.ready(true,300)&&!g.ready(false,300));
 ev.text=" сказку";g.input(ev,600);assert(!g.ready(false,900));assert(g.ready(false,1100));assert(short_music_command(g.text,"алиса")==C::None);
 ev.text="Алиса, пауза.";ev.user_text_final=true;g.input(ev,1200);assert(g.ready(true,1200)&&g.text==ev.text);
 g.reset();assert(g.held.empty()&&!g.resolved&&g.text.empty());
 ev={};ev.kind=K::ModelAudio;g.stash(ev,100);assert(g.expired(4100)&&!g.expired(4099));
 g.reset();ev.audio.resize(8*1024*1024);assert(!g.stash(ev,100));
 auto events=parse_gemini_server_json(R"({"serverContent":{"inputTranscription":{"text":"пауза","finished":true}}})");
 assert(events.size()==1&&events[0].user_text_finished&&!events[0].user_text_final);
 events=parse_gemini_server_json(R"({"serverContent":{"inputTranscription":{"text":"","finished":true}}})");assert(events.size()==1&&events[0].user_text_finished);
 ConversationContext history;auto old=history.append("user","переключи музыку");history.begin_reply(7);history.audio(7,48000);history.append("model","старый ответ",7);
 history.clear();assert(history.snapshot().empty()&&history.bytes()==0);
 auto fresh=history.append("user","который час");assert(fresh>old);
 history.record_tool_receipt(old,"old","не должно появиться");assert(history.snapshot().size()==1&&history.snapshot()[0].text=="который час");
 std::cout<<"PASS strict player state, exact phrases, transcript ordering, history reset and stale receipts\n";
}
