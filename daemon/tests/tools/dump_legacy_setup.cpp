// Golden harness for the Gemini Live setup builder.
//
// Compiles the LEGACY AssistantManager::build_setup_json (verbatim snapshot in
// legacy_setup_snapshot.inc) next to the extracted assistant_catalog functions
// compares every legacy field after explicitly checking/projecting only the
// approved catalog additions; the frozen snapshot is unchanged. For fixed
// configs, clock and callback stand-ins, all remaining JSON must match. When a path is given,
// the new output of the default variant is written there as the golden file.
//
// Build & run (from the repo root):
//   python -m ziglang c++ -std=c++17 -O1 -I daemon/src -I daemon/third_party/mbedtls/include \
//       daemon/tests/tools/dump_legacy_setup.cpp daemon/src/assistant/assistant_catalog.cpp \
//       -o <exe>
//   <exe> daemon/tests/golden/gemini_setup_default.json   -> prints GOLDEN OK
// zig's -O1 defines NDEBUG, which would turn every assert below into a no-op.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "assistant/assistant_catalog.hpp"
#include "assistant/music_reply_policy.hpp"
#include "assistant/information_policy.hpp"
#include "assistant/assistant_personalization.hpp"
#include "assistant/assistant_voices.hpp"
#include "config.hpp"
#include "utils/json_min.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <utility>
#include <string>
#include <set>
#include <vector>

namespace openstation {
namespace {

namespace legacy_setup {

// Fixed stand-ins for everything the legacy member function read from its
// surroundings (AssistantCallbacks fields and the system clock).
static const char* const kRuntimeCtx =
    "Текущее состояние колонки:\n"
    "- Местоположение: Казань (указано вручную)\n"
    "- Голос: Puck; стиль часов: classic; стиль визуализатора: pulse_bars\n"
    "- Сейчас играет: Яндекс Музыка — Моя волна\n";
static const char* const kPluginInstr =
    "Дополнительно доступны инструменты плагинов: plugin_my_tool.";
// 2025-01-01 12:00:00 UTC — mid-day so the date is stable in every time zone.
static const std::time_t kFixedNow = 1735732800;

json::Value g_plugin_tools = json::Value::make_arr();

// Callable members so the legacy `if (cb_.get_x)` truthiness test and the call
// both behave exactly as with the real AssistantCallbacks.
struct LegacyCallbacks {
    std::function<std::string()> get_runtime_context = [] { return std::string(kRuntimeCtx); };
    std::function<std::string()> get_plugin_instructions = [] { return std::string(kPluginInstr); };
    std::function<json::Value()> get_plugin_tools = [] { return g_plugin_tools; };
};
LegacyCallbacks cb_;

// AssistantManager::personalize_system_prompt (assistant_manager.cpp @ f6af389)
static std::string personalize_system_prompt(std::string custom_sp,
                                             const std::string& raw_name,
                                             bool is_male_voice) {
    return personalize_assistant_system_prompt(std::move(custom_sp), raw_name, is_male_voice);
}

static std::time_t legacy_fixed_now() { return kFixedNow; }

#if defined(_WIN32)
// localtime_r is POSIX-only; Windows hosts get the equivalent localtime_s.
// (Defined only here: where the POSIX function exists, the snapshot calls it directly.)
static int localtime_r(const std::time_t* t, struct tm* out) {
    return localtime_s(out, t) == 0 ? 0 : 1;
}
#endif

json::Value legacy_build_setup_json(const AssistantConfig& c, bool announcement, bool manual_activity);

#include "legacy_setup_snapshot.inc"

} // namespace legacy_setup

struct Variant {
    const char* label;
    AssistantConfig cfg;
    bool announcement = false;
    bool manual_activity = false;
    bool with_plugin_tool = false;
    bool is_golden = false;
};

std::string first_diff(const std::string& a, const std::string& b) {
    size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) ++i;
    const size_t from = i > 60 ? i - 60 : 0;
    std::string s = "first difference at byte " + std::to_string(i) +
                    " (legacy " + std::to_string(a.size()) + " B, new " + std::to_string(b.size()) + " B)\n";
    s += "  legacy: ..." + a.substr(from, i - from + 60) + "\n";
    s += "  new:    ..." + b.substr(from, i - from + 60) + "\n";
    return s;
}

json::Value stub_plugin_tool() {
    json::Value td = json::Value::make_obj();
    td["name"] = json::Value::make_str("plugin_my_tool");
    td["description"] = json::Value::make_str("Stub plugin tool declaration appended after the built-ins");
    td["behavior"] = json::Value::make_str("BLOCKING");
    json::Value schema = json::Value::make_obj();
    schema["type"] = json::Value::make_str("OBJECT");
    json::Value props = json::Value::make_obj();
    json::Value q = json::Value::make_obj();
    q["type"] = json::Value::make_str("STRING");
    q["description"] = json::Value::make_str("Parameter");
    props["query"] = std::move(q);
    schema["properties"] = std::move(props);
    json::Value req = json::Value::make_arr();
    req.push(json::Value::make_str("query"));
    schema["required"] = std::move(req);
    td["parameters"] = std::move(schema);
    return td;
}

// Explicitly approved additions to the old setup contract. This literal is kept
// independent of the builder: an unrelated prompt change must still fail parity.
constexpr const char* kIntentionalCapabilitiesAddition =
    "\n- Интернет-радио: radio_control(play, query) выбирает станцию/жанр; пустой query — последнюю/избранную. "
    "next/prev переключают станции, stop останавливает радио, open открывает его экран.\n"
    "- Home Assistant: сначала ha_get_states для реальных устройств и состояний, затем ha_call_service для управления. "
    "Встроенный Zigbee: zigbee_list_devices, zigbee_control и zigbee_permit_join для сопряжения.\n"
    "- Spotify: при явно названном сервисе service=spotify. kind задаёт track/album/playlist; "
    "queue_query добавляет в очередь; podcast=true выбирает подкаст; trackTitle и artist сохраняют точные названия. "
    "Ссылку передавай в query целиком; сохраняй слова «мой плейлист» для личных плейлистов. "
    "Не утверждай, что воспроизведение началось, если результат сообщает только открытие приложения.\n";

const std::set<std::string> kAddedToolNames = {
    "radio_control", "ha_get_states", "ha_call_service",
    "zigbee_list_devices", "zigbee_control", "zigbee_permit_join"
};

std::set<std::string> checked_strings(const json::Value& values) {
    assert(values.is_arr());
    std::set<std::string> result;
    for (const auto& value : values.arr_val) {
        assert(value.is_str() && result.insert(value.as_str()).second);
    }
    return result;
}

const json::Value& catalog_function(const json::Value& decls, const char* name) {
    assert(decls.is_arr());
    for (const auto& fn : decls.arr_val) {
        if (fn.get("name") && fn.get("name")->as_str() == name) return fn;
    }
    assert(false && "missing required tool");
    static const json::Value absent;
    return absent;
}

const json::Value& catalog_properties(const json::Value& fn) {
    assert(fn.get("parameters") && fn.get("parameters")->is_obj());
    const auto& schema = *fn.get("parameters");
    assert(schema.get("type") && schema.get("type")->as_str() == "OBJECT");
    assert(schema.get("properties") && schema.get("properties")->is_obj());
    return *schema.get("properties");
}

void expect_properties(const json::Value& fn,
                       std::initializer_list<std::pair<const char*, const char*>> fields,
                       std::initializer_list<const char*> required) {
    const auto& props = catalog_properties(fn);
    assert(props.obj_val.size() == fields.size());
    for (const auto& field : fields) {
        const auto* prop = props.get(field.first);
        assert(prop && prop->is_obj() && prop->get("type"));
        assert(prop->get("type")->as_str() == field.second);
        assert(prop->get("description") && !prop->get("description")->as_str().empty());
    }
    std::set<std::string> expected;
    for (const char* key : required) expected.insert(key);
    const auto* actual = fn.get("parameters")->get("required");
    if (expected.empty()) assert(!actual);
    else assert(actual && checked_strings(*actual) == expected);
}

void expect_enum(const json::Value& props, const char* name,
                 std::initializer_list<const char*> ids) {
    assert(props.get(name) && props.get(name)->get("enum"));
    std::set<std::string> expected;
    for (const char* id : ids) expected.insert(id);
    assert(checked_strings(*props.get(name)->get("enum")) == expected);
}

void assert_catalog_contract(const json::Value& decls, bool agent,
                             const char* provider, bool plugin) {
    // Independent union, rather than a count or a comparison to voices_for()/the builder.
    std::set<std::string> expected = {
        "web_search", "get_weather", "fetch_url", "http_request", "get_device_status",
        "system_info", "device_power", "bluetooth_control", "set_volume", "set_eq_preset",
        "set_assistant_voice", "set_assistant_name", "set_styles", "set_location", "manage_memory",
        "set_audio_route", "play_sound", "set_mic_mute", "set_mic_sensitivity", "set_led_ring",
        "set_led_screen", "show_screen_banner", "manage_timer", "tv_hdmi_cec", "remote_control",
        "find_remote", "setup_remote", "type_text", "music_control", "manage_apps", "mqtt_publish",
        "draw_led_icon", "stop_assistant", "radio_control", "ha_get_states", "ha_call_service",
        "zigbee_list_devices", "zigbee_control", "zigbee_permit_join"
    };
    if (agent) { expected.insert("shell_exec"); expected.insert("adb_exec"); }
    if (plugin) expected.insert("plugin_my_tool");
    std::set<std::string> actual;
    assert(decls.is_arr());
    for (const auto& fn : decls.arr_val) {
        assert(fn.get("name") && actual.insert(fn.get("name")->as_str()).second);
        assert(fn.get("description") && !fn.get("description")->as_str().empty());
        assert(fn.get("behavior") && fn.get("behavior")->as_str() == "BLOCKING");
    }
    assert(actual == expected);
    if (plugin) assert(decls.arr_val.back().dump(-1) == stub_plugin_tool().dump(-1));

    const auto& radio = catalog_function(decls, "radio_control");
    expect_properties(radio, {{"action", "STRING"}, {"query", "STRING"}, {"url", "STRING"},
                            {"open_ui", "BOOLEAN"}}, {"action"});
    expect_enum(catalog_properties(radio), "action", {"play", "search", "pause", "stop", "next", "prev", "list", "open"});
    expect_properties(catalog_function(decls, "ha_get_states"),
                      {{"domain", "STRING"}, {"query", "STRING"}}, {});
    expect_properties(catalog_function(decls, "ha_call_service"),
                      {{"domain", "STRING"}, {"service", "STRING"}, {"entity_id", "STRING"},
                       {"brightness_pct", "INTEGER"}, {"temperature", "NUMBER"}, {"data_json", "STRING"}},
                      {"domain", "service", "entity_id"});
    assert(!catalog_function(decls, "zigbee_list_devices").get("parameters"));
    const auto& zigbee = catalog_function(decls, "zigbee_control");
    expect_properties(zigbee, {{"device", "STRING"}, {"command", "STRING"}, {"value", "INTEGER"}},
                      {"device", "command"});
    expect_enum(catalog_properties(zigbee), "command", {"on", "off", "toggle", "brightness", "color_temp", "target_temp", "hvac_mode", "identify", "refresh"});
    expect_properties(catalog_function(decls, "zigbee_permit_join"), {{"seconds", "INTEGER"}}, {"seconds"});
    expect_enum(catalog_properties(catalog_function(decls, "set_led_screen")), "mode",
                {"off", "clock", "text", "spectrum", "snake", "face"});

    expect_enum(catalog_properties(catalog_function(decls, "manage_timer")), "action",
                {"set", "list", "cancel", "stop"});
    const auto& music = catalog_function(decls, "music_control");
    expect_properties(music, {{"action", "STRING"}, {"kind", "STRING"}, {"query", "STRING"},
                             {"podcast", "BOOLEAN"}, {"trackTitle", "STRING"}, {"artist", "STRING"},
                             {"mood", "STRING"}, {"open_ui", "BOOLEAN"}, {"service", "STRING"},
                             {"seconds", "INTEGER"}, {"position_sec", "INTEGER"}, {"mode", "STRING"}}, {"action"});
    const auto& music_props = catalog_properties(music);
    expect_enum(music_props, "action", {"play_my_wave", "play_query", "queue_query", "play_pause", "play", "pause",
                                      "stop", "next", "prev", "like", "dislike", "play_liked", "open", "seek", "status", "shuffle", "shuffle_on", "shuffle_off"});
    expect_enum(music_props, "kind", {"track", "album", "playlist"});
    expect_enum(music_props, "mood", {"any", "energetic", "fun", "calm", "sad"});
    expect_enum(music_props, "mode", {"absolute", "relative"});
    assert(music_props.get("query")->get("description")->as_str() ==
           "Catalog search terms in their original spelling or the full Spotify URI. "
           "Keep the words «мой плейлист» when the user asks for one of their own "
           "playlists (e.g. «мой плейлист Дорога»)");
    const auto& voice_props = catalog_properties(catalog_function(decls, "set_assistant_voice"));
    if (std::string(provider) == "openai") {
        expect_enum(voice_props, "voice", {"alloy", "ash", "ballad", "coral", "echo", "sage", "shimmer", "verse", "marin", "cedar"});
    } else {
        assert(std::string(provider) == "gemini");
        expect_enum(voice_props, "voice", {"Leda", "Aoede", "Sulafat", "Kore", "Zephyr", "Autonoe", "Callirrhoe",
                    "Despina", "Achernar", "Erinome", "Gacrux", "Laomedeia", "Pulcherrima", "Vindemiatrix",
                    "Charon", "Puck", "Algenib", "Zubenelgenubi", "Sadachbia", "Fenrir", "Orus", "Achird",
                    "Algieba", "Alnilam", "Enceladus", "Iapetus", "Rasalgethi", "Sadaltager", "Schedar", "Umbriel"});
    }
}

void remove_enum_id(json::Value& property, const char* id) {
    auto& values = property["enum"].arr_val;
    const auto before = values.size();
    values.erase(std::remove_if(values.begin(), values.end(), [&](const json::Value& v) {
        return v.as_str() == id;
    }), values.end());
    assert(values.size() + 1 == before);
}

// By-value projection removes only reviewed changes. Every other legacy byte
// remains protected by the frozen snapshot, including provider-independent tools.
json::Value project_known_additions(json::Value fresh) {
    auto& text = fresh["setup"]["systemInstruction"]["parts"].arr_val[0]["text"];
    std::string prompt = text.as_str();
    const auto at = prompt.find(kIntentionalCapabilitiesAddition);
    assert(at != std::string::npos);
    prompt.erase(at, std::string(kIntentionalCapabilitiesAddition).size());
    assert(prompt.find(kIntentionalCapabilitiesAddition) == std::string::npos);
    constexpr const char* kPlayerAndAlarmInstructions =
        "Указывай оригинальное написание треков и артистов, русские имена и группы пиши кириллицей. "
        "Избранное, любимые треки или «мне нравится» как название подборки -> play_liked. "
        "Для перемотки используй seek с относительным seconds (назад со знаком минус) или абсолютным position_sec, в начало -> position_sec=0. "
        "Если звенит таймер или будильник и пользователь просит остановить звонок, используй manage_timer(action=\"stop\"). ";
    const auto player_at = prompt.find(kPlayerAndAlarmInstructions);
    assert(player_at != std::string::npos);
    prompt.erase(player_at, std::string(kPlayerAndAlarmInstructions).size());
    text = json::Value::make_str(prompt);
    // Check the 2.0 additions and ordering before projecting back to legacy vocabulary.
    auto& transcription = fresh["setup"]["inputAudioTranscription"];
    assert(transcription["customVocabulary"].dump(-1) == transcription["adaptationPhrases"].dump(-1));
    auto& phrases = transcription["adaptationPhrases"].arr_val;
    auto remove_after = [&](const char* prior, const char* word) {
        auto it = std::find_if(phrases.begin(), phrases.end(), [word](const auto& v) { return v.as_str() == word; });
        assert(it != phrases.begin() && it != phrases.end() && (it-1)->as_str() == prior);
        phrases.erase(it);
    };
    remove_after("мне нравится", "любимые треки");
    remove_after("избранное", "мне нравится");
    remove_after("Моя волна", "избранное");
    remove_after("останови таймер", "выключи будильник");
    remove_after("выключи таймер", "останови таймер");
    remove_after("поставь", "выключи таймер");
    remove_after("включи", "поставь");
    remove_after("стоп", "хватит");
    remove_after("песня", "музыка");
    remove_after("трек", "песня");
    phrases.push_back(json::Value::make_str("песня"));
    phrases.push_back(json::Value::make_str("музыка"));
    transcription["customVocabulary"] = transcription["adaptationPhrases"];
    if (!fresh["setup"].get("tools")) return fresh; // Announcements have no declarations.
    for (auto& tool : fresh["setup"]["tools"].arr_val) {
        if (!tool.get("functionDeclarations")) continue;
        auto& functions = tool["functionDeclarations"].arr_val;
        for (auto& fn : functions) {
            const auto name = fn.get("name")->as_str();
            if (name == "set_led_screen") remove_enum_id(fn["parameters"]["properties"]["mode"], "face");
            if (name == "manage_timer") {
                auto& action = fn["parameters"]["properties"]["action"];
                remove_enum_id(action, "stop");
                action["description"] = json::Value::make_str("Timer action");
            }
            if (name == "music_control") {
                auto& props = fn["parameters"]["properties"];
                for (const char* id : {"queue_query", "shuffle", "shuffle_on", "shuffle_off"})
                    remove_enum_id(props["action"], id);
                assert(props.obj_val.erase("position_sec") == 1);
                props["seconds"]["description"] = json::Value::make_str("Seek position/offset in seconds when action=seek");
                for (const char* field : {"kind", "podcast", "trackTitle", "artist"}) assert(props.obj_val.erase(field) == 1);
                props["query"]["description"] = json::Value::make_str("Search query (track title, artist, album) when action='play_query'");
            }
            if (name == "set_assistant_voice") {
                json::Value original = json::Value::make_arr();
                for (const char* id : {"Aoede", "Kore", "Leda", "Zephyr", "Puck", "Charon", "Fenrir", "Orus"}) {
                    original.push(json::Value::make_str(id));
                }
                fn["parameters"]["properties"]["voice"]["enum"] = std::move(original);
            }
        }
        const auto before = functions.size();
        functions.erase(std::remove_if(functions.begin(), functions.end(), [](const json::Value& fn) {
            return kAddedToolNames.count(fn.get("name")->as_str()) != 0;
        }), functions.end());
        assert(functions.size() + kAddedToolNames.size() == before);
    }
    return fresh;
}


// New pipeline: the exact call sequence the session worker will use.
json::Value new_setup(const AssistantConfig& c,
                      bool announcement,
                      bool manual_activity,
                      const json::Value& plugin_tools) {
    const bool male = is_male_voice(c.voice_name, "gemini");
    const std::string sys_text = build_system_prompt_text(c, male, legacy_setup::kRuntimeCtx,
                                                          legacy_setup::kPluginInstr, legacy_setup::kFixedNow);
    const json::Value decls = build_tool_decls(c, "gemini", plugin_tools);
    return build_gemini_setup(c, announcement, manual_activity, sys_text, decls);
}

} // namespace
} // namespace openstation

int main(int argc, char** argv) {
    using namespace openstation;
    std::setvbuf(stdout, nullptr, _IONBF, 0); // keep the report visible if a check aborts
    const char* golden_path = argc > 1 ? argv[1] : nullptr;

    AssistantConfig fixed; // defaults + the non-default fields from the task
    fixed.name = "Джарвис";
    fixed.voice_name = "Puck";
    fixed.google_search = true;
    fixed.agent_mode = true;
    fixed.vad_silence_ms = 900;
    fixed.memory_notes = {"Любит рок-музыку", "Город: Казань"};

    AssistantConfig stock = AssistantConfig();

    AssistantConfig female = AssistantConfig(); // female voice, no search, no agent mode, remote VAD
    female.name = "  ";                        // blank name -> Алиса
    female.voice_name = "Aoede";
    female.google_search = false;
    female.agent_mode = false;

    AssistantConfig blank_voice = AssistantConfig(); // empty voice -> Aoede in speechConfig
    blank_voice.voice_name = "";

    std::vector<Variant> variants = {
        {"default  (announcement=false, manual_activity=false)", fixed, false, false, false, true},
        {"announce (announcement=true)", fixed, true, false, false, false},
        {"remote   (manual_activity=true)", fixed, false, true, false, false},
        {"plugin   (one plugin tool appended)", fixed, false, false, true, false},
        {"stock    (defaults)", stock, false, false, false, false},
        {"female   (Алиса, Aoede, no search, no agent)", female, false, false, false, false},
        {"novoice  (empty voice_name)", blank_voice, false, false, false, false},
    };

    AssistantConfig alternate_model = fixed;
    alternate_model.gemini_model = "gemini-2.5-flash-native-audio-preview";
    variants.push_back({"configured Gemini model", alternate_model});
    AssistantConfig prefixed_model = fixed;
    prefixed_model.gemini_model = "models/gemini-2.5-flash-native-audio-preview";
    variants.push_back({"prefixed Gemini model", prefixed_model});
    AssistantConfig empty_model = fixed;
    empty_model.gemini_model.clear();
    variants.push_back({"empty Gemini model fallback", empty_model});

    int failures = 0;
    std::string golden;
    for (const Variant& v : variants) {
        json::Value plugin_tools = json::Value::make_arr();
        if (v.with_plugin_tool) plugin_tools.push(stub_plugin_tool());
        legacy_setup::g_plugin_tools = plugin_tools; // the legacy code reads the same stub

        json::Value legacy = legacy_setup::legacy_build_setup_json(v.cfg, v.announcement, v.manual_activity);
        // Intentional policy addition: retain byte parity for every other setup field.
        auto& legacy_text = legacy["setup"]["systemInstruction"]["parts"].arr_val[0]["text"];
        legacy_text = json::Value::make_str(legacy_text.as_str() + kMusicReplyInstructions + kInformationPolicy);
        // The common grounded search replaces the RSS implementation; other tools stay identical.
        if (legacy["setup"].get("tools")) {
            for (auto& tool : legacy["setup"]["tools"].arr_val) {
                if (!tool.get("functionDeclarations")) continue;
                for (auto& fn : tool["functionDeclarations"].arr_val) {
                    if (!fn.get("name") || fn.get("name")->as_str() != "web_search") continue;
                    fn["description"] = json::Value::make_str(kWebSearchDescription);
                    fn["parameters"]["properties"]["query"]["description"] = json::Value::make_str("Full user question for web search. Preserve the user's exact names and entities; do not guess translations or replace them.");
                }
            }
        }
        const json::Value fresh = new_setup(v.cfg, v.announcement, v.manual_activity, plugin_tools);
        std::string expected_model = v.cfg.gemini_model.empty() ? "gemini-3.8-live" : v.cfg.gemini_model;
        if (expected_model.rfind("models/", 0) != 0) expected_model = "models/" + expected_model;
        legacy["setup"]["model"] = json::Value::make_str(expected_model);
        const auto actual_catalog = build_tool_decls(v.cfg, "gemini", plugin_tools);
        assert_catalog_contract(actual_catalog, v.cfg.agent_mode, "gemini", v.with_plugin_tool);
        const json::Value projected = project_known_additions(fresh);
        const std::string a = legacy.dump(-1);
        const std::string b = projected.dump(-1);
        if (a != b) {
            std::printf("MISMATCH %s\n%s", v.label, first_diff(a, b).c_str());
            ++failures;
            continue;
        }
        if (v.is_golden) golden = fresh.dump(-1);
        std::printf("MATCH    %s (%zu bytes)\n", v.label, b.size());
    }

    // Envelope and expanded catalog assertions, independent of legacy remainder parity.
    {
        // Names of the functionDeclarations entry wherever it sits in tools[].
        auto decl_names = [](const json::Value& setup) {
            std::vector<std::string> names;
            for (const auto& t : setup.get("tools")->arr_val) {
                const json::Value* fd = t.get("functionDeclarations");
                if (!fd) continue;
                for (const auto& d : fd->arr_val) names.push_back(d.get("name") ? d.get("name")->as_str() : "");
            }
            return names;
        };
        auto has = [](const std::vector<std::string>& v, const char* n) {
            return std::find(v.begin(), v.end(), n) != v.end();
        };

        const json::Value fresh = new_setup(fixed, false, false, json::Value::make_arr());
        assert(fresh.is_obj() && fresh.obj_val.size() == 1 && fresh.get("setup") && fresh.get("setup")->is_obj());
        const json::Value* s = fresh.get("setup");
        assert(s->get("model")->as_str() == "models/gemini-3.8-live");
        assert(s->get("tools")->is_arr() && s->get("tools")->arr_val.size() == 2); // googleSearch + functionDeclarations
        assert(s->get("tools")->arr_val[0].get("googleSearch"));
        assert(s->get("realtimeInputConfig")->get("automaticActivityDetection")->get("silenceDurationMs")->as_int() == 900);
        const std::vector<std::string> names = decl_names(*s);
        assert(names.size() == 41); // Legacy 35 + radio/HA/Zigbee six-tool union
        assert(names.front() == "web_search" && names.back() == "zigbee_permit_join");
        assert(has(names, "shell_exec") && has(names, "adb_exec") && has(names, "set_assistant_voice"));
        for (const auto& d : s->get("tools")->arr_val[1].get("functionDeclarations")->arr_val) {
            assert(d.get("behavior") && d.get("behavior")->as_str() == "BLOCKING"); // thinking locked off
        }
        // Gemini union retains the original eight-id prefix and tool description
        for (const auto& d : s->get("tools")->arr_val[1].get("functionDeclarations")->arr_val) {
            if (d.get("name")->as_str() != "set_assistant_voice") continue;
            const json::Value& voice = *d.get("parameters")->get("properties")->get("voice");
            assert(voice.get("description")->as_str() == voice_tool_description("gemini"));
            assert(voice.get("enum")->arr_val.size() == 30);
            assert(voice.get("enum")->arr_val[0].as_str() == "Aoede" && voice.get("enum")->arr_val[7].as_str() == "Orus");
        }

        // announcement -> no tools at all; remote -> VAD disabled
        assert(!new_setup(fixed, true, false, json::Value::make_arr()).get("setup")->get("tools"));
        assert(new_setup(fixed, false, true, json::Value::make_arr())
                   .get("setup")->get("realtimeInputConfig")->get("automaticActivityDetection")->get("disabled")->as_bool());

        // no google search -> only functionDeclarations; no agent mode -> no shell/adb
        const json::Value f2 = new_setup(female, false, false, json::Value::make_arr());
        const json::Value* s2 = f2.get("setup");
        assert(s2->get("tools")->arr_val.size() == 1 && s2->get("tools")->arr_val[0].get("functionDeclarations"));
        const std::vector<std::string> names2 = decl_names(*s2);
        assert(names2.size() == 39 && !has(names2, "shell_exec") && !has(names2, "adb_exec"));
        assert(s2->get("realtimeInputConfig")->get("automaticActivityDetection")->get("silenceDurationMs")->as_int() == 900);

        // Plugin tools are appended after the full built-in union, verbatim
        const json::Value f3 = new_setup(fixed, false, false, [&] { json::Value a = json::Value::make_arr(); a.push(stub_plugin_tool()); return a; }());
        const std::vector<std::string> names3 = decl_names(*f3.get("setup"));
        assert(names3.size() == 42 && names3.back() == "plugin_my_tool");

        // Provider switch: only set_assistant_voice differs (10 OpenAI ids, table description).
        const json::Value g_decls = build_tool_decls(fixed, "gemini", json::Value::make_arr());
        const json::Value o_decls = build_tool_decls(fixed, "openai", json::Value::make_arr());
        assert(g_decls.arr_val.size() == o_decls.arr_val.size());
        assert_catalog_contract(g_decls, true, "gemini", false);
        assert_catalog_contract(o_decls, true, "openai", false);
        for (const char* provider : {"gemini", "openai"}) {
            auto c = fixed; c.mode = provider;
            const auto prompt = build_system_prompt_text(c, true, legacy_setup::kRuntimeCtx,
                legacy_setup::kPluginInstr, legacy_setup::kFixedNow);
            assert(prompt.find(kIntentionalCapabilitiesAddition) != std::string::npos);
            assert(prompt.find(kMusicReplyInstructions) != std::string::npos);
            assert(prompt.find(kInformationPolicy) != std::string::npos);
        }
        assert(new_setup(alternate_model, false, false, json::Value::make_arr()).get("setup")->get("model")->as_str()
               == "models/gemini-2.5-flash-native-audio-preview");
        assert(new_setup(prefixed_model, false, false, json::Value::make_arr()).get("setup")->get("model")->as_str()
               == "models/gemini-2.5-flash-native-audio-preview");
        assert(new_setup(empty_model, false, false, json::Value::make_arr()).get("setup")->get("model")->as_str()
               == "models/gemini-3.8-live");
        size_t voice_idx = g_decls.arr_val.size();
        for (size_t i = 0; i < g_decls.arr_val.size(); ++i) {
            if (g_decls.arr_val[i].get("name")->as_str() == "set_assistant_voice") voice_idx = i;
            else assert(g_decls.arr_val[i].dump(-1) == o_decls.arr_val[i].dump(-1));
        }
        assert(voice_idx < g_decls.arr_val.size());
        const json::Value& o_voice = *o_decls.arr_val[voice_idx].get("parameters")->get("properties")->get("voice");
        assert(o_voice.get("description")->as_str() == voice_tool_description("openai"));
        assert(o_voice.get("enum")->arr_val.size() == voices_for("openai").size());
        for (size_t i = 0; i < voices_for("openai").size(); ++i) {
            assert(o_voice.get("enum")->arr_val[i].as_str() == voices_for("openai")[i].id);
        }
        // Everything but the "voice" property is byte-identical between providers.
        json::Value g_fn = g_decls.arr_val[voice_idx];
        json::Value o_fn = o_decls.arr_val[voice_idx];
        g_fn["parameters"]["properties"].obj_val.erase("voice");
        o_fn["parameters"]["properties"].obj_val.erase("voice");
        assert(g_fn.dump(-1) == o_fn.dump(-1));
        // Gender helper routes by provider.
        assert(is_male_voice("Puck", "gemini") && !is_male_voice("Puck", "openai"));
        assert(is_male_voice("cedar", "openai") && !is_male_voice("marin", "openai"));
        assert(!is_male_voice("marin", nullptr));
    }

    if (golden_path) {
        FILE* f = std::fopen(golden_path, "wb");
        if (!f) {
            std::printf("cannot write %s\n", golden_path);
            return 2;
        }
        std::fwrite(golden.data(), 1, golden.size(), f);
        std::fputc('\n', f);
        std::fclose(f);
        std::printf("wrote %s (%zu bytes + newline)\n", golden_path, golden.size());
    }

    if (failures) {
        std::printf("GOLDEN FAILED (%d mismatch)\n", failures);
        return 1;
    }
    std::printf("GOLDEN OK\n");
    return 0;
}
