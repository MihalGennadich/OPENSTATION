#ifdef NDEBUG
#undef NDEBUG
#endif
#include "plugins/plugin_manager.hpp"
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <thread>
#include <type_traits>
#include <unistd.h>

namespace openstation { bool ensure_sntp_time(int) { return false; } }
using namespace openstation;
using json::Value;
namespace fs = std::filesystem;
static int failures = 0;
static void check(bool ok, const std::string& label) {
    std::cout << (ok ? "PASS " : "FAIL ") << label << std::endl;
    if (!ok) ++failures;
}
static std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
static Value parse(const std::string& text) { Value v; assert(json::Parser::parse(text, v)); return v; }
static Value manifest(const std::map<std::string,std::string>& files, const std::string& version="1") {
    Value m=parse(R"({"id":"package-probe","name":"Package probe","version":"1","settingsSchema":[{"key":"token","type":"secret","default":""},{"key":"player_id","type":"string","default":"default"}],"tools":[{"name":"plugin_probe_status","runner":{"type":"shell","command":"printf '{\"ok\":true}'"}},{"name":"plugin_probe_play","runner":{"type":"shell","script":"run.sh"}}],"musicService":{"version":1,"statusTool":"plugin_probe_status","actions":{"play_query":"plugin_probe_play"}},"hooks":{"onEnable":{"type":"shell","command":"printf enabled > enabled.marker"},"onDisable":{"type":"shell","command":"printf disabled > disabled.marker"}}})");
    m["version"]=Value::make_str(version); m["files"]=Value::make_arr();
    for (const auto& file:files) {
        Value entry=Value::make_obj(); entry["path"]=Value::make_str(file.first);
        entry["sha256"]=Value::make_str(PluginManager::sha256_hex_str(file.second));
        m["files"].push(std::move(entry));
    }
    return m;
}
template<class T,class=void> struct has_url_install:std::false_type {};
template<class T> struct has_url_install<T,std::void_t<decltype(std::declval<T&>().install_from_url(
    std::declval<const std::string&>(),std::declval<std::string&>(),nullptr,std::declval<const std::string&>()))>>:std::true_type {};
template<class T> static bool install_url(T& manager,const std::string& url,std::string& err,const std::string& pin,const std::atomic<bool>* abort=nullptr) {
    if constexpr(has_url_install<T>::value) return manager.install_from_url(url,err,abort,pin);
    err="URL install API is absent"; return false;
}
static bool wait_file(const fs::path& p) {
    for(int i=0;i<200;++i) { if(fs::exists(p)) return true; std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    return false;
}
int main(int argc,char** argv) {
    fs::path base = argc >= 2 ? argv[1] : (std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp");
    fs::create_directories(base);
    std::string temporary = (base / "plugin-install-regression-XXXXXX").string();
    assert(::mkdtemp(temporary.data())); fs::path root = temporary;
    const std::string script="#!/bin/sh\nprintf '{\"ok\":true,\"pair\":\"'; cat a.txt; touch reading.marker; sleep 0.1; cat b.txt; printf '\"}'\n";
    std::map<std::string,std::string> old_files{{"a.txt","old"},{"b.txt","old"},{"run.sh",script}};
    auto old=manifest(old_files); std::string err;
    {
        PluginManager pm; assert(pm.init((root/"missing").string()));
        check(!pm.install_from_manifest(old,"local://test",{},true,err),"missing payload rejected before clean install");
    }
    {
        PluginManager pm; const auto base=root/"roundtrip"; assert(pm.init(base.string()));
        check(pm.install_from_manifest(old,"https://release.example/v1/plugin.json",old_files,true,err),"clean direct install with complete payload");
        Value settings=parse(R"({"token":"fake-regression-token","player_id":"player-kept"})");
        assert(pm.update_settings("package-probe",settings,err));
        assert(pm.set_enabled("package-probe",false,err));
        check(wait_file(base/"installed/package-probe/disabled.marker"),"onDisable shell hook runs");
        auto updated=old; updated["version"]=Value::make_str("2");
        Value added=parse(R"({"key":"new_setting","type":"string","default":"new-default"})");
        updated["settingsSchema"].push(added);
        check(pm.install_from_manifest(updated,"https://release.example/v2/plugin.json",old_files,true,err),"valid update");
        auto rec=pm.get_plugin_json("package-probe");
        check(!rec["enabled"].as_bool(true)&&rec["settings"]["player_id"].as_str()=="player-kept", "update preserves enabled=false and user settings");
        check(rec["settings"]["token"].as_str()!="fake-regression-token", "public JSON redacts token");
        const auto persisted=parse(read_file(base/"state.json"));
        check(persisted.get("plugins")->arr_val[0].get("settings")->get("token")->as_str()=="fake-regression-token", "persisted token preserved");
        check(pm.get_music_services().arr_val.empty()&&!pm.has_tool("plugin_probe_play"),"disabled plugin hidden from tools/musicService");
        assert(pm.set_enabled("package-probe",true,err));
        check(wait_file(base/"installed/package-probe/enabled.marker"),"onEnable shell hook runs");
        check(pm.get_music_services().arr_val.size()==1&&pm.has_tool("plugin_probe_play"),"enabled plugin tools/musicService registered");
        const auto route=pm.music_route_for_tool("plugin_probe_play");
        check(route.get("service")&&route.get("service")->as_str()=="plugin:package-probe"&&route.get("action")->as_str()=="play_query", "music route maps declared action");
        check(pm.get_assistant_tool_decls().arr_val.size()==2,"assistant tool declarations retained");
        pm.stop();
        PluginManager restarted; assert(restarted.init(base.string()));
        auto loaded=restarted.get_plugin_json("package-probe");
        check(loaded["enabled"].as_bool()&&loaded["version"].as_str()=="2"&&loaded["settings"]["player_id"].as_str()=="player-kept"&&loaded["settings"]["new_setting"].as_str()=="new-default", "restart retains updated manifest/settings/enabled/defaults");
    }
    auto rejected_unchanged=[&](const std::string& label,Value updated,std::map<std::string,std::string> files,bool block_state=false){
        PluginManager pm; const auto base=root/label; assert(pm.init(base.string()));
        assert(pm.install_from_manifest(old,"local://old",old_files,true,err));
        const auto before=read_file(base/"state.json");
        if(block_state) fs::create_directory(base/"state.json.tmp");
        const bool ok=pm.install_from_manifest(updated,"local://new",files,true,err);
        check(!ok,label+": install rejected");
        check(read_file(base/"installed/package-probe/a.txt")=="old"&&read_file(base/"installed/package-probe/b.txt")=="old"&&
              pm.get_plugin_json("package-probe")["version"].as_str()=="1"&&read_file(base/"state.json")==before,label+": old files/manifest/state retained");
    };
    auto new_files=old_files;new_files["a.txt"]="new";new_files["b.txt"]="new"; auto next=manifest(new_files,"2");
    auto corrupt=new_files;corrupt["b.txt"]="bad";
    rejected_unchanged("bad_hash",next,corrupt);
    auto missing=new_files;missing.erase("b.txt");rejected_unchanged("missing_file",next,missing);
    auto extra=new_files;extra["z-extra.txt"]="extra";rejected_unchanged("extra_file",next,extra);
    auto traversal=new_files;traversal["z/../bad"]="bad";rejected_unchanged("invalid_extra_path",next,traversal);
    auto malformed=next;malformed["files"].arr_val[0]["sha256"]=Value::make_str("not-sha");rejected_unchanged("invalid_hash",malformed,new_files);
    auto duplicate=next;duplicate["files"].push(duplicate["files"].arr_val[0]);rejected_unchanged("duplicate_path",duplicate,new_files);
    rejected_unchanged("state_write_failure",next,new_files,true);
    auto no_hash=next;no_hash["files"].arr_val[0].obj_val.erase("sha256");rejected_unchanged("missing_hash",no_hash,new_files);
    auto external=next;external["files"].arr_val[0]["url"]=Value::make_str("https://other.example/file");rejected_unchanged("external_file_url",external,new_files);
    auto invalid=next;invalid["files"].arr_val[0]["path"]=Value::make_str("a//bad");rejected_unchanged("invalid_declared_path",invalid,new_files);
    {
        auto oversized=new_files;oversized["a.txt"]=std::string(16*1024*1024+1,'x');
        auto too_large=manifest(oversized,"2");rejected_unchanged("per_file_size_cap",too_large,std::move(oversized));
    }
    {
        std::map<std::string,std::string> oversized;
        for(int i=0;i<4;++i)oversized["large-"+std::to_string(i)]=std::string(16*1024*1024,'x');
        oversized["last"]="x";auto too_large=manifest(oversized,"2");
        rejected_unchanged("total_size_cap",too_large,std::move(oversized));
    }
    {
        std::map<std::string,std::string> too_many;
        for(int i=0;i<65;++i)too_many["file-"+std::to_string(i)]="x";
        auto declaration=manifest(too_many,"2");rejected_unchanged("file_count_cap",declaration,std::move(too_many));
    }
    {
        PluginManager pm;const auto base=root/"concurrent";assert(pm.init(base.string()));assert(pm.install_from_manifest(old,"local://old",old_files,true,err));
        auto running=std::async(std::launch::async,[&]{return pm.execute_tool("plugin_probe_play",Value::make_obj(),nullptr);});
        assert(wait_file(base/"installed/package-probe/reading.marker"));
        auto update=std::async(std::launch::async,[&]{std::string e;return pm.install_from_manifest(next,"local://new",new_files,true,e);});
        const auto result=running.get();check(result.get("json")&&result.get("json")->get("pair")->as_str()=="oldold","in-flight runner sees one complete old package");
        check(update.get(),"concurrent update commits after runner");
        const auto newer=pm.execute_tool("plugin_probe_play",Value::make_obj(),nullptr);
        check(newer.get("json")&&newer.get("json")->get("pair")->as_str()=="newnew","next runner sees one complete new package");
    }
    {
        PluginManager pm;const auto base=root/"independent";assert(pm.init(base.string()));
        auto blocking_files=old_files;
        blocking_files["run.sh"]="#!/bin/sh\ntouch reading.marker; while [ ! -f release.marker ]; do sleep 0.01; done; printf '{\"ok\":true}'\n";
        auto blocking=manifest(blocking_files);assert(pm.install_from_manifest(blocking,"local://one",blocking_files,true,err));
        auto other=old;other["id"]=Value::make_str("independent-probe");assert(pm.install_from_manifest(other,"local://two",old_files,true,err));
        auto running=std::async(std::launch::async,[&]{return pm.execute_tool("plugin_probe_play",Value::make_obj(),nullptr);});
        assert(wait_file(base/"installed/package-probe/reading.marker"));
        other["version"]=Value::make_str("2");
        auto update=std::async(std::launch::async,[&]{std::string e;return pm.install_from_manifest(other,"local://two-new",old_files,true,e);});
        const bool independent=update.wait_for(std::chrono::milliseconds(300))==std::future_status::ready;
        std::ofstream(base/"installed/package-probe/release.marker")<<"release";
        check(independent&&update.get(),"another plugin can update while first plugin runner is blocked");
        check(running.get().get("ok")->as_bool(),"blocked runner resumes normally");
    }
    {
        PluginCallbacks cb;std::vector<std::string> requested;std::string failure_mode;
        const std::string url="https://release.example/v2/plugin.json"; const std::string body=next.dump();
        cb.http_hook=[&](const HttpClientRequest& req){requested.push_back(req.url);HttpClientResponse r;r.ok=true;r.status_code=200;r.final_url=req.url;
            if(req.url==url)r.body=body;else{const auto rel=req.url.substr(req.url.find_last_of('/')+1);auto i=new_files.find(rel);if(i==new_files.end()){r.ok=false;r.status_code=404;}else r.body=i->second;}
            if(failure_mode=="network"&&req.url!=url){r.ok=false;r.status_code=503;}
            if(failure_mode=="truncated"&&req.url!=url)r.truncated=true;
            if(failure_mode=="wrong_bytes"&&req.url!=url)r.body+="corruption";
            if(failure_mode=="oversized_manifest"&&req.url==url)r.body=std::string(256*1024+1,'x');
            return r;};
        PluginManager pm;assert(pm.init((root/"url").string(),cb));
        check(install_url(pm,url,err,PluginManager::sha256_hex_str(body)),"URL manifest with pin installs sibling payload");
        check(requested.size()==4,"URL fetches manifest plus all declared files");
        check(!install_url(pm,url,err,std::string(64,'0')),"wrong manifest pin rejected");
        for(const char* mode:{"network","truncated","wrong_bytes","oversized_manifest"}) {
            failure_mode=mode;
            check(!install_url(pm,url,err,""),std::string("URL rejects ")+mode);
            check(read_file(root/"url/installed/package-probe/a.txt")=="new"&&read_file(root/"url/installed/package-probe/b.txt")=="new"&&
                  pm.get_plugin_json("package-probe")["version"].as_str()=="2",std::string("URL failure retains old package: ")+mode);
        }
        failure_mode.clear();const auto count=requested.size();std::atomic<bool> abort{true};
        check(!install_url(pm,url,err,"",&abort)&&requested.size()==count,"cancelled URL install makes no HTTP requests");
    }
    if(argc>=4) {
        const auto real=parse(read_file(argv[2])); std::map<std::string,std::string> files;
        for(const auto& item:real.get("files")->arr_val)files[item.get("path")->as_str()]=read_file(fs::path(argv[3])/item.get("path")->as_str());
        PluginCallbacks cb;size_t downloads=0;const std::string real_url="https://release.example/music-assistant-1.7.2/plugin.json";
        const auto raw=read_file(argv[2]);
        cb.http_hook=[&](const HttpClientRequest& request){++downloads;HttpClientResponse response;response.ok=true;response.status_code=200;response.final_url=request.url;
            if(request.url==real_url)response.body=raw;
            else{const auto name=request.url.substr(request.url.find_last_of('/')+1);const auto found=files.find(name);if(found==files.end()){response.ok=false;response.status_code=404;}else response.body=found->second;}
            return response;};
        PluginManager pm;assert(pm.init((root/"real-ma").string(),cb));
        check(install_url(pm,real_url,err,PluginManager::sha256_hex_str(raw)),"real MA release manifest and complete payload install via URL API");
        check(downloads==5,"real MA downloads manifest and four sibling payload files");
        check(pm.get_music_services().arr_val.size()==1&&pm.has_tool("plugin_ma_service_status"),"real MA tools/musicService contract registered");
        auto shuffle_route=pm.music_route_for_tool("plugin_ma_shuffle");
        check(shuffle_route.get("action") && shuffle_route.get("action")->as_str()=="shuffle",
              "MA shuffle binding resolves to the generic active-player route");
        for(const auto& file:files) check(read_file(root/"real-ma/installed/music-assistant"/file.first)==file.second,"real MA installed bytes: "+file.first);
    }
    std::cout<<"INSTALL_REGRESSION_FAILURES="<<failures<<std::endl;return failures?1:0;
}
