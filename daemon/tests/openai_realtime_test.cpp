// zig's -O1 defines NDEBUG, which would turn every assert below into a no-op.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "assistant/openai_realtime.hpp"
#include "assistant/live_event.hpp"
#include "utils/base64.hpp"
#include "utils/json_min.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace {

using openstation::live::ErrorKind;
using openstation::live::LiveEvent;
using openstation::openai_rt::ErrorInfo;
using openstation::openai_rt::Session;
using openstation::openai_rt::SessionParams;
using Kind = LiveEvent::Kind;
using openstation::json::Value;

// ---------------------------------------------------------------- helpers ---

std::string signature(const std::vector<LiveEvent>& evs) {
    std::string s;
    for (size_t i = 0; i < evs.size(); ++i) {
        if (i) s += '|';
        s += openstation::live::kind_name(evs[i].kind);
    }
    return s;
}

Value parse(const std::string& frame) {
    Value v;
    assert(openstation::json::Parser::parse(frame, v) && v.is_obj());
    return v;
}

std::string type_of(const std::string& frame) {
    const Value v = parse(frame);
    return v.get("type") ? v.get("type")->as_str() : std::string();
}

size_t count_type(const std::vector<std::string>& tx, const char* type) {
    size_t n = 0;
    for (const std::string& f : tx) {
        if (type_of(f) == type) ++n;
    }
    return n;
}

std::string b64_zeros(size_t bytes) {
    const std::vector<uint8_t> v(bytes, 0);
    return openstation::b64::encode(v.data(), v.size());
}

std::string frame(const char* type, const char* id, size_t bytes) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str("response.output_audio.delta");
    m["response_id"] = Value::make_str(id);
    m["item_id"] = Value::make_str(type);
    m["output_index"] = Value::make_int(0);
    m["content_index"] = Value::make_int(0);
    m["delta"] = Value::make_str(b64_zeros(bytes));
    return m.dump(-1);
}

// response.output_audio.delta of `bytes` PCM bytes for item `item` of response `rid`.
std::string audio_delta(const char* rid, const char* item, size_t bytes) {
    return frame(item, rid, bytes);
}

std::string text_delta(const char* type, const char* rid, const char* text) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str(type);
    m["response_id"] = Value::make_str(rid);
    m["item_id"] = Value::make_str("item_asst");
    m["delta"] = Value::make_str(text);
    return m.dump(-1);
}

std::string response_created(const char* rid) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str("response.created");
    Value r = Value::make_obj();
    r["id"] = Value::make_str(rid);
    r["status"] = Value::make_str("in_progress");
    m["response"] = std::move(r);
    return m.dump(-1);
}

std::string response_done(const char* rid, const char* status, const char* detail_code = nullptr) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str("response.done");
    Value r = Value::make_obj();
    r["id"] = Value::make_str(rid);
    r["status"] = Value::make_str(status);
    if (detail_code) {
        Value sd = Value::make_obj();
        Value e = Value::make_obj();
        e["code"] = Value::make_str(detail_code);
        e["message"] = Value::make_str("boom");
        sd["error"] = std::move(e);
        r["status_details"] = std::move(sd);
    } else {
        r["status_details"] = Value::make_null();
    }
    Value usage = Value::make_obj();
    usage["total_tokens"] = Value::make_int(253);
    Value det = Value::make_obj();
    det["cached_tokens"] = Value::make_int(64);
    usage["input_token_details"] = std::move(det);
    r["usage"] = std::move(usage);
    m["response"] = std::move(r);
    return m.dump(-1);
}

std::string input_committed(const char* item) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str("input_audio_buffer.committed");
    m["item_id"] = Value::make_str(item);
    m["previous_item_id"] = Value::make_null();
    return m.dump(-1);
}

std::string transcription(const char* kind, const char* item, const char* text) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str(std::string("conversation.item.input_audio_transcription.") + kind);
    m["item_id"] = Value::make_str(item);
    m["content_index"] = Value::make_int(0);
    m[kind == std::string("delta") ? "delta" : "transcript"] = Value::make_str(text);
    return m.dump(-1);
}

std::string function_call_done(const char* rid, const char* call_id, const char* name, const char* args) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str("response.function_call_arguments.done");
    m["response_id"] = Value::make_str(rid);
    m["item_id"] = Value::make_str("item_fc");
    m["output_index"] = Value::make_int(0);
    m["call_id"] = Value::make_str(call_id);
    m["name"] = Value::make_str(name);
    m["arguments"] = Value::make_str(args);
    return m.dump(-1);
}

std::string error_frame(const char* type, const char* code, const char* message, const char* param = nullptr,
                        const char* event_id = nullptr) {
    Value m = Value::make_obj();
    m["type"] = Value::make_str("error");
    m["event_id"] = Value::make_str("event_srv");
    Value e = Value::make_obj();
    e["type"] = Value::make_str(type);
    e["code"] = code ? Value::make_str(code) : Value::make_null();
    e["message"] = Value::make_str(message);
    e["param"] = param ? Value::make_str(param) : Value::make_null();
    e["event_id"] = event_id ? Value::make_str(event_id) : Value::make_null();
    m["error"] = std::move(e);
    return m.dump(-1);
}

// A session that has completed the handshake (session.created -> session.updated).
struct Fixture {
    Session sess;
    std::vector<std::string> tx;
    int64_t now = 1000;

    explicit Fixture(const SessionParams& p = SessionParams()) : sess(p) {
        auto evs = sess.on_server_frame(R"({"type":"session.created","event_id":"e1","session":{"id":"sess_1","expires_at":1756324625}})",
                                        now, tx);
        assert(evs.empty() && tx.size() == 1);
        evs = sess.on_server_frame(R"({"type":"session.updated","event_id":"e2","session":{"id":"sess_1","expires_at":1756324832}})",
                                   now, tx);
        assert(signature(evs) == "ready");
        tx.clear();
    }

    std::vector<LiveEvent> feed(const std::string& f) { return sess.on_server_frame(f, now, tx); }
    std::vector<LiveEvent> tick(int64_t t) { return sess.take_due(t, tx); }

    // User speaks one chunk and ends the turn -> response.create in tx.
    void start_turn(const char* rid) {
        const std::vector<int16_t> pcm(1600, 0);
        sess.on_audio_16k(pcm.data(), pcm.size(), tx);
        assert(sess.appended());
        sess.end_turn(tx);
        assert(!sess.appended());
        assert(sess.response_active());
        auto evs = feed(response_created(rid));
        assert(signature(evs) == "model_turn_begin");
    }
};

std::vector<std::string> item_ops(const std::vector<std::string>& tx, const char* type) {
    std::vector<std::string> out;
    for (const std::string& f : tx) {
        if (type_of(f) != type) continue;
        const Value v = parse(f);
        assert(v.get("event_id") && !v.get("event_id")->as_str().empty());
        assert(v.get("item_id"));
        out.push_back(v.get("item_id")->as_str());
    }
    return out;
}

std::string event_id_of(const std::vector<std::string>& tx, const char* type) {
    for (const std::string& f : tx) {
        if (type_of(f) == type) return parse(f).get("event_id")->as_str();
    }
    return std::string();
}

const char kGeoBody[] =
    "{\"error\":{\"message\":\"Country, region, or territory not supported\",\"type\":\"request_forbidden\","
    "\"param\":null,\"code\":\"unsupported_country_region_territory\"}}";

ErrorInfo upgrade(int status, const std::string& body, const std::string& err = "HTTP upgrade rejected") {
    openstation::WsUpgradeInfo info;
    info.status = status;
    info.status_line = "HTTP/1.1 " + std::to_string(status) + " X";
    info.body_prefix = body;
    return openstation::openai_rt::classify_upgrade_failure(info, err);
}

ErrorInfo inband(const char* type, const char* code, const char* message, bool before_ready = false,
                 const char* param = nullptr) {
    Value e = Value::make_obj();
    e["type"] = Value::make_str(type);
    e["code"] = code ? Value::make_str(code) : Value::make_null();
    e["message"] = Value::make_str(message);
    e["param"] = param ? Value::make_str(param) : Value::make_null();
    e["event_id"] = Value::make_str("evt_7");
    return openstation::openai_rt::classify_inband_error(e, before_ready);
}

// ----------------------------------------------------------- pure helpers ---

void test_pure_helpers() {
    using namespace openstation::openai_rt;

    assert(model_allowed("gpt-realtime-2.1-mini"));
    assert(model_allowed("gpt-realtime-2.1"));
    assert(!model_allowed("gpt-realtime"));
    assert(!model_allowed("gpt-4o-realtime-preview"));
    assert(!model_allowed(""));

    // sanitize_api_key: Bearer prefix (any case), whitespace, control bytes, cap
    assert(sanitize_api_key("sk-abc") == "sk-abc");
    assert(sanitize_api_key("Bearer sk-abc") == "sk-abc");
    assert(sanitize_api_key("bearer   sk-abc") == "sk-abc");
    assert(sanitize_api_key("  BEARER\tsk-abc\r\n") == "sk-abc");
    assert(sanitize_api_key("sk-a\r\nX-Injected: 1") == "sk-aX-Injected:1");
    assert(sanitize_api_key("sk a b") == "skab");
    assert(sanitize_api_key("") == "");
    assert(sanitize_api_key("Bearer") == "Bearer");
    assert(sanitize_api_key(std::string(300, 'k')).size() == 256);
    {
        const std::string capped = sanitize_api_key("Bearer " + std::string(300, 'k'));
        assert(capped.size() == 256 && capped[0] == 'k');
    }

    // scrub_secrets: sk-<8+ key chars> -> sk-***, shorter fragments untouched
    assert(scrub_secrets("Incorrect API key provided: sk-proj-ABCDEFGH12345. Please") ==
           "Incorrect API key provided: sk-***. Please");
    assert(scrub_secrets("key sk-abcdefgh key") == "key sk-*** key");
    assert(scrub_secrets("sk-short") == "sk-short");
    assert(scrub_secrets("sk-") == "sk-");
    assert(scrub_secrets("no secrets here") == "no secrets here");
    assert(scrub_secrets("") == "");
    assert(scrub_secrets("sk-abc12345 sk-defghijk") == "sk-*** sk-***");
    assert(scrub_secrets("xsk-12345678") == "xsk-***");
    assert(scrub_secrets("sk-ABCDEFGH!") == "sk-***!");  // '!' ends the run
    assert(scrub_secrets("disk-1234567") == "disk-1234567");        // 7 chars -> below the threshold
    assert(scrub_secrets("risk-management") == "risk-***");         // no word boundary, same as the regex
    assert(scrub_secrets(std::string("sk-") + std::string(8, '_')) == "sk-***");

    // header validation delegates to the RFC 7230 token rules of the transport
    assert(valid_header_name("Authorization"));
    assert(valid_header_name("!#$%&'*+-.^_`|~0Az"));
    assert(!valid_header_name(""));
    assert(!valid_header_name("Bad Name"));
    assert(!valid_header_name("X\r\nY"));
    assert(valid_header_value("Bearer abc"));
    assert(!valid_header_value(""));
    assert(!valid_header_value("Bearer abc\r\nInjected: 1"));
    assert(!valid_header_value(std::string("a\0b", 3)));
    assert(valid_header_value(" a b "));

    // ws_path: percent-encoding keeps unreserved characters
    openstation::AssistantConfig c;
    assert(ws_path(c) == "/v1/realtime?model=gpt-realtime-2.1-mini");
    c.openai_model = "gpt realtime/2.1~x";
    assert(ws_path(c) == "/v1/realtime?model=gpt%20realtime%2F2.1~x");
    c.openai_model.clear();
    assert(ws_path(c) == "/v1/realtime?model=gpt-realtime-2.1-mini");

    // handshake headers: sanitized key, none without a key
    c.openai_api_key = "Bearer sk-secret";
    auto hdrs = handshake_headers(c);
    assert(hdrs.size() == 1 && hdrs[0].first == "Authorization" && hdrs[0].second == "Bearer sk-secret");
    c.openai_api_key = " \r\n";
    assert(handshake_headers(c).empty());

    // clean_keywords: strips <, >, CR, LF; trims; drops empties and duplicates; keeps order
    {
        std::vector<std::string> kw = {"<Алиса>", "Яндекс Музыка\r\n", "  ", "Яндекс Музыка", "Моя\nволна",
                                       "\tМоя волна \r"};
        const std::vector<std::string> clean = clean_keywords(kw);
        assert(clean.size() == 4);
        assert(clean[0] == "Алиса" && clean[1] == "Яндекс Музыка" && clean[2] == "Мояволна" && clean[3] == "Моя волна");
        assert(clean_keywords({}).empty());
    }

    // convert_tool_decls: UPPERCASE -> lower-case recursively, behavior dropped, enum/required kept
    {
        const char* decls =
            R"([{"name":"get_weather","description":"Weather","behavior":"BLOCKING",)"
            R"("parameters":{"type":"OBJECT","properties":{"city":{"type":"STRING","description":"City"},)"
            R"("days":{"type":"INTEGER"},"flags":{"type":"ARRAY","items":{"type":"STRING"}},)"
            R"("opts":{"type":"OBJECT","properties":{"q":{"type":"BOOLEAN","enum":["A","B"]}}}},)"
            R"("required":["city","days"]}},)"
            R"({"name":"no_params","description":"x","behavior":"NON_BLOCKING"},)"
            R"({"type":"function","name":"already","parameters":{"type":"object","properties":{"a":{"type":"string"}}}},)"
            R"("junk"])";
        Value src;
        assert(openstation::json::Parser::parse(decls, src));
        const Value tools = convert_tool_decls(src);
        assert(tools.is_arr() && tools.arr_val.size() == 3);
        const Value& w = tools.arr_val[0];
        assert(w.get("type")->as_str() == "function" && w.get("name")->as_str() == "get_weather");
        assert(!w.get("behavior"));
        assert(w.get("description")->as_str() == "Weather");
        const Value* p = w.get("parameters");
        assert(p && p->get("type")->as_str() == "object");
        const Value* props = p->get("properties");
        assert(props->get("city")->get("type")->as_str() == "string");
        assert(props->get("city")->get("description")->as_str() == "City");
        assert(props->get("days")->get("type")->as_str() == "integer");
        assert(props->get("flags")->get("items")->get("type")->as_str() == "string");
        const Value* opts = props->get("opts");
        assert(opts->get("type")->as_str() == "object");
        assert(opts->get("properties")->get("q")->get("type")->as_str() == "boolean");
        assert(opts->get("properties")->get("q")->get("enum")->arr_val.size() == 2);
        assert(p->get("required")->arr_val.size() == 2 && p->get("required")->arr_val[0].as_str() == "city");
        const Value& n = tools.arr_val[1];
        assert(n.get("name")->as_str() == "no_params" && !n.get("behavior"));
        assert(n.get("parameters")->get("type")->as_str() == "object");
        assert(n.get("parameters")->get("properties")->is_obj() && n.get("parameters")->get("properties")->obj_val.empty());
        assert(!n.get("required"));
        const Value& a = tools.arr_val[2];
        assert(a.get("name")->as_str() == "already");
        assert(a.get("parameters")->get("properties")->get("a")->get("type")->as_str() == "string");
        assert(convert_tool_decls(Value::make_null()).arr_val.empty());
        // single object input is accepted as one declaration
        Value one;
        assert(openstation::json::Parser::parse(R"({"name":"solo","parameters":{"type":"OBJECT","properties":{"x":{"type":"NUMBER"}}}})", one));
        const Value t2 = convert_tool_decls(one);
        assert(t2.arr_val.size() == 1 && t2.arr_val[0].get("parameters")->get("properties")->get("x")->get("type")->as_str() == "number");
    }

    // user_text_for returns the stored text or a default per kind
    {
        ErrorInfo info;
        info.kind = ErrorKind::Quota;
        assert(user_text_for(info) != "");
        info.text = "custom";
        assert(user_text_for(info) == "custom");
    }
}

// -------------------------------------------------------- session.update ---

void test_session_update_content() {
    SessionParams p;
    p.instructions = "Be brief.";
    p.voice = "cedar";
    p.vad_silence_ms = 900;
    p.keywords = {"<Алиса>", "Яндекс Музыка"};
    {
        Value tools = Value::make_arr();
        Value t = Value::make_obj();
        t["type"] = Value::make_str("function");
        t["name"] = Value::make_str("web_search");
        tools.push(std::move(t));
        p.tools = tools;
    }

    // manual mode: turn_detection null, tools passed through, tool_choice auto
    {
        std::vector<std::string> tx;
        Session sess(p);
        auto evs = sess.on_server_frame(R"({"type":"session.created","session":{"id":"s","expires_at":1756324625}})", 1000, tx);
        assert(evs.empty() && tx.size() == 1);
        const Value u = parse(tx[0]);
        assert(u.get("type")->as_str() == "session.update");
        assert(u.get("event_id") && u.get("event_id")->as_str() == "evt_1");
        const Value* s = u.get("session");
        assert(s->get("type")->as_str() == "realtime");
        assert(s->get("instructions")->as_str() == "Be brief.");
        assert(s->get("output_modalities")->arr_val.size() == 1 && s->get("output_modalities")->arr_val[0].as_str() == "audio");
        const Value* in = s->get("audio")->get("input");
        assert(in->get("format")->get("type")->as_str() == "audio/pcm");
        assert(in->get("format")->get("rate")->as_int() == 24000);
        assert(in->get("turn_detection")->is_null());
        assert(in->get("noise_reduction")->is_null());
        const Value* tr = in->get("transcription");
        assert(tr->get("model")->as_str() == "gpt-transcribe");
        assert(tr->get("languages")->arr_val.size() == 2 && tr->get("languages")->arr_val[0].as_str() == "ru" &&
               tr->get("languages")->arr_val[1].as_str() == "en");
        assert(tr->get("keywords")->arr_val.size() == 2 && tr->get("keywords")->arr_val[0].as_str() == "Алиса" &&
               tr->get("keywords")->arr_val[1].as_str() == "Яндекс Музыка");
        const Value* out = s->get("audio")->get("output");
        assert(out->get("format")->get("rate")->as_int() == 24000);
        assert(out->get("voice")->as_str() == "cedar");
        assert(out->get("speed")->as_int() == 1);
        assert(s->get("tools")->arr_val.size() == 1 && s->get("tools")->arr_val[0].get("name")->as_str() == "web_search");
        assert(s->get("tool_choice")->as_str() == "auto");
        assert(!s->get("reasoning") && !s->get("parallel_tool_calls") && !s->get("max_response_output_tokens"));
        assert(tx[0].find('<') == std::string::npos || tx[0].find("<Алиса>") == std::string::npos);
    }

    // announcement: tools [] + tool_choice none
    {
        SessionParams a = p;
        a.announcement = true;
        std::vector<std::string> tx;
        Session sess(a);
        sess.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 1000, tx);
        const Value parsed = parse(tx[0]); // Own the JSON while its child pointer is used.
        const Value* s = parsed.get("session");
        assert(s->get("tools")->is_arr() && s->get("tools")->arr_val.empty());
        assert(s->get("tool_choice")->as_str() == "none");
    }

    // server_vad hybrid: create_response/interrupt_response off, silence clamped
    {
        SessionParams v = p;
        v.turn_mode = "server_vad";
        v.vad_silence_ms = 900;
        std::vector<std::string> tx;
        Session sess(v);
        sess.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 1000, tx);
        const Value parsed = parse(tx[0]); // Own the JSON while its child pointer is used.
        const Value* td = parsed.get("session")->get("audio")->get("input")->get("turn_detection");
        assert(td->get("type")->as_str() == "server_vad");
        assert(td->get("threshold")->as_double() == 0.5);
        assert(td->get("prefix_padding_ms")->as_int() == 300);
        assert(td->get("silence_duration_ms")->as_int() == 600);
        assert(td->get("create_response")->as_bool() == false);
        assert(td->get("interrupt_response")->as_bool() == false);
    }
    {
        SessionParams v = p;
        v.turn_mode = "server_vad";
        v.vad_silence_ms = 500;   // 500 - 300 = 200 -> clamped to 300
        std::vector<std::string> tx;
        Session sess(v);
        sess.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 1000, tx);
        const Value parsed = parse(tx[0]); // Own the JSON while its child pointer is used.
        const Value* td = parsed.get("session")->get("audio")->get("input")->get("turn_detection");
        assert(td->get("silence_duration_ms")->as_int() == 300);
    }
    {
        SessionParams v = p;
        v.turn_mode = "server_vad";
        v.vad_silence_ms = 5000;  // 4700 -> clamped to 2000
        std::vector<std::string> tx;
        Session sess(v);
        sess.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 1000, tx);
        const Value parsed = parse(tx[0]); // Own the JSON while its child pointer is used.
        const Value* td = parsed.get("session")->get("audio")->get("input")->get("turn_detection");
        assert(td->get("silence_duration_ms")->as_int() == 2000);
    }

    // transcription off: null
    {
        SessionParams q = p;
        q.transcription = false;
        std::vector<std::string> tx;
        Session sess(q);
        sess.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 1000, tx);
        const Value parsed = parse(tx[0]); // Own the JSON while its child pointer is used.
        const Value* in = parsed.get("session")->get("audio")->get("input");
        assert(in->get("transcription")->is_null());
    }

    // default voice when empty; a second session.created would reuse nothing (fresh object per connection)
    {
        SessionParams d;
        std::vector<std::string> tx;
        Session sess(d);
        sess.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 1000, tx);
        const Value parsed = parse(tx[0]); // Own the JSON while its child pointer is used.
        const Value* out = parsed.get("session")->get("audio")->get("output");
        assert(out->get("voice")->as_str() == "marin");
        assert(parse(tx[0]).get("session")->get("instructions")->as_str() == "");
        assert(parse(tx[0]).get("session")->get("tools")->arr_val.empty());
        assert(parse(tx[0]).get("session")->get("tool_choice")->as_str() == "auto");
    }

    // non-object / non-JSON frames: no events, no frames
    {
        SessionParams d;
        std::vector<std::string> tx;
        Session sess(d);
        assert(sess.on_server_frame("", 0, tx).empty());
        assert(sess.on_server_frame("not json", 0, tx).empty());
        assert(sess.on_server_frame("[1,2]", 0, tx).empty());
        assert(sess.on_server_frame("null", 0, tx).empty());
        assert(sess.on_server_frame(R"({"type":"unknown.event","x":1})", 0, tx).empty());
        assert(sess.on_server_frame("{}", 0, tx).empty());
        assert(tx.empty() && !sess.ready());
    }
}

// --------------------------------------------------------- Ready/expires ---

void test_ready_and_expires() {
    Fixture f;
    assert(f.sess.ready());
    assert(f.sess.expires_at() == 1756324832);  // refreshed by session.updated
    // conversation.created: nothing
    assert(f.feed(R"({"type":"conversation.created","conversation":{"id":"c1"}})").empty());
    // Ready with expires_at from created when session.updated carries none
    {
        std::vector<std::string> tx;
        Session s((SessionParams()));
        s.on_server_frame(R"({"type":"session.created","session":{"id":"s","expires_at":1756324625}})", 1000, tx);
        auto evs = s.on_server_frame(R"({"type":"session.updated","session":{"id":"s"}})", 1000, tx);
        assert(signature(evs) == "ready" && evs[0].expires_at_unix == 1756324625 && s.expires_at() == 1756324625);
    }
}

// ---------------------------------------------------------- audio framing ---

void test_audio_framing() {
    Fixture f;
    std::vector<int16_t> pcm(1600);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<int16_t>((i * 7) % 3000 - 1500);
    f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
    assert(f.tx.size() == 1);
    const Value a = parse(f.tx[0]);
    assert(a.get("type")->as_str() == "input_audio_buffer.append");
    assert(!a.get("event_id"));
    assert(a.get("audio")->as_str().size() == 6400);  // 2400 samples * 2 bytes -> 4800 bytes -> 6400 chars
    const std::vector<uint8_t> bytes = openstation::b64::decode(a.get("audio")->as_str());
    assert(bytes.size() == 4800);
    assert(f.sess.appended());
    // an odd leftover sample alone yields nothing; paired with the next one it does
    f.tx.clear();
    f.sess.on_audio_16k(pcm.data(), 1, f.tx);
    assert(f.tx.empty());
    f.sess.on_audio_16k(pcm.data(), 1, f.tx);
    assert(f.tx.size() == 1);
    assert(openstation::b64::decode(parse(f.tx[0]).get("audio")->as_str()).size() == 6);  // 3 samples
    f.tx.clear();
    f.sess.on_audio_16k(nullptr, 0, f.tx);
    assert(f.tx.empty());
    // clear_input_buffer
    f.sess.clear_input_buffer(f.tx);
    assert(f.tx.size() == 1 && type_of(f.tx[0]) == "input_audio_buffer.clear" && !f.sess.appended());
}

// ---------------------------------------------------------------- end_turn ---

void test_end_turn() {
    // empty buffer -> nothing
    {
        Fixture f;
        f.sess.end_turn(f.tx);
        assert(f.tx.empty() && !f.sess.response_active());
    }
    // inactive -> commit + create
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx);
        assert(f.tx.size() == 2);
        assert(type_of(f.tx[0]) == "input_audio_buffer.commit" && parse(f.tx[0]).get("event_id"));
        assert(type_of(f.tx[1]) == "response.create" && parse(f.tx[1]).get("event_id"));
        f.sess.end_turn(f.tx);  // buffer empty again: nothing more
        assert(f.tx.size() == 2);
    }
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx);
        assert(f.tx.size() == 2 && type_of(f.tx[0]) == "input_audio_buffer.commit" && type_of(f.tx[1]) == "response.create");
        assert(f.sess.response_active() && !f.sess.cancel_pending() && !f.sess.tools_pending());
        assert(parse(f.tx[1]).get("event_id") && !parse(f.tx[1]).get("response_id"));
        // done{completed} without defer: no second create
        f.tx.clear();
        auto evs = f.feed(response_done("resp_1", "completed"));
        assert(signature(evs) == "turn_done" && f.tx.empty() && !f.sess.response_active());
        assert(f.sess.diag().responses == 1 && f.sess.diag().last_usage_total == 253 && f.sess.diag().last_usage_cached == 64);
    }
    // active -> commit only; the deferred create goes out on done
    {
        Fixture f;
        f.start_turn("resp_1");
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "input_audio_buffer.commit");
        assert(f.sess.response_active());
        f.sess.end_turn(f.tx);  // nothing appended since: ignored
        assert(f.tx.size() == 1);
        auto evs = f.feed(response_done("resp_1", "completed"));
        assert(signature(evs) == "turn_done");
        assert(f.tx.size() == 2 && type_of(f.tx[1]) == "response.create" && f.sess.response_active());
        // the next done must not create again
        f.feed(response_created("resp_2"));
        f.tx.clear();
        evs = f.feed(response_done("resp_2", "completed"));
        assert(signature(evs) == "turn_done" && f.tx.empty() && !f.sess.response_active());
    }
    // failed / incomplete -> TurnDone too, with the detail in text, no create
    {
        Fixture f;
        f.start_turn("resp_1");
        f.tx.clear();
        auto evs = f.feed(response_done("resp_1", "failed", "server_error"));
        assert(signature(evs) == "turn_done" && evs[0].text.find("failed") != std::string::npos &&
               evs[0].text.find("server_error") != std::string::npos);
        assert(f.tx.empty() && !f.sess.response_active());
        f.start_turn("resp_2");
        f.tx.clear();
        evs = f.feed(response_done("resp_2", "incomplete"));
        assert(signature(evs) == "turn_done" && evs[0].text == "incomplete" && !f.sess.response_active());
    }
}

// The server rejects a commit with < 100 ms of audio; a create after that rejection makes the
// model re-answer the previous turn. The adapter must not send such a commit at all.
void test_end_turn_min_audio() {
    Fixture f;
    assert(f.sess.appended_ms() == 0);
    // 80 ms of noise (the on-station log: "buffer only has 80.00ms") -> no commit, no create
    const std::vector<int16_t> pcm(1280, 0);
    f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
    assert(f.sess.appended() && f.sess.appended_ms() == 80);
    f.tx.clear();
    f.sess.end_turn(f.tx);
    assert(f.tx.empty() && !f.sess.response_active() && f.sess.appended() && f.sess.appended_ms() == 80);
    // the host drops it explicitly
    f.sess.clear_input_buffer(f.tx);
    assert(f.tx.size() == 1 && type_of(f.tx[0]) == "input_audio_buffer.clear");
    assert(!f.sess.appended() && f.sess.appended_ms() == 0);
    // 40 ms + 80 ms = 120 ms -> commit + create, counter back to zero
    f.tx.clear();
    const std::vector<int16_t> pcm40(640, 0);
    f.sess.on_audio_16k(pcm40.data(), pcm40.size(), f.tx);
    f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
    assert(f.sess.appended_ms() == 120);
    f.tx.clear();
    f.sess.end_turn(f.tx);
    assert(f.tx.size() == 2 && type_of(f.tx[0]) == "input_audio_buffer.commit" && type_of(f.tx[1]) == "response.create");
    assert(f.sess.appended_ms() == 0 && f.sess.response_active());
    // a single leftover sample yields no frame and no time
    f.tx.clear();
    f.sess.on_audio_16k(pcm.data(), 1, f.tx);
    assert(f.tx.empty() && !f.sess.appended() && f.sess.appended_ms() == 0);
}

// --------------------------------------------------------------- send_text ---

void test_send_text() {
    Fixture f;
    f.sess.send_text("Как дела?", f.tx);
    assert(f.tx.size() == 2);
    const Value c = parse(f.tx[0]);
    assert(c.get("type")->as_str() == "conversation.item.create" && c.get("event_id"));
    const Value* item = c.get("item");
    assert(item->get("type")->as_str() == "message" && item->get("role")->as_str() == "user");
    assert(item->get("content")->arr_val.size() == 1);
    assert(item->get("content")->arr_val[0].get("type")->as_str() == "input_text");
    assert(item->get("content")->arr_val[0].get("text")->as_str() == "Как дела?");
    assert(type_of(f.tx[1]) == "response.create" && f.sess.response_active() && !f.sess.appended());
    // appended_ is untouched: the host clears the buffer separately
    const std::vector<int16_t> pcm(1600, 0);
    f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
    f.tx.clear();
    f.sess.send_text("Ещё", f.tx);
    assert(f.tx.size() == 2 && f.sess.appended());
    // a deferred create is cleared: after done only the text create exists
    {
        Fixture g;
        g.start_turn("resp_1");
        const std::vector<int16_t> pcm2(1600, 0);
        g.sess.on_audio_16k(pcm2.data(), pcm2.size(), g.tx);
        g.sess.end_turn(g.tx);  // defer
        g.tx.clear();
        g.sess.send_text("текст", g.tx);
        assert(g.tx.size() == 2);
        g.feed(response_created("resp_2"));
        g.tx.clear();
        auto evs = g.feed(response_done("resp_2", "completed"));
        assert(signature(evs) == "turn_done" && g.tx.empty() && !g.sess.response_active());
    }
}

// -------------------------------------------------------- send_tool_results ---

void test_send_tool_results() {
    Value ok = Value::make_obj();
    ok["ok"] = Value::make_bool(true);
    ok["value"] = Value::make_int(42);
    {
        Fixture f;
        std::vector<std::pair<std::string, Value>> results = {{"call_1", ok}, {"call_2", ok}};
        f.sess.send_tool_results(results, true, f.tx);
        assert(f.tx.size() == 3);
        for (size_t i = 0; i < 2; ++i) {
            const Value c = parse(f.tx[i]);
            assert(c.get("type")->as_str() == "conversation.item.create" && c.get("event_id"));
            const Value* item = c.get("item");
            assert(item->get("type")->as_str() == "function_call_output");
            assert(item->get("call_id")->as_str() == (i == 0 ? "call_1" : "call_2"));
            assert(item->get("output")->as_str() == ok.dump(-1));
        }
        assert(type_of(f.tx[2]) == "response.create" && f.sess.response_active() && !f.sess.tools_pending());
        // done of that response: nothing deferred
        f.feed(response_created("resp_2"));
        f.tx.clear();
        auto evs = f.feed(response_done("resp_2", "completed"));
        assert(signature(evs) == "turn_done" && f.tx.empty());
    }
    {
        // continue_turn=false: outputs only
        Fixture f;
        std::vector<std::pair<std::string, Value>> results = {{"call_1", Value::make_str("plain text")}};
        f.sess.send_tool_results(results, false, f.tx);
        assert(f.tx.size() == 1);
        assert(parse(f.tx[0]).get("item")->get("output")->as_str() == "plain text");
        assert(!f.sess.response_active());
    }
    {
        // oversize output: capped with the marker, UTF-8 safe
        Fixture f;
        std::string big;
        for (int i = 0; i < 9000; ++i) big += "\xD0\xB1";  // 18000 bytes of Cyrillic "б"
        std::vector<std::pair<std::string, Value>> results = {{"call_1", Value::make_str(big)}};
        f.sess.send_tool_results(results, false, f.tx);
        assert(f.tx.size() == 1);
        const std::string out = parse(f.tx[0]).get("item")->get("output")->as_str();
        assert(out.size() <= openstation::openai_rt::kMaxToolOutputBytes);
        assert(out.find("...[обрезано OpenStation, 18000 байт]") != std::string::npos);
        assert(out.find("\xD0\xB1") != std::string::npos);
        // the cut ends on a whole character: the last "б" before the marker is D0 B1
        const size_t marker = out.find("...[обрезано");
        assert(marker != std::string::npos);
        assert(static_cast<unsigned char>(out[marker - 1]) == 0xB1 && static_cast<unsigned char>(out[marker - 2]) == 0xD0);
        assert(out.compare(0, marker, big, 0, marker) == 0);  // prefix of the original, nothing else altered
    }
}

// --------------------------------------------- ToolCalls wait for transcript ---

void test_tool_calls_wait_for_transcript() {
    // transcript completed before the 400 ms deadline -> immediate
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(input_committed("user_1"));
        f.feed(function_call_done("resp_1", "call_1", "get_weather", R"({"city":"Казань"})"));
        f.feed(function_call_done("resp_1", "call_2", "set_volume", R"({"percent":30})"));
        f.tx.clear();
        f.now = 1500;
        auto evs = f.feed(response_done("resp_1", "completed"));
        assert(evs.empty() && f.tx.empty() && !f.sess.response_active() && f.sess.tools_pending());
        assert(f.tick(1550).empty());  // no transcript yet
        f.now = 1600;
        evs = f.feed(transcription("delta", "user_1", "привет"));
        assert(signature(evs) == "user_text_delta" && evs[0].text == "привет" && evs[0].user_text_is_late);
        assert(!evs[0].user_text_final);
        assert(f.tick(1650).empty());  // delta alone does not release the calls
        evs = f.feed(transcription("completed", "user_1", "привет включи погоду"));
        assert(signature(evs) == "user_text_delta" && evs[0].text == "привет включи погоду" && evs[0].user_text_is_late);
        assert(evs[0].user_text_final && evs[0].item_id == "user_1");
        evs = f.tick(1700);
        assert(signature(evs) == "tool_calls" && evs[0].calls.size() == 2);
        assert(evs[0].calls[0].id == "call_1" && evs[0].calls[0].name == "get_weather");
        assert(evs[0].calls[0].args.get("city")->as_str() == "Казань");
        assert(evs[0].calls[1].id == "call_2" && evs[0].calls[1].args.get("percent")->as_int() == 30);
        assert(!evs[0].calls[0].args.get("__invalid_args") && !evs[0].calls[0].args.get("__over_budget"));
        assert(f.sess.tools_pending() && f.tx.empty());
        assert(f.tick(1750).empty());  // once
        assert(f.sess.diag().tool_calls == 2);
    }
    // no transcript -> released by take_due at 400 ms, not before
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(input_committed("user_1"));
        f.feed(function_call_done("resp_1", "call_1", "get_weather", "{}"));
        f.now = 2000;
        assert(f.feed(response_done("resp_1", "completed")).empty());
        assert(f.tick(2399).empty());
        auto evs = f.tick(2400);
        assert(signature(evs) == "tool_calls" && evs[0].calls.size() == 1 && evs[0].calls[0].id == "call_1");
        assert(!f.sess.last_error_detail().empty());
    }
    // transcription failed -> released immediately
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(input_committed("user_1"));
        f.feed(function_call_done("resp_1", "call_1", "x", "{}"));
        f.now = 2000;
        f.feed(response_done("resp_1", "completed"));
        assert(f.feed(R"({"type":"conversation.item.input_audio_transcription.failed","item_id":"user_1","error":{"code":"audio_unintelligible","message":"nope"}})").empty());
        assert(signature(f.tick(2010)) == "tool_calls");
    }
    // completed for another item does not release; transcription disabled -> never waits
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(input_committed("user_1"));
        f.feed(function_call_done("resp_1", "call_1", "x", "{}"));
        f.now = 2000;
        f.feed(response_done("resp_1", "completed"));
        assert(f.feed(transcription("completed", "user_old", "старое")).empty());
        assert(f.tick(2100).empty());
        assert(signature(f.tick(2400)) == "tool_calls");
    }
    {
        SessionParams p;
        p.transcription = false;
        Fixture f(p);
        f.start_turn("resp_1");
        f.feed(input_committed("user_1"));
        f.feed(function_call_done("resp_1", "call_1", "x", "{}"));
        f.now = 2000;
        f.feed(response_done("resp_1", "completed"));
        assert(signature(f.tick(2005)) == "tool_calls");
    }
    // invalid arguments JSON and the per-session budget are flagged in args
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(function_call_done("resp_1", "call_bad", "shell_exec", "{not json"));
        f.feed(function_call_done("resp_1", "call_ok", "get_device_status", ""));
        f.now = 2000;
        f.feed(response_done("resp_1", "completed"));
        auto evs = f.tick(2400);
        assert(evs.size() == 1 && evs[0].calls.size() == 2);
        assert(evs[0].calls[0].args.is_obj() && evs[0].calls[0].args.obj_val.size() == 1);
        assert(evs[0].calls[0].args.get("__invalid_args")->as_str() == "1");
        assert(evs[0].calls[1].args.is_obj() && evs[0].calls[1].args.obj_val.empty());
        // budget: 24 calls per session are executable, later ones are only marked
        // (2 emitted above, 11 rounds x 2 = 24 so far)
        for (int round = 0; round < 11; ++round) {
            f.feed(response_created("resp_r"));
            for (int i = 0; i < 2; ++i) f.feed(function_call_done("resp_r", "c", "t", "{}"));
            f.now += 1000;
            f.feed(response_done("resp_r", "completed"));
            evs = f.tick(f.now + 400);
            assert(evs.size() == 1 && evs[0].calls.size() == 2);
            for (const auto& c : evs[0].calls) assert(!c.args.get("__over_budget"));
        }
        assert(f.sess.diag().tool_calls == 24);
        f.feed(response_created("resp_r"));
        for (int i = 0; i < 3; ++i) f.feed(function_call_done("resp_r", "c", "t", "{}"));
        f.now += 1000;
        f.feed(response_done("resp_r", "completed"));
        evs = f.tick(f.now + 400);
        assert(evs.size() == 1 && evs[0].calls.size() == 3);
        for (const auto& c : evs[0].calls) {
            assert(c.args.get("__over_budget") && c.args.get("__over_budget")->as_str() == "1");
            assert(c.id == "c" && c.name == "t");  // still answered by the host, never executed
        }
        assert(f.sess.diag().tool_calls == 27);
    }
    // calls of a cancelled response are dropped at collection time
    {
        Fixture f;
        f.start_turn("resp_1");
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_local_barge_in(0, 0, 0, f.tx);  // cancel resp_1 (ledger empty)
        assert(f.sess.cancel_pending());
        f.feed(function_call_done("resp_1", "call_x", "t", "{}"));
        f.feed(response_done("resp_1", "cancelled"));
        f.now += 1000;
        assert(f.tick(f.now).empty() && !f.sess.tools_pending());
    }
}

// ------------------------------------------------------------ done{cancelled} ---

void test_cancelled_done() {
    Fixture f;
    f.start_turn("resp_1");
    f.tx.clear();
    f.sess.on_local_barge_in(0, 0, 0, f.tx);
    assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.cancel");
    {
        const Value c = parse(f.tx[0]);
        assert(c.get("response_id")->as_str() == "resp_1" && c.get("event_id"));
    }
    assert(f.sess.cancel_pending() && f.sess.response_active() && f.sess.diag().barges == 1);
    f.tx.clear();
    auto evs = f.feed(response_done("resp_1", "cancelled"));
    assert(evs.empty() && f.tx.empty());
    assert(!f.sess.cancel_pending() && !f.sess.response_active());
    // a second barge-in without an active response sends nothing
    f.sess.on_local_barge_in(0, 0, 0, f.tx);
    assert(f.tx.empty() && f.sess.diag().barges == 1);

    // done{cancelled} flushes a deferred create (the user already finished speaking)
    {
        Fixture g;
        g.start_turn("resp_1");
        const std::vector<int16_t> pcm(1600, 0);
        g.sess.on_audio_16k(pcm.data(), pcm.size(), g.tx);
        g.sess.end_turn(g.tx);  // commit + defer
        g.tx.clear();
        g.sess.on_local_barge_in(0, 0, 0, g.tx);
        assert(g.tx.size() == 1);
        assert(g.feed(response_done("resp_1", "cancelled")).empty());
        assert(g.tx.size() == 2 && type_of(g.tx[1]) == "response.create" && g.sess.response_active() && !g.sess.cancel_pending());
    }
}

// ---------------------------------------------------- late done of old response ---

void test_late_done_keeps_new_response_active() {
    Fixture f;
    f.start_turn("resp_1");
    f.tx.clear();
    f.sess.on_local_barge_in(0, 0, 0, f.tx);  // cancel resp_1
    f.sess.send_text("новый ход", f.tx);      // create resp_2 right away
    assert(f.tx.size() == 3 && f.sess.response_active() && f.sess.cancel_pending());
    f.tx.clear();
    // late done{cancelled} of resp_1: nothing changes for resp_2
    assert(f.feed(response_done("resp_1", "cancelled")).empty());
    assert(f.sess.response_active() && f.sess.diag().responses == 0);
    auto evs = f.feed(response_created("resp_2"));
    assert(signature(evs) == "model_turn_begin" && !f.sess.cancel_pending());
    evs = f.feed(audio_delta("resp_2", "item_2", 4800));
    assert(signature(evs) == "model_audio");
    // and a stale completed done for resp_1 is ignored as well
    assert(f.feed(response_done("resp_1", "completed")).empty() && f.sess.response_active());
    f.tx.clear();
    evs = f.feed(response_done("resp_2", "completed"));
    assert(signature(evs) == "turn_done" && f.tx.empty() && !f.sess.response_active());
    // cancel watchdog does not fire for the cleared cancel
    f.now += 10000;
    assert(f.tick(f.now).empty());
}

// --------------------------------------------------------- dropped deltas ---

void test_deltas_of_cancelled_response_dropped() {
    Fixture f;
    f.start_turn("resp_1");
    auto evs = f.feed(audio_delta("resp_1", "item_1", 4800));
    assert(signature(evs) == "model_audio" && evs[0].audio.size() == 4800 && evs[0].audio_rate == 24000 &&
           evs[0].item_id == "item_1");
    evs = f.feed(text_delta("response.output_audio_transcript.delta", "resp_1", "При"));
    assert(signature(evs) == "model_text_delta" && evs[0].text == "При");
    evs = f.feed(text_delta("response.output_text.delta", "resp_1", "вет"));
    assert(signature(evs) == "model_text_delta" && evs[0].text == "вет");
    evs = f.feed(text_delta("response.output_audio_transcription.delta", "resp_1", "!"));
    assert(signature(evs) == "model_text_delta");
    evs = f.feed(audio_delta("resp_1", "item_1", 0));
    assert(evs.empty());
    f.sess.on_local_barge_in(0, 0, 0, f.tx);
    f.tx.clear();
    // dropped until done{cancelled}
    assert(f.feed(audio_delta("resp_1", "item_1", 4800)).empty());
    assert(f.feed(text_delta("response.output_audio_transcript.delta", "resp_1", "х")).empty());
    assert(f.feed(text_delta("response.output_text.delta", "resp_1", "х")).empty());
    assert(f.feed(response_done("resp_1", "cancelled")).empty());
    // a new response is heard again
    f.sess.send_text("дальше", f.tx);
    f.feed(response_created("resp_2"));
    evs = f.feed(audio_delta("resp_2", "item_2", 4800));
    assert(signature(evs) == "model_audio");
    evs = f.feed(text_delta("response.output_audio_transcript.delta", "resp_2", "ок"));
    assert(signature(evs) == "model_text_delta");
    // ledger rolled: diag untouched by the dropped deltas
    assert(f.sess.diag().responses == 0);
}

// ----------------------------------------------------------- barge-in ledger ---

void test_barge_in_ledger() {
    // three items, interrupted in the middle of item 2
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "item_1", 4800));   // 100 ms
        f.feed(audio_delta("resp_1", "item_2", 9600));   // 200 ms
        f.feed(audio_delta("resp_1", "item_3", 4800));   // 100 ms
        f.tx.clear();
        f.sess.on_local_barge_in(/*written_total=*/7200, /*cur_start=*/0, /*prev_start=*/0, f.tx);
        assert(f.tx.size() == 3);
        assert(type_of(f.tx[0]) == "response.cancel");
        const Value t = parse(f.tx[1]);
        assert(t.get("type")->as_str() == "conversation.item.truncate" && t.get("item_id")->as_str() == "item_2");
        assert(t.get("content_index")->as_int() == 0 && t.get("audio_end_ms")->as_int() == 50);
        const Value d = parse(f.tx[2]);
        assert(d.get("type")->as_str() == "conversation.item.delete" && d.get("item_id")->as_str() == "item_3");
        assert(f.tx[1].find("item_1") == std::string::npos);
        assert(f.sess.diag().truncates == 1 && f.sess.diag().last_truncate_played_ms == 50 &&
               f.sess.diag().last_truncate_received_ms == 200 && f.sess.diag().last_truncate_end_ms == 50);
        // deltas after the barge-in are dropped; a second barge-in before done sends nothing
        assert(f.feed(audio_delta("resp_1", "item_3", 4800)).empty());
        f.tx.clear();
        f.sess.on_local_barge_in(8000, 0, 0, f.tx);
        assert(f.tx.empty());
    }
    // nothing played -> delete from the first item
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "item_1", 4800));
        f.feed(audio_delta("resp_1", "item_2", 4800));
        f.tx.clear();
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        assert(f.tx.size() == 3 && type_of(f.tx[0]) == "response.cancel");
        assert(item_ops(f.tx, "conversation.item.delete") == (std::vector<std::string>{"item_1", "item_2"}));
        assert(item_ops(f.tx, "conversation.item.truncate").empty() && f.sess.diag().truncates == 0);
    }
    // fully played -> only the cancel
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "item_1", 4800));
        f.tx.clear();
        f.sess.on_local_barge_in(4800, 0, 0, f.tx);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.cancel");
    }
    // exact item boundary: the next item got nothing -> delete, previous untouched
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "item_1", 4800));
        f.feed(audio_delta("resp_1", "item_2", 4800));
        f.tx.clear();
        f.sess.on_local_barge_in(4800, 0, 0, f.tx);
        assert(f.tx.size() == 2 && item_ops(f.tx, "conversation.item.delete") == (std::vector<std::string>{"item_2"}));
    }
    // previous response ledger (after a tool round) with engine totals
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "p1", 9600));
        f.feed(function_call_done("resp_1", "call_1", "t", "{}"));
        f.now = 1500;
        assert(f.feed(response_done("resp_1", "completed")).empty());
        assert(signature(f.tick(1900)) == "tool_calls");
        Value ok = Value::make_obj();
        ok["ok"] = Value::make_bool(true);
        f.sess.send_tool_results({{"call_1", ok}}, true, f.tx);
        f.feed(response_created("resp_2"));
        f.feed(audio_delta("resp_2", "i1", 4800));
        f.tx.clear();
        // prev started at engine total 500 (fully played: 12000 >= 9600), current at 10100, 2400 frames into i1
        f.sess.on_local_barge_in(/*written_total=*/12500, /*cur_start=*/10100, /*prev_start=*/500, f.tx);
        assert(f.tx.size() == 2 && type_of(f.tx[0]) == "response.cancel" && parse(f.tx[0]).get("response_id")->as_str() == "resp_2");
        assert(type_of(f.tx[1]) == "conversation.item.truncate" && parse(f.tx[1]).get("item_id")->as_str() == "i1" &&
               parse(f.tx[1]).get("audio_end_ms")->as_int() == 50);
    }
    {
        // previous response still playing: it is truncated, the current one has not started
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "p1", 9600));
        f.now = 1500;
        f.feed(response_done("resp_1", "completed"));
        f.sess.send_text("дальше", f.tx);
        f.feed(response_created("resp_2"));
        f.feed(audio_delta("resp_2", "i1", 4800));
        f.tx.clear();
        f.sess.on_local_barge_in(/*written_total=*/5300, /*cur_start=*/10100, /*prev_start=*/500, f.tx);
        assert(f.tx.size() == 2);
        assert(type_of(f.tx[1]) == "conversation.item.truncate" && parse(f.tx[1]).get("item_id")->as_str() == "p1" &&
               parse(f.tx[1]).get("audio_end_ms")->as_int() == 100);
    }
    // prev_start == 0: no previous ledger pending, even if one exists
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "p1", 9600));
        f.now = 1500;
        f.feed(response_done("resp_1", "completed"));
        f.sess.send_text("дальше", f.tx);
        f.feed(response_created("resp_2"));
        f.feed(audio_delta("resp_2", "i1", 4800));
        f.tx.clear();
        f.sess.on_local_barge_in(2400, 0, 0, f.tx);
        assert(f.tx.size() == 2 && parse(f.tx[1]).get("item_id")->as_str() == "i1");
    }
    // Not generating, but audio remains: truncate its tail without cancel.
    {
        Fixture f;
        f.feed(audio_delta("resp_x", "item_x", 4800));
        f.sess.on_local_barge_in(2400, 0, 0, f.tx);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "conversation.item.truncate");
        assert(f.sess.diag().barges == 1 && !f.sess.cancel_pending());
        f.start_turn("resp_1");
        f.feed(response_done("resp_1", "completed"));
        f.tx.clear();
        f.sess.on_local_barge_in(2400, 0, 0, f.tx);
        assert(f.tx.empty());
    }
    // cancel_response: the same cancel without the ledger
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(audio_delta("resp_1", "item_1", 4800));
        f.tx.clear();
        f.sess.cancel_response(f.tx);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.cancel" && parse(f.tx[0]).get("response_id")->as_str() == "resp_1");
        assert(f.sess.cancel_pending() && f.sess.diag().barges == 0);
        assert(f.feed(audio_delta("resp_1", "item_1", 4800)).empty());
        assert(f.feed(response_done("resp_1", "cancelled")).empty() && !f.sess.response_active());
        f.sess.cancel_response(f.tx);
        assert(f.tx.size() == 1);
    }
    // blind cancel before response.created: no response_id in the frame, done{cancelled} still attributed
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);
        f.tx.clear();
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        assert(f.tx.size() == 1 && !parse(f.tx[0]).get("response_id"));
        f.feed(response_created("resp_1"));
        assert(f.feed(audio_delta("resp_1", "item_1", 4800)).empty());
        assert(f.feed(response_done("resp_1", "cancelled")).empty() && !f.sess.response_active() && !f.sess.cancel_pending());
    }
}

// ---------------------------------------------------------------- watchdogs ---

void test_watchdogs() {
    // cancel watchdog: no done{cancelled} within 2 s -> resync + deferred create
    {
        Fixture f;
        f.start_turn("resp_1");
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);  // defer
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        f.tx.clear();
        assert(f.tick(10000).empty());  // stamps cancel_ms_
        assert(f.tick(11999).empty() && f.tx.empty());
        auto evs = f.tick(12000);
        assert(evs.empty());
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.create");
        assert(!f.sess.cancel_pending() && f.sess.response_active() && !f.sess.last_error_detail().empty());
        // the late done{cancelled} of the old response is ignored
        f.feed(response_created("resp_2"));
        assert(f.feed(response_done("resp_1", "cancelled")).empty() && f.sess.response_active());
    }
    {
        // without a deferred create the resync leaves no response active
        Fixture f;
        f.start_turn("resp_1");
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        f.tx.clear();
        f.tick(5000);
        assert(f.tick(7000).empty());
        assert(!f.sess.cancel_pending() && !f.sess.response_active() && f.tx.empty());
    }
    // response watchdog: 30 s without done -> cancel + soft error
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);
        f.tx.clear();
        assert(f.tick(1000).empty());  // stamps created_ms_ (no response.created yet)
        assert(f.tick(30999).empty() && f.tx.empty());
        auto evs = f.tick(31000);
        // The soft error is followed by Interrupted so the host runs its reset (Listening, hold released).
        assert(signature(evs) == "error|interrupted" && evs[0].error_kind == ErrorKind::Server && !evs[0].fatal &&
               evs[0].text == "Нет ответа от OpenAI");
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.cancel" && !parse(f.tx[0]).get("response_id"));
        assert(f.sess.cancel_pending() && f.sess.response_active());
        // then the cancel watchdog resyncs (no deferred create)
        assert(f.tick(32999).empty());
        assert(f.tick(33000).empty() && !f.sess.cancel_pending() && !f.sess.response_active());
    }
    {
        // with response.created the 30 s are measured from it (created at t = 1000)
        Fixture f;
        f.start_turn("resp_1");
        f.tx.clear();
        assert(f.tick(30999).empty() && f.tx.empty());
        auto evs = f.tick(31000);
        assert(signature(evs) == "error|interrupted" && f.tx.size() == 1 && parse(f.tx[0]).get("response_id")->as_str() == "resp_1");
        // done{cancelled} closes it silently
        f.tx.clear();
        assert(f.feed(response_done("resp_1", "cancelled")).empty() && !f.sess.cancel_pending() && !f.sess.response_active());
    }
    // the watchdog restarts for a new response
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(response_done("resp_1", "completed"));
        f.sess.send_text("снова", f.tx);
        f.now = 2000;
        f.feed(response_created("resp_2"));
        f.tx.clear();
        assert(f.tick(31999).empty() && f.tx.empty());
        assert(signature(f.tick(32000)) == "error|interrupted" && f.tx.size() == 1);
    }
}

// ------------------------------------------------------ in-band special cases ---

void test_inband_special_cases() {
    // response_cancel_not_active attributed to our cancel: nothing is active
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        assert(f.tx.size() == 4);  // append, commit, create, cancel
        const std::string evt = event_id_of(f.tx, "response.cancel");
        auto evs = f.feed(error_frame("invalid_request_error", "response_cancel_not_active", "no active response", nullptr, evt.c_str()));
        assert(signature(evs) == "error" && evs[0].error_kind == ErrorKind::None && !evs[0].fatal && evs[0].text.empty());
        assert(!f.sess.response_active() && !f.sess.cancel_pending());
    }
    // ... but not for a foreign / older cancel
    {
        Fixture f;
        f.start_turn("resp_1");
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        const std::string cancel_evt = event_id_of(f.tx, "response.cancel");
        auto evs = f.feed(error_frame("invalid_request_error", "response_cancel_not_active", "x", nullptr, "evt_other"));
        assert(signature(evs) == "error" && f.sess.response_active() && f.sess.cancel_pending());
        // a newer create since the cancel also blocks the reset
        f.sess.send_text("ход", f.tx);
        evs = f.feed(error_frame("invalid_request_error", "response_cancel_not_active", "x", nullptr, cancel_evt.c_str()));
        assert(signature(evs) == "error" && f.sess.response_active());
    }
    // deferred create is flushed when the server confirms nothing is active
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        const std::string evt = event_id_of(f.tx, "response.cancel");
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);  // defer (cancel pending)
        f.tx.clear();
        f.feed(error_frame("invalid_request_error", "response_cancel_not_active", "x", nullptr, evt.c_str()));
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.create" && f.sess.response_active());
    }
    // conversation_already_has_active_response: resync to the server, create deferred to done
    {
        Fixture f;
        f.start_turn("resp_1");
        f.tx.clear();
        f.sess.on_local_barge_in(0, 0, 0, f.tx);
        assert(f.feed(response_done("resp_1", "cancelled")).empty() && !f.sess.response_active());
        f.tx.clear();
        auto evs = f.feed(error_frame("invalid_request_error", "conversation_already_has_active_response", "active", "response.create"));
        assert(signature(evs) == "error" && evs[0].error_kind == ErrorKind::None && !evs[0].fatal);
        assert(f.sess.response_active() && f.sess.diag().last_error_kind == "benign.conversation_already_has_active_response");
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);  // commit only, deferred
        assert(count_type(f.tx, "response.create") == 0);
        f.feed(response_created("resp_2"));
        f.tx.clear();
        evs = f.feed(response_done("resp_2", "completed"));
        assert(signature(evs) == "turn_done" && f.tx.size() == 1 && type_of(f.tx[0]) == "response.create");
    }
    // commit on an empty buffer is benign
    {
        Fixture f;
        auto evs = f.feed(error_frame("invalid_request_error", "input_audio_buffer_commit_empty", "empty", "input_audio_buffer.commit"));
        assert(signature(evs) == "error" && evs[0].error_kind == ErrorKind::None && !evs[0].fatal && evs[0].text.empty());
        assert(f.sess.ready());
    }
    // recoverable errors: three in a row become fatal; a completed response resets the counter
    {
        Fixture f;
        auto evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value", "conversation.item.truncate"));
        assert(signature(evs) == "error" && evs[0].error_kind == ErrorKind::InvalidRequest && !evs[0].fatal && !evs[0].text.empty());
        assert(f.sess.last_error_detail().find("invalid_value") != std::string::npos && f.sess.diag().last_error_kind == "invalid_request");
        evs = f.feed(error_frame("server_error", "server_error", "oops"));
        assert(evs[0].error_kind == ErrorKind::Server && !evs[0].fatal);
        evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value"));
        assert(evs[0].fatal);
        f.start_turn("resp_1");
        f.feed(response_done("resp_1", "completed"));
        evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value"));
        assert(!evs[0].fatal);
        // every recoverable kind counts, fatal ones never do
        evs = f.feed(error_frame("rate_limit_error", "rate_limit_exceeded", "slow down"));
        assert(evs[0].error_kind == ErrorKind::RateLimit && !evs[0].fatal);
        evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value"));
        assert(evs[0].fatal);
        f.sess.send_text("снова", f.tx);
        f.feed(response_created("resp_2"));
        f.feed(response_done("resp_2", "completed"));
        evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value"));
        assert(!evs[0].fatal);
        evs = f.feed(error_frame("invalid_request_error", "invalid_api_key", "bad key"));
        assert(evs[0].fatal && evs[0].error_kind == ErrorKind::Auth);
        evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value"));
        assert(!evs[0].fatal);  // the fatal error did not advance the recoverable counter
        evs = f.feed(error_frame("invalid_request_error", "invalid_value", "bad value"));
        assert(evs[0].fatal);
    }
    // before Ready: every in-band error is fatal with the param in the text
    {
        std::vector<std::string> tx;
        Session s((SessionParams()));
        s.on_server_frame(R"({"type":"session.created","session":{"id":"s"}})", 0, tx);
        auto evs = s.on_server_frame(error_frame("invalid_request_error", "invalid_value", "Unknown parameter: 'session.audio.input.transcription.keywords[0]'", "session.audio.input.transcription.keywords[0]"), 0, tx);
        assert(signature(evs) == "error" && evs[0].fatal && evs[0].before_ready && evs[0].error_kind == ErrorKind::InvalidRequest);
        assert(evs[0].text.find("session.audio.input.transcription.keywords[0]") != std::string::npos);
        evs = s.on_server_frame(error_frame("invalid_request_error", "invalid_api_key", "Incorrect API key"), 0, tx);
        assert(evs[0].fatal && evs[0].error_kind == ErrorKind::Auth);
        // Ready resets the recoverable counter (nothing to assert here beyond no crash)
        s.on_server_frame(R"({"type":"session.updated","session":{"id":"s"}})", 0, tx);
        evs = s.on_server_frame(error_frame("invalid_request_error", "invalid_value", "x"), 0, tx);
        assert(!evs[0].fatal && !evs[0].before_ready);
    }
    // rate_limits.updated and usage land in diag
    {
        Fixture f;
        assert(f.feed(R"({"type":"rate_limits.updated","rate_limits":[{"name":"requests","limit":1000,"remaining":999,"reset_seconds":60},{"name":"tokens","limit":50000,"remaining":49950,"reset_seconds":60}]})").empty());
        assert(f.sess.diag().last_rate_limits == "requests 999/1000 (reset 60s); tokens 49950/50000 (reset 60s)");
    }
    // a done for a response we never saw created is accepted when it is the only one
    {
        Fixture f;
        f.sess.send_text("x", f.tx);
        assert(signature(f.feed(response_done("resp_unknown", "completed"))) == "turn_done");
    }
    // the server rejects our response.create (rate limit): no response will ever come,
    // the bookkeeping is released and the turn is handed back to the host
    {
        Fixture f;
        const std::vector<int16_t> pcm(1600, 0);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);
        assert(f.tx.size() == 3 && type_of(f.tx[2]) == "response.create");  // append, commit, create
        const std::string create_evt = parse(f.tx[2]).get("event_id")->as_str();
        f.tx.clear();
        const std::string err = R"({"type":"error","event_id":"ev_err","error":{"type":"rate_limit_error","code":"rate_limit_exceeded","message":"Rate limit reached","param":null,"event_id":")" +
                                create_evt + R"("}})";
        auto evs = f.feed(err);
        assert(signature(evs) == "error|turn_done" && !evs[0].fatal && evs[0].error_kind == ErrorKind::RateLimit);
        assert(!f.sess.response_active() && f.tx.empty());
        // the next user turn creates a response again (nothing is deferred)
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.sess.end_turn(f.tx);
        assert(type_of(f.tx.back()) == "response.create" && f.sess.response_active());
        // an unrelated error does not touch the active response
        evs = f.feed(R"({"type":"error","event_id":"ev_other","error":{"type":"invalid_request_error","code":"invalid_value","message":"x","param":"audio_end_ms","event_id":"evt_other"}})");
        assert(signature(evs) == "error" && f.sess.response_active());
    }
    // has_prev: the first response after daemon start legitimately has prev_start == 0
    {
        Fixture f;
        f.feed(response_created("resp_1"));
        f.feed(audio_delta("resp_1", "p1", 9600));
        f.now = 1500;
        assert(signature(f.feed(response_done("resp_1", "completed"))) == "turn_done");
        f.sess.send_text("дальше", f.tx);
        f.feed(response_created("resp_2"));
        f.feed(audio_delta("resp_2", "i1", 4800));
        f.tx.clear();
        f.sess.on_local_barge_in(/*written_total=*/5300, /*cur_start=*/10100, /*prev_start=*/0, f.tx, /*has_prev=*/true);
        assert(f.tx.size() == 2 && type_of(f.tx[1]) == "conversation.item.truncate" &&
               parse(f.tx[1]).get("item_id")->as_str() == "p1" && parse(f.tx[1]).get("audio_end_ms")->as_int() == 110);
    }
}

// -------------------------------------------------------------- classification ---

void test_classification() {
    using openstation::openai_rt::classify_close;
    using openstation::openai_rt::classify_inband_error;
    const std::string geo_text = "OpenAI недоступен из вашего региона или маршрута.";

    // --- upgrade failures: body code first, then status ---
    {
        ErrorInfo e = upgrade(403, kGeoBody, "HTTP upgrade rejected: HTTP/1.1 403 Forbidden | " + std::string(kGeoBody));
        assert(e.kind == ErrorKind::GeoBlocked && e.fatal);
        assert(e.text.find(geo_text) == 0);
        assert(e.detail.find("unsupported_country_region_territory") != std::string::npos);
    }
    {
        // geo code without a status (relay reported 0)
        ErrorInfo e = upgrade(0, kGeoBody);
        assert(e.kind == ErrorKind::GeoBlocked && e.fatal);
    }
    {
        ErrorInfo e = upgrade(403, "<html><head><title>Just a moment...</title></head><body>cf-chl</body></html>",
                              "HTTP upgrade rejected: HTTP/1.1 403 Forbidden | <html>");
        assert(e.kind == ErrorKind::Transport && e.fatal);
        assert(e.text.find("HTTP 403") != std::string::npos && e.text.find("JSON") != std::string::npos);
    }
    {
        ErrorInfo e = upgrade(401, R"({"error":{"message":"Missing bearer authentication in header","type":"invalid_request_error","param":null,"code":null}})",
                              "HTTP upgrade rejected: HTTP/1.1 401 Unauthorized | {\"error\":...");
        assert(e.kind == ErrorKind::Auth && e.fatal);
        assert(e.text.find("platform.openai.com/api-keys") != std::string::npos);
    }
    {
        ErrorInfo e = upgrade(401, R"({"error":{"message":"Incorrect API key provided: sk-proj-abcdefghijklmnop. You can find your API key at https://platform.openai.com/account/api-keys.","type":"invalid_request_error","param":null,"code":"invalid_api_key"}})",
                              "HTTP upgrade rejected: HTTP/1.1 401 Unauthorized | ...");
        assert(e.kind == ErrorKind::Auth && e.fatal);
        assert(e.detail.find("sk-proj-abcdefghijklmnop") == std::string::npos && e.detail.find("sk-***") != std::string::npos);
    }
    {
        ErrorInfo e = upgrade(401, R"({"error":{"message":"Your account is deactivated.","type":"account_deactivated","code":"account_deactivated"}})");
        assert(e.kind == ErrorKind::Auth && e.fatal && e.text == "Аккаунт OpenAI деактивирован.");
    }
    {
        ErrorInfo e = upgrade(429, R"({"error":{"message":"You exceeded your current quota.","type":"insufficient_quota","code":"insufficient_quota"}})");
        assert(e.kind == ErrorKind::Quota && e.fatal && e.text.find("баланс") != std::string::npos);
        e = upgrade(429, R"({"error":{"message":"limit","type":"insufficient_quota","code":"organization_spend_limit_exceeded"}})");
        assert(e.kind == ErrorKind::Quota && e.fatal);
        e = upgrade(429, R"({"error":{"message":"limit","type":"insufficient_quota","code":"project_usage_limit_exceeded"}})");
        assert(e.kind == ErrorKind::Quota && e.fatal);
        e = upgrade(429, R"({"error":{"message":"You exceeded your current quota, please check your plan and billing details.","type":"insufficient_quota","code":"billing_hard_limit_reached"}})");
        assert(e.kind == ErrorKind::Quota && e.fatal);
    }
    {
        ErrorInfo e = upgrade(429, R"({"error":{"message":"Rate limit reached","type":"rate_limit_error","code":"rate_limit_exceeded"}})");
        assert(e.kind == ErrorKind::RateLimit && e.fatal && e.text.find("лимит запросов") != std::string::npos);
        e = upgrade(429, "");
        assert(e.kind == ErrorKind::RateLimit && e.fatal);
    }
    {
        ErrorInfo e = upgrade(500, R"({"error":{"message":"The server had an error.","type":"server_error","code":"server_error"}})");
        assert(e.kind == ErrorKind::Server && e.fatal && e.text.find("HTTP 5xx") != std::string::npos);
        e = upgrade(503, "<html>Service Unavailable</html>", "HTTP upgrade rejected: HTTP/1.1 503 | ...");
        assert(e.kind == ErrorKind::Server && e.fatal);
    }
    {
        // TCP / TLS failure: status 0, raw error text (scrubbed, capped)
        std::string long_err = "tcp connect failed: " + std::string(400, 'x') + " key sk-abcdefghijklmnop1234";
        ErrorInfo e = upgrade(0, "", long_err);
        assert(e.kind == ErrorKind::Transport && e.fatal);
        assert(e.text.find("Нет связи с OpenAI: ") == 0 && e.text.size() < 260);
        assert(e.text.find("sk-***") != std::string::npos || e.text.find("sk-") == std::string::npos);
        assert(e.detail.find("sk-abcdefghijklmnop1234") == std::string::npos);
    }
    {
        // 403 with JSON but another code: still fatal, route-level text
        ErrorInfo e = upgrade(403, R"({"error":{"message":"Forbidden","type":"request_forbidden","code":"org_unverified"}})");
        assert(e.fatal && (e.kind == ErrorKind::GeoBlocked || e.kind == ErrorKind::Transport));
    }

    // --- in-band errors ---
    {
        ErrorInfo e = inband("invalid_request_error", "invalid_value", "bad", true, "session.tools[3]");
        assert(e.fatal && e.kind == ErrorKind::InvalidRequest);
        assert(e.text.find("session.tools[3]") != std::string::npos && e.text.find("отклонил настройки сессии") != std::string::npos);
        e = inband("invalid_request_error", "invalid_value", "bad", true);
        assert(e.fatal && e.text.find("param=-") != std::string::npos);
        e = inband("invalid_request_error", "unsupported_country_region_territory", "x", true);
        assert(e.fatal && e.kind == ErrorKind::GeoBlocked);
        e = inband("insufficient_quota", "insufficient_quota", "x", true);
        assert(e.fatal && e.kind == ErrorKind::Quota);
    }
    {
        // fatal by type
        assert(inband("insufficient_quota", "insufficient_quota", "x").kind == ErrorKind::Quota);
        assert(inband("insufficient_quota", "insufficient_quota", "x").fatal);
        assert(inband("request_forbidden", "request_forbidden", "x").kind == ErrorKind::Auth);
        assert(inband("request_forbidden", "request_forbidden", "x").fatal);
        assert(inband("authentication_error", "invalid_api_key", "x").kind == ErrorKind::Auth);
        assert(inband("authentication_error", "invalid_api_key", "x").fatal);
        assert(inband("invalid_request_error", "invalid_api_key", "x").kind == ErrorKind::Auth);
        assert(inband("invalid_request_error", "invalid_api_key", "x").fatal);
        // fatal by code
        assert(inband("invalid_request_error", "credit_balance_exhausted", "x").kind == ErrorKind::Quota);
        assert(inband("invalid_request_error", "account_deactivated", "x").kind == ErrorKind::Auth);
        assert(inband("invalid_request_error", "billing_hard_limit_reached", "x").kind == ErrorKind::Quota);
        assert(inband("invalid_request_error", "organization_spend_limit_exceeded", "x").kind == ErrorKind::Quota);
        assert(inband("invalid_request_error", "project_spend_limit_exceeded", "x").kind == ErrorKind::Quota);
        assert(inband("invalid_request_error", "organization_usage_limit_exceeded", "x").kind == ErrorKind::Quota);
        assert(inband("invalid_request_error", "model_not_found", "x").kind == ErrorKind::InvalidRequest);
        assert(inband("invalid_request_error", "model_not_found", "x").fatal);
        assert(inband("invalid_request_error", "unsupported_country_region_territory", "x").kind == ErrorKind::GeoBlocked);
    }
    {
        // recoverable
        ErrorInfo e = inband("rate_limit_error", "rate_limit_exceeded", "x");
        assert(!e.fatal && e.kind == ErrorKind::RateLimit);
        e = inband("rate_limit_error", "slow_down", "x");
        assert(!e.fatal && e.kind == ErrorKind::RateLimit);
        e = inband("invalid_request_error", "rate_limit_exceeded", "x");
        assert(!e.fatal && e.kind == ErrorKind::RateLimit);
        e = inband("server_error", "server_error", "x");
        assert(!e.fatal && e.kind == ErrorKind::Server);
        e = inband("invalid_request_error", "invalid_value", "x");
        assert(!e.fatal && e.kind == ErrorKind::InvalidRequest && e.text.find("invalid_value") != std::string::npos);
        e = inband("invalid_request_error", nullptr, "The 'type' field is missing.");
        assert(!e.fatal && e.kind == ErrorKind::InvalidRequest && e.text.find("invalid_request_error") != std::string::npos);
    }
    {
        // prod-experience strings matched as substrings
        ErrorInfo e = inband("invalid_request_error", "session_expired", "x");
        assert(e.fatal && e.kind == ErrorKind::SessionExpired && e.text.find("60 минут") != std::string::npos);
        e = inband("invalid_request_error", nullptr, "Your session hit the max session duration (session_expired)");
        assert(e.fatal && e.kind == ErrorKind::SessionExpired);
        e = inband("server_error", "keepalive_timeout", "keepalive ping timeout");
        assert(e.fatal && e.kind == ErrorKind::Transport && e.text.find("keepalive") != std::string::npos);
        e = inband("invalid_request_error", "beta_api_shape_disabled", "x");
        assert(e.fatal && e.kind == ErrorKind::InvalidRequest);
    }
    {
        // benign
        for (const char* code : {"input_audio_buffer_commit_empty", "response_cancel_not_active",
                                 "conversation_already_has_active_response"}) {
            const ErrorInfo e = inband("invalid_request_error", code, "x");
            assert(e.kind == ErrorKind::None && !e.fatal && e.text.empty() && !e.detail.empty());
        }
    }
    {
        // secrets never leak into text/detail
        ErrorInfo e = inband("invalid_request_error", "invalid_api_key", "Incorrect API key provided: sk-proj-abcdefghijklmnop.");
        assert(e.detail.find("sk-proj-abcdefghijklmnop") == std::string::npos && e.detail.find("sk-***") != std::string::npos);
    }

    // --- close frames ---
    assert(classify_close(1000, "", false).kind == ErrorKind::None);
    assert(!classify_close(1000, "", false).fatal && classify_close(1000, "", false).text.empty());
    assert(classify_close(1000, "session_expired", false).kind == ErrorKind::SessionExpired);
    assert(classify_close(1000, "session_expired", false).fatal);
    assert(classify_close(1000, "Session_Expired", true).kind == ErrorKind::SessionExpired);
    assert(classify_close(1011, "keepalive ping timeout", false).kind == ErrorKind::Transport);
    assert(classify_close(1011, "keepalive ping timeout", false).fatal);
    assert(classify_close(1011, "keepalive ping timeout", false).text.find("keepalive") != std::string::npos);
    assert(classify_close(4000, "invalid_request_error.invalid_api_key", false).kind == ErrorKind::InvalidRequest);
    assert(!classify_close(4000, "invalid_request_error.invalid_api_key", false).fatal);
    assert(classify_close(1011, "", false).kind == ErrorKind::Transport);
    assert(!classify_close(1011, "", false).fatal);
    assert(classify_close(1011, "", false).text.find("1011") != std::string::npos);  // code interpolated
    assert(classify_close(1006, "", true).text.find("1006") != std::string::npos);
    assert(classify_close(1006, "", false).kind == ErrorKind::Transport);
    // before Ready: always fatal
    assert(classify_close(1007, "", true).fatal && classify_close(1007, "", true).kind == ErrorKind::Transport);
    assert(classify_close(1006, "", true).fatal && classify_close(1006, "", true).kind == ErrorKind::Transport);
    assert(classify_close(0, "", true).fatal && classify_close(0, "", true).kind == ErrorKind::Transport);
    assert(classify_close(1000, "", true).fatal && classify_close(1000, "", true).kind == ErrorKind::Transport);
    assert(classify_close(4000, "invalid_request_error.invalid_api_key", true).fatal);
    assert(classify_close(1000, "session_expired", true).kind == ErrorKind::SessionExpired);
    assert(classify_close(1011, "keepalive ping timeout", true).kind == ErrorKind::Transport);
}

// ------------------------------------------------------- transcript gate ---

// A turn that interrupted a reply is committed, but the response is only created once the
// server transcript proves the item is the user. The station's own voice (residual echo) or
// silence is deleted from the conversation and the host gets TurnDropped instead.
void test_transcript_gate() {
    const std::vector<int16_t> pcm(1600, 0);
    // echo of the reply -> item deleted, no response
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(text_delta("response.output_audio_transcript.delta", "resp_1", "Понятно, я готова"));
        f.feed(response_done("resp_1", "completed"));
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, /*gate_on_transcript=*/true);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "input_audio_buffer.commit");
        assert(!f.sess.response_active() && f.sess.transcript_gate_pending());
        f.tx.clear();
        f.feed(input_committed("user_2"));
        // streamed deltas are withheld until the verdict
        assert(f.feed(transcription("delta", "user_2", "Понятно, я")).empty());
        auto evs = f.feed(transcription("completed", "user_2", "Понятно, я готова"));
        assert(signature(evs) == "turn_dropped" && evs[0].text.find("echo") != std::string::npos);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "conversation.item.delete");
        assert(parse(f.tx[0]).get("item_id")->as_str() == "user_2" && parse(f.tx[0]).get("event_id"));
        assert(!f.sess.response_active() && !f.sess.transcript_gate_pending() && !f.sess.appended());
        assert(f.sess.diag().gated_turns == 1 && f.sess.diag().dropped_echo == 1 && f.sess.diag().dropped_empty == 0);
        assert(f.sess.last_error_detail().find("turn dropped") != std::string::npos);
        // a later transcription of another item is plain again
        f.feed(input_committed("user_3"));
        evs = f.feed(transcription("completed", "user_3", "Привет"));
        assert(signature(evs) == "user_text_delta" && evs[0].user_text_final);
    }
    // a fragment of the reply with a cut first word is still recognised as its echo
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(text_delta("response.output_audio_transcript.delta", "resp_1", "Секунду, я уточню прогноз погоды по Казани"));
        f.feed(response_done("resp_1", "completed"));
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        f.tx.clear();
        f.feed(input_committed("user_2"));
        auto evs = f.feed(transcription("completed", "user_2", "у, я уточню прогноз погоды"));
        assert(signature(evs) == "turn_dropped");
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "conversation.item.delete" && !f.sess.response_active());
    }
    // the user's own words -> the withheld transcript goes out once, then the response
    {
        Fixture f;
        f.start_turn("resp_1");
        f.feed(text_delta("response.output_audio_transcript.delta", "resp_1", "Понятно, я готова"));
        f.feed(response_done("resp_1", "completed"));
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        f.tx.clear();
        f.feed(input_committed("user_2"));
        assert(f.feed(transcription("delta", "user_2", "Вклю")).empty());
        auto evs = f.feed(transcription("completed", "user_2", "Включи музыку"));
        assert(signature(evs) == "user_text_delta" && evs[0].text == "Включи музыку" && evs[0].user_text_final &&
               evs[0].user_text_is_late && evs[0].item_id == "user_2");
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "response.create" && f.sess.response_active());
        assert(!f.sess.transcript_gate_pending() && f.sess.diag().dropped_echo == 0 && f.sess.diag().dropped_empty == 0);
        evs = f.feed(response_created("resp_2"));
        assert(signature(evs) == "model_turn_begin");
    }
    // silence -> dropped, counted separately
    {
        Fixture f;
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        f.tx.clear();
        f.feed(input_committed("user_2"));
        auto evs = f.feed(transcription("completed", "user_2", "  "));
        assert(signature(evs) == "turn_dropped" && evs[0].text.find("empty") != std::string::npos);
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "conversation.item.delete" && !f.sess.response_active());
        assert(f.sess.diag().dropped_empty == 1);
    }
    // No final transcript in time: drop, never answer possible echo.
    {
        Fixture f;
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        f.tx.clear();
        f.feed(input_committed("user_2"));
        assert(f.feed(transcription("delta", "user_2", "При")).empty());
        f.now = 3000;
        assert(f.tick(3000).empty() && f.tx.empty());
        assert(f.tick(3000 + openstation::openai_rt::kTranscriptGateMs - 1).empty());
        auto evs = f.tick(3000 + openstation::openai_rt::kTranscriptGateMs);
        assert(signature(evs) == "turn_dropped");
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "conversation.item.delete" && !f.sess.response_active());
        // The late transcript cannot revive the deleted turn.
        evs = f.feed(transcription("completed", "user_2", "Привет"));
        assert(evs.empty());
    }
    // Transcription failure also fails closed.
    {
        Fixture f;
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        f.tx.clear();
        f.feed(input_committed("user_2"));
        f.feed(transcription("delta", "user_2", "При"));
        auto evs = f.feed(R"({"type":"conversation.item.input_audio_transcription.failed","item_id":"user_2","error":{"code":"audio_unintelligible","message":"nope"}})");
        assert(signature(evs) == "turn_dropped");
        assert(f.tx.size() == 1 && type_of(f.tx[0]) == "conversation.item.delete" && !f.sess.response_active());
    }
    // a completed transcript of another item does not resolve the gate
    {
        Fixture f;
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        f.tx.clear();
        f.feed(input_committed("user_2"));
        assert(f.feed(transcription("completed", "user_old", "старое")).empty());
        assert(f.sess.transcript_gate_pending() && f.tx.empty());
    }
    // transcription disabled: the gate is ignored, commit + create at once
    {
        SessionParams p;
        p.transcription = false;
        Fixture f(p);
        f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        assert(f.tx.size() == 2 && type_of(f.tx[0]) == "input_audio_buffer.commit" && type_of(f.tx[1]) == "response.create");
        assert(f.sess.response_active() && !f.sess.transcript_gate_pending());
    }
    // under 100 ms: no commit at all, gate or not
    {
        Fixture f;
        const std::vector<int16_t> tiny(1280, 0);
        f.sess.on_audio_16k(tiny.data(), tiny.size(), f.tx);
        f.tx.clear();
        f.sess.end_turn(f.tx, true);
        assert(f.tx.empty() && !f.sess.transcript_gate_pending());
    }
}

void test_context_restore_and_continue() {
    const std::vector<openstation::ContextTurn> history = {
        {"user", "Расскажи сказку."}, {"model", "В городе стояли четыре фонаря."},
        {"tool", "reboot"}, {"system", "not dialogue"}
    };
    Session unready{SessionParams()};
    std::vector<std::string> tx;
    unready.restore_context(history, tx);
    assert(tx.empty()); // cannot seed before session.updated
    Fixture f;
    f.sess.restore_context(history, f.tx);
    assert(f.tx.size() == 2 && !f.sess.response_active());
    for (size_t n=0; n<2; ++n) {
        const Value seed = parse(f.tx[n]);
        assert(type_of(f.tx[n]) == "conversation.item.create");
        const auto* item = seed.get("item");
        assert(item->get("type")->as_str() == "message");
        assert(item->get("role")->as_str() == (n == 0 ? "user" : "assistant"));
        const auto& content = item->get("content")->arr_val;
        assert(content.size() == 1);
        assert(content[0].get("type")->as_str() == (n == 0 ? "input_text" : "output_text"));
        assert(content[0].get("text")->as_str() == history[n].text);
    }
    assert(count_type(f.tx, "response.create") == 0);
    f.tx.clear();
    f.sess.restore_context(history, f.tx);
    assert(f.tx.empty()); // duplicate Ready/replay must not duplicate old turns
    f.sess.send_text("Продолжи.", f.tx);
    assert(count_type(f.tx, "conversation.item.create") == 1 && count_type(f.tx, "response.create") == 1);

    // A different connection can restore the same memory again.
    Fixture next;
    next.sess.restore_context(history, next.tx);
    assert(next.tx.size() == 2 && !next.sess.response_active());
}

void test_completed_playback_interruption() {
    Fixture f;
    f.start_turn("story");
    f.feed(audio_delta("story", "story_audio", 48000 * 10)); // ten seconds generated
    f.feed(response_done("story", "completed"));
    assert(!f.sess.response_active());
    f.tx.clear();
    f.sess.on_local_barge_in(96000, 0, 0, f.tx); // two seconds actually played
    assert(count_type(f.tx, "response.cancel") == 0);
    assert(count_type(f.tx, "conversation.item.truncate") == 1);
    const Value cut = parse(f.tx[0]);
    assert(cut.get("item_id")->as_str() == "story_audio");
    assert(cut.get("audio_end_ms")->as_i64() == 2000);
    f.tx.clear();
    f.sess.on_local_barge_in(96000, 0, 0, f.tx);
    assert(f.tx.empty()); // repeated name must not delete/truncate it twice
    const std::vector<int16_t> pcm(4800, 0);
    f.sess.on_audio_16k(pcm.data(), pcm.size(), f.tx);
    f.tx.clear();
    f.sess.end_turn(f.tx, true);
    f.feed(input_committed("continue"));
    f.feed(transcription("completed", "continue", "Алиса, продолжи сказку."));
    assert(count_type(f.tx, "response.create") == 1);
    assert(count_type(f.tx, "session.update") == 0); // same conversation, no replay/reconnect

    Fixture unheard;
    unheard.start_turn("r");
    unheard.feed(audio_delta("r", "unheard", 48000));
    unheard.feed(response_done("r", "completed"));
    unheard.tx.clear();
    unheard.sess.on_local_barge_in(0, 0, 0, unheard.tx);
    assert(count_type(unheard.tx, "conversation.item.delete") == 1);
    assert(count_type(unheard.tx, "response.cancel") == 0);

    Fixture heard;
    heard.start_turn("r");
    heard.feed(audio_delta("r", "heard", 48000));
    heard.feed(response_done("r", "completed"));
    heard.tx.clear();
    heard.sess.on_local_barge_in(48000, 0, 0, heard.tx);
    assert(heard.tx.empty()); // fully heard history stays intact
}

void test_completion_races_name_interrupt() {
    Fixture f;
    f.start_turn("story");
    f.feed(audio_delta("story", "item", 48000));
    f.tx.clear();
    f.sess.on_local_barge_in(24000, 0, 0, f.tx);
    assert(count_type(f.tx, "response.cancel") == 1);
    assert(f.feed(audio_delta("story", "item", 48000)).empty());
    f.tx.clear();
    const auto evs = f.feed(response_done("story", "completed"));
    assert(evs.empty()); // no stale TurnDone to erase the new utterance's timestamp
    assert(!f.sess.cancel_pending() && !f.sess.response_active());
}

void test_silent_command_history_is_completed() {
    openstation::ConversationContext history;
    const auto request = history.append("user", "Алиса, дальше.");
    Value args = Value::make_obj(); args["action"] = Value::make_str("next");
    Value result = Value::make_obj(); result["ok"] = Value::make_bool(true);
    result["silent"] = Value::make_bool(true);
    history.tool_result(request, "old_call", "music_control", args, result);
    Fixture f;
    f.sess.restore_context(history.snapshot(), f.tx);
    assert(f.tx.size() == 2 && !f.sess.response_active());
    const auto old_request = parse(f.tx[0]);
    const auto receipt = parse(f.tx[1]);
    assert(old_request.get("item")->get("role")->as_str() == "user");
    assert(receipt.get("item")->get("role")->as_str() == "assistant");
    assert(receipt.get("item")->get("content")->arr_val[0].get("text")->as_str().find("выполнено") != std::string::npos);
    for (const auto& frame : f.tx) {
        const auto msg = parse(frame);
        assert(type_of(frame) == "conversation.item.create");
        assert(msg.get("item")->get("type")->as_str() == "message");
    }
    // A genuinely new 'next' is still a valid command with its own tool call.
    f.tx.clear();
    f.sess.send_text("Ещё один трек.", f.tx);
    assert(count_type(f.tx, "response.create") == 1);
    f.feed(response_created("new_request"));
    f.feed(function_call_done("new_request", "new_call", "music_control", R"({"action":"next"})"));
    f.feed(response_done("new_request", "completed"));
    const auto events = f.tick(f.now + openstation::openai_rt::kToolCallsTranscriptWaitMs + 1);
    assert(signature(events) == "tool_calls");
    assert(events[0].calls.size() == 1 && events[0].calls[0].id == "new_call");
}

} // namespace

int main() {
    test_pure_helpers();
    test_session_update_content();
    test_ready_and_expires();
    test_audio_framing();
    test_end_turn();
    test_end_turn_min_audio();
    test_send_text();
    test_send_tool_results();
    test_tool_calls_wait_for_transcript();
    test_cancelled_done();
    test_late_done_keeps_new_response_active();
    test_deltas_of_cancelled_response_dropped();
    test_barge_in_ledger();
    test_watchdogs();
    test_inband_special_cases();
    test_classification();
    test_transcript_gate();
    test_context_restore_and_continue();
    test_completed_playback_interruption();
    test_completion_races_name_interrupt();
    test_silent_command_history_is_completed();
    std::printf("openai_realtime_test: OK\n");
    return 0;
}
