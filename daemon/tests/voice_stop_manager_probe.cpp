// Actual manager + streaming recognizer; local PCM, discarded TTS, no real player mutations.
#include "assistant/assistant_manager.hpp"
#include <cassert>
#include <cmath>
#include <fstream>
#include <iterator>
#include <cstdio>
using namespace openstation;
using json::Value;
int64_t tick(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
int main(int argc,char** argv){
 if(argc!=2)return 2;
 DaemonConfig full;if(!full.load())return 3;
 auto cfg=full.assistant;cfg.enabled=true;cfg.wake_word_enabled=true;cfg.quick_commands=true;
 cfg.voice_barge_in_mode="commands";cfg.follow_up_sec=3;cfg.max_session_sec=45;cfg.kws_keywords="Алиса";
 std::atomic<int> stops{0},unexpected{0};std::atomic<int64_t> playback_end{0};
 AssistantCallbacks cb;
 cb.play_pcm=[&](const int16_t*,size_t n,int rate,int,uint32_t){playback_end.store(std::max(tick(),playback_end.load())+int64_t(n)*1000/rate);};
 cb.play_wake_chime=[&]{playback_end.store(tick()+250);};
 cb.clear_playback=[&]{playback_end.store(0);};
 cb.is_playback_or_tail_active=[&]{return tick()<playback_end.load();};
 cb.quick_command=[&](const QuickAction& a){if(a.command==QuickCommand::Stop)++stops;else ++unexpected;};
 cb.execute_tool=[&](const std::string&,const Value&,const std::atomic<bool>*){++unexpected;Value v=Value::make_obj();v["ok"]=Value::make_bool(false);return v;};
 AssistantManager manager;assert(manager.start(cfg,cb));
 auto wait=[&](auto predicate,int seconds){auto end=tick()+seconds*1000;while(tick()<end){if(predicate())return true;std::this_thread::sleep_for(std::chrono::milliseconds(25));}return false;};
 auto ready=[&]{auto s=manager.get_status_json();return s.get("quickCommandsReady")&&s.get("quickCommandsReady")->as_bool()&&s.get("wakeWord")->get("ready")->as_bool();};
 assert(wait(ready,90));
 auto feed=[&](const char* file){
  std::ifstream input(std::string(argv[1])+"/"+file+".pcm",std::ios::binary);assert(input);
  std::vector<char> bytes{std::istreambuf_iterator<char>(input),{}};std::vector<int16_t> pcm(8000,0);
  for(size_t i=0;i<bytes.size();i+=2)pcm.push_back(int16_t(uint8_t(bytes[i])|(uint8_t(bytes[i+1])<<8)));
  pcm.resize(pcm.size()+32000,0);
  for(size_t off=0;off<pcm.size();off+=512){
   size_t n=std::min<size_t>(512,pcm.size()-off);double sum=0;for(size_t i=0;i<n;++i)sum+=double(pcm[off+i])*pcm[off+i];
   float rms=std::sqrt(sum/n);manager.feed_audio_16k(pcm.data()+off,n,rms,40,true,rms,40);
   std::this_thread::sleep_for(std::chrono::milliseconds(32));
  }
 };
 Value report=Value::make_obj();report["physicalMicrophone"]=Value::make_bool(false);report["audiblePlayback"]=Value::make_bool(false);
 auto save=[&]{std::ofstream f("/data/local/tmp/stop-music-probe-20261209/result.json");f<<report.dump(2);};
 feed("alice_stop");bool alice=wait([&]{return stops==1&&!manager.is_active();},10);
 report["aliceStopMusicOnce"]=Value::make_bool(alice);save();if(!alice){manager.stop();return 4;}
 std::this_thread::sleep_for(std::chrono::seconds(1));cfg.kws_keywords="Джарвис";manager.update_config(cfg);
 assert(wait([&]{return !ready();},5));assert(wait(ready,90));
 feed("jarvis_stop");bool jarvis=wait([&]{return stops==2&&!manager.is_active();},10);
 report["jarvisStopMusicOnce"]=Value::make_bool(jarvis);save();if(!jarvis){manager.stop();return 5;}
 std::this_thread::sleep_for(std::chrono::seconds(1));cfg.kws_keywords="Алиса";manager.update_config(cfg);
 assert(wait([&]{return !ready();},5));assert(wait(ready,90));
 assert(manager.send_text_prompt("Расскажи длинную сказку про волшебный лес. Начни: Меня зовут Алиса, и вот моя история."));
 bool spoken=wait([&]{return manager.state()==AssistantState::Speaking&&tick()<playback_end.load();},35);
 report["replyBegan"]=Value::make_bool(spoken);save();if(!spoken){manager.stop();return 6;}
 feed("alice_stop");bool reply=wait([&]{return !manager.is_active();},10);
 report["nameStopEndsReply"]=Value::make_bool(reply);report["replyStopPreservesMusic"]=Value::make_bool(stops==2);
 report["unexpectedCommands"]=Value::make_int(unexpected.load());
 bool ok=reply&&stops==2&&unexpected==0;report["ok"]=Value::make_bool(ok);save();manager.stop();return ok?0:7;
}
