// zig's -O1 defines NDEBUG, which would turn every assert below into a no-op.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "assistant/assistant_personalization.hpp"
#include "assistant/assistant_voices.hpp"

#include <cstring>
#include <set>
#include <string>
#include <vector>

int main() {
    using namespace openstation;

    // --- counts and order ---
    const std::vector<VoiceInfo>& g = voices_for("gemini");
    const std::vector<VoiceInfo>& o = voices_for("openai");
    assert(g.size() == 30);
    assert(o.size() == 10);
    // Unknown / empty providers fall back to the Gemini table.
    assert(&voices_for(nullptr) == &g);
    assert(&voices_for("") == &g);
    assert(&voices_for("wyoming") == &g);
    assert(&voices_for("GEMINI") == &g); // exact provider match only

    const char* gemini_order[] = {"Aoede", "Kore", "Leda", "Zephyr", "Puck", "Charon", "Fenrir", "Orus"};
    for (size_t i = 0; i < 8; ++i) assert(g[i].id == std::string(gemini_order[i]));
    const char* openai_order[] = {"alloy", "ash", "ballad", "coral", "echo", "sage", "shimmer", "verse", "marin", "cedar"};
    for (size_t i = 0; i < 10; ++i) assert(o[i].id == std::string(openai_order[i]));

    const std::set<std::string> expected_gemini = {"Leda", "Aoede", "Sulafat", "Kore", "Zephyr", "Autonoe", "Callirrhoe", "Despina", "Achernar", "Erinome", "Gacrux", "Laomedeia", "Pulcherrima", "Vindemiatrix", "Charon", "Puck", "Algenib", "Zubenelgenubi", "Sadachbia", "Fenrir", "Orus", "Achird", "Algieba", "Alnilam", "Enceladus", "Iapetus", "Rasalgethi", "Sadaltager", "Schedar", "Umbriel"};
    std::set<std::string> actual_gemini;
    int gemini_male = 0;
    for (const auto& v : g) { actual_gemini.insert(v.id); gemini_male += std::string(v.gender) == "male"; }
    assert(actual_gemini == expected_gemini && gemini_male == 16);

    // Every entry is fully described and ids are unique per provider.
    for (const std::vector<VoiceInfo>* table : {&g, &o}) {
        for (size_t i = 0; i < table->size(); ++i) {
            const VoiceInfo& v = (*table)[i];
            assert(v.id && *v.id && v.label_ru && *v.label_ru && v.tags_ru && *v.tags_ru);
            assert(std::strcmp(v.gender, "male") == 0 || std::strcmp(v.gender, "female") == 0);
            assert(std::string(v.tags_ru).find(v.gender == std::string("male") ? "мужской" : "женский") == 0);
            for (size_t j = i + 1; j < table->size(); ++j) assert(std::strcmp(v.id, (*table)[j].id) != 0);
        }
    }
    // Gemini labels are the web UI #astVoice option texts ("<Id> (<adjectives>)").
    for (const VoiceInfo& v : g) {
        assert(std::string(v.label_ru).rfind(std::string(v.id) + " (", 0) == 0);
    }
    assert(g[0].label_ru == std::string("Aoede (женский, мягкий)"));
    assert(g[4].label_ru == std::string("Puck (мужской, бодрый)"));

    // --- gender tables ---
    for (const VoiceInfo& v : g) {
        assert(voice_is_male("gemini", v.id) == is_male_voice_name(v.id));
        assert(std::string(v.gender) == (is_male_voice_name(v.id) ? "male" : "female"));
    }
    for (const char* m : {"Puck", "Charon", "Fenrir", "Orus"}) assert(voice_is_male("gemini", m));
    for (const char* f : {"Aoede", "Kore", "Leda", "Zephyr"}) assert(!voice_is_male("gemini", f));
    // OpenAI genders are provisional (not documented by OpenAI) but fixed by the table.
    size_t female_count = 0;
    size_t male_count = 0;
    for (const VoiceInfo& v : o) {
        const bool male = std::strcmp(v.gender, "male") == 0;
        assert(voice_is_male("openai", v.id) == male);
        male ? ++male_count : ++female_count;
    }
    assert(female_count == 4 && male_count == 6);
    for (const char* f : {"marin", "coral", "sage", "shimmer"}) assert(!voice_is_male("openai", f));
    for (const char* m : {"cedar", "ash", "echo", "verse", "ballad", "alloy"}) assert(voice_is_male("openai", m));
    // The two providers do not share ids.
    for (const VoiceInfo& v : g) assert(!voice_is_male("openai", v.id));
    for (const VoiceInfo& v : o) assert(!voice_is_male("gemini", v.id));

    // --- voice_known: exact, case-sensitive, per provider ---
    for (const VoiceInfo& v : g) {
        assert(voice_known("gemini", v.id));
        assert(!voice_known("openai", v.id));
    }
    for (const VoiceInfo& v : o) {
        assert(voice_known("openai", v.id));
        assert(!voice_known("gemini", v.id));
    }
    assert(!voice_known("gemini", "puck"));
    assert(!voice_known("gemini", "AOEDE"));
    assert(!voice_known("gemini", "marin"));
    assert(!voice_known("gemini", ""));
    assert(!voice_known("openai", "Marin"));
    assert(!voice_known("openai", ""));
    assert(!voice_known("openai", "aoede"));

    // --- defaults ---
    assert(default_voice("gemini") == std::string("Aoede"));
    assert(default_voice("openai") == std::string("marin"));
    assert(default_voice(nullptr) == std::string("Aoede"));
    assert(default_voice_for_gender("gemini", true) == "Charon");
    assert(default_voice_for_gender("gemini", false) == "Aoede");
    assert(default_voice_for_gender("gemini", true, "Charon") == "Fenrir");
    assert(default_voice_for_gender("gemini", true, "Orus") == "Charon"); // wraps to the first
    assert(default_voice_for_gender("gemini", false, "Aoede") == "Kore");
    assert(default_voice_for_gender("openai", true) == "cedar");   // newest voices first
    assert(default_voice_for_gender("openai", false) == "marin");
    assert(default_voice_for_gender("openai", true, "cedar") == "ash");
    assert(default_voice_for_gender("openai", false, "marin") == "coral");
    assert(default_voice_for_gender("openai", false, "shimmer") == "marin");
    assert(default_voice_for_gender("openai", true, "alloy") == "cedar");
    // Legacy Gemini preference (main.cpp): Charon / Aoede first
    assert(default_voice_for_gender("gemini", true, "Charon") == "Fenrir");
    assert(default_voice_for_gender("gemini", false, "Kore") == "Aoede");
    // Always a known voice of the requested gender
    for (const VoiceInfo& cur : o) {
        const std::string m = default_voice_for_gender("openai", true, cur.id);
        const std::string f = default_voice_for_gender("openai", false, cur.id);
        assert(voice_known("openai", m) && voice_is_male("openai", m) && m != cur.id);
        assert(voice_known("openai", f) && !voice_is_male("openai", f) && f != cur.id);
    }

    // --- canonical_gemini_voice / voice_name_allowed_gemini ---
    assert(canonical_gemini_voice("puck") == "Puck");
    assert(canonical_gemini_voice("Puck") == "Puck");
    assert(canonical_gemini_voice("PUCK") == "Puck");
    assert(canonical_gemini_voice("aoede") == "Aoede");
    assert(canonical_gemini_voice("  Charon  ") == "Aoede"); // no trimming: exact (ci) names only
    assert(canonical_gemini_voice("marin") == "Aoede");
    assert(canonical_gemini_voice("") == "Aoede");
    assert(canonical_gemini_voice("Алиса") == "Aoede");
    assert(voice_name_allowed_gemini("Puck"));
    assert(voice_name_allowed_gemini("Aoede"));
    assert(!voice_name_allowed_gemini("puck"));
    assert(!voice_name_allowed_gemini("marin"));
    assert(!voice_name_allowed_gemini(""));
    for (const VoiceInfo& v : g) {
        assert(voice_name_allowed_gemini(v.id));
        assert(canonical_gemini_voice(v.id) == v.id);
    }

    // --- normalize_openai_voice ---
    // exact id (case-insensitive, trimmed)
    assert(normalize_openai_voice("cedar", "marin") == "cedar");
    assert(normalize_openai_voice("  CEDAR ", "marin") == "cedar");
    assert(normalize_openai_voice("Marin", "cedar") == "marin");
    // exact label (case-insensitive)
    assert(normalize_openai_voice("Marin (женский, плавный)", "cedar") == "marin");
    assert(normalize_openai_voice("cedar (мужской, тёплый)  ", "marin") == "cedar");
    // id as a standalone word inside a longer answer
    assert(normalize_openai_voice("голос Marin", "cedar") == "marin");
    assert(normalize_openai_voice("Let's use echo please", "marin") == "echo");
    assert(normalize_openai_voice("marin and cedar", "cedar") == "marin"); // table order wins
    // glued letters are not the voice
    assert(normalize_openai_voice("masha", "cedar") == "cedar");
    assert(normalize_openai_voice("ballads", "marin") == "marin");
    assert(normalize_openai_voice("sagem", "marin") == "marin");
    // gender words -> a voice of that gender, different from the current one
    for (const char* male : {"мужской", "Мужской голос", "male", "MALE VOICE", "мужчина", "парень"}) {
        const std::string r = normalize_openai_voice(male, "marin");
        assert(voice_is_male("openai", r) && r != std::string("marin"));
        const std::string r2 = normalize_openai_voice(male, "cedar");
        assert(voice_is_male("openai", r2) && r2 != std::string("cedar"));
    }
    for (const char* female : {"женский", "Женский голос", "female", "FEMALE", "девушка"}) {
        const std::string r = normalize_openai_voice(female, "cedar");
        assert(!voice_is_male("openai", r) && r != std::string("cedar"));
        const std::string r2 = normalize_openai_voice(female, "marin");
        assert(!voice_is_male("openai", r2) && r2 != std::string("marin"));
    }
    assert(normalize_openai_voice("мужской голос", "marin") == "cedar");
    assert(normalize_openai_voice("мужской голос", "cedar") == "ash");
    assert(normalize_openai_voice("женский голос", "cedar") == "marin");
    assert(normalize_openai_voice("женский голос", "coral") == "marin");
    assert(normalize_openai_voice("женский голос", "marin") == "coral");
    // "female" contains "male": the female check must win
    assert(!voice_is_male("openai", normalize_openai_voice("female", "cedar")));
    // otherwise the current voice is kept
    assert(normalize_openai_voice("", "cedar") == "cedar");
    assert(normalize_openai_voice("   ", "cedar") == "cedar");
    assert(normalize_openai_voice("что-то непонятное", "cedar") == "cedar");
    assert(normalize_openai_voice("Aoede", "cedar") == "cedar"); // Gemini name is not an OpenAI voice
    assert(normalize_openai_voice("Zephyr", "") == "");

    // --- voice_tool_description ---
    // Gemini text is byte-identical to the legacy assistant_manager.cpp wording.
    const std::string legacy_desc =
        "Assistant voice: female ('Aoede' warm, 'Kore' soft clear, 'Leda' expressive, 'Zephyr' bright), "
        "male ('Charon' deep calm, 'Fenrir' energetic, 'Puck' friendly, 'Orus' confident)";
    assert(voice_tool_description("gemini") == legacy_desc);
    assert(voice_tool_description(nullptr) == legacy_desc);
    // OpenAI text lists every id in table order and none of the Gemini names.
    const std::string od = voice_tool_description("openai");
    size_t pos = 0;
    for (const VoiceInfo& v : o) {
        const size_t at = od.find(std::string("'") + v.id + "'", pos);
        assert(at != std::string::npos);
        pos = at + 1;
    }
    assert(od.find("Aoede") == std::string::npos && od.find("Puck") == std::string::npos);

    return 0;
}
