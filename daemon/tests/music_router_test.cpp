#include "assistant/music_router.hpp"
#include <cassert>
#include <iostream>
using namespace openstation;using namespace openstation::music;
Value state(const char* st,const char* id="a"){Value v=Value::make_obj();v["ok"]=Value::make_bool(true);v["state"]=Value::make_str(st);v["itemId"]=Value::make_str(id);return v;}
int main(){
 Value envelope=error("shell_failed","shell failed"),partial=error("partial","Дизлайк сохранён, но переход не подтверждён");
 partial["rating_confirmed"]=Value::make_bool(true);envelope["json"]=partial;
 auto unwrapped=unwrap_plugin_result(envelope);
 assert(!success(unwrapped)&&field(unwrapped,"rating_confirmed").as_bool()&&str(unwrapped,"code")=="partial");
 envelope["json"]=state("playing");assert(!success(unwrap_plugin_result(envelope)));
 envelope["json"]=partial;envelope["timedOut"]=Value::make_bool(true);
 assert(str(unwrap_plugin_result(envelope),"code")=="shell_failed");
 std::vector<Service> services(3);services[0].id="yandex";services[1].id="spotify";services[2].id="plugin:example";
 services[2].aliases={"Example Music"};std::map<std::string,Value> states={{"yandex",state("idle")},{"spotify",state("paused")},{"plugin:example",state("playing")}};
 std::string err;
 assert(choose(services,states,"spotify","","play_my_wave",err)=="spotify");
 assert(choose(services,states,"spotify","Example Music","play_my_wave",err)=="plugin:example");
 for(auto action:{"shuffle","shuffle_on","shuffle_off","next","prev","pause","stop","play","seek","like"})assert(choose(services,states,"spotify","",action,err)=="plugin:example");
 assert(choose(services,states,"spotify","yandex","next",err)=="yandex");
 assert(choose(services,states,"missing","","play_my_wave",err).empty()&&err=="selected_service_unavailable");
 states["yandex"]=state("playing");assert(choose(services,states,"spotify","","next",err).empty()&&err=="ambiguous_player");
 states["yandex"]=error("offline","offline");assert(choose(services,states,"spotify","","next",err).empty()&&err=="player_state_unknown");
 states["yandex"]=state("idle");states["plugin:example"]=state("idle");assert(choose(services,states,"yandex","","next",err)=="spotify");
 states["spotify"]=state("idle");assert(choose(services,states,"spotify","","next",err).empty()&&err=="no_active_player");
 int calls[3]={};bool fail=false;std::string item="a";
 for(int i=0;i<3;++i){services[i].actions={"next","pause","play_my_wave"};services[i].status=[&,i](auto){return state(i==2?"playing":"idle",item.c_str());};services[i].execute=[&,i](auto,const Value&,auto){++calls[i];if(fail)return error("offline","offline");item="b";return state("playing");};}
 Router router("/tmp/openstation-router-test.json","plugin:example",[&]{return services;});Value args=Value::make_obj();args["action"]=Value::make_str("next");
 // A stale story in conversation must not be used to infer player state:
 // the shared read-only status tool exposes active plugin players as well.
 Value lookup=Value::make_obj();lookup["action"]=Value::make_str("status");
 const auto catalog=router.execute(lookup,nullptr);
 assert(success(catalog)&&field(catalog,"services").arr_val.size()==3);
 const auto& active=field(catalog,"services").arr_val[2];
 assert(str(active,"id")=="plugin:example"&&str(field(active,"status"),"state")=="playing");
 assert(calls[0]==0&&calls[1]==0&&calls[2]==0);
 auto result=router.execute(args,nullptr);assert(success(result)&&field(result,"silent").as_bool()&&field(result,"stopSession").as_bool());assert(calls[2]==1&&calls[0]==0&&calls[1]==0);
 fail=true;result=router.execute(args,nullptr);assert(!success(result)&&!field(result,"silent").as_bool());assert(calls[2]==2&&calls[0]==0&&calls[1]==0);
 args["service"]=Value::make_str("spotify");args["action"]=Value::make_str("seek");result=router.execute(args,nullptr);assert(str(result,"code")=="unsupported_action"&&calls[1]==0);
 std::atomic<bool> aborted{true};args["action"]=Value::make_str("next");result=router.execute(args,&aborted);assert(str(result,"code")=="cancelled"&&calls[1]==0);
 services.pop_back();args.obj_val.erase("service");args["action"]=Value::make_str("play_my_wave");result=router.execute(args,nullptr);assert(str(result,"code")=="selected_service_unavailable"&&calls[0]==0&&calls[1]==0);
 // Like acknowledgement is shared by all services; transport stays silent.
 Service feedback;feedback.id="plugin:feedback";feedback.actions={"like","dislike","next"};
 feedback.status=[](auto){return state("playing");};bool rejected=false,dislike_ack=false;
 feedback.execute=[&](auto action,const Value&,auto){if(rejected)return error("denied","denied");auto v=state("playing");v["confirmed"]=Value::make_bool(true);if(dislike_ack&&action=="dislike")v["confirmationText"]=Value::make_str("Дизлайк поставлен");return v;};
 Router feedback_router("/tmp/nonexistent-feedback-selection.json","plugin:feedback",[&]{return std::vector<Service>{feedback};});
 Value command=Value::make_obj();command["action"]=Value::make_str("like");
 auto acknowledged=feedback_router.execute(command,nullptr);
 assert(success(acknowledged)&&!field(acknowledged,"silent").as_bool()&&str(acknowledged,"confirmationText")=="Лайк поставлен"&&field(acknowledged,"stopSession").as_bool());
 command["action"]=Value::make_str("next");auto next=feedback_router.execute(command,nullptr);assert(field(next,"silent").as_bool()&&str(next,"confirmationText").empty());
 command["action"]=Value::make_str("dislike");auto dislike=feedback_router.execute(command,nullptr);
 assert(success(dislike)&&field(dislike,"silent").as_bool()); // existing services keep their policy
 dislike_ack=true;dislike=feedback_router.execute(command,nullptr);
 assert(success(dislike)&&!field(dislike,"silent").as_bool()&&str(dislike,"confirmationText")=="Дизлайк поставлен");
 rejected=true;dislike=feedback_router.execute(command,nullptr);
 assert(!success(dislike)&&!field(dislike,"silent").as_bool()&&str(dislike,"confirmationText").empty());
 rejected=true;command["action"]=Value::make_str("like");auto denied=feedback_router.execute(command,nullptr);assert(!success(denied)&&!field(denied,"silent").as_bool()&&str(denied,"confirmationText").empty());
 std::cout<<"PASS routing, ambiguity, disabled service, cancellation, no fallback, confirmed silence\n";
}
