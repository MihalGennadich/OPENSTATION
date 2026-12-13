#include "../src/assistant/assistant_voices.hpp"
#include "../src/plugins/alerts_plugin.hpp"
#include "../src/plugins/live_personas_plugin.hpp"
#include "../src/plugins/plugin_manager.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <set>
#include <utility>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
std::string mkdtemp_dir(const char* prefix) {
    std::string tmpl = std::string("/data/local/tmp/") + prefix + "_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* res = ::mkdtemp(buf.data());
    if (!res) {
        tmpl = std::string("/tmp/") + prefix + "_XXXXXX";
        buf.assign(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        res = ::mkdtemp(buf.data());
    }
    assert(res != nullptr);
    return std::string(res);
}
} // namespace

namespace openstation {
bool ensure_sntp_time(int) { return false; }
} // namespace openstation

int main() {
    using namespace openstation;
    const std::string dir = mkdtemp_dir("plugins_integration");

    int profile_applied = 0;
    int profile_cleared = 0;
    int greets = 0;
    int previews = 0;
    int chimes = 0;
    std::string last_profile_id;
    std::string last_voice;
    std::string last_announce;
    std::string last_led_scene;
    std::string last_indicator;
    std::string last_greeting;

    PluginCallbacks cb;
    cb.assistant_announce = [&](const std::string& text, const std::string& mode) {
        last_announce = mode + ":" + text;
        return true;
    };
    cb.assistant_apply_profile = [&](const AssistantProfile& p) {
        ++profile_applied;
        last_profile_id = p.id;
        last_voice = p.voice_name;
        return true;
    };
    cb.assistant_clear_profile = [&]() {
        ++profile_cleared;
        return true;
    };
    cb.assistant_preview = [&](const std::string& voice, const std::string&) {
        ++previews;
        last_voice = voice;
        return true;
    };
    cb.assistant_greet = [&](const std::string& greeting) {
        ++greets;
        last_greeting = greeting;
        return true;
    };
    cb.play_alert_chime = [&]() {
        ++chimes;
        return true;
    };
    cb.led_animation = [&](const std::string& kind, int) {
        last_led_scene = kind;
        return true;
    };
    cb.led_indicator = [&](const std::string& kind) {
        last_indicator = kind;
        return true;
    };
    std::string last_face_style = "unset";
    cb.led_face_style = [&](const std::string& style) {
        last_face_style = style;
        return true;
    };
    cb.location = []() { return json::Value::make_obj(); };

    PluginManager pm;
    auto personas = std::make_shared<LivePersonasPlugin>();
    auto alerts = std::make_shared<AlertsPlugin>();
    assert(pm.register_native_plugin(personas));
    assert(pm.register_native_plugin(alerts));
    assert(pm.init(dir + "/plugins", cb));

    auto list = pm.get_plugins_json();
    assert(list["installedCount"].as_int() == 2);
    {
        bool have_personas = false, have_alerts = false;
        for (auto p : list["plugins"].arr_val) {
            if (p["id"].as_str() == "live-personas") {
                have_personas = true;
                assert(p["uiMode"].as_str() == "personas");
                assert(p["builtin"].as_bool(false));
                assert(p["apiVersion"].as_int() == 3);
            }
            if (p["id"].as_str() == "alerts") {
                have_alerts = true;
                assert(p["uiMode"].as_str() == "alerts");
            }
        }
        assert(have_personas && have_alerts);
    }
    // Both built-in plugins are opt-in.
    assert(!pm.get_plugin_json("live-personas")["enabled"].as_bool(true));
    assert(!pm.get_plugin_json("alerts")["enabled"].as_bool(true));

    // --- Personas: enable, switch, preview, custom CRUD, reset, disable ---
    std::string err;
    assert(pm.set_enabled("live-personas", true, err));
    assert(profile_applied == 1);
    assert(last_profile_id == "alice_live");
    assert(last_led_scene == "face_classic");
    assert(last_face_style == "classic");  // the persona face stays on in dialogs
    auto rt = pm.get_plugin_json("live-personas")["runtime"];
    assert(rt["personas"].arr_val.size() == 7);

    // The Symbiote persona brings its face; a face chosen by tool lasts until the next switch.
    {
        json::Value a = json::Value::make_obj();
        a["persona"] = json::Value::make_str("symbiote");
        a["greet"] = json::Value::make_bool(false);
        assert(pm.run_action("live-personas", "select", a)["ok"].as_bool(false));
        assert(last_face_style == "symbiote");
        assert(last_led_scene == "face_symbiote");
        json::Value fa = json::Value::make_obj();
        fa["style"] = json::Value::make_str("cat");
        assert(pm.execute_tool("set_face_style", fa, nullptr)["ok"].as_bool(false));
        assert(last_face_style == "cat");
        fa["style"] = json::Value::make_str("unknown_face");
        assert(!pm.execute_tool("set_face_style", fa, nullptr)["ok"].as_bool(true));
        assert(last_face_style == "cat");
        a["persona"] = json::Value::make_str("alice_live");
        assert(pm.run_action("live-personas", "select", a)["ok"].as_bool(false));
        assert(last_face_style == "classic");
    }
    // Runtime exposes the complete union; the UI selects its active provider.
    assert(rt["voices"].arr_val.size() == 40);
    std::set<std::pair<std::string, std::string>> voice_ids;
    int gemini_voices = 0, openai_voices = 0;
    for (const auto& voice : rt["voices"].arr_val) {
        assert(voice.get("provider") && voice.get("provider")->is_str());
        assert(voice.get("name") && voice.get("name")->is_str());
        const auto provider = voice.get("provider")->as_str();
        const auto name = voice.get("name")->as_str();
        assert(voice_ids.emplace(provider, name).second);
        assert(voice_known(provider.c_str(), name));
        if (provider == "gemini") ++gemini_voices;
        else if (provider == "openai") ++openai_voices;
        else assert(false && "unexpected voice provider");
    }
    assert(gemini_voices == 30 && openai_voices == 10);
    assert(voice_ids.count({"openai", "marin"}) == 1);
    assert(voice_ids.count({"openai", "cedar"}) == 1);
    assert(voice_ids.count({"gemini", "Algenib"}) == 1);

    json::Value args = json::Value::make_obj();
    args["persona"] = json::Value::make_str("кибер демон");
    args["greet"] = json::Value::make_bool(true);
    auto res = pm.run_action("live-personas", "select", args);
    assert(res["ok"].as_bool(false));
    assert(res["active"].as_str() == "cyber_demon");
    assert(last_profile_id == "cyber_demon");
    assert(last_voice == "Algenib");
    assert(last_led_scene == "face_cyber_demon");
    assert(greets == 1);
    assert(last_greeting.find("Явился") != std::string::npos);
    assert(pm.get_plugin_json("live-personas")["settings"]["activePersona"].as_str() == "cyber_demon");

    json::Value pv = json::Value::make_obj();
    pv["voice"] = json::Value::make_str("бархатный");
    pv["text"] = json::Value::make_str("Проверка голоса");
    res = pm.run_action("live-personas", "preview", pv);
    assert(res["ok"].as_bool(false));
    assert(previews == 1);
    assert(last_voice == "Charon");

    json::Value save = json::Value::make_obj();
    json::Value persona = json::Value::make_obj();
    persona["id"] = json::Value::make_str("captain");
    persona["name"] = json::Value::make_str("Капитан");
    persona["voiceName"] = json::Value::make_str("Orus");
    persona["faceStyle"] = json::Value::make_str("humanoid");
    persona["greeting"] = json::Value::make_str("На связи.");
    persona["characterPrompt"] = json::Value::make_str("Ты — капитан корабля.");
    save["persona"] = persona;
    res = pm.run_action("live-personas", "save_persona", save);
    assert(res["ok"].as_bool(false));
    assert(res["active"].as_str() == "captain");
    assert(pm.get_plugin_json("live-personas")["runtime"]["customCount"].as_int() == 1);
    const std::string kv_path = dir + "/plugins/live-personas/kv.json";
    struct stat st {};
    assert(::stat(kv_path.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    res = pm.run_action("live-personas", "delete_persona", [] {
        json::Value a = json::Value::make_obj();
        a["id"] = json::Value::make_str("captain");
        return a;
    }());
    assert(res["ok"].as_bool(false));
    assert(pm.get_plugin_json("live-personas")["runtime"]["customCount"].as_int() == 0);

    // --- Alerts: tests, ack, webhook, no network (enabled=false keeps worker idle) ---
    json::Value s = json::Value::make_obj();
    s["enabled"] = json::Value::make_bool(false);
    s["city"] = json::Value::make_str("Воронеж");
    assert(pm.update_settings("alerts", s, err));
    const int chimes_before = chimes;
    assert(pm.set_enabled("alerts", true, err));

    // A test is a demo: chime, short animation and "Это проверка ...", no alarm state and
    // no persistent ring indicator.
    const std::string indicator_before_test = last_indicator;
    res = pm.run_action("alerts", "test_rocket", json::Value::make_obj());
    assert(res["ok"].as_bool(false));
    assert(chimes == chimes_before + 1);
    assert(last_indicator == indicator_before_test);
    assert(last_led_scene == "rocket");
    assert(last_announce.rfind("alert:", 0) == 0);
    assert(last_announce.find("Это проверка оповещения") != std::string::npos);
    assert(!pm.get_plugin_json("alerts")["runtime"]["alarm"]["active"].as_bool(true));

    res = pm.run_action("alerts", "ack", json::Value::make_obj());
    assert(res["ok"].as_bool(false));
    assert(last_indicator.empty());

    // Webhook (registered route, same origin). Without a token it is refused: anyone on the
    // LAN could otherwise make the speaker announce a missile alarm.
    HttpRequest req;
    req.method = "POST";
    req.path = "/api/plugins/alerts/webhook";
    req.host = "station.local";
    req.body = R"({"type":"bpla","text":"Тест webhook","place":"Воронеж"})";
    HttpResponse resp;
    assert(pm.handle_http(req, resp));
    assert(resp.status == 403);
    assert(!pm.get_plugin_json("alerts")["runtime"]["alarm"]["active"].as_bool(true));

    json::Value tok = json::Value::make_obj();
    tok["webhookToken"] = json::Value::make_str("hook-secret-1");
    assert(pm.update_settings("alerts", tok, err));

    req.body = R"({"type":"bpla","text":"Тест webhook","place":"Воронеж","token":"wrong"})";
    assert(pm.handle_http(req, resp));
    assert(resp.status == 403);

    req.body = R"({"type":"bpla","text":"Тест webhook","place":"Воронеж","token":"hook-secret-1"})";
    assert(pm.handle_http(req, resp));
    assert(resp.status == 200);
    assert(last_indicator == "bpla");
    assert(last_announce.find("беспилотник") != std::string::npos);
    assert(pm.get_plugin_json("alerts")["runtime"]["alarm"]["kind"].as_str() == "bpla");

    req.body = "";
    req.query = "token=hook-secret-1";
    req.body = R"({"type":"clear"})";
    assert(pm.handle_http(req, resp));
    assert(resp.status == 200);
    assert(last_indicator.empty());
    assert(last_led_scene == "clear");
    req.query.clear();

    // The model's LED tool only animates; it never leaves the ring indicator lit.
    json::Value targs = json::Value::make_obj();
    targs["kind"] = json::Value::make_str("rocket");
    res = pm.execute_tool("show_alert_visual", targs, nullptr);
    assert(res["ok"].as_bool(false));
    assert(last_led_scene == "rocket");
    assert(last_indicator.empty());

    // A disabled plugin's webhook does nothing, even with the right token.
    assert(pm.set_enabled("alerts", false, err));
    req.body = R"({"type":"rocket","token":"hook-secret-1"})";
    assert(pm.handle_http(req, resp));
    assert(resp.status == 409);
    assert(last_indicator.empty());
    assert(pm.set_enabled("alerts", true, err));

    res = pm.run_action("alerts", "reset", json::Value::make_obj());
    assert(res["ok"].as_bool(false));

    // Secret must not leak through GET /api/plugins.
    json::Value sec = json::Value::make_obj();
    sec["webhookToken"] = json::Value::make_str("supersecret");
    assert(pm.update_settings("alerts", sec, err));
    auto pub = pm.get_plugin_json("alerts");
    assert(pub["settings"]["webhookToken"].as_str() == "••••");
    assert(pub["runtime"]["settings"]["webhookToken"].as_str() == "••••");
    const std::string dumped = pub.dump(-1);
    assert(dumped.find("supersecret") == std::string::npos);

    // "" keeps the secret, an explicit null clears it.
    json::Value keep = json::Value::make_obj();
    keep["webhookToken"] = json::Value::make_str("");
    assert(pm.update_settings("alerts", keep, err));
    assert(pm.get_plugin_json("alerts")["settings"]["webhookToken"].as_str() == "••••");
    json::Value clear = json::Value::make_obj();
    clear["webhookToken"] = json::Value();
    assert(pm.update_settings("alerts", clear, err));
    assert(pm.get_plugin_json("alerts")["settings"]["webhookToken"].as_str().empty());
    assert(pm.get_plugin_json("alerts")["runtime"]["settings"]["webhookToken"].as_str().empty());

    // Disabled personas release the runtime profile.
    assert(pm.set_enabled("live-personas", false, err));
    assert(profile_cleared == 1);
    assert(last_face_style.empty());  // stock face back when personas are off
    assert(last_indicator.empty());

    std::printf("ALL_PLUGINS_INTEGRATION_TESTS_PASSED\n");
    return 0;
}
