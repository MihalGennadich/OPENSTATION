// The zig host driver predefines NDEBUG in optimized builds; keep the checks below alive.
#undef NDEBUG
#include <cassert>

#include "assistant/tls_ws_client.hpp"
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace openstation;

int main() {
    // Without extra headers the request must be byte-identical to the legacy hard-coded literal
    const std::string legacy =
        "GET /v1/realtime?model=gpt-4o HTTP/1.1\r\n"
        "Host: api.openai.com:443\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "User-Agent: OpenStationMax/1.0\r\n"
        "\r\n";
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
    const std::string path = "/v1/realtime?model=gpt-4o";
    const std::string fixed_part = legacy.substr(0, legacy.size() - 2); // everything up to the UA line
    const std::string plain = build_upgrade_request("api.openai.com", 443, path, key, {});
    assert(plain == legacy);
    assert(plain.size() == legacy.size());

    // Extra headers land right after the User-Agent line, in order, before the final CRLF
    const std::vector<std::pair<std::string, std::string>> hdrs = {
        {"Authorization", "Bearer abc"},
        {"OpenAI-Beta", "realtime=v1"},
    };
    const std::string req = build_upgrade_request("api.openai.com", 443, path, key, hdrs);
    const std::string ua_line = "User-Agent: OpenStationMax/1.0\r\n";
    const size_t ua_pos = req.find(ua_line);
    assert(ua_pos != std::string::npos);
    const size_t first = req.find("Authorization: Bearer abc\r\n");
    const size_t second = req.find("OpenAI-Beta: realtime=v1\r\n");
    assert(first == ua_pos + ua_line.size());
    assert(second == first + strlen("Authorization: Bearer abc\r\n"));
    assert(req.substr(second + strlen("OpenAI-Beta: realtime=v1\r\n")) == "\r\n");
    assert(req.compare(req.size() - 2, 2, "\r\n") == 0);
    assert(req.substr(0, ua_pos + ua_line.size()) == fixed_part); // fixed part untouched
    assert(req == fixed_part + "Authorization: Bearer abc\r\nOpenAI-Beta: realtime=v1\r\n\r\n");

    // Headers that fail validation are never emitted (defence in depth against CR/LF injection)
    const std::vector<std::pair<std::string, std::string>> bad = {
        {"Authorization", "Bearer abc"},
        {"Bad Name", "x"},
        {"X", "a\r\nInjected: 1"},
        {"", "x"},
        {"X", ""},
    };
    assert(build_upgrade_request("api.openai.com", 443, path, key, bad) ==
           fixed_part + "Authorization: Bearer abc\r\n\r\n");

    // Header names: RFC 7230 token characters only, non-empty, at most 256 chars
    assert(valid_ws_header_name("Authorization"));
    assert(valid_ws_header_name("OpenAI-Beta"));
    assert(valid_ws_header_name("sec-websocket-protocol"));
    assert(valid_ws_header_name("!#$%&'*+-.^_`|~0Az"));
    assert(valid_ws_header_name(std::string(256, 'a')));
    assert(!valid_ws_header_name(""));
    assert(!valid_ws_header_name("Bad Name"));
    assert(!valid_ws_header_name("X:Y"));
    assert(!valid_ws_header_name("X: Y"));
    assert(!valid_ws_header_name(std::string(257, 'a')));
    assert(!valid_ws_header_name("X\r\nY"));
    assert(!valid_ws_header_name(std::string("X\0Y", 3)));
    assert(!valid_ws_header_name("X\tY"));
    assert(!valid_ws_header_name("X(Y)"));
    assert(!valid_ws_header_name("X=Y"));
    assert(!valid_ws_header_name("X/Y"));
    assert(!valid_ws_header_name("X\x7F"));
    assert(!valid_ws_header_name("\xC3\xA9")); // non-ASCII bytes are not token characters

    // Header values: non-empty, no CR, LF, NUL, no other control bytes, no DEL; >= 0x80 allowed
    assert(valid_ws_header_value("Bearer abc"));
    assert(valid_ws_header_value("realtime=v1"));
    assert(valid_ws_header_value(" a b "));
    assert(valid_ws_header_value("\xC3\xA9"));
    assert(!valid_ws_header_value(""));
    assert(!valid_ws_header_value("Bearer abc\r"));
    assert(!valid_ws_header_value("Bearer abc\n"));
    assert(!valid_ws_header_value("Bearer abc\r\nX: y"));
    assert(!valid_ws_header_value(std::string("Bearer\0abc", 10)));
    assert(!valid_ws_header_value(std::string(1, '\0')));
    assert(!valid_ws_header_value("a\tb"));
    assert(!valid_ws_header_value("a\x7F" "b"));
    assert(!valid_ws_header_value("a\x01" "b"));

    // Diagnostics default-initialise
    WsUpgradeInfo info;
    assert(info.status == 0);
    assert(info.status_line.empty());
    assert(info.body_prefix.empty());
    WsFrame fr;
    assert(fr.opcode == 0);
    assert(fr.payload.empty());
    assert(fr.close_code == 0);
    assert(fr.close_reason.empty());
    return 0;
}
