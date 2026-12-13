#include "assistant/proxy_selector.hpp"
#include "assistant/smart_dns.hpp"
#include "assistant/tls_ws_client.hpp"
#include "utils/logger.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <mutex>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <thread>
#include <vector>

namespace openstation {
namespace {
std::mutex cache_mu;
std::string cache_host, cache_address;
std::chrono::steady_clock::time_point cache_until;
std::string failed_host, failed_address;
std::chrono::steady_clock::time_point failed_until;

std::vector<std::string> resolve_host_ips(const char* hostname, size_t max_ips = 4) {
    std::vector<std::string> out;
    if (!hostname || !*hostname) return out;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (getaddrinfo(hostname, "443", &hints, &results) != 0 || !results) return out;
    for (auto* p = results; p && out.size() < max_ips; p = p->ai_next) {
        char ip[INET6_ADDRSTRLEN]{};
        const void* src = nullptr;
        if (p->ai_family == AF_INET) src = &reinterpret_cast<sockaddr_in*>(p->ai_addr)->sin_addr;
        else if (p->ai_family == AF_INET6) src = &reinterpret_cast<sockaddr_in6*>(p->ai_addr)->sin6_addr;
        if (src && inet_ntop(p->ai_family, src, ip, sizeof(ip)) &&
            std::find(out.begin(), out.end(), ip) == out.end()) {
            out.emplace_back(ip);
        }
    }
    freeaddrinfo(results);
    return out;
}

bool build_dns_sockaddr(const std::string& ip, sockaddr_in& out) {
    out = {};
    out.sin_family = AF_INET;
    out.sin_port = htons(53);
    return inet_pton(AF_INET, ip.c_str(), &out.sin_addr) == 1;
}

std::vector<std::string> query_dns_udp(const std::string& server_ip,
                                       const std::vector<unsigned char>& packet,
                                       uint16_t id,
                                       const std::vector<unsigned char>& question,
                                       int timeout_ms = 1800) {
    sockaddr_in server{};
    if (!build_dns_sockaddr(server_ip, server)) return {};
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    std::vector<std::string> answers;
    if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof(server)) == 0 &&
        send(fd, packet.data(), packet.size(), 0) == static_cast<ssize_t>(packet.size())) {
        pollfd pfd{fd, POLLIN, 0};
        if (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN)) {
            unsigned char buf[4096];
            ssize_t n = recv(fd, buf, sizeof(buf), 0);
            if (n > 0) answers = parse_smart_dns_reply(buf, static_cast<size_t>(n), id, question);
        }
    }
    close(fd);
    return answers;
}

std::vector<std::string> query_dns_tcp(const std::string& server_ip,
                                       const std::vector<unsigned char>& packet,
                                       uint16_t id,
                                       const std::vector<unsigned char>& question,
                                       int timeout_ms = 2200) {
    sockaddr_in server{};
    if (!build_dns_sockaddr(server_ip, server) || packet.size() > 65000) return {};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return {};
    std::vector<std::string> answers;
    int rc = connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof(server));
    if (rc == 0 || (rc < 0 && errno == EINPROGRESS)) {
        pollfd pfd{fd, POLLOUT, 0};
        if (rc == 0 || (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLOUT))) {
            int err = 0;
            socklen_t elen = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                std::vector<unsigned char> framed(2 + packet.size());
                framed[0] = static_cast<unsigned char>(packet.size() >> 8);
                framed[1] = static_cast<unsigned char>(packet.size() & 0xff);
                std::copy(packet.begin(), packet.end(), framed.begin() + 2);
                size_t sent = 0;
                while (sent < framed.size()) {
                    ssize_t n = send(fd, framed.data() + sent, framed.size() - sent, MSG_NOSIGNAL);
                    if (n > 0) { sent += static_cast<size_t>(n); continue; }
                    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        pollfd wp{fd, POLLOUT, 0};
                        if (poll(&wp, 1, timeout_ms) > 0) continue;
                    }
                    break;
                }
                if (sent == framed.size()) {
                    unsigned char buf[4098];
                    size_t got = 0;
                    uint16_t expected_len = 0;
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                    while (got < sizeof(buf)) {
                        int rem = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now()).count());
                        if (rem <= 0) break;
                        pollfd rp{fd, POLLIN, 0};
                        if (poll(&rp, 1, rem) <= 0 || !(rp.revents & POLLIN)) break;
                        ssize_t n = recv(fd, buf + got, sizeof(buf) - got, 0);
                        if (n <= 0) break;
                        got += static_cast<size_t>(n);
                        if (got >= 2) {
                            expected_len = static_cast<uint16_t>((buf[0] << 8) | buf[1]);
                            if (expected_len > 4096) break;
                            if (got >= static_cast<size_t>(2 + expected_len)) {
                                answers = parse_smart_dns_reply(buf + 2, expected_len, id, question);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    close(fd);
    return answers;
}

std::vector<std::string> query_smart_dns() {
    // Only Smart DNS resolves generativelanguage.googleapis.com so the rest of
    // the station keeps its system DNS untouched.
    const std::vector<unsigned char> question = {
        18,'g','e','n','e','r','a','t','i','v','e','l','a','n','g','u','a','g','e',
        10,'g','o','o','g','l','e','a','p','i','s',3,'c','o','m',0,0,1,0,1};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const uint16_t id = static_cast<uint16_t>(ticks ^ static_cast<decltype(ticks)>(getpid()));
    std::vector<unsigned char> packet = {static_cast<unsigned char>(id >> 8), static_cast<unsigned char>(id),
                                          1,0,0,1,0,0,0,0,0,0};
    packet.insert(packet.end(), question.begin(), question.end());

    std::vector<std::string> servers = {"153.80.200.170", "45.8.146.110"};
    for (const auto& ip : resolve_host_ips("dns.comss.one", 4)) {
        if (ip.find(':') == std::string::npos &&
            std::find(servers.begin(), servers.end(), ip) == servers.end()) {
            servers.push_back(ip);
        }
    }

    for (const auto& srv : servers) {
        auto ans = query_dns_udp(srv, packet, id, question);
        if (!ans.empty()) return ans;
    }
    // Retry over DNS-over-TCP when routers/ISPs block or hijack external UDP port 53.
    for (const auto& srv : servers) {
        auto ans = query_dns_tcp(srv, packet, id, question);
        if (!ans.empty()) return ans;
    }
    return {};
}
}

std::string cached_proxy_address(const std::string& host) {
    unsigned char numeric[sizeof(in6_addr)];
    if (inet_pton(AF_INET, host.c_str(), numeric) == 1 ||
        inet_pton(AF_INET6, host.c_str(), numeric) == 1) return host;
    std::lock_guard<std::mutex> lock(cache_mu);
    if (cache_host == host || (host == "smart-auto" && cache_host == "ai-pool.comss.one"))
        return cache_address;
    return {};
}

void invalidate_proxy_selection(const std::string& host) {
    std::lock_guard<std::mutex> lock(cache_mu);
    if (cache_host == host && !cache_address.empty()) {
        failed_host = host;
        failed_address = cache_address;
        failed_until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        cache_host.clear();
        cache_address.clear();
    }
}

std::string select_fast_proxy(const std::string& host, const std::string& ca_path,
                              bool force_refresh, const std::string& exclude) {
    if (host.empty()) return {};
    unsigned char numeric[sizeof(in6_addr)];
    if (inet_pton(AF_INET, host.c_str(), numeric) == 1 ||
        inet_pton(AF_INET6, host.c_str(), numeric) == 1) return host == exclude ? "" : host;
    std::string failed;
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        if (!force_refresh && cache_host == host && !cache_address.empty() &&
            std::chrono::steady_clock::now() < cache_until) return cache_address;
        if (failed_host == host && std::chrono::steady_clock::now() < failed_until) failed = failed_address;
    }
    std::vector<std::string> addresses;
    if (host == "smart-auto") {
        addresses = query_smart_dns();
    } else {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* results = nullptr;
    if (getaddrinfo(host.c_str(), "443", &hints, &results) != 0 || !results) return {};
    for (auto* p = results; p && addresses.size() < 8; p = p->ai_next) {
        char ip[INET6_ADDRSTRLEN]{};
        const void* src = nullptr;
        if (p->ai_family == AF_INET) src = &reinterpret_cast<sockaddr_in*>(p->ai_addr)->sin_addr;
        else if (p->ai_family == AF_INET6) src = &reinterpret_cast<sockaddr_in6*>(p->ai_addr)->sin6_addr;
        if (src && inet_ntop(p->ai_family, src, ip, sizeof(ip)) && ip != exclude &&
            std::find(addresses.begin(), addresses.end(), ip) == addresses.end()) addresses.emplace_back(ip);
    }
    freeaddrinfo(results);
    }
    addresses.erase(std::remove(addresses.begin(), addresses.end(), exclude), addresses.end());
    if (!failed.empty()) addresses.erase(std::remove(addresses.begin(), addresses.end(), failed), addresses.end());
    std::sort(addresses.begin(), addresses.end());
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    if (addresses.size() > 8) addresses.resize(8);
    std::vector<long long> latency(addresses.size(), -1);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < addresses.size(); ++i) {
        threads.emplace_back([&, i] {
            const auto start = std::chrono::steady_clock::now();
            TlsWsClient probe;
            std::string error;
            if (probe.connect("generativelanguage.googleapis.com", 443, "", ca_path,
                              error, 3500, addresses[i], true)) {
                latency[i] = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();
            }
        });
    }
    for (auto& thread : threads) thread.join();
    size_t best = addresses.size();
    for (size_t i = 0; i < addresses.size(); ++i) {
        if (latency[i] >= 0 && (best == addresses.size() || latency[i] < latency[best])) best = i;
    }
    if (best == addresses.size()) {
        return {};
    }
    LOGI("ProxySelector", "Selected %s from %s (TLS %lld ms)", addresses[best].c_str(), host.c_str(), latency[best]);
    {
        std::lock_guard<std::mutex> lock(cache_mu);
        cache_host = host;
        cache_address = addresses[best];
        cache_until = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    }
    return addresses[best];
}

bool connect_best_proxy(TlsWsClient& client, const std::string& host,
                        const std::string& path, const std::string& ca_path,
                        std::string& error, int timeout_ms) {
    std::string address = select_fast_proxy(host, ca_path);
    if (address.empty()) {
        if (host == "smart-auto") {
            error = "Smart-Auto DNS (153.80.200.170 / dns.comss.one) unreachable";
            return false;
        }
        address = host;
    }
    if (client.connect("generativelanguage.googleapis.com", 443, path, ca_path,
                       error, timeout_ms, address)) return true;
    invalidate_proxy_selection(host);
    if (address == host || error == "aborted") return false;
    std::string next = select_fast_proxy(host, ca_path, true, address);
    if (next.empty() || next == address) return false;
    return client.connect("generativelanguage.googleapis.com", 443, path, ca_path,
                          error, timeout_ms, next);
}
}
