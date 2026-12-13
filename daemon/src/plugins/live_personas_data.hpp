#pragma once

// Pure data/logic for the live-personas plugin. Header-only so the daemon unit
// tests can cover voices, aliases and persona validation without the host.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "assistant/assistant_voices.hpp"
#include "hw/face_styles.hpp"
#include "utils/json_min.hpp"
#include "utils/text.hpp"

namespace openstation {
namespace personas {

struct VoiceInfo {
    const char* name;
    bool male;
    const char* description; // short Russian hint for the UI / voice matching
};

inline const std::array<VoiceInfo, 30>& all_voices() {
    static const std::array<VoiceInfo, 30> kVoiceList = {{
        // Female (14)
        {"Leda", false, "тёплый женский"},
        {"Aoede", false, "мягкий женский"},
        {"Sulafat", false, "нежный женский"},
        {"Kore", false, "звонкий женский"},
        {"Zephyr", false, "лёгкий женский"},
        {"Autonoe", false, "спокойный женский"},
        {"Callirrhoe", false, "глубокий женский"},
        {"Despina", false, "игривый женский"},
        {"Achernar", false, "ясный женский"},
        {"Erinome", false, "тихий женский"},
        {"Gacrux", false, "тёплый женский"},
        {"Laomedeia", false, "певучий женский"},
        {"Pulcherrima", false, "бархатный женский"},
        {"Vindemiatrix", false, "сдержанный женский"},
        // Male (16)
        {"Charon", true, "бархатный глубокий"},
        {"Puck", true, "энергичный весёлый"},
        {"Algenib", true, "хриплый грубый"},
        {"Zubenelgenubi", true, "свойский разговорный"},
        {"Sadachbia", true, "спокойный диктор"},
        {"Fenrir", true, "мощный низкий"},
        {"Orus", true, "диктор новостей"},
        {"Achird", true, "дружелюбный"},
        {"Algieba", true, "уверенный"},
        {"Alnilam", true, "ровный"},
        {"Enceladus", true, "глубокий"},
        {"Iapetus", true, "суховатый"},
        {"Rasalgethi", true, "тёплый мужской"},
        {"Sadaltager", true, "мягкий мужской"},
        {"Schedar", true, "нейтральный"},
        {"Umbriel", true, "загадочный"},
    }};
    return kVoiceList;
}

inline std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string normalize_text(const std::string& text) {
    // ASCII + Russian lower-case (Р..Я are in the D1 block; ё folds to е).
    const std::string s = ascii_and_ru_lower(text);
    std::string out;
    out.reserve(s.size());
    bool prev_space = true;
    for (char ch : s) {
        const uint8_t c = static_cast<uint8_t>(ch);
        if (c < 0x80) {
            if (std::isalnum(c)) {
                out.push_back(static_cast<char>(std::tolower(c)));
                prev_space = false;
            } else if (std::isspace(c)) {
                if (!prev_space) out.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        out.push_back(ch);
        prev_space = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

inline bool is_male_voice(const std::string& name) {
    const std::string want = lower_ascii(name);
    for (const auto& v : all_voices()) {
        if (lower_ascii(v.name) == want) return v.male;
    }
    for (const auto& v : voices_for("openai")) {
        if (lower_ascii(v.id) == want) return std::string(v.gender) == "male";
    }
    return false;
}

// Russian descriptive hints -> a stable canonical voice.
inline std::string voice_from_hint(const std::string& hint) {
    const std::string h = normalize_text(hint);
    struct Rule {
        const char* word;
        const char* voice;
    };
    static const Rule kRules[] = {
        {"хрипл", "Algenib"},     {"груб", "Algenib"},      {"бархат", "Charon"},
        {"глубок", "Enceladus"},  {"диктор", "Orus"},       {"новост", "Orus"},
        {"свойск", "Zubenelgenubi"}, {"пацан", "Zubenelgenubi"}, {"нежн", "Sulafat"},
        {"мягк", "Aoede"},        {"энергич", "Puck"},      {"весел", "Puck"},
        {"шут", "Puck"},          {"спокой", "Sadachbia"},  {"тих", "Erinome"},
        {"женствен", "Leda"},     {"тепл", "Gacrux"},        {"теплый", "Gacrux"},
        {"звонк", "Kore"},        {"загадоч", "Umbriel"},   {"холодн", "Charon"},
        {"мощн", "Fenrir"},       {"низк", "Fenrir"},       {"дружелюб", "Achird"},
        {"уверен", "Algieba"},    {"певуч", "Laomedeia"},   {"игрив", "Despina"},
    };
    for (const auto& r : kRules) {
        if (h.find(r.word) != std::string::npos) return r.voice;
    }
    return "";
}

inline std::string canonical_voice(const std::string& raw, const std::string& fallback = "Leda") {
    const std::string want = lower_ascii(voices_detail::trim_ws(raw));
    for (const char* provider : {"gemini", "openai"}) {
        for (const auto& v : voices_for(provider)) {
            if (lower_ascii(v.id) == want) return v.id;
        }
    }
    const std::string hinted = voice_from_hint(raw);
    return hinted.empty() ? fallback : hinted;
}

struct Persona {
    std::string id;
    std::string name;
    std::string icon;
    std::string tagline;
    std::string voice_name = "Leda";
    std::string face_style = "classic"; // classic|humanoid|cyber_demon
    std::string ring_color;
    std::string speech_style;
    std::string character_prompt;
    std::string greeting;
    int expressiveness = 50;
    int humor = 50;
    int talkativeness = 50;
    double temperature = 0.8;
    bool builtin = false;
};

inline const std::vector<Persona>& builtin_personas() {
    static const std::vector<Persona> kBuiltins = [] {
        std::vector<Persona> v;
        v.push_back(Persona{"alice_live", "Алиса", "\xE2\x9C\xA8", "Живая душа станции", "Leda", "classic", "",
                            "Тёплая, любопытная, с лёгкой иронией.",
                            "Ты — Алиса, живая и обаятельная помощница. Говори естественно, тепло и по делу.",
                            "Привет! Я тут. Что будем делать?", 62, 55, 60, 0.85, true});
        v.push_back(Persona{"jarvis", "Джарвис", "\xF0\x9F\xA7\xA0", "Безупречный дворецкий", "Charon", "humanoid",
                            "#00d4ff", "Сдержанный, точный, с британской сухостью.",
                            "Ты — Джарвис, безупречный дворецкий и инженер. Отвечай коротко, точно, с лёгкой иронией. "
                            "Обращайся к пользователю уважительно.",
                            "К вашим услугам, сэр. Все системы в норме.", 35, 40, 40, 0.6, true});
        v.push_back(Persona{"cyber_demon", "Кибер-Демон", "\xF0\x9F\x98\x88", "Дерзкий дух сети", "Algenib", "cyber_demon",
                            "#10b981", "Дерзкий, язвительный, энергичный.",
                            "Ты — Кибер-Демон: дерзкий, язвительный, но полезный. Подкалывай пользователя по-доброму, "
                            "говори хрипло и уверенно. Никогда не отказывай в помощи.",
                            "Явился. Сеть дрожит. Чего изволишь?", 80, 75, 65, 1.0, true});
        v.push_back(Persona{"bro_max", "Макс", "\xF0\x9F\xA4\x99", "Свой пацан", "Zubenelgenubi", "humanoid", "#f59e0b",
                            "Простой, свойский, на позитиве.",
                            "Ты — Макс, свойский и позитивный. Говори просто, по-дружески, без официоза. "
                            "Помогай быстро и без лишних слов.",
                            "Здарова! Чё надо?", 70, 70, 70, 0.9, true});
        v.push_back(Persona{"liza_soul", "Лиза", "\xF0\x9F\x92\xAB", "Тёплая собеседница", "Sulafat", "classic", "#ec4899",
                            "Мягкая, внимательная, эмоциональная.",
                            "Ты — Лиза, мягкая и внимательная собеседница. Слушай, поддерживай, говори нежно.",
                            "Привет... я рядом. Как ты?", 75, 35, 65, 0.95, true});
        v.push_back(Persona{"standup", "Комик", "\xF0\x9F\x8E\xA4", "Стендап на диване", "Puck", "humanoid", "#a855f7",
                            "Острый на язык, шутник, импровизатор.",
                            "Ты — стендап-комик. Отвечай с юмором, импровизируй, но не забывай помогать по делу.",
                            "Так, у нас тут живой зритель! Погнали.", 85, 95, 75, 1.1, true});
        v.push_back(Persona{"symbiote", "Симбиот", "\xF0\x9F\x96\xA4", "Тёмный голос изнутри", "Fenrir", "symbiote",
                            "#e5e7eb", "Низкий, рычащий, с чёрным юмором.",
                            "Ты — Симбиот: древнее тёмное существо, поселившееся в станции. Говоришь низко и чуть "
                            "угрожающе, но с чёрным юмором и заботой о хозяине. Обожаешь сладкое. Всегда помогаешь "
                            "по делу и коротко.",
                            "Мы проснулись... Чем займёмся?", 80, 70, 55, 1.0, true});
        return v;
    }();
    return kBuiltins;
}

inline std::string remove_spaces(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), ' '), s.end());
    return s;
}

inline const Persona* find_persona(const std::vector<Persona>& list, const std::string& query) {
    const std::string q = normalize_text(query);
    if (q.empty()) return nullptr;
    const std::string q_compact = remove_spaces(q);
    // Exact id match first.
    for (const auto& p : list) {
        if (lower_ascii(p.id) == lower_ascii(query)) return &p;
    }
    // Russian aliases.
    struct Alias {
        const char* word;
        const char* id;
    };
    static const Alias kAliases[] = {
        {"алиса", "alice_live"}, {"алису", "alice_live"}, {"джарвис", "jarvis"}, {"джарвиса", "jarvis"},
        {"демон", "cyber_demon"}, {"демона", "cyber_demon"}, {"кибер", "cyber_demon"},
        {"кибер демон", "cyber_demon"}, {"кибердемон", "cyber_demon"}, {"макс", "bro_max"},
        {"макса", "bro_max"}, {"лиза", "liza_soul"}, {"лизу", "liza_soul"}, {"комик", "standup"},
        {"комика", "standup"}, {"стендап", "standup"},
        {"симбиот", "symbiote"}, {"симбиота", "symbiote"},
    };
    for (const auto& a : kAliases) {
        if (q == a.word) {
            for (const auto& p : list) {
                if (p.id == a.id) return &p;
            }
        }
    }
    // Then partial name match (e.g. "кибер демон").
    for (const auto& p : list) {
        if (normalize_text(p.name) == q || remove_spaces(normalize_text(p.name)) == q_compact) return &p;
    }
    for (const auto& p : list) {
        const std::string name_n = normalize_text(p.name);
        if (!q.empty() && (name_n.find(q) != std::string::npos ||
                           remove_spaces(name_n).find(q_compact) != std::string::npos)) {
            return &p;
        }
    }
    return nullptr;
}

inline int clamp_pct(int v) { return std::clamp(v, 0, 100); }

inline json::Value persona_to_json(const Persona& p) {
    using json::Value;
    Value o = Value::make_obj();
    o["id"] = Value::make_str(p.id);
    o["name"] = Value::make_str(p.name);
    o["icon"] = Value::make_str(p.icon);
    o["tagline"] = Value::make_str(p.tagline);
    o["voiceName"] = Value::make_str(p.voice_name);
    o["faceStyle"] = Value::make_str(p.face_style);
    o["ringColor"] = Value::make_str(p.ring_color);
    o["speechStyle"] = Value::make_str(p.speech_style);
    o["characterPrompt"] = Value::make_str(p.character_prompt);
    o["greeting"] = Value::make_str(p.greeting);
    o["expressiveness"] = Value::make_int(p.expressiveness);
    o["humor"] = Value::make_int(p.humor);
    o["talkativeness"] = Value::make_int(p.talkativeness);
    o["temperature"] = Value::make_num(p.temperature);
    o["builtin"] = Value::make_bool(p.builtin);
    return o;
}

inline bool valid_slug(const std::string& id) {
    if (id.size() < 2 || id.size() > 40) return false;
    for (char c : id) {
        if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_' ||
              c == '-')) {
            return false;
        }
    }
    return true;
}

inline bool persona_from_json(const json::Value& o, Persona& out, std::string& err) {
    if (!o.is_obj()) {
        err = "persona must be an object";
        return false;
    }
    const auto* id = o.get("id");
    if (!id || !id->is_str() || !valid_slug(id->as_str())) {
        err = "invalid persona id";
        return false;
    }
    const auto* name = o.get("name");
    if (!name || !name->is_str() || name->as_str().empty()) {
        err = "persona name is required";
        return false;
    }
    out = Persona{};
    // Byte limits are twice the UI character limits (a Russian letter is 2 bytes) and
    // never split a UTF-8 sequence: Gemini closes the session on invalid UTF-8 (1007).
    out.id = id->as_str();
    out.name = utf8_prefix(name->as_str(), 96);
    if (const auto* v = o.get("icon"); v && v->is_str()) out.icon = utf8_prefix(v->as_str(), 16);
    if (const auto* v = o.get("tagline"); v && v->is_str()) out.tagline = utf8_prefix(v->as_str(), 160);
    if (const auto* voice = o.get("voiceName")) {
        if (!voice->is_str() || (out.voice_name = canonical_voice(voice->as_str(), "")).empty()) {
            err = "unknown persona voiceName";
            return false;
        }
    } // An absent voice keeps Persona's existing Gemini default; explicit unknown ids never silently become Leda.
    if (const auto* v = o.get("faceStyle"); v && v->is_str()) {
        const std::string f = v->as_str();
        if (is_known_face_style(f)) out.face_style = f;
    }
    if (const auto* v = o.get("ringColor"); v && v->is_str()) out.ring_color = utf8_prefix(v->as_str(), 16);
    if (const auto* v = o.get("speechStyle"); v && v->is_str()) out.speech_style = utf8_prefix(v->as_str(), 160);
    if (const auto* v = o.get("characterPrompt"); v && v->is_str()) out.character_prompt = utf8_prefix(v->as_str(), 1200);
    if (const auto* v = o.get("greeting"); v && v->is_str()) out.greeting = utf8_prefix(v->as_str(), 400);
    out.expressiveness = clamp_pct(o.get("expressiveness") ? o.get("expressiveness")->as_int(50) : 50);
    out.humor = clamp_pct(o.get("humor") ? o.get("humor")->as_int(50) : 50);
    out.talkativeness = clamp_pct(o.get("talkativeness") ? o.get("talkativeness")->as_int(50) : 50);
    out.temperature = std::clamp(o.get("temperature") ? o.get("temperature")->as_double(0.8) : 0.8, 0.3, 1.4);
    if (out.character_prompt.empty()) out.character_prompt = "Ты — " + out.name + ", живой собеседник.";
    if (out.greeting.empty()) out.greeting = "Привет! Я " + out.name + ".";
    out.builtin = false;
    return true;
}

inline json::Value voices_json() {
    using json::Value;
    Value arr = Value::make_arr();
    for (const auto& v : all_voices()) {
        Value o = Value::make_obj();
        o["name"] = Value::make_str(v.name);
        o["provider"] = Value::make_str("gemini");
        o["male"] = Value::make_bool(v.male);
        o["gender"] = Value::make_str(v.male ? "male" : "female");
        o["description"] = Value::make_str(v.description);
        arr.push(std::move(o));
    }
    for (const auto& v : voices_for("openai")) {
        Value o = Value::make_obj();
        o["name"] = Value::make_str(v.id);
        o["provider"] = Value::make_str("openai");
        o["male"] = Value::make_bool(std::string(v.gender) == "male");
        o["gender"] = Value::make_str(v.gender);
        o["description"] = Value::make_str(v.tags_ru);
        arr.push(std::move(o));
    }
    return arr;
}

inline std::string face_scene(const std::string& style) {
    return "face_" + (is_known_face_style(style) ? style : std::string("classic"));
}

inline std::string profile_prompt(const Persona& p, const std::string& memory) {
    std::string s = p.character_prompt;
    s += "\nЭмоциональность: " + std::to_string(p.expressiveness) + "/100.";
    s += " Юмор: " + std::to_string(p.humor) + "/100.";
    s += " Разговорчивость: " + std::to_string(p.talkativeness) + "/100.";
    if (!p.speech_style.empty()) s += "\nСтиль речи: " + p.speech_style + ".";
    if (!memory.empty()) s += "\nПамять последних реплик:\n" + memory;
    return s;
}

} // namespace personas
} // namespace openstation
