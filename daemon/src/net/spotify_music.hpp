#pragma once

#include "utils/json_min.hpp"
#include "web/http_ws_server.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

namespace openstation {

struct SpotifyTrackRequest;

class SpotifyMusic {
public:
    explicit SpotifyMusic(const std::atomic<bool>& shutdown);
    HttpResponse handle(const HttpRequest& request);
    void pause_if_playing();
    std::string legacy_provider();
    json::Value music_status(const std::atomic<bool>* abort);
    json::Value music_command(const std::string& action, const json::Value& args, const std::atomic<bool>* abort);

    bool selected();
    HttpResponse voice_command(const json::Value& args, const std::atomic<bool>* abort = nullptr);
    void set_provider(const std::string& provider);

private:
    using Clock = std::chrono::steady_clock;
    HttpResponse begin(const json::Value& input);
    HttpResponse finish(const std::string& state, const std::string& code);
    HttpResponse status();
    HttpResponse browse(const json::Value& input, const SpotifyTrackRequest* requested_track = nullptr,
                        const std::atomic<bool>* abort = nullptr);
    HttpResponse tv_command(const json::Value& input, const std::atomic<bool>* abort = nullptr);
    HttpResponse command(const json::Value& input, const std::atomic<bool>* abort = nullptr);
    int exchange(const std::string& client, const std::string& form, bool refresh,
                 const std::atomic<bool>* abort = nullptr);
    int api(const std::string& path, json::Value& output, const char* method = "GET",
            const std::string& body = "", const std::atomic<bool>* abort = nullptr);
    bool save(const std::string& provider, const std::string& client, const std::string& refresh) const;

    const std::atomic<bool>& shutdown_;
    std::mutex mutex_;
    std::mutex token_refresh_mu_;
    uint64_t auth_epoch_ = 0;
    std::string player_ = "connect";
    std::string provider_ = "yandex";
    std::string client_;
    std::string refresh_;
    std::string access_;
    std::string pending_client_;
    std::string pending_state_;
    std::string pending_verifier_;
    Clock::time_point pending_until_{};
    Clock::time_point access_until_{};
    Clock::time_point retry_at_{};
    Clock::time_point status_until_{};
    json::Value playback_;
    std::string saved_track_;
    std::string checked_track_;
    int playback_status_ = 204;
};

} // namespace openstation
