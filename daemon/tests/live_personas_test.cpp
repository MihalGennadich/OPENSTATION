#include "../src/plugins/live_personas_data.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdio>
#include <string>

int main() {
    using namespace openstation;

    // 30 voices: 14 female + 16 male.
    int male = 0;
    for (const auto& v : personas::all_voices()) male += v.male ? 1 : 0;
    assert(personas::all_voices().size() == 30);
    assert(male == 16);
    assert(30 - male == 14);

    // Canonicalization + Russian descriptive hints.
    assert(personas::canonical_voice("leda") == "Leda");
    assert(personas::canonical_voice("ALGENIB") == "Algenib");
    assert(personas::canonical_voice("хриплый голос") == "Algenib");
    assert(personas::canonical_voice("бархатный") == "Charon");
    assert(personas::canonical_voice("свойский пацан") == "Zubenelgenubi");
    assert(personas::canonical_voice("диктор новостей") == "Orus");
    assert(personas::canonical_voice("нежный") == "Sulafat");
    assert(personas::canonical_voice("энергичный") == "Puck");
    assert(personas::canonical_voice("глубокий") == "Enceladus");
    assert(personas::canonical_voice("несуществующий") == "Leda");
    assert(personas::canonical_voice("несуществующий", "Puck") == "Puck");
    assert(personas::canonical_voice("MARIN") == "marin");
    assert(personas::canonical_voice(" cedar ") == "cedar");
    assert(personas::is_male_voice("cedar") && !personas::is_male_voice("marin"));
    for (const char* provider : {"gemini", "openai"}) {
        for (const auto& v : voices_for(provider)) {
            assert(personas::canonical_voice(v.id) == v.id);
            assert(personas::is_male_voice(v.id) == voice_is_male(provider, v.id));
        }
    }
    const auto voice_options = personas::voices_json();
    int gemini_options = 0, openai_options = 0;
    for (const auto& v : voice_options.arr_val) {
        const auto provider = v.get("provider")->as_str();
        assert(voice_known(provider.c_str(), v.get("name")->as_str()));
        if (provider == "gemini") ++gemini_options;
        else if (provider == "openai") ++openai_options;
        else assert(false);
    }
    assert(gemini_options == 30 && openai_options == 10);

    assert(personas::is_male_voice("Charon"));
    assert(personas::is_male_voice("ALGENIB"));
    assert(!personas::is_male_voice("Leda"));
    assert(!personas::is_male_voice("Sulafat"));

    // Seven built-in personas.
    const auto& builtins = personas::builtin_personas();
    assert(builtins.size() == 7);
    assert(personas::face_scene("symbiote") == "face_symbiote");
    assert(personas::face_scene("cat") == "face_cat");
    assert(personas::face_scene("nope") == "face_classic");
    const char* ids[] = {"alice_live", "jarvis", "cyber_demon", "bro_max", "liza_soul", "standup"};
    for (const char* id : ids) {
        bool found = false;
        for (const auto& p : builtins) found = found || p.id == id;
        assert(found);
    }

    // Russian aliases.
    for (const auto& c : personas::builtin_personas()) {
        assert(personas::find_persona(builtins, c.id) == &c);
    }
    auto alias = [&](const char* q) {
        const auto* p = personas::find_persona(builtins, q);
        return p ? p->id : std::string();
    };
    assert(alias("алиса") == "alice_live");
    assert(alias("Джарвиса") == "jarvis");
    assert(alias("СТЕНДАП") == "standup");
    assert(alias("Симбиота") == "symbiote");

    // Persona text is cut on character boundaries (Gemini rejects invalid UTF-8 with 1007).
    {
        json::Value o = json::Value::make_obj();
        o["id"] = json::Value::make_str("long_one");
        std::string name;
        for (int i = 0; i < 80; ++i) name += "ж";  // 160 bytes
        o["name"] = json::Value::make_str("a" + name);  // odd offset
        std::string prompt;
        for (int i = 0; i < 900; ++i) prompt += "я";
        o["characterPrompt"] = json::Value::make_str("x" + prompt);
        personas::Persona p;
        std::string err;
        assert(personas::persona_from_json(o, p, err));
        auto valid_utf8 = [](const std::string& s) {
            size_t i = 0;
            while (i < s.size()) {
                const unsigned char c = static_cast<unsigned char>(s[i]);
                const size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
                if (n == 0 || i + n > s.size()) return false;
                for (size_t k = 1; k < n; ++k) {
                    if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
                }
                i += n;
            }
            return true;
        };
        assert(valid_utf8(p.name) && p.name.size() <= 96 && p.name.size() >= 90);
        assert(valid_utf8(p.character_prompt) && p.character_prompt.size() <= 1200);
    }
    assert(alias("алису") == "alice_live");
    assert(alias("Джарвис") == "jarvis");
    assert(alias("демон") == "cyber_demon");
    assert(alias("кибер демон") == "cyber_demon");
    assert(alias("макс") == "bro_max");
    assert(alias("Макса") == "bro_max");
    assert(alias("лиза") == "liza_soul");
    assert(alias("комик") == "standup");
    assert(alias("неизвестный") == "");
    assert(personas::find_persona(builtins, "") == nullptr);

    // Custom persona validation.
    json::Value src;
    assert(json::Parser::parse(R"JSON({
      "id": "captain",
      "name": "Капитан",
      "voiceName": "хриплый",
      "faceStyle": "cyber_demon",
      "temperature": 2.5,
      "humor": 250,
      "expressiveness": -10
    })JSON", src));
    personas::Persona p;
    std::string err;
    assert(personas::persona_from_json(src, p, err));
    assert(p.voice_name == "Algenib");
    assert(p.temperature == 1.4);
    assert(p.humor == 100);
    assert(p.expressiveness == 0);
    assert(p.face_style == "cyber_demon");
    assert(!p.builtin);
    src["voiceName"] = json::Value::make_str("marin");
    assert(personas::persona_from_json(src, p, err) && p.voice_name == "marin");
    const auto saved = personas::persona_to_json(p);
    assert(saved.get("voiceName")->as_str() == "marin");
    personas::Persona loaded;
    assert(personas::persona_from_json(saved, loaded, err) && loaded.voice_name == "marin");
    src["voiceName"] = json::Value::make_str("unknown-voice-id");
    assert(!personas::persona_from_json(src, p, err) && !err.empty());
    // Preview fallback is the explicit request, never a different valid female voice.
    assert(personas::canonical_voice("unknown-voice-id", "unknown-voice-id") == "unknown-voice-id");

    json::Value bad;
    assert(json::Parser::parse(R"JSON({"id":"Bad Id","name":"X"})JSON", bad));
    assert(!personas::persona_from_json(bad, p, err));
    assert(!err.empty());

    assert(personas::face_scene("classic") == "face_classic");
    assert(personas::face_scene("humanoid") == "face_humanoid");
    assert(personas::face_scene("cyber_demon") == "face_cyber_demon");
    assert(personas::face_scene("unknown") == "face_classic");

    // Prompt composition keeps character + memory + tuning hints.
    std::string prompt = personas::profile_prompt(builtins[1], "user: привет");
    assert(prompt.find("Джарвис") != std::string::npos);
    assert(prompt.find("user: привет") != std::string::npos);
    assert(prompt.find("Юмор") != std::string::npos);

    std::printf("ALL_LIVE_PERSONAS_TESTS_PASSED\n");
    return 0;
}
