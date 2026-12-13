// zig's -O1 defines NDEBUG, which would turn every assert below into a no-op.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "assistant/gemini_live_parser.hpp"
#include "assistant/live_event.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using openstation::live::ErrorKind;
using openstation::live::LiveEvent;
using Kind = LiveEvent::Kind;

std::string signature(const std::vector<LiveEvent>& evs) {
    std::string s;
    for (size_t i = 0; i < evs.size(); ++i) {
        if (i) s += '|';
        s += openstation::live::kind_name(evs[i].kind);
    }
    return s;
}

void expect_signature(const char* frame, const char* expected) {
    const std::string got = signature(openstation::parse_gemini_server_json(frame));
    if (got != expected) {
        std::fprintf(stderr, "frame:    %s\nexpected: %s\ngot:      %s\n", frame, expected, got.c_str());
    }
    assert(got == expected);
}

// The base64 payload "AAECAwQF" used below is 6 PCM bytes 00 01 02 03 04 05.

} // namespace

int main() {
    using openstation::classify_gemini_close;
    using openstation::parse_gemini_server_json;

    // --- setupComplete: the first frame Gemini sends after the client setup ---
    expect_signature(R"({"setupComplete":{}})", "ready");
    expect_signature(R"({"setupComplete":true})", "ready");
    // The legacy check was "key present" (any type), not truthiness.
    expect_signature(R"({"setupComplete":null})", "ready");
    expect_signature(R"({"setupComplete":false})", "ready");
    {
        const auto evs = parse_gemini_server_json(R"({"setupComplete":{}})");
        assert(evs.size() == 1 && evs[0].kind == Kind::Ready);
        assert(evs[0].text.empty() && evs[0].audio.empty() && evs[0].error_kind == ErrorKind::None && !evs[0].fatal);
    }

    // --- error frames: text + classification, fatal left to the host ---
    {
        const char* geo = R"({"error":{"code":400,"message":"User location is not supported for the API use.","status":"FAILED_PRECONDITION"}})";
        auto evs = parse_gemini_server_json(geo);
        assert(signature(evs) == "error");
        assert(evs[0].kind == Kind::Error);
        assert(evs[0].text == "User location is not supported for the API use.");
        assert(evs[0].error_kind == ErrorKind::GeoBlocked);
        assert(evs[0].fatal == false);
        assert(evs[0].before_ready == false);

        evs = parse_gemini_server_json(R"({"error":{"code":429,"message":"Quota exceeded for metric: generate_content_free_tier_input_tokens","status":"RESOURCE_EXHAUSTED"}})");
        assert(evs.size() == 1 && evs[0].error_kind == ErrorKind::Quota);
        evs = parse_gemini_server_json(R"({"error":{"code":403,"message":"This API key does not have access to the requested billing plan."}})");
        assert(evs.size() == 1 && evs[0].error_kind == ErrorKind::Quota);
        evs = parse_gemini_server_json(R"({"error":{"message":"Service UNAVAILABLE in your REGION"}})");
        assert(evs.size() == 1 && evs[0].error_kind == ErrorKind::GeoBlocked);
        // Keywords are case-insensitive; geo wins over quota (legacy checked the route first).
        evs = parse_gemini_server_json(R"({"error":{"message":"Country not supported, quota issues too"}})");
        assert(evs.size() == 1 && evs[0].error_kind == ErrorKind::GeoBlocked);

        evs = parse_gemini_server_json(R"({"error":{"code":400,"message":"API key not valid. Please pass a valid API key."}})");
        assert(evs.size() == 1 && evs[0].kind == Kind::Error);
        assert(evs[0].error_kind == ErrorKind::None);
        assert(evs[0].text == "API key not valid. Please pass a valid API key.");
        evs = parse_gemini_server_json(R"({"error":{"code":500,"message":"Internal error encountered.","status":"INTERNAL"}})");
        assert(evs.size() == 1 && evs[0].error_kind == ErrorKind::None);

        // Missing / non-string message -> legacy default text.
        evs = parse_gemini_server_json(R"({"error":{"code":500}})");
        assert(evs.size() == 1 && evs[0].text == "Gemini API error");
        evs = parse_gemini_server_json(R"({"error":{"message":42}})");
        assert(evs.size() == 1 && evs[0].text == "Gemini API error");
        // A non-object "error" is not an error frame.
        expect_signature(R"({"error":"boom"})", "");
        expect_signature(R"({"error":null})", "");
    }

    // --- goAway ---
    {
        auto evs = parse_gemini_server_json(R"({"goAway":{"timeLeft":"120s"}})");
        assert(evs.size() == 1 && evs[0].kind == Kind::GoingAway && evs[0].text == "120s");
        evs = parse_gemini_server_json(R"({"goAway":{}})");
        assert(evs.size() == 1 && evs[0].kind == Kind::GoingAway && evs[0].text.empty());
        // Present but not an object: still announced, no timeLeft to read.
        evs = parse_gemini_server_json(R"({"goAway":"120s"})");
        assert(evs.size() == 1 && evs[0].kind == Kind::GoingAway && evs[0].text.empty());
        expect_signature(R"({"goAway":{"timeLeft":"30s"},"serverContent":{"turnComplete":true}})", "going_away|turn_done");
    }

    // --- toolCall with two calls ---
    {
        const char* frame =
            R"({"toolCall":{"functionCalls":[)"
            R"({"name":"get_weather","args":{"city":"Казань","days":3}},)"
            R"({"id":"fc-2","name":"set_volume","args":{"percent":30,"target":"woofer"}}]}})";
        auto evs = parse_gemini_server_json(frame);
        assert(signature(evs) == "tool_calls");
        assert(evs[0].kind == Kind::ToolCalls && evs[0].calls.size() == 2);
        assert(evs[0].calls[0].id.empty() && evs[0].calls[0].name == "get_weather");
        assert(evs[0].calls[0].args.is_obj());
        assert(evs[0].calls[0].args.get("city")->as_str() == "Казань");
        assert(evs[0].calls[0].args.get("days")->as_int() == 3);
        assert(evs[0].calls[1].id == "fc-2" && evs[0].calls[1].name == "set_volume");
        assert(evs[0].calls[1].args.get("percent")->as_int() == 30);
        assert(evs[0].calls[1].args.get("target")->as_str() == "woofer");

        // Missing id / args -> "" / empty object (legacy defaults).
        evs = parse_gemini_server_json(R"({"toolCall":{"functionCalls":[{"name":"get_device_status"}]}})");
        assert(evs.size() == 1 && evs[0].calls.size() == 1);
        assert(evs[0].calls[0].id.empty() && evs[0].calls[0].args.is_obj() && evs[0].calls[0].args.obj_val.empty());
        // Missing / empty functionCalls -> one ToolCalls with no calls.
        evs = parse_gemini_server_json(R"({"toolCall":{"functionCalls":[]}})");
        assert(evs.size() == 1 && evs[0].kind == Kind::ToolCalls && evs[0].calls.empty());
        evs = parse_gemini_server_json(R"({"toolCall":{}})");
        assert(evs.size() == 1 && evs[0].kind == Kind::ToolCalls && evs[0].calls.empty());
        // A non-object toolCall is ignored.
        expect_signature(R"({"toolCall":true})", "");
        // Realistic shape: tool call followed by the end of the turn in the same frame.
        expect_signature(R"({"toolCall":{"functionCalls":[{"id":"a1","name":"stop_assistant","args":{}}]},"serverContent":{"turnComplete":true}})",
                         "tool_calls|turn_done");
    }

    // --- full serverContent frame: events in the legacy field-walk order ---
    {
        const char* frame =
            R"({"serverContent":{)"
            R"("interrupted":true,)"
            R"("inputTranscription":{"text":"привет"},)"
            R"("modelTurn":{"parts":[)"
            R"({"inlineData":{"mimeType":"audio/pcm;rate=24000","data":"AAECAwQF"}},)"
            R"({"text":"Let me think about the weather","thought":true},)"
            R"({"text":"Привет! Сейчас расскажу."}]},)"
            R"("outputTranscription":{"text":"Привет! Сейчас расскажу."},)"
            R"("turnComplete":true}})";
        auto evs = parse_gemini_server_json(frame);
        const std::string got = signature(evs);
        assert(got == "interrupted|user_text_delta|model_turn_begin|model_audio|model_text_delta|model_text_delta|turn_done");
        assert(evs[0].kind == Kind::Interrupted);
        assert(evs[1].kind == Kind::UserTextDelta && evs[1].text == "привет" && evs[1].user_text_is_late == false);
        assert(evs[2].kind == Kind::ModelTurnBegin && evs[2].text.empty());
        assert(evs[3].kind == Kind::ModelAudio);
        assert(evs[3].audio == std::vector<uint8_t>({0x00, 0x01, 0x02, 0x03, 0x04, 0x05}));
        assert(evs[3].audio_rate == 24000 && evs[3].item_id.empty());
        assert(evs[4].kind == Kind::ModelTextDelta && evs[4].text == "Привет! Сейчас расскажу.");
        assert(evs[5].kind == Kind::ModelTextDelta && evs[5].text == "Привет! Сейчас расскажу.");
        assert(evs[6].kind == Kind::TurnDone && evs[6].text.empty());
        // Nothing leaked into the audio/text fields of unrelated events.
        for (const auto& ev : evs) {
            if (ev.kind != Kind::ModelAudio) assert(ev.audio.empty());
            if (ev.kind == Kind::ModelAudio) assert(ev.text.empty());
            assert(ev.error_kind == ErrorKind::None && !ev.fatal && !ev.before_ready);
            assert(ev.calls.empty() && ev.close_code == 0 && ev.close_reason.empty() && ev.expires_at_unix == 0);
        }
    }

    // --- modelTurn details ---
    {
        // audio/L16 with rate -> parsed rate; default 24000 when absent / out of range.
        auto evs = parse_gemini_server_json(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"audio/L16;codec=pcm;rate=16000","data":"AAECAwQF"}}]}}})");
        assert(evs.size() == 2 && evs[1].kind == Kind::ModelAudio && evs[1].audio_rate == 16000 && evs[1].audio.size() == 6);
        evs = parse_gemini_server_json(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"AUDIO/PCM;rate=48000","data":"AAECAwQF"}}]}}})");
        assert(evs.size() == 2 && evs[1].audio_rate == 48000);
        evs = parse_gemini_server_json(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"data":"AAECAwQF"}}]}}})");
        assert(evs.size() == 2 && evs[1].audio_rate == 24000);
        evs = parse_gemini_server_json(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"audio/pcm;rate=96000","data":"AAECAwQF"}}]}}})");
        assert(evs.size() == 2 && evs[1].audio_rate == 24000);

        // Non-PCM mime or empty payload: dropped before decoding (legacy), turn still announced.
        expect_signature(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"audio/opus;rate=48000","data":"AAECAwQF"}}]}}})", "model_turn_begin");
        expect_signature(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"audio/pcm;rate=24000","data":""}}]}}})", "model_turn_begin");
        // inlineData wins over text in the same part (legacy if / else-if).
        expect_signature(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"audio/pcm;rate=24000","data":"AAECAwQF"},"text":"x"}]}}})", "model_turn_begin|model_audio");
        // Several audio parts keep their order.
        expect_signature(R"({"serverContent":{"modelTurn":{"parts":[{"inlineData":{"mimeType":"audio/pcm;rate=24000","data":"AAECAwQF"}},{"inlineData":{"mimeType":"audio/pcm;rate=24000","data":"AAECAwQF"}}]}}})", "model_turn_begin|model_audio|model_audio");
        // Empty deltas are ignored like in the legacy code.
        expect_signature(R"({"serverContent":{"inputTranscription":{"text":""},"outputTranscription":{"text":""},"modelTurn":{"parts":[{"text":""}]}}})", "model_turn_begin");
        // thought=true text is skipped; a non-bool thought counts as false.
        expect_signature(R"({"serverContent":{"modelTurn":{"parts":[{"text":"a","thought":true},{"text":"b","thought":"yes"},{"text":"c"}]}}})", "model_turn_begin|model_text_delta|model_text_delta");
        // modelTurn without / with a non-array parts list still announces the turn.
        expect_signature(R"({"serverContent":{"modelTurn":{}}})", "model_turn_begin");
        expect_signature(R"({"serverContent":{"modelTurn":{"parts":"oops"}}})", "model_turn_begin");
        // Non-string text fields are ignored.
        expect_signature(R"({"serverContent":{"inputTranscription":{"text":5},"outputTranscription":{"text":true},"modelTurn":{"parts":[{"text":1}]}}})", "model_turn_begin");
    }

    // --- turn completion ---
    expect_signature(R"({"serverContent":{"generationComplete":true}})", "turn_done");
    expect_signature(R"({"serverContent":{"turnComplete":true,"generationComplete":true}})", "turn_done");
    expect_signature(R"({"serverContent":{"turnComplete":false,"generationComplete":false}})", "");
    expect_signature(R"({"serverContent":{"generationComplete":1}})", "turn_done"); // truthy non-bool
    expect_signature(R"({"serverContent":{"interrupted":1}})", "interrupted");
    expect_signature(R"({"serverContent":{"interrupted":false}})", "");
    expect_signature(R"({"serverContent":{"interrupted":"true"}})", ""); // as_bool on a string -> false
    // interactionStatus is ignored (extended thinking is locked off).
    expect_signature(R"({"interactionStatus":"IDLE"})", "");
    expect_signature(R"({"interactionStatus":"IN_PROGRESS","serverContent":{"generationComplete":true}})", "turn_done");

    // --- non-JSON / non-object -> empty ---
    assert(parse_gemini_server_json("").empty());
    assert(parse_gemini_server_json("not json").empty());
    assert(parse_gemini_server_json("[1,2,3]").empty());
    assert(parse_gemini_server_json("null").empty());
    assert(parse_gemini_server_json("42").empty());
    assert(parse_gemini_server_json("\"str\"").empty());
    assert(parse_gemini_server_json(R"({"setupComplete":true} trailing)").empty());
    assert(parse_gemini_server_json(R"({"a":1)").empty());
    expect_signature(R"({})", "");

    // --- error AND setupComplete in one frame -> both events, error first ---
    {
        auto evs = parse_gemini_server_json(R"({"error":{"message":"Internal error encountered."},"setupComplete":true})");
        assert(signature(evs) == "error|ready");
        assert(evs[0].kind == Kind::Error && evs[0].error_kind == ErrorKind::None);
        assert(evs[1].kind == Kind::Ready);
    }

    // --- everything at once keeps the global order ---
    {
        auto evs = parse_gemini_server_json(
            R"({"error":{"message":"quota"},"setupComplete":true,"goAway":{"timeLeft":"30s"},)"
            R"("toolCall":{"functionCalls":[{"id":"1","name":"get_device_status","args":{}}]},)"
            R"("serverContent":{"inputTranscription":{"text":"статус"},"outputTranscription":{"text":"Ок"},"turnComplete":true}})");
        assert(signature(evs) == "error|ready|going_away|tool_calls|user_text_delta|model_text_delta|turn_done");
        assert(evs[0].error_kind == ErrorKind::Quota);
        assert(evs[2].text == "30s");
        assert(evs[3].calls.size() == 1 && evs[3].calls[0].name == "get_device_status");
        assert(evs[4].text == "статус" && evs[5].text == "Ок");
    }

    // --- classify_gemini_close ---
    assert(classify_gemini_close(1007, "") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(1006, "") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(0, "") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(1000, "User country is not supported") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(1000, "unsupported region") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(1000, "LOCATION not supported") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(1011, "") == ErrorKind::Quota);
    assert(classify_gemini_close(1000, "Quota exceeded") == ErrorKind::Quota);
    assert(classify_gemini_close(1000, "billing") == ErrorKind::Quota);
    assert(classify_gemini_close(1000, "plan required") == ErrorKind::Quota);
    assert(classify_gemini_close(1000, "") == ErrorKind::None);
    assert(classify_gemini_close(1000, "normal closure") == ErrorKind::None);
    assert(classify_gemini_close(1008, "policy violation") == ErrorKind::None);
    assert(classify_gemini_close(1013, "try again later") == ErrorKind::None);
    assert(classify_gemini_close(4000, "") == ErrorKind::None);
    // Geo takes precedence over quota (legacy tried the route fallback first).
    assert(classify_gemini_close(1007, "quota") == ErrorKind::GeoBlocked);
    assert(classify_gemini_close(0, "billing") == ErrorKind::GeoBlocked);

    return 0;
}
