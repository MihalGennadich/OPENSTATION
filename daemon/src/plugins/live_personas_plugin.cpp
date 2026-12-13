#include "plugins/live_personas_plugin.hpp"

#include "utils/logger.hpp"
#include "utils/text.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>

namespace openstation {
using json::Value;

namespace {

using json::Value;

std::string setting_str(const std::map<std::string, json::Value>& s, const char* key, const std::string& def) {
    auto it = s.find(key);
    return (it != s.end() && it->second.is_str()) ? it->second.as_str() : def;
}

bool setting_bool(const std::map<std::string, json::Value>& s, const char* key, bool def) {
    auto it = s.find(key);
    return (it != s.end()) ? it->second.as_bool(def) : def;
}

int setting_int(const std::map<std::string, json::Value>& s, const char* key, int def) {
    auto it = s.find(key);
    return (it != s.end()) ? it->second.as_int(def) : def;
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

Value persona_list_json(const std::vector<personas::Persona>& list) {
    Value arr = Value::make_arr();
    for (const auto& p : list) arr.push(personas::persona_to_json(p));
    return arr;
}

} // namespace

json::Value LivePersonasPlugin::manifest_json() const {
    Value m = Value::make_obj();
    m["schemaVersion"] = Value::make_int(2);
    m["apiVersion"] = Value::make_int(3);
    m["id"] = Value::make_str("live-personas");
    m["name"] = Value::make_str("Студия живых персонажей");
    m["version"] = Value::make_str("1.0.0");
    m["author"] = Value::make_str("OpenStation");
    m["category"] = Value::make_str("Ассистент");
    m["icon"] = Value::make_str("/sprites/plugin.svg");
    m["uiMode"] = Value::make_str("personas");
    m["builtin"] = Value::make_bool(true);
    m["description"] = Value::make_str(
        "Живые ИИ-персонажи на Gemini Live: 30 голосов, характер, эмоции, LED-лицо, приветствие и память беседы.");
    m["assistantHint"] = Value::make_str("Скажи «смени персонажа на Джарвиса», «позови Макса» или «следующий».");

    Value perms = Value::make_arr();
    for (const char* p : {plugin_perm::kAssistantProfile, plugin_perm::kAssistantAnnounce, plugin_perm::kAssistantPreview,
                          plugin_perm::kLedAnimation, plugin_perm::kLedIndicator, plugin_perm::kStorageKv}) {
        perms.push(Value::make_str(p));
    }
    m["permissions"] = std::move(perms);

    auto opt = [](const char* key, const char* label, const char* type, const Value& def) {
        Value o = Value::make_obj();
        o["key"] = Value::make_str(key);
        o["label"] = Value::make_str(label);
        o["type"] = Value::make_str(type);
        o["default"] = def;
        return o;
    };
    Value schema = Value::make_arr();
    schema.push(opt("activePersona", "Активный персонаж", "text", Value::make_str("alice_live")));
    schema.push(opt("humanSpeech", "Живая речь", "bool", Value::make_bool(true)));
    schema.push(opt("affectiveDialog", "Эмоциональный диалог", "bool", Value::make_bool(true)));
    schema.push(opt("sessionMemory", "Память беседы", "bool", Value::make_bool(true)));
    schema.push(opt("keepWakeWordOnSwitch", "Не менять слово активации", "bool", Value::make_bool(true)));
    schema.push(opt("followUpSec", "Пауза диалога, сек", "number", Value::make_int(8)));
    m["settingsSchema"] = std::move(schema);

    auto action = [](const char* id, const char* label) {
        Value a = Value::make_obj();
        a["id"] = Value::make_str(id);
        a["label"] = Value::make_str(label);
        Value r = Value::make_obj();
        r["type"] = Value::make_str("native");
        a["runner"] = std::move(r);
        return a;
    };
    Value acts = Value::make_arr();
    acts.push(action("select", "Включить персонажа"));
    acts.push(action("preview", "Прослушать голос"));
    acts.push(action("greet", "Поприветствовать"));
    acts.push(action("next_persona", "Следующий персонаж"));
    acts.push(action("save_persona", "Сохранить своего персонажа"));
    acts.push(action("delete_persona", "Удалить своего персонажа"));
    acts.push(action("reset", "Сбросить к встроенным"));
    m["actions"] = std::move(acts);

    auto prop = [](const char* type, const char* desc) {
        Value p = Value::make_obj();
        p["type"] = Value::make_str(type);
        p["description"] = Value::make_str(desc);
        return p;
    };
    Value tools = Value::make_arr();
    {
        Value t = Value::make_obj();
        t["name"] = Value::make_str("switch_persona");
        t["description"] = Value::make_str("Переключить живого персонажа по ID, имени или русскому алиасу.");
        Value params = Value::make_obj();
        params["persona"] = prop("STRING", "ID, имя или алиас: алиса, джарвис, демон, макс, лиза, комик, симбиот");
        params["apply_visuals"] = prop("BOOLEAN", "Показать LED-лицо персонажа (по умолчанию true)");
        t["parameters"] = std::move(params);
        Value req = Value::make_arr();
        req.push(Value::make_str("persona"));
        t["required"] = std::move(req);
        Value r = Value::make_obj();
        r["type"] = Value::make_str("native");
        t["runner"] = std::move(r);
        tools.push(std::move(t));
    }
    {
        Value t = Value::make_obj();
        t["name"] = Value::make_str("list_personas");
        t["description"] = Value::make_str("Показать список живых персонажей и активного персонажа.");
        t["parameters"] = Value::make_obj();
        Value r = Value::make_obj();
        r["type"] = Value::make_str("native");
        t["runner"] = std::move(r);
        tools.push(std::move(t));
    }
    {
        Value t = Value::make_obj();
        t["name"] = Value::make_str("set_face_style");
        t["description"] = Value::make_str(
            "Сменить лицо персонажа на экране: classic, humanoid, cyber_demon, symbiote, cat, robot или kawaii.");
        Value params = Value::make_obj();
        params["style"] = prop("STRING", "classic | humanoid | cyber_demon | symbiote | cat | robot | kawaii");
        t["parameters"] = std::move(params);
        Value r = Value::make_obj();
        r["type"] = Value::make_str("native");
        t["runner"] = std::move(r);
        tools.push(std::move(t));
    }
    m["tools"] = std::move(tools);

    Value vcs = Value::make_arr();
    auto vc = [](std::initializer_list<const char*> phrases, const char* persona, bool greet) {
        Value o = Value::make_obj();
        Value ph = Value::make_arr();
        for (const auto* p : phrases) ph.push(Value::make_str(p));
        o["phrases"] = std::move(ph);
        o["actionId"] = Value::make_str("select");
        Value a = Value::make_obj();
        a["persona"] = Value::make_str(persona);
        a["greet"] = Value::make_bool(greet);
        o["args"] = std::move(a);
        return o;
    };
    vcs.push(vc({"смени персонажа на алису", "позови алису"}, "alice_live", true));
    vcs.push(vc({"включи джарвиса", "смени персонажа на джарвиса", "позови джарвиса"}, "jarvis", true));
    vcs.push(vc({"включи кибер демона", "смени персонажа на демона", "позови демона"}, "cyber_demon", true));
    vcs.push(vc({"смени персонажа на макса", "позови макса"}, "bro_max", true));
    vcs.push(vc({"смени персонажа на лизу", "позови лизу"}, "liza_soul", true));
    vcs.push(vc({"включи комика", "смени персонажа на комика", "позови комика"}, "standup", true));
    vcs.push(vc({"включи симбиота", "смени персонажа на симбиота", "позови симбиота"}, "symbiote", true));
    {
        Value o = Value::make_obj();
        Value ph = Value::make_arr();
        for (const char* p : {"следующий персонаж", "другой персонаж", "смени персонажа"}) {
            ph.push(Value::make_str(p));
        }
        o["phrases"] = std::move(ph);
        o["actionId"] = Value::make_str("next_persona");
        vcs.push(std::move(o));
    }
    m["voiceCommands"] = std::move(vcs);
    return m;
}

void LivePersonasPlugin::load_custom_from(const json::Value& arr) {
    custom_.clear();
    if (!arr.is_arr()) return;
    for (const auto& item : arr.arr_val) {
        personas::Persona p;
        std::string err;
        if (personas::persona_from_json(item, p, err)) custom_.push_back(std::move(p));
        if (custom_.size() >= 20) break;
    }
}

void LivePersonasPlugin::persist_custom() {
    if (!host_.kv_set) return;
    json::Value arr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        arr = persona_list_json(custom_);
    }
    host_.kv_set("personas", arr);
}

std::vector<personas::Persona> LivePersonasPlugin::all_locked() const {
    std::vector<personas::Persona> out = personas::builtin_personas();
    for (const auto& p : custom_) out.push_back(p);
    return out;
}

const personas::Persona* LivePersonasPlugin::find_locked(const std::string& query) const {
    std::vector<personas::Persona> all = all_locked();
    const auto* found = personas::find_persona(all, query);
    if (!found) return nullptr;
    // Return a pointer into stable storage: builtins are static, customs live in custom_.
    for (const auto& p : personas::builtin_personas()) {
        if (p.id == found->id) return &p;
    }
    for (const auto& p : custom_) {
        if (p.id == found->id) return &p;
    }
    return nullptr;
}

const personas::Persona* LivePersonasPlugin::find_active_locked() const {
    if (const auto* p = find_locked(active_id_)) return p;
    return &personas::builtin_personas().front();
}

std::string LivePersonasPlugin::memory_text_locked() const {
    std::string out;
    for (const auto& item : memory_) {
        if (!out.empty()) out += "\n";
        out += item.second;
    }
    return utf8_suffix(out, 1800);
}

void LivePersonasPlugin::build_profile_locked(const personas::Persona& p, AssistantProfile& ap) const {
    ap.id = p.id;
    ap.name = p.name;
    ap.voice_name = p.voice_name;
    ap.system_prompt = personas::profile_prompt(p, session_memory_ ? memory_text_locked() : "");
    ap.temperature = p.temperature;
    ap.follow_up_sec = std::clamp(follow_up_, 4, 18);
    ap.human_speech = human_speech_;
    ap.affective_dialog = affective_;
    ap.vocabulary = {"смени персонажа", "позови", "следующий персонаж"};
    for (const auto& item : all_locked()) ap.vocabulary.push_back(item.name);
}

json::Value LivePersonasPlugin::apply_active(std::map<std::string, json::Value>& settings, bool do_greet,
                                             bool visuals) {
    AssistantProfile ap;
    std::string greeting;
    std::string id;
    std::string name;
    std::string voice;
    std::string face;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const personas::Persona* p = find_active_locked();
        if (!p) {
            Value err = Value::make_obj();
            err["ok"] = Value::make_bool(false);
            err["error"] = Value::make_str("persona not found");
            return err;
        }
        id = p->id;
        name = p->name;
        voice = p->voice_name;
        face = face_override_.empty() ? p->face_style : face_override_;
        greeting = p->greeting;
        build_profile_locked(*p, ap);
        settings["activePersona"] = Value::make_str(id);
    }
    // Host calls must never run under the plugin mutex (they take manager locks).
    if (host_.apply_assistant_profile) host_.apply_assistant_profile(ap);
    // The persona's face stays on the screen in every dialog, not only for the greeting shot.
    if (host_.face_style) host_.face_style(face);
    if (visuals && host_.led_animation) host_.led_animation(personas::face_scene(face), 8000);
    if (do_greet && host_.greet) host_.greet(greeting);
    Value out = Value::make_obj();
    out["ok"] = Value::make_bool(true);
    out["active"] = Value::make_str(id);
    out["name"] = Value::make_str(name);
    out["voiceName"] = Value::make_str(voice);
    out["greeting"] = Value::make_str(greeting);
    out["faceStyle"] = Value::make_str(face);
    return out;
}

json::Value LivePersonasPlugin::select_persona(const std::string& query, bool apply_visuals, bool do_greet,
                                               std::map<std::string, json::Value>& settings) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        const personas::Persona* p = find_locked(query);
        if (!p) {
            Value out = Value::make_obj();
            out["ok"] = Value::make_bool(false);
            out["error"] = Value::make_str("unknown persona: " + query);
            return out;
        }
        active_id_ = p->id;
        face_override_.clear();
    }
    return apply_active(settings, do_greet, apply_visuals);
}

bool LivePersonasPlugin::on_init(const std::map<std::string, json::Value>& settings, bool enabled) {
    json::Value custom_arr;
    const bool have_custom = host_.kv_get && host_.kv_get("personas", custom_arr) && custom_arr.is_arr();
    bool was_enabled = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        enabled_ = enabled;
        was_enabled = enabled;
        human_speech_ = setting_bool(settings, "humanSpeech", true);
        affective_ = setting_bool(settings, "affectiveDialog", true);
        session_memory_ = setting_bool(settings, "sessionMemory", true);
        keep_wake_ = setting_bool(settings, "keepWakeWordOnSwitch", true);
        follow_up_ = std::clamp(setting_int(settings, "followUpSec", 8), 4, 18);
        active_id_ = setting_str(settings, "activePersona", "alice_live");
        if (have_custom) load_custom_from(custom_arr);
    }
    if (host_.subscribe) {
        host_.subscribe("assistant.transcript", [this](const json::Value& payload) { on_transcript(payload); });
    }
    // After a reboot the plugin must restore the runtime profile before the assistant starts.
    if (was_enabled) {
        std::map<std::string, json::Value> dummy;
        json::Value applied = apply_active(dummy, /*do_greet=*/false, /*visuals=*/false);
        if (!applied.get("ok") || !applied.get("ok")->as_bool(false)) {
            LOGW("LivePersonas", "Startup profile restore failed for '%s'", active_id_.c_str());
        }
    }
    LOGI("LivePersonas", "Init: enabled=%d active=%s custom=%zu memory=%d", enabled ? 1 : 0, active_id_.c_str(),
         custom_.size(), session_memory_ ? 1 : 0);
    return true;
}

bool LivePersonasPlugin::on_set_enabled(bool enabled, std::string& out_error) {
    std::map<std::string, json::Value> dummy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        enabled_ = enabled;
    }
    if (!enabled) {
        if (host_.clear_assistant_profile) host_.clear_assistant_profile();
        if (host_.face_style) host_.face_style("");
        if (host_.led_indicator) host_.led_indicator("");
        LOGI("LivePersonas", "Disabled: assistant profile cleared, LED face released");
        return true;
    }
    Value r = apply_active(dummy, false, true);
    if (!r.get("ok") || !r.get("ok")->as_bool(false)) {
        out_error = "failed to apply persona";
        return false;
    }
    return true;
}

bool LivePersonasPlugin::on_settings_changed(std::map<std::string, json::Value>& io_settings, std::string& out_error) {
    std::string prev_active;
    bool was_enabled = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prev_active = active_id_;
        was_enabled = enabled_;
        human_speech_ = setting_bool(io_settings, "humanSpeech", human_speech_);
        affective_ = setting_bool(io_settings, "affectiveDialog", affective_);
        session_memory_ = setting_bool(io_settings, "sessionMemory", session_memory_);
        keep_wake_ = setting_bool(io_settings, "keepWakeWordOnSwitch", keep_wake_);
        follow_up_ = std::clamp(setting_int(io_settings, "followUpSec", follow_up_), 4, 18);
        const std::string wanted = setting_str(io_settings, "activePersona", active_id_);
        if (find_locked(wanted)) active_id_ = wanted;
        io_settings["activePersona"] = Value::make_str(active_id_);
        io_settings["humanSpeech"] = Value::make_bool(human_speech_);
        io_settings["affectiveDialog"] = Value::make_bool(affective_);
        io_settings["sessionMemory"] = Value::make_bool(session_memory_);
        io_settings["keepWakeWordOnSwitch"] = Value::make_bool(keep_wake_);
        io_settings["followUpSec"] = Value::make_int(follow_up_);
    }
    if (was_enabled) {
        Value r = apply_active(io_settings, false, false);
        if (!r.get("ok") || !r.get("ok")->as_bool(false)) {
            out_error = "active persona is invalid";
            return false;
        }
    }
    (void)prev_active;
    return true;
}

json::Value LivePersonasPlugin::on_action(const std::string& action_id, const json::Value& args,
                                          std::map<std::string, json::Value>& settings) {
    Value out = Value::make_obj();
    if (action_id == "select") {
        std::string query = args.get("persona") ? args.get("persona")->as_str() : "";
        if (query.empty() && args.get("id")) query = args.get("id")->as_str();
        if (query.empty()) query = setting_str(settings, "activePersona", active_id_);
        const bool visuals = args.get("applyVisuals") ? args.get("applyVisuals")->as_bool(true) : true;
        const bool do_greet = args.get("greet") ? args.get("greet")->as_bool(true) : false;
        return select_persona(query, visuals, do_greet, settings);
    }
    if (action_id == "next_persona") {
        std::string next;
        {
            std::lock_guard<std::mutex> lk(mu_);
            std::vector<personas::Persona> all = all_locked();
            size_t idx = 0;
            for (size_t i = 0; i < all.size(); ++i) {
                if (all[i].id == active_id_) {
                    idx = i;
                    break;
                }
            }
            next = all[(idx + 1) % all.size()].id;
            active_id_ = next;
        }
        return apply_active(settings, true, true);
    }
    if (action_id == "preview") {
        std::string voice = args.get("voice") ? args.get("voice")->as_str() : "";
        // Keep preview text short and valid UTF-8 for the active voice backend.
        std::string text = utf8_prefix(args.get("text") ? args.get("text")->as_str() : "", 400);
        if (voice.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            const auto* p = find_active_locked();
            if (p) {
                voice = p->voice_name;
                if (text.empty()) text = p->greeting;
            }
        }
        const bool ok = host_.preview_voice && host_.preview_voice(personas::canonical_voice(voice, voice), text);
        out["ok"] = Value::make_bool(ok);
        if (!ok) out["error"] = Value::make_str("preview unavailable");
        return out;
    }
    if (action_id == "greet") {
        std::string greeting;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const auto* p = find_active_locked();
            if (p) greeting = p->greeting;
        }
        const bool ok = !greeting.empty() && host_.greet && host_.greet(greeting);
        out["ok"] = Value::make_bool(ok);
        if (!ok) out["error"] = Value::make_str("greet unavailable");
        return out;
    }
    if (action_id == "reset") {
        {
            std::lock_guard<std::mutex> lk(mu_);
            custom_.clear();
            active_id_ = "alice_live";
        }
        persist_custom();
        settings["activePersona"] = Value::make_str("alice_live");
        return apply_active(settings, false, true);
    }
    if (action_id == "save_persona") {
        const json::Value* src = args.get("persona");
        if (!src || !src->is_obj()) src = &args;
        personas::Persona p;
        std::string err;
        if (!personas::persona_from_json(*src, p, err)) {
            out["ok"] = Value::make_bool(false);
            out["error"] = Value::make_str(err);
            return out;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& b : personas::builtin_personas()) {
                if (b.id == p.id) p.id += "_custom";
            }
            bool replaced = false;
            for (auto& c : custom_) {
                if (c.id == p.id) {
                    c = p;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                if (custom_.size() >= 20) {
                    out["ok"] = Value::make_bool(false);
                    out["error"] = Value::make_str("limit of 20 custom personas reached");
                    return out;
                }
                custom_.push_back(p);
            }
            active_id_ = p.id;
        }
        persist_custom();
        settings["activePersona"] = Value::make_str(p.id);
        return apply_active(settings, false, true);
    }
    if (action_id == "delete_persona") {
        const std::string id = args.get("id") ? args.get("id")->as_str() : "";
        if (id.empty()) {
            out["ok"] = Value::make_bool(false);
            out["error"] = Value::make_str("id is required");
            return out;
        }
        bool removed = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto it = custom_.begin(); it != custom_.end(); ++it) {
                if (it->id == id) {
                    custom_.erase(it);
                    removed = true;
                    break;
                }
            }
            if (removed && active_id_ == id) active_id_ = "alice_live";
        }
        if (!removed) {
            out["ok"] = Value::make_bool(false);
            out["error"] = Value::make_str("custom persona not found");
            return out;
        }
        persist_custom();
        settings["activePersona"] = Value::make_str(active_id_);
        return apply_active(settings, false, false);
    }
    if (action_id == "set_face") {
        const std::string style = args.get("style") ? args.get("style")->as_str() : "classic";
        return set_face(style);
    }
    if (action_id == "memory_clear") {
        std::lock_guard<std::mutex> lk(mu_);
        memory_.clear();
        memory_dirty_ = true;
        out["ok"] = Value::make_bool(true);
        return out;
    }
    if (action_id == "set_toggles") {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (args.get("humanSpeech")) human_speech_ = args.get("humanSpeech")->as_bool(true);
            if (args.get("affectiveDialog")) affective_ = args.get("affectiveDialog")->as_bool(true);
            if (args.get("sessionMemory")) session_memory_ = args.get("sessionMemory")->as_bool(true);
            if (args.get("keepWakeWordOnSwitch")) keep_wake_ = args.get("keepWakeWordOnSwitch")->as_bool(true);
            if (args.get("followUpSec")) follow_up_ = std::clamp(args.get("followUpSec")->as_int(8), 4, 18);
            settings["humanSpeech"] = Value::make_bool(human_speech_);
            settings["affectiveDialog"] = Value::make_bool(affective_);
            settings["sessionMemory"] = Value::make_bool(session_memory_);
            settings["keepWakeWordOnSwitch"] = Value::make_bool(keep_wake_);
            settings["followUpSec"] = Value::make_int(follow_up_);
        }
        return apply_active(settings, false, false);
    }
    out["ok"] = Value::make_bool(false);
    out["error"] = Value::make_str("unknown action: " + action_id);
    return out;
}

json::Value LivePersonasPlugin::on_tool(const std::string& tool_name, const json::Value& args,
                                        std::map<std::string, json::Value>& settings) {
    Value out = Value::make_obj();
    if (tool_name == "switch_persona") {
        const std::string q = args.get("persona") ? args.get("persona")->as_str() : "";
        const bool visuals = args.get("apply_visuals") ? args.get("apply_visuals")->as_bool(true) : true;
        Value r = select_persona(q, visuals, true, settings);
        if (r.get("ok") && r.get("ok")->as_bool(false)) {
            r["spoken"] = Value::make_str("Теперь с тобой " + r["name"].as_str() + ".");
        }
        return r;
    }
    if (tool_name == "list_personas") {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<personas::Persona> all = all_locked();
        Value arr = Value::make_arr();
        for (const auto& p : all) {
            Value o = Value::make_obj();
            o["id"] = Value::make_str(p.id);
            o["name"] = Value::make_str(p.name);
            o["voiceName"] = Value::make_str(p.voice_name);
            o["builtin"] = Value::make_bool(p.builtin);
            arr.push(std::move(o));
        }
        out["ok"] = Value::make_bool(true);
        out["active"] = Value::make_str(active_id_);
        out["personas"] = std::move(arr);
        return out;
    }
    if (tool_name == "set_face_style") {
        const std::string style = args.get("style") ? args.get("style")->as_str() : "classic";
        return set_face(style);
    }
    out["ok"] = Value::make_bool(false);
    out["error"] = Value::make_str("unknown tool: " + tool_name);
    return out;
}

json::Value LivePersonasPlugin::set_face(const std::string& style) {
    Value out = Value::make_obj();
    if (!is_known_face_style(style)) {
        out["ok"] = Value::make_bool(false);
        out["error"] = Value::make_str("unknown face style: " + style);
        return out;
    }
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        face_override_ = style;  // until the next persona switch
        enabled = enabled_;
    }
    if (enabled && host_.face_style) host_.face_style(style);
    const bool ok = host_.led_animation && host_.led_animation(personas::face_scene(style), 6000);
    out["ok"] = Value::make_bool(ok);
    out["faceStyle"] = Value::make_str(style);
    return out;
}

json::Value LivePersonasPlugin::get_runtime_json() const {
    std::lock_guard<std::mutex> lk(mu_);
    Value rt = Value::make_obj();
    rt["enabled"] = Value::make_bool(enabled_);
    rt["activePersona"] = Value::make_str(active_id_);
    rt["humanSpeech"] = Value::make_bool(human_speech_);
    rt["affectiveDialog"] = Value::make_bool(affective_);
    rt["sessionMemory"] = Value::make_bool(session_memory_);
    rt["keepWakeWordOnSwitch"] = Value::make_bool(keep_wake_);
    rt["followUpSec"] = Value::make_int(follow_up_);
    const auto* active = find_active_locked();
    if (active) {
        rt["activeName"] = Value::make_str(active->name);
        rt["activeVoice"] = Value::make_str(active->voice_name);
        rt["activeFace"] = Value::make_str(active->face_style);
        rt["activeColor"] = Value::make_str(active->ring_color);
    }
    rt["personas"] = persona_list_json(all_locked());
    rt["voices"] = personas::voices_json();
    rt["memoryCount"] = Value::make_int(static_cast<int64_t>(memory_.size()));
    rt["customCount"] = Value::make_int(static_cast<int64_t>(custom_.size()));
    return rt;
}

void LivePersonasPlugin::on_transcript(const json::Value& payload) {
    if (!payload.is_obj()) return;
    const auto* role = payload.get("role");
    const auto* text = payload.get("text");
    if (!role || !text || !text->is_str()) return;
    const std::string t = text->as_str();
    if (t.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (!enabled_ || !session_memory_) return;
    memory_.emplace_back(now_ms(), role->as_str() + ": " + utf8_prefix(t, 200));
    memory_dirty_ = true;
    while (memory_.size() > 10) memory_.pop_front();
    size_t total = 0;
    for (const auto& item : memory_) total += item.second.size();
    while (total > 1800 && !memory_.empty()) {
        total -= memory_.front().second.size();
        memory_.pop_front();
    }
}

void LivePersonasPlugin::on_tick(int64_t now_ms_value) {
    (void)now_ms_value;
    const int64_t now = now_ms();
    bool refresh = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        while (!memory_.empty() && now - memory_.front().first > 45 * 60 * 1000) {
            memory_.pop_front();
            memory_dirty_ = true;
        }
        if (enabled_ && session_memory_ && memory_dirty_ && now - last_memory_push_ms_ >= 5000) {
            refresh = true;
            last_memory_push_ms_ = now;
        }
    }
    if (!refresh) return;
    // Only between dialogs: applying a profile during a live session would restart it.
    if (host_.assistant_state) {
        const json::Value st = host_.assistant_state();
        if (const auto* a = st.get("active"); a && a->as_bool(false)) return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        memory_dirty_ = false;
    }
    std::map<std::string, json::Value> scratch;
    apply_active(scratch, /*do_greet=*/false, /*visuals=*/false);
}

} // namespace openstation
