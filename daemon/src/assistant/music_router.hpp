#pragma once
#include "utils/json_min.hpp"
#include "assistant/short_music_command.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
namespace openstation {
namespace music {
using json::Value;
inline const Value& field(const Value& v,const char* k){static const Value empty;auto p=v.get(k);return p?*p:empty;}
inline std::string str(const Value& v,const char* k){return field(v,k).as_str();}
inline Value error(const std::string& code,const std::string& message){Value v=Value::make_obj();v["ok"]=Value::make_bool(false);v["error"]=Value::make_str(message);v["code"]=Value::make_str(code);v["silent"]=Value::make_bool(false);v["stopSession"]=Value::make_bool(true);return v;}
inline bool success(const Value& v){return field(v,"ok").is_bool()&&field(v,"ok").as_bool()&&str(v,"error").empty();}
inline Value unwrap_plugin_result(Value raw){
 const auto* inner=raw.get("json");if(!inner||!inner->is_obj())return raw;
 if(success(raw))return *inner;
 // Preserve a structured application failure (including a saved rating) while
 // never promoting a failed/timed-out shell envelope to successful execution.
 const auto* ok=inner->get("ok");
 if(!field(raw,"timedOut").as_bool()&&ok&&ok->is_bool()&&!ok->as_bool())return *inner;
 return raw;
}
inline bool transport(const std::string& a){return a=="next"||a=="prev"||a=="pause"||a=="stop"||a=="play"||a=="play_pause"||a=="seek"||a=="like"||a=="dislike"||a=="shuffle"||a=="shuffle_on"||a=="shuffle_off";}
struct Service {
 std::string id,name,revision;std::vector<std::string> aliases;std::set<std::string> actions;
 std::function<Value(const std::atomic<bool>*)> status;
 std::function<Value(const std::string&,const Value&,const std::atomic<bool>*)> execute;
};
// Pure selection policy: unknown statuses cannot silently select a different service.
inline std::string choose(const std::vector<Service>& services,const std::map<std::string,Value>& states,
 const std::string& selected,const std::string& explicit_service,const std::string& action,std::string& failure){
 if(!explicit_service.empty()){
  for(const auto& s:services)if(s.id==explicit_service)return s.id;
  std::vector<std::string> matches;
  for(const auto& s:services)if(s.id==explicit_service||s.name==explicit_service||std::find(s.aliases.begin(),s.aliases.end(),explicit_service)!=s.aliases.end())matches.push_back(s.id);
  if(matches.size()==1)return matches.front();failure=matches.empty()?"service_unavailable":"ambiguous_service";return "";
 }
 if(!transport(action)){
  for(const auto& s:services)if(s.id==selected)return selected;
  failure="selected_service_unavailable";return "";
 }
 std::vector<std::string> playing,paused;bool unknown=false;
 for(const auto& s:services){auto it=states.find(s.id);if(it==states.end()||!success(it->second)){unknown=true;continue;}
  const auto state=str(it->second,"state");if(state=="playing")playing.push_back(s.id);else if(state=="paused")paused.push_back(s.id);
 }
 if(unknown){failure="player_state_unknown";return "";}
 auto& active=playing.empty()?paused:playing;
 if(active.size()==1)return active.front();
 failure=active.empty()?"no_active_player":"ambiguous_player";return "";
}
class Router {
 using Clock=std::chrono::steady_clock;
 struct Cache{Value value;Clock::time_point at;std::string revision;};
 std::function<std::vector<Service>()> registry_;std::string path_,selected_="yandex";
 std::mutex mu_,command_mu_;std::map<std::string,Cache> cache_;
 Value state(const Service& s,const std::atomic<bool>* abort,bool force=false){
  {std::lock_guard<std::mutex> lk(mu_);auto it=cache_.find(s.id);if(!force&&it!=cache_.end()&&it->second.revision==s.revision&&Clock::now()-it->second.at<std::chrono::seconds(2))return it->second.value;}
  Value v;try{v=s.status(abort);}catch(...){v=error("status_failed","Не удалось проверить музыкальный сервис");}
  if(success(v)&&str(v,"state")!="playing"&&str(v,"state")!="paused"&&str(v,"state")!="idle")v=error("invalid_status","Некорректное состояние музыкального сервиса");
  {std::lock_guard<std::mutex> lk(mu_);cache_[s.id]={v,Clock::now(),s.revision};}return v;
 }
public:
 Router(std::string path,std::string legacy,std::function<std::vector<Service>()> registry):registry_(std::move(registry)),path_(std::move(path)),selected_(std::move(legacy)){
  std::ifstream in(path_);std::string raw((std::istreambuf_iterator<char>(in)),{});Value v;if(json::Parser::parse(raw,v)&&!str(v,"provider").empty())selected_=str(v,"provider");
 }
 std::string selected(){std::lock_guard<std::mutex> lk(mu_);return selected_;}
 Value select(const std::string& id){
  auto services=registry_();if(std::none_of(services.begin(),services.end(),[&](const Service& s){return s.id==id;}))return error("unknown_service","Музыкальный сервис недоступен");
  std::lock_guard<std::mutex> lk(mu_);Value v=Value::make_obj();v["provider"]=Value::make_str(id);
  const auto tmp=path_+".tmp";{std::ofstream out(tmp,std::ios::trunc);out<<v.dump();out.close();if(!out)return error("save_failed","Не удалось сохранить выбор сервиса");}
  if(std::rename(tmp.c_str(),path_.c_str()))return error("save_failed","Не удалось сохранить выбор сервиса");selected_=id;v["ok"]=Value::make_bool(true);return v;
 }
 Value catalog(bool with_status=false,const std::atomic<bool>* abort=nullptr,bool force=false){
  auto services=registry_();Value out=Value::make_obj();out["provider"]=Value::make_str(selected());out["services"]=Value::make_arr();out["ok"]=Value::make_bool(true);
  std::vector<std::future<Value>> jobs;
  if(with_status)for(const auto& s:services)jobs.push_back(std::async(std::launch::async,[&,s]{return state(s,abort,force);}));
  size_t index=0;
  for(const auto& s:services){Value row=Value::make_obj();row["id"]=Value::make_str(s.id);row["name"]=Value::make_str(s.name);row["actions"]=Value::make_arr();for(const auto& a:s.actions)row["actions"].push(Value::make_str(a));
   if(with_status)row["status"]=jobs[index++].get();out["services"].push(row);}
  return out;
 }
 std::string instructions(){auto c=catalog();std::string out="Музыкальный сервис по умолчанию: "+str(c,"provider")+". Доступные сервисы (используй точный ID в service): ";
  for(const auto& s:field(c,"services").arr_val)out+=str(s,"id")+" = "+str(s,"name")+"; ";
  return out+"Общие музыкальные команды выполняй через music_control. Короткие команды «дальше», «пауза», «продолжить» обрабатываются отдельно по текущему состоянию проигрывателя. Если к тебе поступило «дальше» без играющего проигрывателя, продолжи тему только текущего открытого диалога; если темы нет, уточни «Что продолжить?». Явная просьба «продолжи сказку/рассказ» сохраняет смысл рассказа даже во время музыки. Наличие музыки не меняет смысл других запросов: на «который час» ответь временем, не вызывай музыкальные инструменты. Эти правила не меняют приоритет остановки ответа по «стоп». Явно названный сервис передавай в service. Иначе service не передавай: запуск пойдёт выбранному сервису, транспорт — текущему проигрывателю. Никогда не пробуй другой сервис после ошибки. Специальные инструменты плагинов сохраняются для функций вне music_control. Не произноси вступления перед музыкальной командой. Успех silent означает конец хода без речи; ошибку объясни кратко, при ambiguous_player уточни сервис.";
 }
 Value short_command(const std::string& action, bool dialogue_context, const std::atomic<bool>* abort) {
  const auto command=action=="next"?ShortMusicCommand::Next:action=="pause"?ShortMusicCommand::Pause:action=="play"?ShortMusicCommand::Resume:ShortMusicCommand::None;
  if(abort&&abort->load())return error("cancelled","Команда отменена");
  const auto decision=choose_short_music(command,catalog(true,abort,true),dialogue_context);
  Value result=Value::make_obj();
  result["handled"]=Value::make_bool(decision.handled);
  if(!decision.handled)return result;
  if(!decision.error.empty())result=error("short_command_unavailable",decision.error);
  else {Value args=Value::make_obj();args["action"]=Value::make_str(action);args["service"]=Value::make_str(decision.service);
   result=execute(args,abort,command==ShortMusicCommand::Resume?"paused":"playing");}
  result["handled"]=Value::make_bool(true);
  if(!success(result))result["shortReply"]=Value::make_str(!decision.error.empty()?decision.error:"Не удалось выполнить команду.");
  return result;
 }
 Value execute(Value args,const std::atomic<bool>* abort,const std::string& required_state=""){
  std::unique_lock<std::mutex> command(command_mu_,std::try_to_lock);if(!command.owns_lock())return error("music_busy","Другая музыкальная команда ещё выполняется");
  const auto started=Clock::now();
  auto services=registry_();std::string action=str(args,"action"),explicit_id=str(args,"service"),failure;
  if(action=="status"){Value out=catalog(true);out["stopSession"]=Value::make_bool(true);return out;}
  std::map<std::string,Value> states;
  if(explicit_id.empty()&&transport(action)){
   std::vector<std::future<Value>> jobs;for(const auto& s:services)jobs.push_back(std::async(std::launch::async,[&,s]{return state(s,abort,true);}));
   for(size_t i=0;i<services.size();++i)states[services[i].id]=jobs[i].get();
  }
  const auto target=choose(services,states,selected(),explicit_id,action,failure);
  if(target.empty()){auto v=error(failure,failure=="ambiguous_player"?"Играет несколько сервисов. Уточните, которым управлять":failure=="no_active_player"?"Нет активного проигрывателя":failure=="player_state_unknown"?"Не удалось определить текущий проигрыватель. Назовите сервис":"Выбранный музыкальный сервис недоступен");
   if(failure=="player_state_unknown"){v["unavailableServices"]=Value::make_arr();for(const auto& entry:states)if(!success(entry.second)){Value e=Value::make_obj();e["id"]=Value::make_str(entry.first);e["error"]=field(entry.second,"error");e["timedOut"]=field(entry.second,"timedOut");v["unavailableServices"].push(e);}}return v;}
  const auto it=std::find_if(services.begin(),services.end(),[&](const Service& s){return s.id==target;});const Service s=*it;
  if(!s.actions.count(action))return error("unsupported_action","Сервис «"+s.name+"» не поддерживает эту команду");
  if(abort&&abort->load())return error("cancelled","Команда отменена");
  Value before=states.count(target)?states.at(target):state(s,abort,true),result;
  if(!required_state.empty() && (!success(before)||str(before,"state")!=required_state))
   return error("player_state_changed","Состояние проигрывателя изменилось. Повтори команду.");
  const auto routed=Clock::now();
  try { result=s.execute(action,args,abort); } catch(...) { result=error("execution_failed","Сервис не подтвердил выполнение команды. Повторять автоматически нельзя"); }result["service"]=Value::make_str(target);
  const auto executed=Clock::now();
  // Do not trust a shell exit code or accepted=true as confirmation of playback.
  bool confirmed=success(result)&&field(result,"confirmed").as_bool();
  if(success(result)&&!confirmed){
   const auto deadline=Clock::now()+std::chrono::seconds(5);
   do{
    if(abort&&abort->load())break;
    Value after=state(s,abort,true);const auto st=str(after,"state");
    if(success(after)){
     if(action=="next"||action=="prev"||action=="dislike")confirmed=st=="playing"&&!str(after,"itemId").empty()&&str(after,"itemId")!=str(before,"itemId");
     else if(action=="pause"||action=="stop")confirmed=st=="paused"||st=="idle";
     else if(action=="play_pause")confirmed=st!=(str(before,"state"))&&(st=="playing"||st=="paused");
     else if(action=="play")confirmed=st=="playing";
     else if(action=="play_my_wave"||action=="play_query"||action=="play_liked")confirmed=st=="playing"&&(str(before,"state")!="playing"||str(before,"itemId")!=str(after,"itemId"));
    }
    if(confirmed)break;std::this_thread::sleep_for(std::chrono::milliseconds(150));
   }while(Clock::now()<deadline);
  }
  if(success(result)&&!confirmed)result=error("outcome_unconfirmed","Команда принята, но результат пока не подтверждён. Повторно её не выполняю");
  result["service"]=Value::make_str(target);
  const bool acknowledge_like=action=="like"&&success(result)&&confirmed;
  const bool acknowledge_dislike=action=="dislike"&&success(result)&&confirmed&&
      str(result,"confirmationText")=="Дизлайк поставлен";
  result["silent"]=Value::make_bool(success(result)&&confirmed&&!acknowledge_like&&!acknowledge_dislike);
  result["stopSession"]=Value::make_bool(true);
  if(acknowledge_like)result["confirmationText"]=Value::make_str("Лайк поставлен");
  result["timingMs"]=Value::make_obj();
  result["timingMs"]["route"]=Value::make_int(std::chrono::duration_cast<std::chrono::milliseconds>(routed-started).count());
  result["timingMs"]["execute"]=Value::make_int(std::chrono::duration_cast<std::chrono::milliseconds>(executed-routed).count());
  result["timingMs"]["verify"]=Value::make_int(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-executed).count());
  {std::lock_guard<std::mutex> lk(mu_);cache_.erase(target);}return result;
 }
};
} // music
} // openstation
