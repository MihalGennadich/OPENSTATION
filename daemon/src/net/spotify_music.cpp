#include "net/spotify_music.hpp"

#include "net/http_client.hpp"
#include "assistant/music_router.hpp"
#include "net/spotify_track_match.hpp"
#include "system/station_helpers.hpp"

#include <algorithm>
#include <iterator>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <string_view>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace openstation {
namespace {

using json::Value;
constexpr char kSpotifyTv[] = "com.spotify.tv.android";
constexpr char kAccountPath[] = "/data/local/openstation/.spotify-music.json";
constexpr char kRedirect[] = "http://127.0.0.1:8080/api/music/spotify/callback";
constexpr char kDeviceName[] = "OpenStation Max"; // Same name used by spotify_receiver.sh.
constexpr char kScope[] = "user-read-playback-state user-modify-playback-state "
                          "playlist-read-private playlist-read-collaborative user-library-read user-library-modify";

const Value& field(const Value& object, const char* key) {
    static const Value empty;
    const auto* value = object.get(key);
    return value ? *value : empty;
}

std::string str(const Value& object, const char* key) {
    return field(object, key).as_str();
}

HttpResponse reply(Value value, int status = 200) {
    return HttpResponse::json(value.dump(), status);
}

HttpResponse error(const char* message, int status) {
    Value value = Value::make_obj();
    value["error"] = Value::make_str(message);
    return reply(std::move(value), status);
}

HttpResponse ok() {
    return HttpResponse::json("{\"ok\":true}");
}

HttpResponse api_error(int status) {
    switch (status) {
        case 401: return error("Подключите аккаунт Spotify заново.", 401);
        case 403: return error("Spotify ограничил доступ. Проверьте Premium и доступ аккаунта в настройках приложения Spotify for Developers.", 403);
        case 404: return error("Устройство или запись недоступны в Spotify.", 404);
        case 499: return error("Команда Spotify отменена.", 499);
        case 429: return error("Spotify временно ограничил запросы. Повторите чуть позже.", 429);
        default: return error("Spotify не ответил. Проверьте интернет на станции.", 502);
    }
}

bool hex_string(std::string_view value) {
    return std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

bool spotify_id(std::string_view value) {
    return value.size() == 22 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    });
}

std::string device_id() {
    unsigned char digest[20];
    if (mbedtls_sha1(reinterpret_cast<const unsigned char*>(kDeviceName), sizeof(kDeviceName) - 1, digest) != 0)
        return {};
    char hex[41] {};
    for (size_t i = 0; i < sizeof(digest); ++i)
        snprintf(hex + i * 2, 3, "%02x", static_cast<unsigned>(digest[i]));
    return hex;
}

std::string base64url(const unsigned char* bytes, size_t count) {
    unsigned char data[128] {};
    size_t size = 0;
    if (mbedtls_base64_encode(data, sizeof(data), &size, bytes, count) != 0) return {};
    std::string result(reinterpret_cast<const char*>(data), size);
    std::replace(result.begin(), result.end(), '+', '-');
    std::replace(result.begin(), result.end(), '/', '_');
    return result.substr(0, result.find('='));
}

std::string random_string() {
    unsigned char bytes[32];
    if (getrandom(bytes, sizeof(bytes), 0) != static_cast<ssize_t>(sizeof(bytes))) return {};
    return base64url(bytes, sizeof(bytes));
}

bool safe_post(const HttpRequest& request) {
    return (request.content_type == "application/json" || request.content_type.rfind("application/json;", 0) == 0) &&
           (request.origin.empty() || request.origin == "http://" + request.host || request.origin == "https://" + request.host);
}

std::string query(const std::string& raw, std::string_view key) {
    size_t start = 0;
    while (start < raw.size()) {
        const size_t next = raw.find('&', start);
        const std::string_view param(raw.data() + start, std::min(next, raw.size()) - start);
        if (param.size() > key.size() && param.substr(0, key.size()) == key && param[key.size()] == '=') {
            // Spotify's PKCE parameters use the unreserved URI alphabet.
            return std::string(param.substr(key.size() + 1));
        }
        if (next == std::string::npos) break;
        start = next + 1;
    }
    return {};
}

std::string title(const Value& item) {
    auto value = str(item, "name");
    return value.empty() ? "Без названия" : value;
}

std::string image(const Value& item) {
    const auto& images = field(item, "images").arr_val;
    if (images.empty()) return {};
    const auto url = str(images.front(), "url");
    return url.rfind("https://", 0) == 0 ? url : "";
}

Value music_item(const Value& item, const std::string& fallback_kind = "") {
    auto kind = str(item, "type");
    if (kind.empty()) kind = fallback_kind;
    if (kind != "track" && kind != "album" && kind != "playlist" && kind != "episode")
        return {};
    auto id = str(item, "id");
    if (!spotify_id(id) || field(item, "is_local").as_bool()) return {};
    Value result = Value::make_obj();
    result["id"] = Value::make_str(id);
    result["kind"] = Value::make_str(kind);
    result["title"] = Value::make_str(title(item));
    std::string detail;
    for (const auto& artist : field(item, "artists").arr_val) {
        if (!detail.empty()) detail += ", ";
        detail += title(artist);
    }
    if (detail.empty() && kind == "playlist") detail = str(field(item, "owner"), "display_name");
    if (detail.empty() && kind == "episode") detail = str(field(item, "show"), "name");
    result["detail"] = Value::make_str(detail);
    auto cover = image(item);
    if (cover.empty()) cover = image(field(item, "album"));
    result["cover"] = Value::make_str(cover);
    result["durationMs"] = Value::make_int(field(item, "duration_ms").as_i64());
    result["link"] = Value::make_str("https://open.spotify.com/" + kind + "/" + id);
    result["playable"] = Value::make_bool(field(item, "is_playable").as_bool(true));
    return result;
}

} // namespace

SpotifyMusic::SpotifyMusic(const std::atomic<bool>& shutdown) : shutdown_(shutdown) {
    const int fd = open(kAccountPath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    struct stat info {};
    std::array<char, 8192> data {};
    const ssize_t size = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == 0 &&
                         (info.st_mode & 0077) == 0 ? read(fd, data.data(), data.size()) : -1;
    close(fd);
    Value state;
    if (size <= 0 || size == static_cast<ssize_t>(data.size()) ||
        !json::Parser::parse(std::string(data.data(), static_cast<size_t>(size)), state)) return;
    if (str(state, "provider") == "spotify") provider_ = "spotify";
    else if (str(state, "provider") == "radio") provider_ = "radio";
    if (str(state, "player") == "tv") player_ = "tv";
    const auto client = str(state, "clientId");
    if (client.size() == 32 && hex_string(client)) {
        client_ = client;
        refresh_ = str(state, "refresh");
    }
}

bool SpotifyMusic::save(const std::string& provider, const std::string& client, const std::string& refresh) const {
    Value state = Value::make_obj();
    state["provider"] = Value::make_str(provider);
    state["player"] = Value::make_str(player_);
    state["clientId"] = Value::make_str(client);
    state["refresh"] = Value::make_str(refresh);
    const auto data = state.dump();
    char temp[] = "/data/local/openstation/.spotify-music-XXXXXX";
    const int fd = mkstemp(temp);
    if (fd < 0) return false;
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t count = write(fd, data.data() + sent, data.size() - sent);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        sent += static_cast<size_t>(count);
    }
    const bool written = sent == data.size() && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    if (written && closed && rename(temp, kAccountPath) == 0) return true;
    unlink(temp);
    return false;
}

HttpResponse SpotifyMusic::handle(const HttpRequest& request) {
    if (request.method == "GET" && request.path == "/api/music/spotify/status") {
        return status();
    }
    if (request.method == "GET" && request.path == "/api/music/spotify/callback") {
        const auto result = finish(query(request.query, "state"), query(request.query, "code"));
        const char* html = result.status == 200
            ? "<!doctype html><meta charset=utf-8><title>OpenStation · Spotify</title><p>Spotify подключён. Можно вернуться в OpenStation.</p><p><a href='/spotify.html'>Открыть плеер</a></p>"
            : "<!doctype html><meta charset=utf-8><title>OpenStation · Spotify</title><p>Вход не завершён. Вернитесь в плеер и повторите вход.</p>";
        const std::string body(html);
        auto response = HttpResponse::bytes({body.begin(), body.end()}, "text/html; charset=utf-8", result.status);
        return response;
    }
    if (request.method == "GET" && request.path == "/api/music/provider") {
        std::lock_guard<std::mutex> lock(mutex_);
        Value output = Value::make_obj();
        output["provider"] = Value::make_str(provider_);
        return reply(std::move(output));
    }
    if (request.method != "POST") return error("Неизвестный запрос к Spotify.", 404);
    Value input;
    if (!safe_post(request) || request.body.size() > 8192 ||
        !json::Parser::parse(request.body, input) || !input.is_obj())
        return error("Откройте веб-пульт станции напрямую.", 400);
    if (request.path == "/api/music/provider") {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto next = str(input, "provider");
        if (next != "yandex" && next != "spotify" && next != "radio") return error("Неизвестный музыкальный сервис.", 400);
        if (next != provider_) {
            if (!save(next, client_, refresh_)) return error("Не удалось сохранить выбор сервиса.", 500);
            provider_ = next;
        }
        return ok();
    }
    if (request.path == "/api/music/spotify/player") {
        const auto next = str(input, "player");
        if (next != "connect" && next != "tv") return error("Неизвестный плеер Spotify.", 400);
        if (next == "tv") {
            const auto pkg = run_argv_with_timeout({"/system/bin/pm", "path", kSpotifyTv}, 3);
            if (pkg.exit_code != 0 || pkg.output.find("package:") == std::string::npos)
                return error("Установите Spotify для Android TV на станции.", 409);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto previous = player_;
        player_ = next;
        if (!save(provider_, client_, refresh_)) {
            player_ = previous;
            return error("Не удалось сохранить выбор плеера Spotify.", 500);
        }
        status_until_ = {};
        return ok();
    }
    if (request.path == "/api/music/spotify/login") {
        std::lock_guard<std::mutex> lock(mutex_);
        return begin(input);
    }
    if (request.path == "/api/music/spotify/finish") return finish(str(input, "state"), str(input, "code"));
    if (request.path == "/api/music/spotify/browse") return browse(input);
    if (request.path == "/api/music/spotify/command") return command(input);
    if (request.path == "/api/music/spotify/logout") {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!save(provider_, client_, "")) return error("Не удалось сохранить выход из аккаунта.", 500);
        ++auth_epoch_;
        refresh_.clear();
        access_.clear();
        pending_state_.clear();
        pending_verifier_.clear();
        playback_ = {};
        checked_track_.clear();
        saved_track_.clear();
        status_until_ = {};
        return ok();
    }
    return error("Неизвестный запрос к Spotify.", 404);
}

HttpResponse SpotifyMusic::begin(const Value& input) {
    auto client = str(input, "clientId");
    if (client.empty()) client = client_;
    if (client.size() != 32 || !hex_string(client)) return error("Укажите Client ID из Spotify for Developers.", 400);
    auto state = random_string();
    auto verifier = random_string();
    unsigned char digest[32];
    if (state.empty() || verifier.empty() ||
        mbedtls_sha256(reinterpret_cast<const unsigned char*>(verifier.data()), verifier.size(), digest, 0) != 0)
        return error("Не удалось подготовить вход в Spotify.", 500);
    pending_client_ = client;
    pending_state_ = state;
    pending_verifier_ = verifier;
    pending_until_ = Clock::now() + std::chrono::minutes(10);
    Value output = Value::make_obj();
    output["url"] = Value::make_str(std::string("https://accounts.spotify.com/authorize?response_type=code&client_id=") +
        client + "&code_challenge_method=S256&code_challenge=" + base64url(digest, sizeof(digest)) +
        "&scope=" + url_encode(kScope) + "&redirect_uri=" + url_encode(kRedirect) + "&state=" + state);
    return reply(std::move(output));
}

HttpResponse SpotifyMusic::finish(const std::string& state, const std::string& code) {
    std::string p_client;
    std::string p_verifier;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_state_.empty() || state != pending_state_ || Clock::now() >= pending_until_)
            return error("Ссылка входа устарела. Начните вход заново.", 400);
        if (code.empty() || code.size() > 1024) return error("В ссылке отсутствует код входа Spotify.", 400);
        p_client = pending_client_;
        p_verifier = pending_verifier_;
        pending_state_.clear();
        pending_verifier_.clear();
    }
    const auto result = exchange(p_client, "grant_type=authorization_code&code=" + url_encode(code) +
        "&redirect_uri=" + url_encode(kRedirect) + "&code_verifier=" + p_verifier, false);
    if (result == 400 || result == 401) return error("Spotify отклонил код. Проверьте Client ID и адрес перенаправления.", 400);
    if (result != 200) return api_error(result);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_until_ = {};
        checked_track_.clear();
        saved_track_.clear();
    }
    return ok();
}

int SpotifyMusic::exchange(const std::string& client, const std::string& form, bool refresh, const std::atomic<bool>* abort) {
    if (shutdown_.load() || (abort && abort->load())) return 499;
    uint64_t start_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        start_epoch = auth_epoch_;
    }
    HttpClientRequest request;
    request.url = "https://accounts.spotify.com/api/token";
    request.method = "POST";
    request.headers["Content-Type"] = "application/x-www-form-urlencoded";
    request.body = form + "&client_id=" + client;
    request.max_redirects = 0;
    request.max_body_bytes = 16384;
    request.abort_req = abort ? abort : &shutdown_;
    const auto response = http_perform(request);
    if (shutdown_.load() || (abort && abort->load())) return 499;
    Value result;
    if (response.truncated || !json::Parser::parse(response.body, result))
        return response.status_code == 200 ? 502 : response.status_code;
    if (response.status_code != 200) {
        if (refresh && response.status_code == 400 && str(result, "error") == "invalid_grant") {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auth_epoch_ != start_epoch) return 401;
            if (save(provider_, client_, "")) refresh_.clear();
            access_.clear();
            return 401;
        }
        return response.status_code;
    }
    auto access = str(result, "access_token");
    auto updated_refresh = str(result, "refresh_token");
    const int lifetime = field(result, "expires_in").as_int(0);
    std::lock_guard<std::mutex> lock(mutex_);
    if (auth_epoch_ != start_epoch) return 401;
    if (updated_refresh.empty() && refresh) updated_refresh = refresh_;
    if (access.empty() || updated_refresh.empty() || lifetime <= 0) return 502;
    if ((client != client_ || updated_refresh != refresh_) && !save(provider_, client, updated_refresh))
        return 500;
    client_ = client;
    refresh_ = std::move(updated_refresh);
    access_ = std::move(access);
    access_until_ = Clock::now() + std::chrono::seconds(std::clamp(lifetime - 30, 1, 86400));
    return 200;
}

int SpotifyMusic::api(const std::string& path, Value& output, const char* method, const std::string& body, const std::atomic<bool>* abort) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (shutdown_.load() || (abort && abort->load())) return 499;
        std::string cur_access;
        std::string cur_client;
        std::string cur_refresh;
        bool need_refresh = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (refresh_.empty()) return 401;
            if (Clock::now() < retry_at_) return 429;
            need_refresh = access_.empty() || Clock::now() >= access_until_;
            cur_client = client_;
            cur_refresh = refresh_;
            cur_access = access_;
        }
        if (need_refresh) {
            std::lock_guard<std::mutex> tlock(token_refresh_mu_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (refresh_.empty()) return 401;
                need_refresh = access_.empty() || Clock::now() >= access_until_;
                cur_client = client_;
                cur_refresh = refresh_;
                cur_access = access_;
            }
            if (need_refresh) {
                int result = exchange(cur_client, "grant_type=refresh_token&refresh_token=" + url_encode(cur_refresh), true, abort);
                if (result != 200) return result;
                std::lock_guard<std::mutex> lock(mutex_);
                cur_access = access_;
            }
        }
        HttpClientRequest request;
        request.method = method;
        request.url = "https://api.spotify.com/v1" + path;
        request.headers["Authorization"] = "Bearer " + cur_access;
        if (!body.empty()) request.headers["Content-Type"] = "application/json";
        request.body = body;
        request.max_redirects = 0;
        request.max_body_bytes = 3 * 1024 * 1024;
        request.abort_req = abort ? abort : &shutdown_;
        if (shutdown_.load() || (abort && abort->load())) return 499;
        const auto response = http_perform(request);
        if (shutdown_.load() || (abort && abort->load())) return 499;
        if (response.status_code == 401 && attempt == 0) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (access_ == cur_access) access_.clear();
            continue;
        }
        if (response.status_code == 429) {
            const auto it = response.headers.find("retry-after");
            const int seconds = it == response.headers.end() ? 30 : atoi(it->second.c_str());
            std::lock_guard<std::mutex> lock(mutex_);
            retry_at_ = Clock::now() + std::chrono::seconds(std::clamp(seconds, 2, 3600));
        }
        if (response.status_code == 200 &&
            (response.truncated || (response.body.empty() ? std::string_view(method) == "GET"
                                                           : !json::Parser::parse(response.body, output)))) return 502;
        return response.status_code;
    }
    return 401;
}

HttpResponse SpotifyMusic::status() {
    Value output = Value::make_obj();
    bool need_fetch = false;
    std::string cached_checked_track;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        output["clientConfigured"] = Value::make_bool(!client_.empty());
        output["redirect"] = Value::make_str(kRedirect);
        output["player"] = Value::make_str(player_);
        need_fetch = !refresh_.empty() && Clock::now() >= status_until_;
        cached_checked_track = checked_track_;
        if (!need_fetch) {
            output["linked"] = Value::make_bool(!refresh_.empty());
            output["playback"] = playback_;
            if (!refresh_.empty() && playback_status_ != 200 && playback_status_ != 204)
                output["spotifyStatus"] = Value::make_int(playback_status_);
            return reply(std::move(output));
        }
    }

    Value playback;
    const int pstatus = api("/me/player?additional_types=track%2Cepisode", playback);
    Value next_playback;
    const auto& device = field(playback, "device");
    const auto id = device_id();
    std::string next_checked_track;
    std::string next_saved_track;
    bool updated_saved = false;
    if (pstatus == 200 && !id.empty() && str(device, "id") == id) {
        next_playback = music_item(field(playback, "item"));
        if (!next_playback.is_null()) {
            next_playback["playing"] = Value::make_bool(field(playback, "is_playing").as_bool());
            next_playback["positionMs"] = Value::make_int(field(playback, "progress_ms").as_i64());
            if (str(next_playback, "kind") == "track") {
                const auto track = str(next_playback, "id");
                if (cached_checked_track != track) {
                    Value savings;
                    if (api("/me/library/contains?uris=" + url_encode("spotify:track:" + track), savings) == 200 &&
                        savings.is_arr() && !savings.arr_val.empty() && savings.arr_val.front().is_bool()) {
                        next_checked_track = track;
                        next_saved_track = savings.arr_val.front().as_bool() ? track : "";
                        updated_saved = true;
                    }
                }
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    playback_status_ = pstatus;
    playback_ = std::move(next_playback);
    if (updated_saved) {
        checked_track_ = std::move(next_checked_track);
        saved_track_ = std::move(next_saved_track);
    }
    if (!playback_.is_null() && str(playback_, "kind") == "track" && checked_track_ == str(playback_, "id")) {
        playback_["saved"] = Value::make_bool(saved_track_ == checked_track_);
    }
    status_until_ = Clock::now() + std::chrono::seconds(playback_status_ == 200 || playback_status_ == 204 ? 8 : 20);
    output["linked"] = Value::make_bool(!refresh_.empty());
    output["playback"] = playback_;
    if (!refresh_.empty() && playback_status_ != 200 && playback_status_ != 204)
        output["spotifyStatus"] = Value::make_int(playback_status_);
    return reply(std::move(output));
}

HttpResponse SpotifyMusic::browse(const Value& input, const SpotifyTrackRequest* requested_track, const std::atomic<bool>* abort) {
    const auto section = str(input, "section");
    auto kind = str(input, "kind");
    const auto id = str(input, "id");
    const int offset = std::clamp(field(input, "offset").as_int(), 0, section == "search" ? 1000 : 100000);
    const int limit = section == "search" ? 10 : 24;
    const auto paging = "limit=" + std::to_string(limit) + "&offset=" + std::to_string(offset);
    std::string path;
    bool wrapped_items = false;
    if (section == "search") {
        const auto term = str(input, "query");
        if (term.empty() || term.size() > 480 || (kind != "track" && kind != "album" && kind != "playlist" && kind != "episode"))
            return error("Укажите трек, исполнителя или название.", 400);
        path = "/search?type=" + kind + "&q=" + url_encode(term) + "&" + paging;
    } else if (section == "playlists") {
        kind = "playlist";
        path = "/me/playlists?" + paging;
    } else if (section == "saved") {
        kind = "track";
        wrapped_items = true;
        path = "/me/tracks?" + paging;
    } else if (section == "album" && spotify_id(id)) {
        kind = "track";
        path = "/albums/" + id + "/tracks?" + paging;
    } else if (section == "playlist" && spotify_id(id)) {
        kind = "track";
        wrapped_items = true;
        path = "/playlists/" + id + "/items?" + paging;
    } else {
        return error("Неизвестный раздел Spotify.", 400);
    }
    Value result;
    int response = api(path, result, "GET", "", abort);
    // Some existing Extended Quota applications still expose the old playlist endpoint.
    if (response == 404 && section == "playlist")
        response = api("/playlists/" + id + "/tracks?" + paging, result, "GET", "", abort);
    if (response == 403 && section == "playlist")
        return error("Spotify показывает состав только своих и совместных плейлистов. Этот плейлист можно включить целиком.", 403);
    if (response != 200) return api_error(response);
    const Value& page = section == "search" ? field(result, (kind + "s").c_str()) : result;
    Value output = Value::make_obj();
    output["items"] = Value::make_arr();
    for (const auto& entry : field(page, "items").arr_val) {
        const auto& modern = field(entry, "item");
        const auto& item = wrapped_items ? (modern.is_obj() ? modern : field(entry, "track")) : entry;
        if (requested_track) {
            std::vector<std::string> artists;
            for (const auto& artist : field(item, "artists").arr_val) {
                artists.push_back(str(artist, "name"));
            }
            if (!spotify_track_matches(*requested_track, str(item, "name"), artists)) continue;
        }
        auto row = music_item(item, kind);
        if (!row.is_null()) output["items"].push(std::move(row));
    }
    output["total"] = Value::make_int(field(page, "total").as_i64(-1));
    const bool has_more = !str(page, "next").empty() && (section != "search" || offset < 1000);
    output["nextOffset"] = has_more ? Value::make_int(offset + limit) : Value::make_null();
    return reply(std::move(output));
}

HttpResponse SpotifyMusic::tv_command(const Value& input, const std::atomic<bool>* abort) {
    if (shutdown_.load() || (abort && abort->load())) return api_error(499);
    const auto action = str(input, "action");
    if (action == "play") {
        const auto kind = str(input, "kind");
        const auto id = str(input, "id");
        if (!spotify_id(id) || (kind != "track" && kind != "album" && kind != "playlist" && kind != "episode"))
            return error("Некорректная ссылка Spotify.", 400);
        const auto launch = run_argv_with_timeout(
            {"/system/bin/am", "start", "-W", "-a", "android.intent.action.VIEW",
             "-d", "spotify:" + kind + ":" + id, "-p", kSpotifyTv}, 6);
        if (launch.exit_code != 0 || launch.output.find("Error:") != std::string::npos)
            return error("Не удалось открыть ссылку в Spotify TV.", 409);
        Value result = Value::make_obj();
        result["ok"] = Value::make_bool(true);
        result["opened"] = Value::make_bool(true);
        return reply(std::move(result));
    }
    const auto key = action == "resume" ? "play" : action == "toggle" ? "play-pause" : action;
    if (key != "play" && key != "pause" && key != "play-pause" && key != "next" && key != "previous")
        return error("Эта команда доступна через Spotify Connect.", 409);

    // Android 9 exposes media-key dispatch to the system session only.
    // Refuse to send a key when another app is the current destination.
    const auto sessions = run_argv_with_timeout({"/system/bin/dumpsys", "media_session"}, 3, 65536);
    if (sessions.exit_code != 0 ||
        sessions.output.find(std::string("Media button session is ") + kSpotifyTv + "/") == std::string::npos)
        return error("Spotify TV ещё не управляет воспроизведением. Откройте трек в Spotify TV.", 409);
    if (shutdown_.load() || (abort && abort->load())) return api_error(499);
    const auto dispatch = run_argv_with_timeout({"/system/bin/media", "dispatch", key}, 3);
    if (dispatch.exit_code != 0) return error("Android не принял команду Spotify TV.", 502);
    return ok();
}

HttpResponse SpotifyMusic::command(const Value& input, const std::atomic<bool>* abort) {
    if (shutdown_.load() || (abort && abort->load())) return api_error(499);
    const auto action = str(input, "action");
    const auto kind = str(input, "kind");
    const auto id = str(input, "id");
    const auto context_kind = str(input, "contextKind");
    const auto context_id = str(input, "contextId");
    const bool track = kind == "track" || kind == "episode";
    const bool context = kind == "album" || kind == "playlist";
    bool tv = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tv = player_ == "tv";
    }
    if (tv && action != "save" && action != "unsave") return tv_command(input, abort);
    Value result;
    if ((action == "save" || action == "unsave") && kind == "track" && spotify_id(id)) {
        const int saved = api("/me/library?uris=" + url_encode("spotify:track:" + id),
                              result, action == "save" ? "PUT" : "DELETE", "", abort);
        std::lock_guard<std::mutex> lock(mutex_);
        status_until_ = {};
        if (saved == 200 || saved == 204) {
            checked_track_ = id;
            saved_track_ = action == "save" ? id : "";
        }
        return saved == 200 || saved == 204 ? ok() : api_error(saved);
    }
    const char* method = "PUT";
    std::string path;
    Value payload = Value::make_obj();
    if (action == "play" && spotify_id(id) && (track || context)) {
        path = "/play?";
        if (context) {
            payload["context_uri"] = Value::make_str("spotify:" + kind + ":" + id);
        } else if ((context_kind == "playlist" || context_kind == "album") && spotify_id(context_id)) {
            payload["context_uri"] = Value::make_str("spotify:" + context_kind + ":" + context_id);
            payload["offset"] = Value::make_obj();
            payload["offset"]["uri"] = Value::make_str("spotify:" + kind + ":" + id);
        } else {
            payload["uris"] = Value::make_arr();
            payload["uris"].push(Value::make_str("spotify:" + kind + ":" + id));
            for (const auto& next : field(input, "nextTracks").arr_val) {
                if (payload["uris"].arr_val.size() >= 50) break;
                const auto next_id = next.as_str();
                if (spotify_id(next_id)) payload["uris"].push(Value::make_str("spotify:track:" + next_id));
            }
        }
    } else if (action == "resume") {
        path = "/play?";
    } else if (action == "pause") {
        path = "/pause?";
    } else if (action == "next" || action == "previous") {
        path = "/" + action + "?";
        method = "POST";
    } else if (action == "seek" && field(input, "positionMs").is_num()) {
        const auto position = std::clamp<int64_t>(field(input, "positionMs").as_i64(), 0, 86400000);
        path = "/seek?position_ms=" + std::to_string(position) + "&";
    } else if (action == "queue" && track && spotify_id(id)) {
        path = "/queue?uri=" + url_encode("spotify:" + kind + ":" + id) + "&";
        method = "POST";
    } else {
        return error("Неизвестная команда Spotify.", 400);
    }
    const auto target = device_id();
    if (target.empty()) return error("Не удалось определить Spotify Connect на станции.", 500);
    const int devices = api("/me/player/devices", result, "GET", "", abort);
    if (devices != 200) return api_error(devices);
    const auto& list = field(result, "devices").arr_val;
    const auto receiver = std::find_if(list.begin(), list.end(), [&](const Value& item) {
        return str(item, "id") == target && !field(item, "is_restricted").as_bool();
    });
    if (receiver == list.end()) return error(
        "Включите Spotify Connect на станции и выберите «OpenStation Max» в списке устройств Spotify на телефоне.", 409);
    const int response = api("/me/player" + path + "device_id=" + target, result, method,
                             action == "play" ? payload.dump() : "", abort);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        status_until_ = {};
    }
    return response == 200 || response == 202 || response == 204 ? ok() : api_error(response);
}

void SpotifyMusic::pause_if_playing() {
    bool tv = false;
    bool connect_playing = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tv = (player_ == "tv");
        connect_playing = field(playback_, "playing").as_bool();
    }
    if (tv) {
        const auto sessions = run_argv_with_timeout({"/system/bin/dumpsys", "media_session"}, 2, 65536);
        if (sessions.exit_code == 0 &&
            sessions.output.find(std::string("Media button session is ") + kSpotifyTv + "/") != std::string::npos) {
            run_argv_with_timeout({"/system/bin/media", "dispatch", "pause"}, 2);
        }
        return;
    }
    if (!connect_playing) return;
    const auto target = device_id();
    if (target.empty()) return;
    Value response;
    const int code = api("/me/player/pause?device_id=" + target, response, "PUT");
    if (code == 200 || code == 204) {
        std::lock_guard<std::mutex> lock(mutex_);
        playback_["playing"] = Value::make_bool(false);
        status_until_ = {};
    }
}

std::string SpotifyMusic::legacy_provider() {
    std::lock_guard<std::mutex> lock(mutex_);
    return provider_;
}

bool SpotifyMusic::selected() {
    std::lock_guard<std::mutex> lock(mutex_);
    return provider_ == "spotify";
}

HttpResponse SpotifyMusic::voice_command(const Value& args, const std::atomic<bool>* abort) {
    if (shutdown_.load() || (abort && abort->load())) return api_error(499);
    const auto action = str(args, "action");
    const auto query = str(args, "query");
    const auto kind = str(args, "kind");
    Value input = Value::make_obj();
    if (action == "play_query" || action == "play_liked" || action == "queue_query") {
        const auto uri = query.rfind("spotify:", 0) == 0;
        constexpr std::string_view link_prefix = "https://open.spotify.com/";
        const bool link = query.compare(0, link_prefix.size(), link_prefix) == 0;
        if (action != "play_liked" && (uri || link)) {
            const size_t start = uri ? 8 : link_prefix.size();
            const auto separator = query.find(uri ? ':' : '/', start);
            if (separator == std::string::npos) return error("Некорректная ссылка Spotify.", 400);
            const auto end = query.find_first_of("?#", separator + 1);
            input["kind"] = Value::make_str(query.substr(start, separator - start));
            input["id"] = Value::make_str(query.substr(separator + 1, end - separator - 1));
            input["action"] = Value::make_str(action == "queue_query" ? "queue" : "play");
            const auto response = command(input, abort);
            if (response.status != 200 || action == "queue_query") return response;
            Value result = Value::make_obj();
            result["ok"] = Value::make_bool(true);
            Value player_result;
            json::Parser::parse(std::string(response.body.begin(), response.body.end()), player_result);
            result["opened"] = Value::make_bool(field(player_result, "opened").as_bool());
            result["started"] = Value::make_bool(!field(player_result, "opened").as_bool());
            return reply(std::move(result));
        }
        Value selection = Value::make_obj();
        selection["section"] = Value::make_str(action == "play_liked" ? "saved" : "search");
        const auto search_kind = field(args, "podcast").as_bool() ? "episode" :
                                 (kind.empty() || action == "queue_query" ? "track" : kind);
        selection["kind"] = Value::make_str(search_kind);
        const SpotifyTrackRequest requested_track{query, str(args, "trackTitle"), str(args, "artist")};
        const bool match_track = action != "play_liked" && search_kind == "track";
        selection["query"] = Value::make_str(match_track ? requested_track.search_term() : query);
        const auto response = browse(selection, match_track ? &requested_track : nullptr, abort);
        if (response.status != 200) return response;
        Value results;
        if (!json::Parser::parse(std::string(response.body.begin(), response.body.end()), results))
            return error("Не удалось прочитать результаты Spotify.", 502);
        const auto& items = field(results, "items").arr_val;
        const auto match = std::find_if(items.begin(), items.end(), [](const Value& item) {
            return field(item, "playable").as_bool();
        });
        if (match == items.end()) return error("В Spotify нет совпадения. Уточните название или исполнителя.", 404);
        input = *match;
        input["action"] = Value::make_str(action == "queue_query" ? "queue" : "play");
        if (action != "queue_query" && str(*match, "kind") == "track") {
            input["nextTracks"] = Value::make_arr();
            for (auto next = std::next(match); next != items.end(); ++next) {
                if (field(*next, "playable").as_bool())
                    input["nextTracks"].push(field(*next, "id"));
            }
        }
        const auto playback = command(input, abort);
        if (playback.status != 200) return playback;
        Value result = Value::make_obj();
        result["ok"] = Value::make_bool(true);
        Value player_result;
        json::Parser::parse(std::string(playback.body.begin(), playback.body.end()), player_result);
        const bool opened = field(player_result, "opened").as_bool();
        result["opened"] = Value::make_bool(opened);
        result["started"] = Value::make_bool(action != "queue_query" && !opened);
        result["title"] = field(*match, "title");
        result["artist"] = field(*match, "detail");
        return reply(std::move(result));
    }

    std::string command_action = action;
    bool tv = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tv = player_ == "tv";
    }
    if (tv && action == "play_pause") {
        input["action"] = Value::make_str("toggle");
        return tv_command(input, abort);
    }
    if (action == "play" || action == "play_my_wave") command_action = "resume";
    if (action == "stop") command_action = "pause";
    if (action == "prev") command_action = "previous";
    if (tv && (action == "like" || action == "dislike"))
        return error("Для этой команды выберите трек в каталоге Spotify.", 409);
    if (action == "play_pause" || action == "like" || action == "dislike" || action == "seek") {
        Value state;
        const int code = api("/me/player", state, "GET", "", abort);
        if (code != 200 && code != 204) return api_error(code);
        const auto target = device_id();
        const bool station_active = !target.empty() && str(field(state, "device"), "id") == target;
        if (action == "play_pause") {
            command_action = station_active && field(state, "is_playing").as_bool() ? "pause" : "resume";
        } else if (action == "seek") {
            if (!station_active) return error("На станции нет активного воспроизведения Spotify.", 409);
            const int64_t progress_ms = field(state, "progress_ms").as_i64(0);
            const int64_t dur_ms = field(field(state, "item"), "duration_ms").as_i64(86400000);
            int64_t target_ms = progress_ms;
            if (args.get("position_sec")) {
                target_ms = std::clamp<int64_t>(args.get("position_sec")->as_i64(0) * 1000LL, 0LL, dur_ms);
            } else {
                const int64_t delta_s = args.get("seconds") ? std::clamp<int64_t>(args.get("seconds")->as_i64(0), -600LL, 600LL) : 0LL;
                if (delta_s == 0) return error("Укажите количество секунд для перемотки.", 400);
                target_ms = std::clamp<int64_t>(progress_ms + delta_s * 1000LL, 0LL, dur_ms);
            }
            input["positionMs"] = Value::make_int(target_ms);
            command_action = "seek";
        } else {
            const auto& track = field(state, "item");
            if (!station_active || str(track, "type") != "track")
                return error("На станции нет текущего трека Spotify.", 409);
            input["kind"] = Value::make_str("track");
            input["id"] = field(track, "id");
            command_action = action == "like" ? "save" : "unsave";
        }
    }
    input["action"] = Value::make_str(command_action);
    const auto response = command(input, abort);
    if (response.status != 200 || command_action != "resume") return response;
    Value result = Value::make_obj();
    result["ok"] = Value::make_bool(true);
    result["started"] = Value::make_bool(true);
    return reply(std::move(result));
}

void SpotifyMusic::set_provider(const std::string& provider) {
    if (provider != "yandex" && provider != "spotify" && provider != "radio") return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (provider == provider_) return;
    if (save(provider, client_, refresh_)) {
        provider_ = provider;
    }
}

} // namespace openstation

namespace openstation {
json::Value SpotifyMusic::music_status(const std::atomic<bool>* abort) {
    if (shutdown_.load() || (abort && abort->load())) return music::error("cancelled", "Команда отменена");
    bool linked = false;
    bool tv = false;
    uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        linked = !refresh_.empty();
        tv = player_ == "tv";
        epoch = auth_epoch_;
    }
    Value out = Value::make_obj();
    out["ok"] = Value::make_bool(true);
    out["state"] = Value::make_str("idle");
    out["available"] = Value::make_bool(tv || linked);
    out["playerId"] = Value::make_str(tv ? kSpotifyTv : device_id());
    if (tv) {
        // Inspect only Spotify's own Android session. An opened activity is not playback.
        const auto sessions = run_argv_with_timeout({"/system/bin/dumpsys", "media_session"}, 3, 65536);
        if (shutdown_.load() || (abort && abort->load())) return music::error("cancelled", "Команда отменена");
        if (sessions.exit_code != 0) return music::error("spotify_status_failed", "Не удалось проверить Spotify TV");
        const std::string package_field = std::string("package=") + kSpotifyTv;
        const auto package = sessions.output.find(package_field);
        if (package == std::string::npos) return out;
        const auto line_start = sessions.output.rfind('\n', package);
        const size_t start = line_start == std::string::npos ? 0 : line_start + 1;
        const size_t indent = package - start;
        size_t end = sessions.output.size();
        for (size_t pos = sessions.output.find('\n', package); pos != std::string::npos;) {
            ++pos;
            const auto next = sessions.output.find('\n', pos);
            const auto content = sessions.output.find_first_not_of(" \t\r\n", pos);
            if (content != std::string::npos && (next == std::string::npos || content < next) && content - pos < indent) {
                end = pos;
                break;
            }
            pos = next;
        }
        const auto block = sessions.output.substr(start, end - start);
        const auto state_pos = block.find("state=PlaybackState {");
        const auto code_pos = state_pos == std::string::npos ? state_pos : block.find("state=", state_pos + 6);
        if (code_pos == std::string::npos) return music::error("spotify_status_unknown", "Spotify TV не сообщил состояние воспроизведения");
        char* tail = nullptr;
        const long state = std::strtol(block.c_str() + code_pos + 6, &tail, 10);
        if (tail == block.c_str() + code_pos + 6) return music::error("spotify_status_unknown", "Некорректное состояние Spotify TV");
        if (state == 3) out["state"] = Value::make_str("playing");
        else if (state == 2) out["state"] = Value::make_str("paused");
        else if (state != 0 && state != 1) return music::error("spotify_status_unknown", "Spotify TV ещё меняет состояние воспроизведения");
        const auto description = block.find("description=");
        if (description != std::string::npos) {
            const auto value_start = description + 12;
            const auto value_end = block.find_first_of("\r\n", value_start);
            const auto value = block.substr(value_start, value_end - value_start);
            if (value != "null" && !value.empty()) {
                out["itemId"] = Value::make_str(value);
                out["title"] = Value::make_str(value);
            }
        }
        return out;
    }
    if (!linked) return out;
    Value playback;
    const int code = api("/me/player?additional_types=track%2Cepisode", playback, "GET", "", abort);
    if (shutdown_.load() || (abort && abort->load())) return music::error("cancelled", "Команда отменена");
    if (code != 200 && code != 204) return music::error("spotify_status_failed", "Не удалось получить состояние Spotify");
    Value item;
    const auto target = device_id();
    if (code == 200 && !target.empty() && str(field(playback, "device"), "id") == target) {
        item = music_item(field(playback, "item"));
        if (!item.is_null()) {
            item["playing"] = field(playback, "is_playing");
            item["positionMs"] = field(playback, "progress_ms");
            out["state"] = Value::make_str(field(item, "playing").as_bool() ? "playing" : "paused");
            out["itemId"] = field(item, "id");
            out["title"] = field(item, "title");
            out["positionMs"] = field(item, "positionMs");
        } else if (field(playback, "is_playing").as_bool()) {
            return music::error("spotify_status_unknown", "Spotify не сообщил текущую запись");
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auth_epoch_ != epoch || player_ == "tv") return music::error("spotify_state_changed", "Настройки Spotify изменились");
        playback_status_ = code;
        playback_ = std::move(item);
        status_until_ = {};
    }
    return out;
}

json::Value SpotifyMusic::music_command(const std::string& action, const Value& args, const std::atomic<bool>* abort) {
    if (shutdown_.load() || (abort && abort->load())) return music::error("cancelled", "Команда отменена");
    Value input = args;
    input["action"] = Value::make_str(action);
    HttpResponse response;
    int64_t seek_target = -1;
    if (action == "seek") {
        if (!field(args, "seconds").is_num()) return music::error("invalid_seconds", "Нужно указать время перемотки");
        // Clamp before multiplication, including malicious/out-of-range numeric input.
        seek_target = std::clamp<int64_t>(field(args, "seconds").as_i64(), -86400, 86400) * 1000;
        if (str(args, "mode") == "relative") {
            const auto current = music_status(abort);
            if (!music::success(current) || !field(current, "positionMs").is_num())
                return music::error("position_unknown", "Не удалось определить текущую позицию Spotify");
            seek_target += field(current, "positionMs").as_i64();
        }
        seek_target = std::clamp<int64_t>(seek_target, 0, 86400000);
        input["positionMs"] = Value::make_int(seek_target);
        response = command(input, abort);
    } else {
        response = voice_command(input, abort);
    }
    Value result;
    if (!json::Parser::parse(std::string(response.body.begin(), response.body.end()), result))
        return music::error("spotify_response_invalid", "Не удалось прочитать ответ Spotify");
    if (shutdown_.load() || (abort && abort->load())) return music::error("cancelled", "Команда отменена");
    if (response.status != 200) return music::error("spotify_error", str(result, "error"));
    result["ok"] = Value::make_bool(true);
    // Library/queue endpoints acknowledge the mutation. Playback commands are
    // verified by Router using this service's fresh state, not HTTP acceptance.
    result["confirmed"] = Value::make_bool(action == "like" || action == "dislike" || action == "queue_query");
    if (action == "seek") {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        do {
            if (shutdown_.load() || (abort && abort->load())) return music::error("cancelled", "Команда отменена");
            const auto after = music_status(abort);
            if (music::success(after) && field(after, "positionMs").is_num() &&
                std::abs(field(after, "positionMs").as_i64() - seek_target) < 2500) {
                result["confirmed"] = Value::make_bool(true);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        } while (Clock::now() < deadline);
    }
    return result;
}
} // namespace openstation
