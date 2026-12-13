#pragma once

#include <cctype>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace openstation {

// One selectable assistant voice. `label_ru` is the text the web UI shows for
// the voice, `tags_ru` lists the adjectives (gender first) the model may use
// when the user asks for "another voice".
struct VoiceInfo {
    const char* id;
    const char* label_ru;
    const char* gender; // "female" / "male"
    const char* tags_ru;
};

namespace voices_detail {

// Gemini Live union catalog. The original eight ids retain their labels and
// order; the remaining upstream persona voices follow. 14 female, 16 male.
inline const std::vector<VoiceInfo>& gemini_voices() {
    static const std::vector<VoiceInfo> kVoices = {
        {"Aoede",  "Aoede (женский, мягкий)",      "female", "женский, мягкий, тёплый"},
        {"Kore",   "Kore (женский, яркий)",        "female", "женский, яркий, нежный"},
        {"Leda",   "Leda (женский, живой)",        "female", "женский, живой, выразительный"},
        {"Zephyr", "Zephyr (лёгкий)",              "female", "женский, лёгкий, бодрый"},
        {"Puck",   "Puck (мужской, бодрый)",       "male",   "мужской, бодрый, дружелюбный"},
        {"Charon", "Charon (мужской, глубокий)",   "male",   "мужской, глубокий, спокойный"},
        {"Fenrir", "Fenrir (мужской, энергичный)", "male",   "мужской, энергичный"},
        {"Orus",   "Orus (мужской, ровный)",       "male",   "мужской, ровный, уверенный"},
        // Additional upstream persona voices; descriptions/genders from live_personas_data.hpp.
        {"Sulafat", "Sulafat (нежный женский)", "female", "женский, нежный"},
        {"Autonoe", "Autonoe (спокойный женский)", "female", "женский, спокойный"},
        {"Callirrhoe", "Callirrhoe (глубокий женский)", "female", "женский, глубокий"},
        {"Despina", "Despina (игривый женский)", "female", "женский, игривый"},
        {"Achernar", "Achernar (ясный женский)", "female", "женский, ясный"},
        {"Erinome", "Erinome (тихий женский)", "female", "женский, тихий"},
        {"Gacrux", "Gacrux (тёплый женский)", "female", "женский, тёплый"},
        {"Laomedeia", "Laomedeia (певучий женский)", "female", "женский, певучий"},
        {"Pulcherrima", "Pulcherrima (бархатный женский)", "female", "женский, бархатный"},
        {"Vindemiatrix", "Vindemiatrix (сдержанный женский)", "female", "женский, сдержанный"},
        {"Algenib", "Algenib (хриплый грубый)", "male", "мужской, хриплый грубый"},
        {"Zubenelgenubi", "Zubenelgenubi (свойский разговорный)", "male", "мужской, свойский разговорный"},
        {"Sadachbia", "Sadachbia (спокойный диктор)", "male", "мужской, спокойный диктор"},
        {"Achird", "Achird (дружелюбный)", "male", "мужской, дружелюбный"},
        {"Algieba", "Algieba (уверенный)", "male", "мужской, уверенный"},
        {"Alnilam", "Alnilam (ровный)", "male", "мужской, ровный"},
        {"Enceladus", "Enceladus (глубокий)", "male", "мужской, глубокий"},
        {"Iapetus", "Iapetus (суховатый)", "male", "мужской, суховатый"},
        {"Rasalgethi", "Rasalgethi (тёплый мужской)", "male", "мужской, тёплый"},
        {"Sadaltager", "Sadaltager (мягкий мужской)", "male", "мужской, мягкий"},
        {"Schedar", "Schedar (нейтральный)", "male", "мужской, нейтральный"},
        {"Umbriel", "Umbriel (загадочный)", "male", "мужской, загадочный"},
    };
    return kVoices;
}

// OpenAI Realtime voice ids. Genders are PROVISIONAL — not documented by OpenAI:
// marin/coral/sage/shimmer treated as female, cedar/ash/echo/verse/ballad/alloy
// as male. Labels are approximations of OpenAI's English voice descriptions.
inline const std::vector<VoiceInfo>& openai_voices() {
    static const std::vector<VoiceInfo> kVoices = {
        {"alloy",   "Alloy (мужской, нейтральный)",      "male",   "мужской, нейтральный"},
        {"ash",     "Ash (мужской, сбалансированный)",   "male",   "мужской, сбалансированный"},
        {"ballad",  "Ballad (мужской, эмоциональный)",   "male",   "мужской, эмоциональный"},
        {"coral",   "Coral (женский, яркий)",            "female", "женский, яркий, живой"},
        {"echo",    "Echo (мужской, спокойный)",         "male",   "мужской, спокойный"},
        {"sage",    "Sage (женский, мудрый)",            "female", "женский, мудрый, спокойный"},
        {"shimmer", "Shimmer (женский, мягкий)",         "female", "женский, мягкий, нежный"},
        {"verse",   "Verse (мужской, харизматичный)",    "male",   "мужской, харизматичный"},
        {"marin",   "Marin (женский, плавный)",          "female", "женский, плавный, тёплый"},
        {"cedar",   "Cedar (мужской, тёплый)",           "male",   "мужской, тёплый, дружелюбный"},
    };
    return kVoices;
}

inline bool provider_is_openai(const char* provider) {
    return provider && std::strcmp(provider, "openai") == 0;
}

inline const VoiceInfo* find_voice(const std::vector<VoiceInfo>& table, const std::string& id) {
    for (const VoiceInfo& v : table) {
        if (id == v.id) return &v;
    }
    return nullptr;
}

// ASCII + Cyrillic lowercase so "Мужской голос" matches the male keywords.
inline std::string lower_ascii_ru(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) {
            out.push_back(static_cast<char>(std::tolower(c)));
        } else if (c == 0xD0 && i + 1 < in.size()) {
            unsigned char n = static_cast<unsigned char>(in[i + 1]);
            if (n >= 0x90 && n <= 0x9F) {
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(n + 0x20)); // А..П -> а..п
            } else if (n >= 0xA0 && n <= 0xAF) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(n - 0x20)); // Р..Я -> р..я
            } else {
                out.push_back(static_cast<char>(c));
                out.push_back(static_cast<char>(n));
            }
            ++i;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

inline std::string trim_ws(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// True when `word` (ASCII) occurs in `hay` not glued to another ASCII letter/digit,
// so "masha" does not count as the voice "ash".
inline bool contains_ascii_word(const std::string& hay, const std::string& word) {
    size_t pos = 0;
    while ((pos = hay.find(word, pos)) != std::string::npos) {
        const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(hay[pos - 1]));
        const size_t end = pos + word.size();
        const bool right_ok = (end >= hay.size()) || !std::isalnum(static_cast<unsigned char>(hay[end]));
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

} // namespace voices_detail

// Voice table of a provider. Unknown/empty providers fall back to the Gemini
// table, which is what every pre-OpenAI code path used.
inline const std::vector<VoiceInfo>& voices_for(const char* provider) {
    return voices_detail::provider_is_openai(provider) ? voices_detail::openai_voices()
                                                        : voices_detail::gemini_voices();
}

// Exact, case-sensitive id check: the provider APIs reject other spellings.
inline bool voice_known(const char* provider, const std::string& id) {
    return voices_detail::find_voice(voices_for(provider), id) != nullptr;
}

inline bool voice_is_male(const char* provider, const std::string& id) {
    const VoiceInfo* v = voices_detail::find_voice(voices_for(provider), id);
    return v && std::strcmp(v->gender, "male") == 0;
}

// First voice of the requested gender, skipping `avoid` when the gender has
// more than one option (so "смени голос на мужской" never keeps the current one).
// Candidates follow a per-provider preference order (ids missing from the table
// are skipped, ids absent from the list come last in table order):
//   Gemini: Charon, Fenrir, Puck, Orus, Aoede, Kore, Leda, Zephyr — the order of
//           the legacy normalize_voice_name in main.cpp;
//   OpenAI: marin and cedar first (the newest voices, marin is the default),
//           then the rest of the table.
inline std::string default_voice_for_gender(const char* provider,
                                            bool male,
                                            const std::string& avoid = std::string()) {
    static const char* const kGeminiPreference[] = {"Charon", "Fenrir", "Puck", "Orus", "Aoede", "Kore", "Leda", "Zephyr"};
    static const char* const kOpenaiPreference[] = {"marin", "cedar", "coral", "sage", "shimmer", "ash", "echo", "verse", "ballad", "alloy"};
    const bool openai = voices_detail::provider_is_openai(provider);
    const char* const* preference = openai ? kOpenaiPreference : kGeminiPreference;
    const size_t preference_len = openai ? 10 : 8;

    const std::vector<VoiceInfo>& table = voices_for(provider);
    const char* gender = male ? "male" : "female";
    const VoiceInfo* first = nullptr;
    // Returns the id when it may be used, nullptr to keep looking.
    auto consider = [&](const VoiceInfo& v) -> const char* {
        if (std::strcmp(v.gender, gender) != 0) return nullptr;
        if (!first) first = &v;
        return v.id != avoid ? v.id : nullptr;
    };
    for (size_t i = 0; i < preference_len; ++i) {
        const VoiceInfo* v = voices_detail::find_voice(table, preference[i]);
        if (v) {
            if (const char* r = consider(*v)) return r;
        }
    }
    for (const VoiceInfo& v : table) {
        if (const char* r = consider(v)) return r;
    }
    return first ? first->id : std::string();
}

// Stock voice of a provider (used when the configured one is unusable).
inline const char* default_voice(const char* provider) {
    return voices_detail::provider_is_openai(provider) ? "marin" : "Aoede";
}

// Resolves what the model passed to set_assistant_voice for the OpenAI provider:
// an exact id or label (case-insensitive), or a standalone id word, wins; then
// Russian/English gender words pick a voice of that gender different from
// `current` when possible; anything else keeps `current`.
inline std::string normalize_openai_voice(const std::string& raw, const std::string& current) {
    const std::vector<VoiceInfo>& table = voices_detail::openai_voices();
    const std::string low = voices_detail::lower_ascii_ru(voices_detail::trim_ws(raw));
    if (!low.empty()) {
        for (const VoiceInfo& v : table) {
            if (low == voices_detail::lower_ascii_ru(v.id) ||
                low == voices_detail::lower_ascii_ru(v.label_ru)) {
                return v.id;
            }
        }
        for (const VoiceInfo& v : table) {
            if (voices_detail::contains_ascii_word(low, v.id)) return v.id;
        }
        // "female" contains "male", so the female words must be tested first.
        const bool female = low.find("жен") != std::string::npos ||
                            low.find("девуш") != std::string::npos ||
                            low.find("female") != std::string::npos;
        const bool male = !female && (low.find("муж") != std::string::npos ||
                                      low.find("парен") != std::string::npos ||
                                      low.find("парн") != std::string::npos ||
                                      voices_detail::contains_ascii_word(low, "male"));
        if (female || male) {
            return default_voice_for_gender("openai", male, current);
        }
    }
    return current;
}

// Gemini accepts only the exact prebuilt names; anything else is not a valid
// voiceName and must not be sent in the setup (see canonical_gemini_voice).
inline bool voice_name_allowed_gemini(const std::string& id) {
    return voice_known("gemini", id);
}

// Case-insensitive lookup of a Gemini prebuilt voice; unknown -> "Aoede".
inline std::string canonical_gemini_voice(const std::string& id) {
    const std::string low = voices_detail::lower_ascii_ru(id);
    for (const VoiceInfo& v : voices_detail::gemini_voices()) {
        if (low == voices_detail::lower_ascii_ru(v.id)) return v.id;
    }
    return "Aoede";
}

// Description of the set_assistant_voice "voice" enum. The Gemini text is
// byte-identical to the legacy assistant_manager.cpp wording; the OpenAI text
// is generated from the table so it never drifts from the enum values.
inline std::string voice_tool_description(const char* provider) {
    if (!voices_detail::provider_is_openai(provider)) {
        return "Assistant voice: female ('Aoede' warm, 'Kore' soft clear, 'Leda' expressive, 'Zephyr' bright), "
               "male ('Charon' deep calm, 'Fenrir' energetic, 'Puck' friendly, 'Orus' confident)";
    }
    std::string d = "Assistant voice (OpenAI Realtime): ";
    bool first = true;
    for (const VoiceInfo& v : voices_detail::openai_voices()) {
        if (!first) d += ", ";
        first = false;
        d += "'";
        d += v.id;
        d += "' (";
        d += v.tags_ru;
        d += ")";
    }
    return d;
}

} // namespace openstation
