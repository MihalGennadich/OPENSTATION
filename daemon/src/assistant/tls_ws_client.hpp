#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

namespace openstation {

struct WsFrame {
    uint8_t opcode = 0; // 0x01 text, 0x02 binary, 0x08 close, 0x09 ping, 0x0A pong
    std::string payload;
    uint16_t close_code = 0;
    std::string close_reason; // close frame payload[2:], printable chars only, at most 200 bytes
};

enum class WsRecvStatus {
    Frame,
    Timeout,
    Closed,
    Error
};

// Diagnostics of a failed (non-101) HTTP upgrade response. Filled only when requested by the caller.
struct WsUpgradeInfo {
    int status = 0; // 3-digit HTTP status code, 0 when the status line could not be parsed
    std::string status_line;
    std::string body_prefix; // start of the response body, at most 1024 bytes (2048 when fetched)
};

// RFC 7230 token characters only (alnum and !#$%&'*+-.^_`|~), non-empty, at most 256 chars.
inline bool valid_ws_header_name(const std::string& name) {
    if (name.empty() || name.size() > 256) return false;
    for (char ch : name) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (alnum) continue;
        switch (c) {
            case '!': case '#': case '$': case '%': case '&': case '\'':
            case '*': case '+': case '-': case '.': case '^': case '_':
            case '`': case '|': case '~':
                break;
            default:
                return false;
        }
    }
    return true;
}

// Non-empty, no control bytes (< 0x20, which covers CR, LF and NUL) and no DEL (0x7F).
// Bytes >= 0x80 are allowed.
inline bool valid_ws_header_value(const std::string& value) {
    if (value.empty()) return false;
    for (char ch : value) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

// HTTP/1.1 WebSocket upgrade request. Extra headers are appended in order right after the
// User-Agent line; headers failing validation are dropped so a stray CR/LF can never be injected.
inline std::string build_upgrade_request(const std::string& host,
                                         int port,
                                         const std::string& path_with_query,
                                         const std::string& ws_key,
                                         const std::vector<std::pair<std::string, std::string>>& extra_headers) {
    std::string req =
        "GET " + path_with_query + " HTTP/1.1\r\n"
        "Host: " + host + ":" + std::to_string(port) + "\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: " + ws_key + "\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "User-Agent: OpenStationMax/1.0\r\n";
    for (const auto& hdr : extra_headers) {
        if (!valid_ws_header_name(hdr.first) || !valid_ws_header_value(hdr.second)) continue;
        req += hdr.first + ": " + hdr.second + "\r\n";
    }
    req += "\r\n";
    return req;
}

// Synchronizes CLOCK_REALTIME via SNTP if current clock is pre-2025.
bool ensure_sntp_time(int timeout_ms = 2000);

class TlsWsClient {
public:
    TlsWsClient() = default;
    ~TlsWsClient();

    TlsWsClient(const TlsWsClient&) = delete;
    TlsWsClient& operator=(const TlsWsClient&) = delete;

    // extra_headers are appended to the upgrade request after the User-Agent line (Authorization etc.).
    // When upgrade_info is set it receives the status/line/body of a non-101 response; fetch_error_body
    // additionally reads more of the error body (bounded by Content-Length, 2048 bytes and 500 ms).
    bool connect(const std::string& host,
                 int port,
                 const std::string& path_with_query,
                 const std::string& ca_pem_path,
                 std::string& err_out,
                 int timeout_ms = 8000,
                 const std::string& connect_host_override = "",
                 bool tls_probe_only = false,
                 const std::vector<std::pair<std::string, std::string>>& extra_headers = {},
                 WsUpgradeInfo* upgrade_info = nullptr,
                 bool fetch_error_body = false);

    bool send_text(const std::string& text);
    bool send_pong(const std::string& payload);
    void send_close(uint16_t code = 1000);

    WsRecvStatus recv_frame(WsFrame& out, int timeout_ms, std::string& err_out);

    void request_abort();
    void close();
    bool is_connected() const { return connected_.load(); }

    // Ping frames answered since the last connect(); last_ping_ms() is 0 when none was received.
    uint32_t ping_count() const { return ping_count_.load(); }
    int64_t last_ping_ms() const { return last_ping_ms_.load(); }

private:
    bool tls_write_all(const uint8_t* data, size_t len, int timeout_ms = 5000);
    int tls_read_some(uint8_t* dst, size_t cap, int timeout_ms, int& out_err);
    bool send_ws_frame(uint8_t opcode, const uint8_t* data, size_t len);
    bool try_pop_ws_frame(bool& complete_msg, WsFrame& out, bool& protocol_err);
    void cleanup_tls();

    static int bio_send(void* ctx, const unsigned char* buf, size_t len);
    static int bio_recv(void* ctx, unsigned char* buf, size_t len);

    std::atomic<bool> connected_{false};
    std::atomic<bool> abort_req_{false};
    std::atomic<int> sock_fd_{-1};
    std::atomic<uint32_t> ping_count_{0};
    std::atomic<int64_t> last_ping_ms_{0}; // steady clock ms of the last received ping

    std::mutex send_mu_;
    std::mutex state_mu_;
    std::mutex sock_fd_mu_;

    mbedtls_ssl_context ssl_{};
    mbedtls_ssl_config conf_{};
    mbedtls_x509_crt cacert_{};
    mbedtls_ctr_drbg_context ctr_drbg_{};
    mbedtls_entropy_context entropy_{};
    bool tls_inited_ = false;

    std::vector<uint8_t> rx_buf_;
    uint8_t frag_opcode_ = 0;
    bool in_fragment_ = false;
    std::string frag_acc_;
};

} // namespace openstation
