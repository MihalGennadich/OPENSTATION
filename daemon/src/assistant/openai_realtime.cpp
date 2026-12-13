#include "assistant/openai_realtime.hpp"

#include "utils/base64.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

// OpenAI Realtime (GA) wire protocol adapter. Everything here is pure state
// and JSON: outgoing frames are returned to the host in `tx`, incoming frames
// become provider-neutral LiveEvents. Nothing is logged from this translation
// unit on purpose (it is linked into the host unit tests, where the logger is
// not available); diagnostics travel in last_error_detail() / diag() and in
// the Error events so the host can log them with its own tag.

namespace openstation {
namespace openai_rt {

namespace {

using json::Value;

constexpr size_t kMaxApiKeyChars = 256;

// User-facing texts (Russian). Everything derived from server text is scrubbed
// before it reaches the user or the log.
const char kTextGeo[] =
    "OpenAI недоступен из вашего региона или маршрута. Нужен выход через поддерживаемую страну "
    "(VPN на роутере; поддержка своего relay — в следующей версии).";
const char kTextForbiddenNonJson[] =
    "OpenAI отклонил соединение (HTTP 403, не JSON) — возможна защита от роботов; попробуйте другой маршрут.";
const char kTextBadKey[] = "Неверный OpenAI API ключ. Проверьте ключ на platform.openai.com/api-keys.";
const char kTextDeactivated[] = "Аккаунт OpenAI деактивирован.";
const char kTextQuota[] = "Закончился баланс или лимит OpenAI. Пополните аккаунт.";
const char kTextRateLimit[] = "OpenAI: превышен лимит запросов. Подождите минуту.";
const char kTextServer5xx[] = "Сервер OpenAI временно недоступен (HTTP 5xx).";
const char kTextServerSoft[] = "Сервер OpenAI временно недоступен. Подробности в журнале.";
const char kTextNoResponse[] = "Нет ответа от OpenAI";
const char kTextSessionExpired[] = "Сессия OpenAI истекла (лимит 60 минут).";
const char kTextKeepalive[] = "Сессия прервана (keepalive)";
const char kTextBetaShape[] =
    "Протокол OpenAI изменился (beta_api_shape_disabled). Обновите прошивку OpenStation.";
const char kTextSessionRejected[] =
    "OpenAI отклонил настройки сессии (param=%s). Подробности в журнале.";
const char kTextRequestRejected[] =
    "OpenAI: отклонён запрос (%s). Подробности в журнале.";
const char kTextForbidden[] = "OpenAI запретил запрос для этого ключа (request_forbidden). Подробности в журнале.";
const char kTextModelNotFound[] = "Модель OpenAI недоступна для этого ключа (model_not_found). Подробности в журнале.";
const char kTextClosedBeforeReady[] = "Нет связи с OpenAI: соединение закрыто до готовности (код %s).";
const char kTextClosedAbnormal[] = "Соединение с OpenAI прервано (код %s).";
const char kTextClosedInvalid[] = "OpenAI закрыл сессию из-за ошибки запроса. Подробности в журнале.";

// Tool arguments markers understood by the host: the call must be answered but not executed.
const char kMarkerOverBudget[] = "__over_budget";
const char kMarkerInvalidArgs[] = "__invalid_args";

bool is_alnum_ascii(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

std::string to_lower(std::string s) {
    for (char& c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u >= 'A' && u <= 'Z') c = static_cast<char>(u + 32);
    }
    return s;
}

// `needle` must already be lower-case.
bool contains_ci(const std::string& hay, const char* needle) {
    return !hay.empty() && to_lower(hay).find(needle) != std::string::npos;
}

bool ends_with(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

std::string trim_ws(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string str_field(const Value& obj, const char* key) {
    const Value* v = obj.get(key);
    return (v && v->is_str()) ? v->as_str() : std::string();
}

int64_t i64_field(const Value& obj, const char* key, int64_t def = 0) {
    const Value* v = obj.get(key);
    return (v && v->is_num()) ? v->as_i64() : def;
}

std::string fmt_text(const char* tmpl, const std::string& a) {
    std::string out;
    for (const char* p = tmpl; *p; ++p) {
        if (p[0] == '%' && p[1] == 's') {
            out += a;
            ++p;
        } else {
            out.push_back(*p);
        }
    }
    return out;
}

std::string fmt_text(const char* tmpl, unsigned long v) {
    return fmt_text(tmpl, std::to_string(v));
}

// Percent-encoding for the query string (RFC 3986 unreserved characters kept as is).
std::string percent_encode(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (is_alnum_ascii(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
    }
    return out;
}

Value make_event(const char* type, const std::string& event_id) {
    Value msg = Value::make_obj();
    msg["type"] = Value::make_str(type);
    msg["event_id"] = Value::make_str(event_id);
    return msg;
}

// Lower-cases the UPPERCASE Gemini type names everywhere in a schema; anything
// that is already a JSON Schema type (plugins may use lower case) is left alone.
Value lowercase_schema_types(const Value& in) {
    Value out = in;
    if (out.is_obj()) {
        auto it = out.obj_val.find("type");
        if (it != out.obj_val.end() && it->second.is_str()) {
            const std::string& t = it->second.str_val;
            if (t == "STRING") it->second = Value::make_str("string");
            else if (t == "INTEGER") it->second = Value::make_str("integer");
            else if (t == "NUMBER") it->second = Value::make_str("number");
            else if (t == "BOOLEAN") it->second = Value::make_str("boolean");
            else if (t == "OBJECT") it->second = Value::make_str("object");
            else if (t == "ARRAY") it->second = Value::make_str("array");
        }
        for (auto& kv : out.obj_val) {
            if (kv.first != "type") kv.second = lowercase_schema_types(kv.second);
        }
    } else if (out.is_arr()) {
        for (Value& v : out.arr_val) v = lowercase_schema_types(v);
    }
    return out;
}

// Gemini functionDeclaration -> Realtime tool. A declaration that already is a
// Realtime tool ({"type":"function",...}) passes through unchanged.
bool convert_tool_decl(const Value& decl, Value& out) {
    if (!decl.is_obj()) return false;
    if (const Value* t = decl.get("type"); t && t->is_str() && t->as_str() == "function") {
        out = decl;
        return true;
    }
    out = Value::make_obj();
    out["type"] = Value::make_str("function");
    out["name"] = Value::make_str(str_field(decl, "name"));
    const std::string desc = str_field(decl, "description");
    if (!desc.empty()) out["description"] = Value::make_str(desc);
    Value params = Value::make_obj();
    if (const Value* src = decl.get("parameters"); src && src->is_obj()) {
        params = lowercase_schema_types(*src);
    }
    params["type"] = Value::make_str("object");
    auto props = params.obj_val.find("properties");
    if (props == params.obj_val.end() || !props->second.is_obj()) {
        params["properties"] = Value::make_obj();
    }
    out["parameters"] = std::move(params);
    return true;
}

// First JSON object found in a (possibly truncated / prefixed) HTTP error body.
bool find_error_object(const std::string& text, Value& out) {
    for (size_t p = text.find('{'); p != std::string::npos; p = text.find('{', p + 1)) {
        Value v;
        if (json::Parser::parse(text.substr(p), v) && v.is_obj()) {
            out = std::move(v);
            return true;
        }
    }
    return false;
}

bool is_quota_code(const std::string& code) {
    return code == "insufficient_quota" || code == "credit_balance_exhausted" ||
           code == "billing_hard_limit_reached" || ends_with(code, "_spend_limit_exceeded") ||
           ends_with(code, "_usage_limit_exceeded");
}

// Compact "name remaining/limit (reset s)" list for the diagnostics.
std::string summarize_rate_limits(const Value& list) {
    std::string out;
    if (!list.is_arr()) return out;
    for (const Value& rl : list.arr_val) {
        if (!rl.is_obj()) continue;
        if (!out.empty()) out += "; ";
        out += str_field(rl, "name");
        out += " ";
        out += std::to_string(i64_field(rl, "remaining", -1));
        out += "/";
        out += std::to_string(i64_field(rl, "limit", -1));
        out += " (reset ";
        out += std::to_string(i64_field(rl, "reset_seconds", 0));
        out += "s)";
    }
    return out;
}

std::string error_detail(const Value& err) {
    const std::string code = str_field(err, "code");
    const std::string param = str_field(err, "param");
    const std::string evt = str_field(err, "event_id");
    std::string d = "type=" + str_field(err, "type") + " code=" + (code.empty() ? "-" : code) +
                    " param=" + (param.empty() ? "-" : param) + " event_id=" + (evt.empty() ? "-" : evt) +
                    ": " + str_field(err, "message");
    return scrub_secrets(d);
}

// Lower-case letters/digits of one word (ASCII + Cyrillic); empty for punctuation/space.
std::string normalize_word(const std::string& w) {
    std::string out;
    out.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(w[i]);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c));
        } else if (c == 0xD0 && i + 1 < w.size()) {
            const unsigned char n = static_cast<unsigned char>(w[i + 1]);
            if (n >= 0x90 && n <= 0x9F) { out.push_back(static_cast<char>(0xD0)); out.push_back(static_cast<char>(n + 0x20)); }
            else if (n == 0x81) { out.push_back(static_cast<char>(0xD1)); out.push_back(static_cast<char>(0x91)); }
            else { out.push_back(static_cast<char>(c)); out.push_back(static_cast<char>(n)); }
            ++i;
        } else if (c == 0xD1 && i + 1 < w.size()) {
            out.push_back(static_cast<char>(c));
            out.push_back(static_cast<char>(w[i + 1]));
            ++i;
        }
    }
    return out;
}

// Normalised words of a text, each followed by a space so a word never matches across a boundary.
std::string normalize_words_joined(const std::string& text) {
    std::string out;
    std::string cur;
    for (size_t i = 0; i <= text.size(); ++i) {
        const bool end = (i == text.size());
        const unsigned char c = end ? ' ' : static_cast<unsigned char>(text[i]);
        const bool sep = end || !(is_alnum_ascii(c) || c >= 0x80);
        if (sep) {
            const std::string w = normalize_word(cur);
            if (!w.empty()) { out += w; out += ' '; }
            cur.clear();
        } else {
            cur.push_back(text[i]);
        }
    }
    return out;
}

// True when `transcript` is (a fragment of) the words the model itself just said: the
// residual echo of the reply that the barge-in cut. Every word of >= 3 chars must be found
// in the output transcripts (>= 70% of them, at least one), the transcript itself >= 6 chars.
bool is_echo_transcript(const std::string& transcript, const std::string& output_text,
                        const std::string& prev_output_text) {
    std::vector<std::string> words;
    {
        std::string cur;
        for (size_t i = 0; i <= transcript.size(); ++i) {
            const bool end = (i == transcript.size());
            const unsigned char c = end ? ' ' : static_cast<unsigned char>(transcript[i]);
            const bool sep = end || !(is_alnum_ascii(c) || c >= 0x80);
            if (sep) {
                if (!cur.empty()) words.push_back(normalize_word(cur));
                cur.clear();
            } else {
                cur.push_back(transcript[i]);
            }
        }
    }
    std::string joined;
    for (const auto& w : words) joined += w;
    if (joined.size() < 6) return false;
    const std::string hay = normalize_words_joined(output_text) + " " + normalize_words_joined(prev_output_text);
    int total = 0, matched = 0;
    for (const auto& w : words) {
        if (w.size() < 3) continue;
        ++total;
        if (hay.find(w) != std::string::npos) ++matched;
    }
    return total > 0 && matched > 0 && matched * 10 >= total * 7;
}

} // namespace

// ---------------------------------------------------------------------------

bool model_allowed(const std::string& model) {
    return model == "gpt-realtime-2.1-mini" || model == "gpt-realtime-2.1";
}

std::string sanitize_api_key(const std::string& raw) {
    std::string s = trim_ws(raw);
    // "Bearer sk-..." pasted from the Quickstart docs: drop the scheme and the blanks after it.
    if (s.size() >= 7 && to_lower(s.substr(0, 6)) == "bearer" &&
        std::isspace(static_cast<unsigned char>(s[6]))) {
        size_t i = 6;
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        s = s.substr(i);
    }
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 0x21 && c <= 0x7E) out.push_back(ch);  // the key travels in an HTTP header
    }
    if (out.size() > kMaxApiKeyChars) out.resize(kMaxApiKeyChars);
    return out;
}

std::string scrub_secrets(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    size_t i = 0;
    while (i < text.size()) {
        if (text.compare(i, 3, "sk-") == 0) {
            size_t j = i + 3;
            while (j < text.size()) {
                const unsigned char c = static_cast<unsigned char>(text[j]);
                if (is_alnum_ascii(c) || c == '_' || c == '-') ++j;
                else break;
            }
            if (j - (i + 3) >= 8) {  // sk-<at least 8 key characters>
                out += "sk-***";
                i = j;
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

bool valid_header_name(const std::string& name) {
    return valid_ws_header_name(name);
}

bool valid_header_value(const std::string& value) {
    return valid_ws_header_value(value);
}

json::Value convert_tool_decls(const json::Value& gemini_decls) {
    Value out = Value::make_arr();
    if (gemini_decls.is_obj()) {
        Value tool;
        if (convert_tool_decl(gemini_decls, tool)) out.push(std::move(tool));
        return out;
    }
    if (!gemini_decls.is_arr()) return out;
    for (const Value& decl : gemini_decls.arr_val) {
        Value tool;
        if (convert_tool_decl(decl, tool)) out.push(std::move(tool));
    }
    return out;
}

std::string ws_path(const AssistantConfig& c) {
    return kWsPathPrefix + percent_encode(c.openai_model.empty() ? std::string(kDefaultModel) : c.openai_model);
}

std::vector<std::pair<std::string, std::string>> handshake_headers(const AssistantConfig& c) {
    const std::string key = sanitize_api_key(c.openai_api_key);
    if (key.empty()) return {};
    return {{"Authorization", "Bearer " + key}};
}

std::vector<std::string> clean_keywords(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    for (const std::string& kw : raw) {
        std::string s;
        s.reserve(kw.size());
        for (char ch : kw) {
            // Realtime rejects the whole session update when a keyword holds one of these.
            if (ch == '<' || ch == '>' || ch == '\r' || ch == '\n') continue;
            s.push_back(ch);
        }
        s = trim_ws(s);
        if (s.empty()) continue;
        if (std::find(out.begin(), out.end(), s) != out.end()) continue;
        out.push_back(std::move(s));
    }
    return out;
}

// ---------------------------------------------------------------------------

ErrorInfo classify_upgrade_failure(const WsUpgradeInfo& info, const std::string& err) {
    ErrorInfo out;
    out.fatal = true;
    out.detail = scrub_secrets("HTTP upgrade rejected: status=" + std::to_string(info.status) +
                               " status_line=" + trim_ws(info.status_line) + " body=" + trim_ws(info.body_prefix) +
                               " err=" + err);

    // The error code of the JSON body is the authoritative signal; fall back to
    // substring matching when the body is truncated or not JSON at all.
    Value body;
    bool have_json = false;
    std::string code;
    std::string type;
    for (const std::string* src : {&info.body_prefix, &err}) {
        if (src->empty()) continue;
        Value v;
        if (find_error_object(*src, v)) {
            have_json = true;
            const Value* e = v.get("error");
            if (!e || !e->is_obj()) e = &v;
            code = str_field(*e, "code");
            type = str_field(*e, "type");
            break;
        }
    }
    const std::string low = to_lower(info.body_prefix + " " + err);
    auto has_code = [&](const char* c) { return code == c || low.find(c) != std::string::npos; };

    const bool geo = has_code("unsupported_country_region_territory") ||
                     low.find("unsupported_country") != std::string::npos;
    if (geo) {
        out.kind = live::ErrorKind::GeoBlocked;
        out.text = kTextGeo;
        return out;
    }
    if (info.status == 403 && !have_json) {
        out.kind = live::ErrorKind::Transport;
        out.text = kTextForbiddenNonJson;
        return out;
    }
    if (has_code("invalid_api_key") || (info.status == 401 && low.find("missing bearer") != std::string::npos)) {
        out.kind = live::ErrorKind::Auth;
        out.text = kTextBadKey;
        return out;
    }
    if (has_code("account_deactivated")) {
        out.kind = live::ErrorKind::Auth;
        out.text = kTextDeactivated;
        return out;
    }
    if (is_quota_code(code) || has_code("insufficient_quota") || has_code("credit_balance_exhausted") ||
        low.find("_spend_limit_exceeded") != std::string::npos ||
        low.find("_usage_limit_exceeded") != std::string::npos) {
        out.kind = live::ErrorKind::Quota;
        out.text = kTextQuota;
        return out;
    }
    if (info.status == 429) {
        out.kind = live::ErrorKind::RateLimit;
        out.text = kTextRateLimit;
        return out;
    }
    if (info.status >= 500) {
        out.kind = live::ErrorKind::Server;
        out.text = kTextServer5xx;
        return out;
    }
    if (type == "request_forbidden" && info.status == 403) {
        out.kind = live::ErrorKind::GeoBlocked;
        out.text = kTextGeo;
        return out;
    }
    out.kind = live::ErrorKind::Transport;
    std::string short_err = scrub_secrets(trim_ws(err));
    if (short_err.size() > 200) {
        utf8_truncate(short_err, 200);
        short_err += "...";
    }
    out.text = std::string("Нет связи с OpenAI: ") + short_err;
    return out;
}

ErrorInfo classify_inband_error(const json::Value& err, bool before_ready) {
    ErrorInfo out;
    const std::string type = str_field(err, "type");
    const std::string code = str_field(err, "code");
    const std::string message = str_field(err, "message");
    const std::string param = str_field(err, "param");
    out.detail = error_detail(err);

    // Benign: the host logs these and keeps the session untouched.
    if (code == "input_audio_buffer_commit_empty" || code == "response_cancel_not_active" ||
        code == "conversation_already_has_active_response") {
        out.kind = live::ErrorKind::None;
        out.fatal = false;
        return out;
    }

    // Strings known from production experience rather than from the reference.
    const std::string low = to_lower(code + " " + message);
    if (low.find("session_expired") != std::string::npos) {
        out.kind = live::ErrorKind::SessionExpired;
        out.fatal = true;
        out.text = kTextSessionExpired;
        return out;
    }
    if (low.find("keepalive") != std::string::npos) {
        out.kind = live::ErrorKind::Transport;
        out.fatal = true;
        out.text = kTextKeepalive;
        return out;
    }
    if (low.find("beta_api_shape_disabled") != std::string::npos) {
        out.kind = live::ErrorKind::InvalidRequest;
        out.fatal = true;
        out.text = kTextBetaShape;
        return out;
    }

    // Fatal by code (these also apply before Ready).
    if (code == "unsupported_country_region_territory" || low.find("unsupported_country") != std::string::npos) {
        out.kind = live::ErrorKind::GeoBlocked;
        out.fatal = true;
        out.text = kTextGeo;
        return out;
    }
    if (is_quota_code(code) || type == "insufficient_quota") {
        out.kind = live::ErrorKind::Quota;
        out.fatal = true;
        out.text = kTextQuota;
        return out;
    }
    if (code == "account_deactivated") {
        out.kind = live::ErrorKind::Auth;
        out.fatal = true;
        out.text = kTextDeactivated;
        return out;
    }
    if (code == "invalid_api_key" || type == "authentication_error") {
        out.kind = live::ErrorKind::Auth;
        out.fatal = true;
        out.text = kTextBadKey;
        return out;
    }

    if (before_ready) {
        // The server answers error instead of session.updated when session.update is rejected.
        out.kind = live::ErrorKind::InvalidRequest;
        out.fatal = true;
        out.text = fmt_text(kTextSessionRejected, param.empty() ? std::string("-") : param);
        return out;
    }

    if (code == "model_not_found") {
        out.kind = live::ErrorKind::InvalidRequest;
        out.fatal = true;
        out.text = kTextModelNotFound;
        return out;
    }
    if (type == "request_forbidden") {
        out.kind = live::ErrorKind::Auth;
        out.fatal = true;
        out.text = kTextForbidden;
        return out;
    }
    if (code == "rate_limit_exceeded" || code == "slow_down" || type == "rate_limit_error") {
        out.kind = live::ErrorKind::RateLimit;
        out.fatal = false;
        out.text = kTextRateLimit;
        return out;
    }
    if (type == "server_error") {
        out.kind = live::ErrorKind::Server;
        out.fatal = false;
        out.text = kTextServerSoft;
        return out;
    }
    // Any other invalid_request_error (bad value, unknown event, ...): recoverable.
    out.kind = live::ErrorKind::InvalidRequest;
    out.fatal = false;
    out.text = fmt_text(kTextRequestRejected, scrub_secrets(code.empty() ? type : code));
    return out;
}

ErrorInfo classify_close(uint16_t code, const std::string& reason, bool before_ready) {
    ErrorInfo out;
    out.detail = scrub_secrets("close code=" + std::to_string(code) + " reason=" + trim_ws(reason));
    if (contains_ci(reason, "session_expired")) {
        out.kind = live::ErrorKind::SessionExpired;
        out.fatal = true;
        out.text = kTextSessionExpired;
        return out;
    }
    if (contains_ci(reason, "keepalive")) {
        out.kind = live::ErrorKind::Transport;
        out.fatal = true;
        out.text = kTextKeepalive;
        return out;
    }
    if (before_ready) {
        out.kind = live::ErrorKind::Transport;
        out.fatal = true;
        out.text = fmt_text(kTextClosedBeforeReady, static_cast<unsigned long>(code));
        return out;
    }
    if (contains_ci(reason, "invalid_request_error")) {
        out.kind = live::ErrorKind::InvalidRequest;
        out.fatal = false;
        out.text = kTextClosedInvalid;
        return out;
    }
    if (code == 1000) {
        out.kind = live::ErrorKind::None;
        out.fatal = false;
        return out;
    }
    out.kind = live::ErrorKind::Transport;
    out.fatal = false;
    out.text = fmt_text(kTextClosedAbnormal, static_cast<unsigned long>(code));
    return out;
}

std::string user_text_for(const ErrorInfo& info) {
    if (!info.text.empty()) return info.text;
    switch (info.kind) {
        case live::ErrorKind::GeoBlocked: return kTextGeo;
        case live::ErrorKind::Auth: return kTextBadKey;
        case live::ErrorKind::Quota: return kTextQuota;
        case live::ErrorKind::RateLimit: return kTextRateLimit;
        case live::ErrorKind::SessionExpired: return kTextSessionExpired;
        case live::ErrorKind::InvalidRequest: return "OpenAI отклонил запрос. Подробности в журнале.";
        case live::ErrorKind::Server: return kTextServerSoft;
        case live::ErrorKind::Transport: return "Нет связи с OpenAI.";
        case live::ErrorKind::None: break;
    }
    return std::string();
}

// ---------------------------------------------------------------------------

Session::Session(const SessionParams& params) : params_(params) {
    params_.keywords = clean_keywords(params.keywords);
    if (params_.voice.empty()) params_.voice = kDefaultVoice;
    resampler_.reset();
    // Without input transcription no transcript event will ever arrive.
    transcript_done_ = !params_.transcription;
}

std::string Session::next_event_id() {
    return params_.event_id_prefix + "_" + std::to_string(++evt_seq_);
}

void Session::send_create(std::vector<std::string>& tx) {
    last_create_evt_ = next_event_id();
    append(make_event("response.create", last_create_evt_), tx);
    awaiting_created_ = true;
}

void Session::request_response(std::vector<std::string>& tx) {
    // While a response (or its tool round) is still running the create would be rejected
    // with conversation_already_has_active_response: defer it to response.done / the outputs.
    if (response_active_ || tools_pending()) {
        defer_create_ = true;
        return;
    }
    send_create(tx);
    response_active_ = true;
    ++create_seq_;
    created_ms_ = 0;  // stamped by take_due; response.created sets the precise time
}

std::vector<live::LiveEvent> Session::resolve_transcript_gate(const std::string& transcript, int64_t /*now_ms*/,
                                                             std::vector<std::string>& tx) {
    using Kind = live::LiveEvent::Kind;
    std::vector<live::LiveEvent> out;
    transcript_gate_ = false;
    const std::string text = trim_ws(transcript);
    std::string reason;
    if (text.empty()) {
        reason = "empty transcript";
        ++diag_.dropped_empty;
    } else if (is_echo_transcript(text, output_text_, prev_output_text_)) {
        reason = "echo of the reply: " + text;
        ++diag_.dropped_echo;
    }
    if (!reason.empty()) {
        // The item is already in the conversation: remove it so the model never sees its own
        // words as a user turn, and hand the turn back without a response.
        if (!gated_item_id_.empty()) {
            Value del = make_event("conversation.item.delete", next_event_id());
            del["item_id"] = Value::make_str(gated_item_id_);
            append(std::move(del), tx);
        }
        dropped_user_item_id_ = gated_item_id_;
        last_error_detail_ = "turn dropped (" + scrub_secrets(reason) + ")";
        live::LiveEvent ev;
        ev.kind = Kind::TurnDropped;
        ev.text = reason;
        out.push_back(std::move(ev));
    } else {
        if (!text.empty()) {
            live::LiveEvent ev;
            ev.kind = Kind::UserTextDelta;
            ev.text = text;
            ev.user_text_is_late = true;
            ev.user_text_final = true;  // replaces the withheld deltas (never emitted)
            ev.item_id = gated_item_id_;
            out.push_back(std::move(ev));
        }
        request_response(tx);
    }
    gated_text_.clear();
    gated_item_id_.clear();
    gate_commit_ms_ = 0;
    return out;
}

void Session::append(json::Value msg, std::vector<std::string>& tx) {
    tx.push_back(msg.dump(-1));
}

json::Value Session::build_session_update() const {
    Value session = Value::make_obj();
    session["type"] = Value::make_str("realtime");
    session["instructions"] = Value::make_str(params_.instructions);
    Value modalities = Value::make_arr();
    modalities.push(Value::make_str("audio"));
    session["output_modalities"] = std::move(modalities);

    Value input = Value::make_obj();
    Value in_format = Value::make_obj();
    in_format["type"] = Value::make_str("audio/pcm");
    in_format["rate"] = Value::make_int(24000);
    input["format"] = std::move(in_format);
    if (params_.transcription) {
        Value tr = Value::make_obj();
        tr["model"] = Value::make_str("gpt-transcribe");
        Value langs = Value::make_arr();
        langs.push(Value::make_str("ru"));
        langs.push(Value::make_str("en"));
        tr["languages"] = std::move(langs);
        Value kws = Value::make_arr();
        for (const std::string& kw : params_.keywords) kws.push(Value::make_str(kw));
        tr["keywords"] = std::move(kws);
        input["transcription"] = std::move(tr);
    } else {
        input["transcription"] = Value::make_null();
    }
    // Hardware VQE (AEC/NS) already runs in front of the microphone.
    input["noise_reduction"] = Value::make_null();
    if (params_.turn_mode == "server_vad") {
        Value td = Value::make_obj();
        td["type"] = Value::make_str("server_vad");
        td["threshold"] = Value::make_num(0.5);
        td["prefix_padding_ms"] = Value::make_int(300);
        td["silence_duration_ms"] = Value::make_int(
            std::clamp(params_.vad_silence_ms - 300, 300, 2000));
        td["create_response"] = Value::make_bool(false);
        td["interrupt_response"] = Value::make_bool(false);
        input["turn_detection"] = std::move(td);
    } else {
        input["turn_detection"] = Value::make_null();
    }

    Value output = Value::make_obj();
    Value out_format = Value::make_obj();
    out_format["type"] = Value::make_str("audio/pcm");
    out_format["rate"] = Value::make_int(24000);
    output["format"] = std::move(out_format);
    output["voice"] = Value::make_str(params_.voice);
    output["speed"] = Value::make_int(1);

    Value audio = Value::make_obj();
    audio["input"] = std::move(input);
    audio["output"] = std::move(output);
    session["audio"] = std::move(audio);

    if (params_.announcement) {
        session["tools"] = Value::make_arr();
        session["tool_choice"] = Value::make_str("none");
    } else {
        session["tools"] = params_.tools.is_arr() ? params_.tools : Value::make_arr();
        session["tool_choice"] = Value::make_str("auto");
    }

    Value msg = Value::make_obj();
    msg["type"] = Value::make_str("session.update");
    msg["session"] = std::move(session);
    return msg;
}

void Session::roll_ledger() {
    prev_ledger_ = std::move(ledger_);
    ledger_.clear();
    current_item_id_.clear();
}

std::vector<std::string> Session::truncate_ledger(uint64_t written_r, const std::vector<ItemLedger>& ledger) {
    std::vector<std::string> frames;
    if (ledger.empty()) return frames;

    const int64_t written = static_cast<int64_t>(written_r);
    int64_t before = 0;
    size_t k = ledger.size();
    for (size_t i = 0; i < ledger.size(); ++i) {
        if (before + ledger[i].queued_48k > written) {
            k = i;
            break;
        }
        before += ledger[i].queued_48k;
    }
    if (k == ledger.size()) return frames;  // fully played, nothing to tell the server

    const ItemLedger& item = ledger[k];
    const int64_t end_ms = (written - before) / 48;  // queued_48k counts 48 kHz frames
    if (item.received_ms > 0) {
        if (end_ms <= 0) {
            // Nothing of this item reached the speaker: drop it instead of truncating to 0 ms.
            Value f = make_event("conversation.item.delete", next_event_id());
            f["item_id"] = Value::make_str(item.item_id);
            frames.push_back(f.dump(-1));
        } else {
            Value f = make_event("conversation.item.truncate", next_event_id());
            f["item_id"] = Value::make_str(item.item_id);
            f["content_index"] = Value::make_int(0);
            f["audio_end_ms"] = Value::make_int(std::min(end_ms, item.received_ms));
            frames.push_back(f.dump(-1));
            ++diag_.truncates;
            diag_.last_truncate_played_ms = end_ms;
            diag_.last_truncate_received_ms = item.received_ms;
            diag_.last_truncate_end_ms = std::min(end_ms, item.received_ms);
        }
    }
    for (size_t i = k + 1; i < ledger.size(); ++i) {
        if (ledger[i].received_ms <= 0) continue;
        Value f = make_event("conversation.item.delete", next_event_id());
        f["item_id"] = Value::make_str(ledger[i].item_id);
        frames.push_back(f.dump(-1));
    }
    return frames;
}

std::vector<live::LiveEvent> Session::emit_tool_calls(int64_t, std::vector<std::string>&) {
    std::vector<live::LiveEvent> out;
    live::LiveEvent ev;
    ev.kind = live::LiveEvent::Kind::ToolCalls;
    for (const PendingCall& pc : pending_calls_) {
        live::ToolCall call;
        call.id = pc.call_id;
        call.name = pc.name;
        call.args = pc.args;
        if (diag_.tool_calls >= kMaxToolCallsPerSession) call.args[kMarkerOverBudget] = Value::make_str("1");
        if (!pc.valid_args) call.args[kMarkerInvalidArgs] = Value::make_str("1");
        ++diag_.tool_calls;
        ev.calls.push_back(std::move(call));
    }
    pending_calls_.clear();
    done_with_calls_ms_ = 0;
    tools_running_ = true;
    out.push_back(std::move(ev));
    return out;
}

std::vector<live::LiveEvent> Session::finish_response(const json::Value& response, int64_t now_ms,
                                                      std::vector<std::string>& tx) {
    std::vector<live::LiveEvent> out;
    const std::string id = str_field(response, "id");
    const std::string status = str_field(response, "status");
    const Value* usage = response.get("usage");
    if (usage && usage->is_obj()) {
        diag_.last_usage_total = i64_field(*usage, "total_tokens");
        if (const Value* det = usage->get("input_token_details"); det && det->is_obj()) {
            diag_.last_usage_cached = i64_field(*det, "cached_tokens");
        }
    }

    if (status == "cancelled") {
        // Only our own cancel, attributed by id and by the create counter, changes the state:
        // a late done{cancelled} of a response that was already replaced must not touch the new one.
        const bool ours = cancel_pending_ && !id.empty() &&
                          (id == cancelled_id_ || (cancelled_id_.empty() && id == response_id_));
        if (ours && create_seq_ == cancel_seq_) {
            response_active_ = false;
            cancel_pending_ = false;
            drop_until_done_ = false;
            pending_calls_.clear();
            done_with_calls_ms_ = 0;
            if (defer_create_) {
                defer_create_ = false;
                send_create(tx);
                response_active_ = true;
                ++create_seq_;
                created_ms_ = now_ms;
            }
        } else if (!ours && !id.empty() && id == response_id_) {
            // Cancelled by the server itself (server_vad / policy): the current response is over.
            response_active_ = false;
            cancel_pending_ = false;
            drop_until_done_ = false;
            pending_calls_.clear();
            done_with_calls_ms_ = 0;
            last_error_detail_ = "response.done{cancelled} for the current response without a client cancel";
        } else {
            last_error_detail_ = "ignored response.done{cancelled} of a superseded response id=" + id;
        }
        return out;
    }

    if (!response_id_.empty() && !id.empty() && id != response_id_) {
        last_error_detail_ = "ignored response.done of a stale response id=" + id;
        return out;
    }
    // The cancel lost the race against a completing response: nothing is left to cancel.
    const bool interrupted_completion =
        (cancel_pending_ && (cancelled_id_.empty() || cancelled_id_ == id)) ||
        (!id.empty() && id == cancelled_id_ && create_seq_ == cancel_seq_);
    if (interrupted_completion) {
        cancel_pending_ = false;
        drop_until_done_ = false;
        pending_calls_.clear();
        done_with_calls_ms_ = 0;
    }
    response_active_ = false;
    ++diag_.responses;

    if (status != "completed" && !interrupted_completion) {
        pending_calls_.clear();
        done_with_calls_ms_ = 0;
        std::string detail = status.empty() ? "unknown" : status;
        if (const Value* sd = response.get("status_details"); sd && sd->is_obj()) {
            if (const Value* e = sd->get("error"); e && e->is_obj()) {
                detail += ": " + str_field(*e, "code") + ": " + str_field(*e, "message");
            } else if (const Value* r = sd->get("reason"); r && r->is_str()) {
                detail += ": " + r->as_str();
            }
        }
        detail = scrub_secrets(detail);
        last_error_detail_ = "response.done " + detail;
        live::LiveEvent ev;
        ev.kind = live::LiveEvent::Kind::TurnDone;
        ev.text = detail;
        out.push_back(std::move(ev));
        return out;
    }

    recoverable_errors_ = 0;
    if (!pending_calls_.empty()) {
        // ToolCalls is emitted by take_due once the user transcript arrived (or 400 ms passed).
        // The one response.create of this tool round is sent after the outputs.
        done_with_calls_ms_ = now_ms;
        defer_create_ = false;
        return out;
    }
    if (defer_create_) {
        defer_create_ = false;
        send_create(tx);
        response_active_ = true;
        ++create_seq_;
        created_ms_ = now_ms;
    }
    // A racing completion of the cancelled reply must not close the new user's
    // turn or overwrite its activity boundary on the host.
    if (!interrupted_completion) {
        live::LiveEvent ev;
        ev.kind = live::LiveEvent::Kind::TurnDone;
        out.push_back(std::move(ev));
    }
    return out;
}

// ---------------------------------------------------------------------------

std::vector<live::LiveEvent> Session::on_server_frame(const std::string& raw, int64_t now_ms,
                                                      std::vector<std::string>& tx) {
    using Kind = live::LiveEvent::Kind;
    std::vector<live::LiveEvent> out;
    Value msg;
    if (!json::Parser::parse(raw, msg) || !msg.is_obj()) return out;
    const std::string type = str_field(msg, "type");

    if (type == "session.created") {
        if (const Value* s = msg.get("session"); s && s->is_obj()) {
            if (const Value* e = s->get("expires_at"); e && e->is_num()) expires_at_ = e->as_i64();
        }
        recoverable_errors_ = 0;
        Value update = build_session_update();
        update["event_id"] = Value::make_str(next_event_id());
        append(std::move(update), tx);
        return out;
    }

    if (type == "session.updated") {
        if (const Value* s = msg.get("session"); s && s->is_obj()) {
            if (const Value* e = s->get("expires_at"); e && e->is_num()) expires_at_ = e->as_i64();
        }
        ready_ = true;
        recoverable_errors_ = 0;
        live::LiveEvent ev;
        ev.kind = Kind::Ready;
        ev.expires_at_unix = expires_at_;
        out.push_back(std::move(ev));
        return out;
    }

    if (type == "conversation.created") return out;

    if (type == "input_audio_buffer.committed") {
        committed_user_item_id_ = str_field(msg, "item_id");
        transcript_done_ = !params_.transcription;
        if (transcript_gate_) gated_item_id_ = committed_user_item_id_;
        return out;
    }

    if (type == "response.created") {
        const Value* r = msg.get("response");
        const std::string id = r ? str_field(*r, "id") : std::string();
        if (!id.empty()) response_id_ = id;
        created_ms_ = now_ms;
        if (cancel_pending_) {
            if (!cancelled_id_.empty()) {
                // Only one response writes to the conversation: a different one starting means
                // the cancelled response is gone.
                if (response_id_ != cancelled_id_) cancel_pending_ = false;
            } else if (create_seq_ == cancel_seq_) {
                // Cancel sent before response.created arrived: this is the response we cancelled.
                cancelled_id_ = response_id_;
            } else {
                cancel_pending_ = false;
            }
        }
        if (drop_until_done_ && !cancelled_id_.empty() && response_id_ != cancelled_id_) drop_until_done_ = false;
        awaiting_created_ = false;
        roll_ledger();
        prev_output_text_ = output_text_;  // the reply a barge-in may have cut short
        output_text_.clear();
        response_active_ = true;
        live::LiveEvent ev;
        ev.kind = Kind::ModelTurnBegin;
        out.push_back(std::move(ev));
        return out;
    }

    // Deltas of the response the user interrupted are not played and not shown.
    const std::string response_id = str_field(msg, "response_id");
    const bool dropped = drop_until_done_ && !cancelled_id_.empty() && response_id == cancelled_id_;

    if (type == "response.output_audio.delta") {
        if (dropped) return out;
        std::vector<uint8_t> pcm = b64::decode(str_field(msg, "delta"));
        if (pcm.empty()) return out;
        const int64_t frames = static_cast<int64_t>(pcm.size() / 2);
        const std::string item_id = str_field(msg, "item_id");
        if (ledger_.empty() || ledger_.back().item_id != item_id) {
            ItemLedger item;
            item.item_id = item_id;
            ledger_.push_back(std::move(item));
        }
        ledger_.back().received_ms += static_cast<int64_t>(pcm.size() / 48);
        ledger_.back().queued_48k += 2 * frames;  // what the host hands to play_pcm at 48 kHz
        current_item_id_ = item_id;
        live::LiveEvent ev;
        ev.kind = Kind::ModelAudio;
        ev.audio = std::move(pcm);
        ev.audio_rate = 24000;
        ev.item_id = item_id;
        out.push_back(std::move(ev));
        return out;
    }

    if (type == "response.output_audio_transcript.done" || type == "response.output_text.done") {
        // The final transcript replaces the streamed one (what an echo of this reply transcribes to).
        const std::string done_text = str_field(msg, "transcript");
        if (!done_text.empty()) output_text_ = done_text;
        return out;
    }

    if (type == "response.output_audio_transcript.delta" || type == "response.output_audio_transcription.delta" ||
        type == "response.output_text.delta") {
        if (dropped) return out;
        const std::string delta = str_field(msg, "delta");
        if (delta.empty()) return out;
        output_text_ += delta;
        live::LiveEvent ev;
        ev.kind = Kind::ModelTextDelta;
        ev.text = delta;
        out.push_back(std::move(ev));
        return out;
    }

    // Input transcription runs asynchronously after the commit: always late for the host's timers.
    if (!dropped_user_item_id_.empty() && str_field(msg, "item_id") == dropped_user_item_id_ &&
        type.find("conversation.item.input_audio_transcription.") == 0) return out;
    if (type == "conversation.item.input_audio_transcription.delta") {
        const std::string delta = str_field(msg, "delta");
        if (delta.empty()) return out;
        if (transcript_gate_) {
            gated_text_ += delta;  // shown only if the turn turns out to be the user's
            return out;
        }
        live::LiveEvent ev;
        ev.kind = Kind::UserTextDelta;
        ev.text = delta;
        ev.user_text_is_late = true;
        ev.item_id = str_field(msg, "item_id");
        out.push_back(std::move(ev));
        return out;
    }

    const bool current_user_item = committed_user_item_id_.empty() ||
                                   str_field(msg, "item_id") == committed_user_item_id_;
    if (type == "conversation.item.input_audio_transcription.completed") {
        if (!current_user_item) return out;
        transcript_done_ = true;
        const std::string transcript = str_field(msg, "transcript");
        if (transcript_gate_) {
            auto resolved = resolve_transcript_gate(transcript, now_ms, tx);
            out.insert(out.end(), std::make_move_iterator(resolved.begin()), std::make_move_iterator(resolved.end()));
            return out;
        }
        if (transcript.empty()) return out;
        live::LiveEvent ev;
        ev.kind = Kind::UserTextDelta;
        ev.text = transcript;
        ev.user_text_is_late = true;
        ev.user_text_final = true;  // the whole item: replaces the streamed deltas
        ev.item_id = committed_user_item_id_;
        out.push_back(std::move(ev));
        return out;
    }
    if (type == "conversation.item.input_audio_transcription.failed") {
        if (!current_user_item) return out;
        transcript_done_ = true;
        if (const Value* e = msg.get("error"); e && e->is_obj()) {
            last_error_detail_ = "input transcription failed: " + error_detail(*e);
        }
        if (transcript_gate_) {
            // Without a complete transcript there is no evidence this was the user.
            auto dropped = resolve_transcript_gate("", now_ms, tx);
            out.insert(out.end(), dropped.begin(), dropped.end());
        }
        return out;
    }

    if (type == "response.function_call_arguments.done") {
        if (!cancelled_id_.empty() && response_id == cancelled_id_) {
            last_error_detail_ = "dropped function call of the cancelled response id=" + response_id;
            return out;
        }
        PendingCall call;
        call.call_id = str_field(msg, "call_id");
        call.name = str_field(msg, "name");
        const std::string args = str_field(msg, "arguments");
        Value parsed;
        if (args.empty()) {
            call.args = Value::make_obj();
        } else if (json::Parser::parse(args, parsed) && parsed.is_obj()) {
            call.args = std::move(parsed);
        } else {
            call.valid_args = false;
            call.args = Value::make_obj();
            last_error_detail_ = "function call '" + call.name + "' with invalid arguments JSON";
        }
        pending_calls_.push_back(std::move(call));
        return out;
    }

    if (type == "response.done") {
        const Value* r = msg.get("response");
        if (!r || !r->is_obj()) return out;
        auto evs = finish_response(*r, now_ms, tx);
        out.insert(out.end(), std::make_move_iterator(evs.begin()), std::make_move_iterator(evs.end()));
        return out;
    }

    if (type == "rate_limits.updated") {
        if (const Value* rl = msg.get("rate_limits")) diag_.last_rate_limits = summarize_rate_limits(*rl);
        return out;
    }

    if (type == "error") {
        const Value* e = msg.get("error");
        static const Value kEmpty = Value::make_obj();
        if (!e || !e->is_obj()) e = &kEmpty;
        const std::string code = str_field(*e, "code");
        bool create_rejected_ = false;
        if (code == "response_cancel_not_active") {
            // Only the cancel we sent last, with no newer response.create in between, proves that
            // nothing is active on the server.
            if (create_seq_ == cancel_seq_ && !last_cancel_evt_.empty() &&
                str_field(*e, "event_id") == last_cancel_evt_) {
                response_active_ = false;
                cancel_pending_ = false;
                drop_until_done_ = false;
                if (defer_create_) {
                    defer_create_ = false;
                    send_create(tx);
                    response_active_ = true;
                    ++create_seq_;
                    created_ms_ = 0;  // stamped by take_due
                }
            } else {
                last_error_detail_ = "response_cancel_not_active for an older cancel (event_id=" +
                                     str_field(*e, "event_id") + ")";
            }
        } else if (code == "conversation_already_has_active_response") {
            // Our bookkeeping lost a response: wait for its done, then send the deferred create.
            response_active_ = true;
            defer_create_ = true;
        } else if (!last_create_evt_.empty() && str_field(*e, "event_id") == last_create_evt_) {
            // The server rejected our response.create (rate limit, server error): no
            // response.created/done will ever come, so the bookkeeping must not wait for one.
            response_active_ = false;
            defer_create_ = false;
            created_ms_ = 0;
            last_create_evt_.clear();
            last_error_detail_ += " (in reply to our response.create)";
            create_rejected_ = true;
        }
        ErrorInfo info = classify_inband_error(*e, !ready_);
        if (info.kind != live::ErrorKind::None && !info.fatal) {
            if (++recoverable_errors_ >= 3) {
                info.fatal = true;
                info.text += " (ошибка повторилась трижды)";
            }
        }
        last_error_detail_ = info.detail;
        diag_.last_error_kind = info.kind == live::ErrorKind::None
                                    ? std::string("benign.") + code
                                    : std::string(live::error_kind_name(info.kind));
        live::LiveEvent ev;
        ev.kind = Kind::Error;
        ev.text = info.text;
        ev.error_kind = info.kind;
        ev.fatal = info.fatal;
        ev.before_ready = !ready_;
        out.push_back(std::move(ev));
        if (create_rejected_) {
            // Hand the turn back to the host (Listening, hold released) so the user can repeat.
            create_rejected_ = false;
            live::LiveEvent done;
            done.kind = Kind::TurnDone;
            done.text = "response.create rejected";
            out.push_back(std::move(done));
        }
        return out;
    }

    return out;
}

std::vector<live::LiveEvent> Session::take_due(int64_t now_ms, std::vector<std::string>& tx) {
    using Kind = live::LiveEvent::Kind;
    std::vector<live::LiveEvent> out;

    // Timers armed by callers that have no clock (end_turn, barge-in) start at the first tick after them.
    if (cancel_pending_ && cancel_ms_ == 0) cancel_ms_ = now_ms;
    if (response_active_ && created_ms_ == 0) created_ms_ = now_ms;

    if (transcript_gate_) {
        if (gate_commit_ms_ == 0) gate_commit_ms_ = now_ms;
        if (now_ms - gate_commit_ms_ >= kTranscriptGateMs) {
            // Fail closed: a late/failed transcription must never answer our own echo.
            auto dropped = resolve_transcript_gate("", now_ms, tx);
            for (auto& ev : dropped) if (ev.kind == Kind::TurnDropped) ev.text = "transcription timeout";
            out.insert(out.end(), dropped.begin(), dropped.end());
        }
    }

    if (done_with_calls_ms_ != 0 &&
        (transcript_done_ || now_ms - done_with_calls_ms_ >= kToolCallsTranscriptWaitMs)) {
        if (!transcript_done_) {
            last_error_detail_ = "tool calls handed over without the user transcript (400 ms wait)";
        }
        auto evs = emit_tool_calls(now_ms, tx);
        out.insert(out.end(), std::make_move_iterator(evs.begin()), std::make_move_iterator(evs.end()));
    }

    if (cancel_pending_ && now_ms - cancel_ms_ >= kCancelWatchdogMs) {
        // No response.done{cancelled} arrived: resynchronise instead of waiting forever.
        response_active_ = false;
        cancel_pending_ = false;
        drop_until_done_ = false;
        last_error_detail_ = "cancel watchdog: no response.done{cancelled} within 2000 ms; resynchronised";
        if (defer_create_) {
            defer_create_ = false;
            send_create(tx);
            response_active_ = true;
            ++create_seq_;
            created_ms_ = now_ms;
        }
    }

    if (response_active_ && !cancel_pending_ && created_ms_ != 0 &&
        now_ms - created_ms_ >= kResponseWatchdogMs) {
        const std::string evt = next_event_id();
        Value cancel = make_event("response.cancel", evt);
        if (!response_id_.empty()) cancel["response_id"] = Value::make_str(response_id_);
        append(std::move(cancel), tx);
        cancel_pending_ = true;
        cancelled_id_ = response_id_;
        cancel_seq_ = create_seq_;
        last_cancel_evt_ = evt;
        cancel_ms_ = now_ms;
        last_error_detail_ = "response watchdog: no response.done within 30000 ms; cancelled";
        live::LiveEvent ev;
        ev.kind = Kind::Error;
        ev.error_kind = live::ErrorKind::Server;
        ev.fatal = false;
        ev.text = kTextNoResponse;
        ev.before_ready = !ready_;
        out.push_back(std::move(ev));
        // No done{cancelled} will produce events: let the host run its interrupt reset
        // (Listening, hold released) now.
        live::LiveEvent intr;
        intr.kind = Kind::Interrupted;
        out.push_back(std::move(intr));
    }

    return out;
}

// ---------------------------------------------------------------------------

void Session::on_audio_16k(const int16_t* pcm, size_t n, std::vector<std::string>& tx) {
    std::vector<int16_t> pcm24;
    pcm24.reserve(n + n / 2 + 3);
    resampler_.process(pcm, n, pcm24);
    if (pcm24.empty()) return;
    Value msg = Value::make_obj();
    msg["type"] = Value::make_str("input_audio_buffer.append");
    msg["audio"] = Value::make_str(b64::encode(reinterpret_cast<const uint8_t*>(pcm24.data()), pcm24.size() * 2));
    append(std::move(msg), tx);
    appended_ = true;
    appended_ms_ += static_cast<int64_t>(pcm24.size() / 24);
}

void Session::end_turn(std::vector<std::string>& tx, bool gate_on_transcript) {
    // The server rejects a commit with less than 100 ms of audio (buffer too small):
    // a create after such a commit makes the model re-answer the previous turn.
    if (!appended_ || appended_ms_ < 100) return;
    append(make_event("input_audio_buffer.commit", next_event_id()), tx);
    appended_ = false;
    appended_ms_ = 0;
    if (gate_on_transcript && params_.transcription && !transcript_gate_) {
        // A turn that interrupted a reply may be the station hearing that reply: let the
        // server transcribe it first (resolve_transcript_gate decides), no create yet.
        transcript_gate_ = true;
        gated_item_id_.clear();
        gated_text_.clear();
        gate_commit_ms_ = 0;  // stamped by take_due
        ++diag_.gated_turns;
        return;
    }
    request_response(tx);
}

void Session::restore_context(const std::vector<ContextTurn>& history, std::vector<std::string>& tx) {
    if (!ready_ || context_restored_) return;
    context_restored_ = true;
    for (const auto& entry : history) {
        if ((entry.role != "user" && entry.role != "model") || entry.text.empty()) continue;
        Value content = Value::make_obj();
        content["type"] = Value::make_str(entry.role == "user" ? "input_text" : "output_text");
        content["text"] = Value::make_str(entry.text);
        Value parts = Value::make_arr(); parts.push(std::move(content));
        Value item = Value::make_obj();
        item["type"] = Value::make_str("message");
        item["role"] = Value::make_str(entry.role == "user" ? "user" : "assistant");
        item["content"] = std::move(parts);
        Value create = make_event("conversation.item.create", next_event_id());
        create["item"] = std::move(item);
        append(std::move(create), tx);
    }
}

void Session::send_text(const std::string& text, std::vector<std::string>& tx) {
    Value content = Value::make_obj();
    content["type"] = Value::make_str("input_text");
    content["text"] = Value::make_str(text);
    Value parts = Value::make_arr();
    parts.push(std::move(content));
    Value item = Value::make_obj();
    item["type"] = Value::make_str("message");
    item["role"] = Value::make_str("user");
    item["content"] = std::move(parts);
    Value create = make_event("conversation.item.create", next_event_id());
    create["item"] = std::move(item);
    append(std::move(create), tx);
    // The text create covers the waiting user item as well: no second create on done{B}.
    defer_create_ = false;
    transcript_done_ = true;
    send_create(tx);
    response_active_ = true;
    ++create_seq_;
    created_ms_ = 0;
}

void Session::send_tool_results(const std::vector<std::pair<std::string, json::Value>>& results,
                                bool continue_turn, std::vector<std::string>& tx) {
    for (const auto& result : results) {
        // A string result is already the text output; anything else is serialised.
        std::string output = result.second.is_str() ? result.second.str_val : result.second.dump(-1);
        if (output.size() > kMaxToolOutputBytes) {
            const std::string marker =
                "...[обрезано OpenStation, " + std::to_string(output.size()) + " байт]";
            std::string cut = output;
            utf8_truncate(cut, kMaxToolOutputBytes - marker.size());
            output = cut + marker;
        }
        Value item = Value::make_obj();
        item["type"] = Value::make_str("function_call_output");
        item["call_id"] = Value::make_str(result.first);
        item["output"] = Value::make_str(output);
        Value create = make_event("conversation.item.create", next_event_id());
        create["item"] = std::move(item);
        append(std::move(create), tx);
    }
    pending_calls_.clear();
    done_with_calls_ms_ = 0;
    tools_running_ = false;
    // The explicit create below (when any) is the only one for this tool round.
    defer_create_ = false;
    if (!continue_turn) return;
    send_create(tx);
    response_active_ = true;
    ++create_seq_;
    created_ms_ = 0;
}

void Session::on_local_barge_in(uint64_t written_total_48k, uint64_t cur_start_48k, uint64_t prev_start_48k,
                                std::vector<std::string>& tx, bool has_prev) {
    // Generation can finish well before playback. Truncate that completed reply
    // too, without sending an invalid response.cancel for an inactive response.
    if (cancel_pending_) return;
    if (!response_active_ && ledger_.empty() && prev_ledger_.empty()) return;
    if (response_active_) {
    const std::string evt = next_event_id();
    Value cancel = make_event("response.cancel", evt);
    // Between response.create and response.created the last known id belongs to a finished
    // response: omit it, the cancel then hits the default conversation's active response and
    // response.created binds the bookkeeping to it.
    if (!response_id_.empty() && !awaiting_created_) cancel["response_id"] = Value::make_str(response_id_);
    append(std::move(cancel), tx);
    cancelled_id_ = awaiting_created_ ? std::string() : response_id_;
    cancel_seq_ = create_seq_;
    last_cancel_evt_ = evt;
    cancel_pending_ = true;
    cancel_ms_ = 0;  // stamped by take_due
    drop_until_done_ = true;
    }
    ++diag_.barges;

    // Truncate/delete right away: the server must not wait for response.done to learn what was heard.
    // Frames of the previous response = everything written between its first chunk and
    // the first chunk of the current one (FIFO queue), capped by what was written at all.
    // prev_start may legitimately be 0 (first response after daemon start): the empty
    // ledger is what says "no previous response".
    if ((has_prev || prev_start_48k != 0) && !prev_ledger_.empty() &&
        written_total_48k >= prev_start_48k && cur_start_48k >= prev_start_48k) {
        const uint64_t upto = written_total_48k < cur_start_48k ? written_total_48k : cur_start_48k;
        std::vector<std::string> frames = truncate_ledger(upto - prev_start_48k, prev_ledger_);
        tx.insert(tx.end(), std::make_move_iterator(frames.begin()), std::make_move_iterator(frames.end()));
    }
    prev_ledger_.clear();
    if (cur_start_48k == 0 || written_total_48k >= cur_start_48k) {
        std::vector<std::string> frames = truncate_ledger(written_total_48k - cur_start_48k, ledger_);
        tx.insert(tx.end(), std::make_move_iterator(frames.begin()), std::make_move_iterator(frames.end()));
    }
    ledger_.clear();
    current_item_id_.clear();
}

void Session::clear_input_buffer(std::vector<std::string>& tx) {
    append(make_event("input_audio_buffer.clear", next_event_id()), tx);
    appended_ = false;
    appended_ms_ = 0;
}

void Session::cancel_response(std::vector<std::string>& tx) {
    if (!response_active_ || cancel_pending_) return;
    const std::string evt = next_event_id();
    Value cancel = make_event("response.cancel", evt);
    if (!response_id_.empty() && !awaiting_created_) cancel["response_id"] = Value::make_str(response_id_);
    append(std::move(cancel), tx);
    cancelled_id_ = awaiting_created_ ? std::string() : response_id_;
    cancel_seq_ = create_seq_;
    last_cancel_evt_ = evt;
    cancel_pending_ = true;
    cancel_ms_ = 0;  // stamped by take_due
    drop_until_done_ = true;
}

} // namespace openai_rt
} // namespace openstation
