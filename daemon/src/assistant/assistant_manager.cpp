#include "assistant/listening_deadline.hpp"
#include "net/http_client.hpp"
#include "assistant/assistant_manager.hpp"
#include "assistant/short_music_command.hpp"
#include "assistant/volume_command.hpp"
#include "assistant/command_transcript_gate.hpp"
#include "assistant/assistant_catalog.hpp"
#include "assistant/music_speech_gate.hpp"
#include "assistant/voice_stop_policy.hpp"
#include "assistant/wake_interrupt_policy.hpp"
#include "assistant/assistant_personalization.hpp"
#include "assistant/assistant_intents.hpp"
#include "assistant/wake_recovery_policy.hpp"
#include "assistant/wake_audio_buffer.hpp"
#include "assistant/assistant_voices.hpp"
#include "assistant/gemini_live_parser.hpp"
#include "assistant/openai_realtime.hpp"
#include "assistant/live_turn_policy.hpp"
#include "hw/voice_gain_policy.hpp"
#include "assistant/quiet_speech.hpp"
#include "assistant/tls_ws_client.hpp"
#include "assistant/proxy_selector.hpp"
#include "utils/base64.hpp"
#include "utils/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <future>
#include <deque>
#include <unistd.h>

namespace openstation {

namespace {

constexpr const char* kGeminiHost = "generativelanguage.googleapis.com";
constexpr int kGeminiPort = 443;
constexpr const char* kGeminiWsPathPrefix =
    "/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=";
constexpr const char* kCaBundlePath = "/data/local/openstation/cacert.pem";

// Send ~100 ms frames upstream (1600 samples = 3200 PCM bytes)
constexpr size_t kTxChunkSamples = 1600;
// A connection can take several seconds when the first route fails. Preserve
// the beginning of a spoken request while the verified alternate is selected.
constexpr size_t kMaxConnectingPcmSamples = 16000 * 20;
constexpr size_t kMaxLivePcmSamples = 16000 * 5;

// Settings of the active cloud voice provider (mode "openai" selects OpenAI Realtime).
bool uses_openai(const AssistantConfig& c) { return c.mode == "openai"; }

const std::string& active_api_key(const AssistantConfig& c) {
    return uses_openai(c) ? c.openai_api_key : c.gemini_api_key;
}

std::string active_model(const AssistantConfig& c) {
    return uses_openai(c) ? c.openai_model : (c.gemini_model.empty() ? std::string("gemini-3.8-live") : c.gemini_model);
}

const char* active_provider_label(const AssistantConfig& c) {
    return uses_openai(c) ? "OpenAI" : "Gemini";
}

// Recognition hints shared by both backends (Gemini customVocabulary / OpenAI keywords).
std::vector<std::string> transcription_keywords(const AssistantConfig& c) {
    static const char* const kVocab[] = {
        "Алиса", "Джарвис", "Пятница", "Макс", "Яндекс Музыка", "Моя волна", "включи", "погромче", "потише",
        "стоп", "пауза", "дальше", "назад", "следующий", "предыдущий", "трек",
        "погода", "новости", "громкость", "таймер", "будильник", "OpenStation",
        "привет", "как дела", "сколько время", "который час", "расскажи",
        "SmartTube", "YouTube", "Кинопоиск", "плейлист", "песня", "музыка"
    };
    std::vector<std::string> out;
    const std::string custom_nm = trim_str(c.name);
    if (!custom_nm.empty()) out.push_back(custom_nm);
    for (const auto* w : kVocab) {
        if (custom_nm != w) out.emplace_back(w);
    }
    return out;
}

// Optional taps for the stock Yandex spotter helpers (glibc chroot).
// Each engine reads 16 kHz mono PCM from its own FIFO. When a helper is not
// running, open/write fail harmlessly and AssistantManager falls back to Sherpa KWS.
struct StockSpotterTap {
    const char* fifo;
    int fd = -2;
    int64_t next_try_ms = 0;
};
StockSpotterTap g_stock_spotter_taps[] = {
    {"/data/local/spotter-root/run/spotter.fifo"},        // «Алиса»
    {"/data/local/spotter-root/run/spotter-yandex.fifo"}, // «Яндекс»
};
constexpr size_t kStockSpotterTapCount =
    sizeof(g_stock_spotter_taps) / sizeof(g_stock_spotter_taps[0]);

bool stock_spotter_model_available(const char* dir) {
    char path[256];
    snprintf(path, sizeof(path), "%s/acoustic_model.nnet", dir);
    return ::access(path, R_OK) == 0;
}

bool is_alisa_name(const std::string& name) {
    return name == "\xD0\x90\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0" || // Алиса
           name == "\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0" || // алиса
           name == "Alisa" || name == "ALISA" || name == "alisa";
}

bool stock_alisa_available() {
    return ::access("/data/local/spotter-root/probe", X_OK) == 0 &&
           ::access("/data/local/spotter-root/run_spotter.sh", X_OK) == 0 &&
           stock_spotter_model_available("/data/local/spotter-root/models/alisa-2023");
}

bool stock_yandex_available() {
    return ::access("/data/local/spotter-root/probe", X_OK) == 0 &&
           ::access("/data/local/spotter-root/run_spotter_yandex.sh", X_OK) == 0 &&
           stock_spotter_model_available("/data/local/spotter-root/models/yandex-2022");
}

size_t stock_phrase_index(const AssistantConfig& c) {
    if (c.wake_phrase == "yandex" && stock_yandex_available()) return 1;
    return 0;
}

bool stock_phrase_available(const AssistantConfig& c) {
    return stock_phrase_index(c) == 1 ? stock_yandex_available()
                                      : stock_alisa_available();
}

bool use_stock_wake_config(const AssistantConfig& c) {
    return c.enabled && is_voice_mode(c.mode) && c.wake_word_enabled &&
           is_alisa_name(c.name) && stock_phrase_available(c);
}

void close_all_stock_taps_locked() {
    for (auto& tap : g_stock_spotter_taps) {
        if (tap.fd >= 0) {
            ::close(tap.fd);
            tap.fd = -2;
        }
        tap.next_try_ms = 0;
    }
}

int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string now_hhmmss() {
    std::time_t t = std::time(nullptr);
    struct tm tm_now {};
    localtime_r(&t, &tm_now);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    return buf;
}

std::string url_encode_query(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// True while the session worker runs a tool call. Profile changes made from there must
// reconnect the current session, not stop it or start a new one from the session thread
// (that would detach the running worker and leave two Live sessions alive).
thread_local bool t_in_session_tool_call = false;

struct SessionToolCallScope {
    SessionToolCallScope() { t_in_session_tool_call = true; }
    ~SessionToolCallScope() { t_in_session_tool_call = false; }
};

static std::string utf8_to_lower_ru(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c + 32));
        } else if (c == 0xD0 && i + 1 < s.size()) {
            unsigned char c2 = static_cast<unsigned char>(s[i + 1]);
            if (c2 >= 0x90 && c2 <= 0xAF) {
                if (c2 <= 0x9F) {
                    out.push_back(static_cast<char>(0xD0));
                    out.push_back(static_cast<char>(c2 + 0x20));
                } else {
                    out.push_back(static_cast<char>(0xD1));
                    out.push_back(static_cast<char>(c2 - 0x20));
                }
                i++;
                continue;
            } else if (c2 == 0x81) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(0x91));
                i++;
                continue;
            }
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

// Same utterance ignoring case, punctuation and whitespace (a streamed transcript and its
// final version differ at most that much).
static bool same_words(const std::string& a, const std::string& b) {
    auto norm = [](const std::string& s) {
        std::string out;
        for (unsigned char c : utf8_to_lower_ru(s)) {
            if (std::isalnum(c) || c >= 0x80) out.push_back(static_cast<char>(c));
        }
        return out;
    };
    return norm(a) == norm(b);
}

} // namespace

AssistantManager::~AssistantManager() {
    stop();
}

const char* AssistantManager::state_str(AssistantState st) {
    switch (st) {
        case AssistantState::Idle: return "idle";
        case AssistantState::Connecting: return "connecting";
        case AssistantState::Listening: return "listening";
        case AssistantState::Thinking: return "thinking";
        case AssistantState::Speaking: return "speaking";
        case AssistantState::Error: return "error";
    }
    return "idle";
}

WakeWordSettings AssistantManager::to_ww_settings(const AssistantConfig& c,
                                                  int mic_sensitivity,
                                                  bool stock_active) {
    WakeWordSettings ww;
    const bool voice_enabled = c.enabled && is_voice_mode(c.mode);
    const bool command_barge = voice_enabled && c.voice_commands_enabled();
    ww.kws_enabled = voice_enabled && ((c.wake_word_enabled && !stock_active) || command_barge);
    ww.quick_commands = voice_enabled && c.quick_commands;
    ww.enabled = ww.kws_enabled || ww.quick_commands;
    ww.keywords = c.wake_word_enabled ? c.kws_keywords : "";
    if (command_barge) ww.stop_keywords = with_voice_stop_keywords("", mic_sensitivity);
    ww.threshold = c.kws_threshold;
    ww.score = c.kws_score;
    ww.num_threads = c.kws_threads;
    ww.mic_sensitivity = std::clamp(mic_sensitivity, 10, 100);
    return ww;
}

bool AssistantManager::is_stock_wake_active(const AssistantConfig& c) const {
    return use_stock_wake_config(c) && !stock_fallback_to_kws_.load(std::memory_order_relaxed);
}

bool AssistantManager::start(const AssistantConfig& cfg, AssistantCallbacks cb) {
    stop();
    int sens = 85;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        cfg_ = cfg;
        sens = mic_sensitivity_;
    }
    {
        std::lock_guard<std::mutex> slk(stock_mu_);
        close_all_stock_taps_locked();
        stock_health_.reset();
        stock_ready_.store(false);
        stock_fallback_to_kws_.store(false);
    }
    cb_ = std::move(cb);
    running_.store(true);
    set_state(AssistantState::Idle);

    wake_word_.start(to_ww_settings(cfg, sens, is_stock_wake_active(cfg)), [this](const std::string& kw) {
        if (!running_.load() || mic_muted_.load()) return;

        AssistantConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            c = cfg_;
        }
        if (!c.enabled || !is_voice_mode(c.mode)) return;

        const auto st = state_.load();
        const bool idle = st == AssistantState::Idle || st == AssistantState::Error;
        const bool playback = cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active();
        // Audio admission already checked VQE at capture time. A delayed Sherpa
        // result must not be discarded because capture has since fallen back to ALSA.
        const bool reply_tail = allow_voice_reply_tail(idle, playback, c.voice_commands_enabled(), session_abort_.load());
        if (steady_now_ms() < wake_suppress_until_ms_.load() && !reply_tail) return;
        const bool reply_pending = st == AssistantState::Speaking || st == AssistantState::Thinking ||
            st == AssistantState::Connecting || playback;
        const auto action = wake_keyword_action(is_voice_stop_keyword(kw), c.wake_word_enabled,
                                                c.voice_commands_enabled(), idle, reply_pending);
        switch (action) {
            case WakeKeywordAction::Stop:
                handle_voice_stop(ascii_and_ru_lower(kw) == "стоп");
                break;
            case WakeKeywordAction::Interrupt:
                if (start_session_internal(TriggerSource::WakeWord, "", kw, session_seq_.load()))
                    LOGI("Assistant", "Wake-name interruption accepted: %s", kw.c_str());
                break;
            case WakeKeywordAction::Start:
                start_session_internal(TriggerSource::WakeWord, "", kw);
                break;
            case WakeKeywordAction::Ignore:
                break;
        }
    }, [this](const std::vector<int16_t>& pcm, uint64_t end_sample) {
        const bool voice_playback = cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active() &&
                                    !(cb_.is_alarm_ringing && cb_.is_alarm_ringing());
        if (!cb_.quick_command || !local_asr_ready_ || !running_ || mic_muted_ || is_active() ||
            steady_now_ms() < wake_suppress_until_ms_ || voice_playback) {
            LOGI("Assistant", "Quick segment skipped: ready=%d muted=%d active=%d voice=%d suppressed=%d",
                 int(local_asr_ready_.load()), int(mic_muted_.load()), int(is_active()),
                 int(voice_playback), int(steady_now_ms() < wake_suppress_until_ms_));
            return;
        }
        {
            std::lock_guard<std::mutex> lock(quick_pcm_mu_);
            quick_pending_pcm_ = pcm;
            quick_pending_end_sample_ = end_sample;
            quick_pending_epoch_ = quick_epoch_.load();
            quick_pending_at_ms_ = steady_now_ms();
        }
        quick_pcm_cv_.notify_one();
    });

    if (cfg.enabled && is_voice_mode(cfg.mode) && (cfg.quick_commands ||
        (!uses_openai(cfg) && (cfg.routing != "live" || cfg.gemini_api_key.empty())))) start_quick_command_worker();
    announce_stop_.store(false);
    start_announcement_worker();
    LOGI("Assistant", "Manager started (mode=%s, model=%s, wake=%s, hasKey=%s)",
         cfg.mode.c_str(),
         active_model(cfg).c_str(),
         cfg.wake_word_enabled ? "on" : "off",
         active_api_key(cfg).empty() ? "no" : "yes");
    return true;
}

void AssistantManager::stop() {
    announce_stop_.store(true);
    announce_cv_.notify_all();
    {
        std::lock_guard<std::mutex> lock(quick_pcm_mu_);
        running_.store(false);
    }
    quick_pcm_cv_.notify_one();
    stop_session("daemon_stop");
    {
        std::lock_guard<std::mutex> lk(session_ctrl_mu_);
        if (session_thread_.joinable()) {
            session_thread_.join();
        }
    }
    wake_word_.stop();
    {
        std::lock_guard<std::mutex> slk(stock_mu_);
        close_all_stock_taps_locked();
        stock_health_.reset();
        stock_ready_.store(false);
        stock_fallback_to_kws_.store(false);
    }
    std::lock_guard<std::mutex> lock(quick_worker_mu_);
    if (quick_worker_.joinable()) quick_worker_.join();
    quick_pending_pcm_.clear();
    quick_stop_pending_ = false;

    if (announce_thread_.joinable()) announce_thread_.join();
    {
        std::lock_guard<std::mutex> lk(announce_mu_);
        announce_queue_.clear();
    }
}

void AssistantManager::start_quick_command_worker() {
    std::lock_guard<std::mutex> lock(quick_worker_mu_);
    if (!running_ || quick_worker_.joinable()) return;
    quick_worker_ = std::thread([this] {
        // Avoid loading the recognition and wake word models at the same time.
        for (int i = 0; running_ && !wake_word_.is_ready() && i < 30; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!running_) return;
        std::string error;
        for (int attempt = 0; attempt < 3 && running_; ++attempt) {
            local_asr_ready_ = local_asr_.initialize(error);
            if (local_asr_ready_) break;
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
        if (!local_asr_ready_) {
            LOGW("Assistant", "Quick command recognizer unavailable: %s", error.c_str());
            return;
        }

        std::vector<int16_t> pcm;
        while (running_) {
            bool stop_music = false;
            uint64_t epoch = 0, end_sample = 0;
            int64_t captured_at_ms = 0;
            {
                std::unique_lock<std::mutex> lock(quick_pcm_mu_);
                quick_pcm_cv_.wait(lock, [this] { return !running_ || quick_stop_pending_ || !quick_pending_pcm_.empty(); });
                if (!running_) break;
                stop_music = quick_stop_pending_;
                quick_stop_pending_ = false;
                epoch = quick_pending_epoch_;
                end_sample = quick_pending_end_sample_;
                captured_at_ms = quick_pending_at_ms_;
                quick_pending_pcm_.swap(pcm);
                quick_pending_pcm_.clear();
            }
            if (stop_music) {
                AssistantConfig c;
                { std::lock_guard<std::mutex> lock(cfg_mu_); c = cfg_; }
                if (!mic_muted_ && c.enabled && c.quick_commands && is_voice_mode(c.mode) && cb_.quick_command) {
                    // This stop's target was chosen when the word was recognized.
                    // Do not reinterpret it after the listening session closes.
                    LOGI("Assistant", "Voice stop target: music");
                    cb_.quick_command({QuickCommand::Stop, 0, {}});
                }
                continue;
            }
            if (mic_muted_ || is_active() || steady_now_ms() < wake_suppress_until_ms_ ||
                (cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active() &&
                 !(cb_.is_alarm_ringing && cb_.is_alarm_ringing()))) continue;
            if (epoch != quick_epoch_.load()) continue;
            AssistantConfig recognition_cfg;
            { std::lock_guard<std::mutex> lock(cfg_mu_); recognition_cfg = cfg_; }
            if (!recognition_cfg.enabled || !recognition_cfg.quick_commands ||
                !is_voice_mode(recognition_cfg.mode)) continue;
            std::string text, error;
            const auto asr_started = steady_now_ms();
            LOGI("Assistant", "Quick ASR begin: audio_ms=%zu", pcm.size()/16);
            if (!local_asr_.recognize(pcm, text, error)) {
                LOGW("Assistant", "Quick ASR failed: %s", error.c_str());
                continue;
            }
            const auto command = quick_command_from_transcript(utf8_to_lower_ru(text));
            LOGI("Assistant", "Quick ASR end: elapsed_ms=%lld command=%d text=%.160s",
                 static_cast<long long>(steady_now_ms()-asr_started), static_cast<int>(command.command), text.c_str());
            if (!running_ || mic_muted_ || epoch != quick_epoch_.load() ||
                steady_now_ms() < wake_suppress_until_ms_ ||
                (cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active() &&
                 !(cb_.is_alarm_ringing && cb_.is_alarm_ringing()))) continue;
            if (command.command == QuickCommand::None) {
                // Reuse ASR that already ran for quick commands. Only an exact
                // configured phrase at the START can recover a missed KWS hit.
                // Send the original audio, not this potentially imperfect text.
                if (!recognition_cfg.wake_word_enabled || is_active() ||
                    steady_now_ms() - captured_at_ms > 5000) continue;
                const auto keyword = recovery_wake_prefix(text, recognition_cfg.kws_keywords);
                if (keyword.empty()) continue;
                const auto verify_started = steady_now_ms();
                const bool confirmed = wake_word_.confirm_recovery(pcm, keyword);
                LOGI("Assistant", "Recovery acoustic check: keyword=%s accepted=%d elapsed_ms=%lld",
                     keyword.c_str(), confirmed ? 1 : 0,
                     static_cast<long long>(steady_now_ms() - verify_started));
                if (!confirmed || !running_ || mic_muted_ || is_active() ||
                    epoch != quick_epoch_.load() || steady_now_ms() - captured_at_ms > 5000 ||
                    steady_now_ms() < wake_suppress_until_ms_ ||
                    (cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active() &&
                 !(cb_.is_alarm_ringing && cb_.is_alarm_ringing()))) continue;
                RecoveredWake recovered{pcm, end_sample, epoch};
                if (start_session_internal(TriggerSource::WakeWord, "", keyword, 0, &recovered)) {
                    recovered_wakes_.fetch_add(1);
                    LOGI("Assistant", "Recovered wake from local ASR: keyword=%s", keyword.c_str());
                }
                continue;
            }
            LOGI("Assistant", "Local quick command matched: %d", static_cast<int>(command.command));
            {
                std::lock_guard<std::mutex> lock(cfg_mu_);
                if (!cfg_.enabled || !cfg_.quick_commands || !is_voice_mode(cfg_.mode)) continue;
                if (!uses_openai(cfg_) && (cfg_.routing == "offline" || cfg_.routing == "pc") &&
                    local_voice::uses_internet(command.command)) continue;
            }
            if (!running_ || mic_muted_ || epoch != quick_epoch_.load()) continue;
            if (command.command == QuickCommand::Stop) {
                handle_voice_stop(true, epoch);
                continue;
            }
            if (is_active()) continue;
            const auto short_command=short_music_command(text,recognition_cfg.kws_keywords);
            if(short_command!=ShortMusicCommand::None && cb_.short_music_command){
                const auto result=cb_.short_music_command(short_music_action(short_command),false,nullptr);
                if(!is_active() && epoch==quick_epoch_.load() && running_ &&
                   !(result.get("ok")&&result.get("ok")->as_bool())) {
                    const auto reply=result.get("shortReply")?result.get("shortReply")->as_str():"Не удалось выполнить команду.";
                    announce_update("Произнеси дословно и без добавлений: «"+reply+"»");
                }
                continue;
            }
            cb_.quick_command(command);
        }
    });
}

void AssistantManager::invalidate_full_barge() {
    full_capture_epoch_.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(barge_mu_);
        barge_onset_.reset();
        barge_in_.reset();
    }
    {
        std::lock_guard<std::mutex> lk(tx_mu_);
        tx_pcm_epoch_.fetch_add(1);
        if (pending_full_.active || full_protected_epoch_.load() != 0) tx_pcm_.clear();
        pending_full_ = {};
        full_protected_epoch_.store(0);
    }
}

void AssistantManager::update_config(const AssistantConfig& cfg) {
    bool stop_cur = false;
    bool reload_wake = false;
    int sens = 85;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        if (cfg.gemini_proxy_host != cfg_.gemini_proxy_host || cfg.openai_proxy_host != cfg_.openai_proxy_host) {
            use_proxy_host_.store(false);
        }
        if (cfg.google_search != cfg_.google_search || cfg.gemini_api_key != cfg_.gemini_api_key || !cfg.google_search) {
            search_quota_unsupported_.store(false);
        }
        // A session is bound to one provider's wire protocol; switching the backend
        // mid-session must end it instead of letting it reconnect with the other one.
        if (!cfg.enabled || !is_voice_mode(cfg.mode) || cfg.mode != cfg_.mode ||
            active_api_key(cfg) != active_api_key(cfg_) ||
            (!uses_openai(cfg) && (cfg.routing != cfg_.routing ||
            cfg.cloud_provider != cfg_.cloud_provider || cfg.cloud_workspace != cfg_.cloud_workspace ||
            cfg.cloud_model != cfg_.cloud_model || cfg.cloud_api_key != cfg_.cloud_api_key ||
            cfg.listener != cfg_.listener || cfg.pc_address != cfg_.pc_address || cfg.pc_model != cfg_.pc_model))) {
            stop_cur = true;
        }
        const bool prev_stock = use_stock_wake_config(cfg_);
        const bool next_stock = use_stock_wake_config(cfg);
        reload_wake = (cfg.name != cfg_.name) || (cfg.wake_phrase != cfg_.wake_phrase) || (prev_stock != next_stock);
        if (reload_wake || cfg.kws_keywords != cfg_.kws_keywords ||
            cfg.wake_word_enabled != cfg_.wake_word_enabled ||
            cfg.quick_commands != cfg_.quick_commands || cfg.enabled != cfg_.enabled ||
            cfg.mode != cfg_.mode) quick_epoch_.fetch_add(1);
        if (cfg.mode != cfg_.mode || cfg.enabled != cfg_.enabled ||
            cfg.voice_barge_in_mode != cfg_.voice_barge_in_mode || cfg.echo_guard != cfg_.echo_guard)
            invalidate_full_barge();
        cfg_ = cfg;
        sens = mic_sensitivity_;
    }
    if (reload_wake) {
        std::lock_guard<std::mutex> slk(stock_mu_);
        close_all_stock_taps_locked();
        stock_health_.reset();
        stock_ready_.store(false);
        stock_fallback_to_kws_.store(false);
    }
    const WakeWordSettings ww = to_ww_settings(cfg, sens, is_stock_wake_active(cfg));
    if (reload_wake) {
        wake_word_.restart(ww);
    } else {
        wake_word_.update_settings(ww);
    }
    if (cfg.enabled && is_voice_mode(cfg.mode) && (cfg.quick_commands ||
        (!uses_openai(cfg) && (cfg.routing != "live" || cfg.gemini_api_key.empty())))) start_quick_command_worker();
    if (stop_cur) {
        stop_session("mode_changed");
    }
}

void AssistantManager::set_mic_sensitivity(int sensitivity) {
    int clamped = std::clamp(sensitivity, 10, 100);
    AssistantConfig cfg_copy;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        mic_sensitivity_ = clamped;
        cfg_copy = cfg_;
    }
    wake_word_.update_settings(to_ww_settings(cfg_copy, clamped, is_stock_wake_active(cfg_copy)));
}

void AssistantManager::set_mic_muted(bool muted) {
    mic_muted_.store(muted);
    invalidate_full_barge();
    if (muted) {
        if (remote_turn_.load() && cb_.stop_remote_capture) cb_.stop_remote_capture();
        {
            std::lock_guard<std::mutex> blk(barge_mu_);
            barge_in_.reset();
        }
        {
            std::lock_guard<std::mutex> lk(pre_mu_);
            pre_head_ = 0;
            pre_count_ = 0;
        }
        stop_session("mic_muted");
        wake_word_.set_paused(true);
    } else {
        wake_word_.set_paused(is_active());
    }
}

void AssistantManager::feed_audio_16k(const int16_t* samples, size_t count, float rms, float noise_rms,
                                      bool vqe_input, float raw_rms, float raw_noise) {
    if (remote_turn_.load()) return;
    if (!samples || count == 0 || !running_.load() || mic_muted_.load()) {
        return;
    }

    AssistantConfig c;
    int sens = 85;
    uint64_t capture_epoch;
    const uint64_t capture_sid = session_seq_.load();
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        c = cfg_;
        sens = mic_sensitivity_;
        capture_epoch = full_capture_epoch_.load();
    }
    if (!c.enabled || !is_voice_mode(c.mode)) {
        return;
    }

    const AssistantState st = state_.load();
    const bool physical_playback = cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active();
    // Hardware VQE can keep recording through the wake chime. The chime is
    // feedback, not an assistant reply whose echo should discard the command.
    const bool playback_active = physical_playback && !(vqe_input && wake_input_phase_.load() &&
        (st == AssistantState::Connecting || st == AssistantState::Listening));
    const bool reply_active = (st == AssistantState::Speaking || st == AssistantState::Thinking);
    const bool reply_guard_active = is_playback_or_reply_guard_active(playback_active, reply_active);
    const int64_t now_ms = steady_now_ms();
    last_mic_rms_.store(rms);
    last_noise_rms_.store(noise_rms, std::memory_order_relaxed);
    last_vqe_input_.store(vqe_input, std::memory_order_relaxed);
    // VQE's raw noise floor and amplified PCM are different units. Comparing them
    // kept ambient sound classified as speech and renewed listening indefinitely.
    const float activity_rms = vqe_input ? raw_rms : rms;
    const float activity_noise = vqe_input ? raw_noise : noise_rms;
    if (!reply_guard_active && activity_rms >= dialogue_activity_threshold(activity_noise)) {
        last_speech_ms_.store(now_ms);
    }
    // OpenAI closes turns client-side: after the barge-in gate has fired (>= kTriggerFrames
    // of proven speech) the activity stamp must keep running through the playback tail,
    // otherwise a short command right after "stop"/"next" never commits.
    bool voice_gate_playback = reply_guard_active;
    if (uses_openai(c) && reply_guard_active) {
        bool latched = false;
        {
            std::lock_guard<std::mutex> blk(barge_mu_);
            latched = barge_in_.latched;
        }
        voice_gate_playback = !latched;
    }
    if (should_update_live_voice_ms(activity_rms, activity_noise, voice_gate_playback)) {
        last_voice_ms_.store(now_ms);
    }
    if (uses_openai(c) && state_.load() != AssistantState::Idle && state_.load() != AssistantState::Error) {
        if (!voice_gate_playback && activity_rms >= dialogue_activity_threshold(activity_noise)) {
            if (++speech_run_frames_ >= 10) uncommitted_speech_.store(true);
        } else {
            speech_run_frames_.store(0);
        }
    }
    if (c.speaker_recognition) {
        if (!playback_active && !reply_active && now_ms >= wake_suppress_until_ms_.load()) {
            std::lock_guard<std::mutex> slk(speaker_mu_);
            speaker_classifier_.observe(samples, count, noise_rms, now_ms);
        }
    } else {
        std::lock_guard<std::mutex> slk(speaker_mu_);
        if (speaker_classifier_.snapshot().category != SpeakerCategory::Unknown) {
            speaker_classifier_.reset();
        }
    }

    const bool stock_cfg = use_stock_wake_config(c);
    if (!stock_cfg) {
        std::lock_guard<std::mutex> slk(stock_mu_);
        if (stock_ready_.load() || stock_fallback_to_kws_.load()) {
            close_all_stock_taps_locked();
            stock_health_.reset();
            stock_ready_.store(false);
            stock_fallback_to_kws_.store(false);
        }
    }

    const bool idle = st == AssistantState::Idle || st == AssistantState::Error;
    const bool alarm_ringing = cb_.is_alarm_ringing && cb_.is_alarm_ringing();
    // Audio can outlive the provider's Speaking state. Keep reference checking
    // enabled for that tail and for Thinking when listening for a local stop.
    const bool vqe_reply = should_allow_wake_interrupt(reply_active || playback_active, vqe_input);
    const bool command_barge = c.voice_commands_enabled();
    const bool command_listening = command_barge && (!playback_active || vqe_input) &&
        (st == AssistantState::Listening || st == AssistantState::Thinking || st == AssistantState::Connecting);
    const bool wake_during_reply = vqe_reply && command_barge;
    if (idle || vqe_reply || command_listening) {
        const bool reply_tail = vqe_input && allow_voice_reply_tail(
            idle, playback_active, command_barge, session_abort_.load());
        if (idle && !reply_tail && !alarm_ringing && (now_ms < wake_suppress_until_ms_.load() || playback_active)) return;

        // Keep the words that immediately follow the wake phrase or voice barge-in.
        // Keep enough history to bridge ASR processing time. Ordinary KWS
        // still sends only its configured pre-roll, never this entire history.
        size_t max_pre = static_cast<size_t>(std::max(wake_capture_preroll_ms(c.pre_roll_ms),
                                                     c.quick_commands ? 8000 : 0)) * 16U;
        uint64_t capture_end_sample = 0;
        if (max_pre > 0) {
            std::lock_guard<std::mutex> lk(pre_mu_);
            if (pre_ring_.size() != max_pre) {
                pre_ring_.assign(max_pre, 0);
                pre_head_ = 0;
                pre_count_ = 0;
            }
            for (size_t i = 0; i < count; ++i) {
                pre_ring_[pre_head_] = samples[i];
                pre_head_ = (pre_head_ + 1) % max_pre;
                if (pre_count_ < max_pre) ++pre_count_;
            }
            pre_end_sample_ += count;
            capture_end_sample = pre_end_sample_;
        }

        if ((idle || wake_during_reply) && stock_cfg && (alarm_ringing || now_ms >= wake_suppress_until_ms_.load())) {
            const size_t active = stock_phrase_index(c);
            bool health_changed = false;
            bool fallback_now = false;
            {
                std::lock_guard<std::mutex> slk(stock_mu_);
                for (size_t i = 0; i < kStockSpotterTapCount; ++i) {
                    auto& tap = g_stock_spotter_taps[i];
                    if (i != active) {
                        if (tap.fd >= 0) {
                            ::close(tap.fd);
                            tap.fd = -2;
                        }
                        continue;
                    }
                    if (tap.fd < 0 && now_ms >= tap.next_try_ms) {
                        tap.next_try_ms = now_ms + 1000;
                        tap.fd = ::open(tap.fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
                    }
                    bool write_ok = false;
                    if (tap.fd >= 0) {
                        const ssize_t n = ::write(tap.fd, samples, count * sizeof(int16_t));
                        if (n >= 0 || errno == EAGAIN || errno == EWOULDBLOCK) {
                            write_ok = true;
                        } else if (errno == EPIPE || errno == ENXIO || errno == EBADF) {
                            ::close(tap.fd);
                            tap.fd = -2;
                            tap.next_try_ms = now_ms + 1000;
                        }
                    }
                    health_changed = write_ok ? stock_health_.record_write_ok()
                                              : stock_health_.record_unavailable(now_ms);
                }
                stock_ready_.store(stock_health_.healthy, std::memory_order_relaxed);
                fallback_now = stock_health_.fallback_to_kws;
                stock_fallback_to_kws_.store(fallback_now, std::memory_order_relaxed);
            }
            if (health_changed) {
                if (fallback_now) {
                    LOGW("Assistant", "Stock Yandex spotter FIFO unavailable; switching to OpenStation Sherpa KWS fallback");
                } else {
                    LOGI("Assistant", "Stock Yandex spotter FIFO recovered; resuming stock spotter");
                }
                wake_word_.update_settings(to_ww_settings(c, sens, !fallback_now));
            }
        }

        const bool stock_active = is_stock_wake_active(c);
        if (command_listening || (command_barge && wake_during_reply) ||
            ((idle || wake_during_reply) &&
             (!stock_active ? (c.wake_word_enabled || (idle && c.quick_commands)) : (idle && c.quick_commands)))) {
            wake_word_.set_paused(false);
            wake_word_.feed_audio_16k(samples, count, noise_rms, wake_during_reply, capture_end_sample);
        } else if (!idle && !wake_during_reply) {
            wake_word_.set_paused(true);
        }
        if (idle) return;
    } else {
        wake_word_.set_paused(true);
    }

    // Keep local KWS above this branch. Continuation stays behind the pending onset.
    bool staged_continuation = false, staged_overflow = false;
    {
        std::lock_guard<std::mutex> lk(tx_mu_);
        if (pending_full_.active) {
            staged_continuation = true;
            if (pending_full_.sid == capture_sid && pending_full_.epoch == capture_epoch &&
                capture_epoch == full_capture_epoch_.load() && !session_abort_.load()) {
                if (pending_full_.pcm.size() + count <= kMaxConnectingPcmSamples)
                    pending_full_.pcm.insert(pending_full_.pcm.end(), samples, samples + count);
                else staged_overflow = true;
            }
        }
    }
    if (staged_overflow) {
        stop_session("full_input_overflow");
        set_error("Слишком длинная речь во время перебивания; повторите запрос", false);
        return;
    }
    if (staged_continuation) return;

    // Only full mode sends speech over playback to the provider. Commands are
    // handled locally above; off also blocks wake-name interruption. This policy
    // is independent of echo_guard so disabling AEC protection cannot enable barge-in.

    // Echo Guard / hardware-AEC barge-in gate during TTS playback. A level the EchoTracker
    // explains as the station's own voice (residual after the hardware AEC, normalised by the
    // AGC) is silence to the gate: it must never cut the reply and commit the echo as a turn.
    bool echo_explained = false;
    float echo_pred = 0.0f;
    if (playback_active && raw_rms > 0.0f) {
        std::lock_guard<std::mutex> elk(echo_mu_);
        echo_explained = echo_tracker_.observe(raw_rms, raw_noise);
        echo_pred = echo_tracker_.predicted();
    }
    bool trigger_barge_now = false;
    std::vector<int16_t> onset;
    {
        std::lock_guard<std::mutex> blk(barge_mu_);
        const bool eligible = c.full_voice_barge_in() && reply_guard_active &&
            capture_sid == session_seq_.load() && capture_epoch == full_capture_epoch_.load() &&
            !session_abort_.load() && !mic_muted_.load() && !remote_turn_.load();
        if (eligible && barge_onset_.begin_frame(capture_sid, capture_epoch, now_ms, count))
            barge_in_.reset();
        const auto res = barge_in_.feed(rms, noise_rms, reply_guard_active, vqe_input, c.echo_guard,
                                       c.full_voice_barge_in(), echo_explained && vqe_input, raw_rms, raw_noise);
        if (eligible && res != BargeInGate::Result::Pass)
            barge_onset_.observe(samples, count, barge_in_.frame_candidate,
                                 barge_in_.frame_echo_rejected, barge_in_.speech_frames);
        else barge_onset_.clear_window();
        if (res == BargeInGate::Result::Drop) return;
        trigger_barge_now = res == BargeInGate::Result::TriggerBargeIn;
        if (trigger_barge_now) {
            onset = barge_onset_.take();
            if (!eligible || onset.empty()) { barge_in_.reset(); return; }
        }
    }

    if (trigger_barge_now) {
        {
            // Serialize with ModelAudio: no old chunk may be enqueued after this clear.
            std::lock_guard<std::mutex> playback_lock(playback_mu_);
            {
            std::lock_guard<std::mutex> lk(tx_mu_);
            if (capture_sid != session_seq_.load() || capture_epoch != full_capture_epoch_.load() ||
                session_abort_.load() || mic_muted_.load() || remote_turn_.load()) return;
            tx_pcm_epoch_.fetch_add(1);
            tx_pcm_.clear();
            full_protected_epoch_.store(0);
            pending_full_ = {capture_sid, capture_epoch, 0, true, false, now_ms, std::move(onset)};
            }
            if (cb_.clear_playback) cb_.clear_playback();
        }
        if (capture_epoch != full_capture_epoch_.load() || session_abort_.load()) return;
        // The session worker owns state/activity publication. A delayed capture
        // callback must not restore Listening after the worker has already stopped.
        {
            std::lock_guard<std::mutex> lk(tx_mu_);
            if (!pending_full_.active || pending_full_.epoch != capture_epoch ||
                capture_epoch != full_capture_epoch_.load() || session_abort_.load()) return;
            pending_full_.sequence = barge_in_seq_.fetch_add(1, std::memory_order_release) + 1;
            pending_full_.published = true;
            if (hybrid_reply_.load()) {
                tx_pcm_ = std::move(pending_full_.pcm);
                pending_full_ = {};
                reroute_speech_.store(true);
            }
            LOGI("Assistant", "Full interruption staged: %zu ms (rms=%.0f raw=%.0f noise=%.0f echo=%.0f)",
                 pending_full_.pcm.size() / 16, rms, raw_rms, noise_rms, echo_pred);
        }
        tx_cv_.notify_one();
        return; // the triggering frame is already in onset, exactly once
    }

    std::lock_guard<std::mutex> lk(tx_mu_);
    // Keep the connection backlog intact until it has drained; otherwise the
    // first live microphone callback discards the beginning of the request.
    size_t cap = (st == AssistantState::Connecting || tx_pcm_.size() > kMaxLivePcmSamples)
                     ? kMaxConnectingPcmSamples : kMaxLivePcmSamples;
    if (tx_pcm_.size() + count > cap) {
        size_t overflow = tx_pcm_.size() + count - cap;
        if (overflow >= tx_pcm_.size()) tx_pcm_.clear();
        else tx_pcm_.erase(tx_pcm_.begin(), tx_pcm_.begin() + static_cast<ptrdiff_t>(overflow));
    }
    tx_pcm_.insert(tx_pcm_.end(), samples, samples + count);
    if (tx_pcm_.size() >= kTxChunkSamples) {
        tx_cv_.notify_one();
    }
}

void AssistantManager::feed_playback_16k(const int16_t* samples, size_t count) {
    if (!samples || count == 0) return;
    {
        std::lock_guard<std::mutex> elk(echo_mu_);
        echo_tracker_.feed_reference(samples, count);
    }
    if (running_ && !mic_muted_ && !remote_turn_ && !session_abort_) {
        wake_word_.feed_playback_16k(samples, count);
    }
}

bool AssistantManager::is_active() const {
    AssistantState st = state_.load();
    return st != AssistantState::Idle && st != AssistantState::Error;
}

bool AssistantManager::trigger_session(const std::string& reason) {
    if (is_active()) return true;
    return start_session_internal(TriggerSource::Manual, "", reason);
}

bool AssistantManager::trigger_wake_session(const std::string& keyword) {
    if (!running_.load()) return false;
    AssistantConfig c;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        c = cfg_;
    }
    if (!is_stock_wake_active(c)) return false;
    const bool yandex_active = stock_phrase_index(c) == 1;
    const bool yandex_hit = (keyword == "yandex");
    const bool alisa_hit = (keyword == "stock" || keyword == "\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0" || keyword.empty());
    if ((yandex_hit && !yandex_active) || (alisa_hit && yandex_active)) return false;
    stock_wake_detections_.fetch_add(1, std::memory_order_relaxed);
    std::string phrase = keyword.empty() ? "stock" : keyword;
    if (phrase == "stock") phrase = "\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0";
    else if (phrase == "yandex") phrase = "\xD1\x8F\xD0\xBD\xD0\xB4\xD0\xB5\xD0\xBA\xD1\x81";
    const auto st = state_.load();
    const bool reply_active = (st == AssistantState::Speaking || st == AssistantState::Thinking);
    const uint64_t interrupt_sid =
        should_allow_wake_interrupt(reply_active, last_vqe_input_.load(std::memory_order_relaxed))
            ? session_seq_.load()
            : 0;
    return start_session_internal(TriggerSource::WakeWord, "", phrase, interrupt_sid);
}

bool AssistantManager::begin_remote_turn() {
    return start_session_internal(TriggerSource::Remote, "", "remote_push_to_talk");
}

void AssistantManager::feed_remote_audio_16k(const int16_t* samples, size_t count) {
    if (!samples || !count || !remote_recording_.load() || !running_.load() || mic_muted_.load()) return;
    bool sp_enabled = false;
    {
        std::lock_guard<std::mutex> clk(cfg_mu_);
        sp_enabled = cfg_.speaker_recognition;
    }
    if (sp_enabled) {
        std::lock_guard<std::mutex> slk(speaker_mu_);
        speaker_classifier_.observe(samples, count, 60.0f, steady_now_ms());
    }
    std::lock_guard<std::mutex> lk(tx_mu_);
    if (!remote_recording_.load()) return;
    const size_t cap = kMaxConnectingPcmSamples;
    if (count > cap) { samples += count - cap; count = cap; }
    if (tx_pcm_.size() + count > cap) {
        const size_t overflow = tx_pcm_.size() + count - cap;
        tx_pcm_.erase(tx_pcm_.begin(), tx_pcm_.begin() + static_cast<ptrdiff_t>(overflow));
    }
    tx_pcm_.insert(tx_pcm_.end(), samples, samples + count);
    remote_samples_.fetch_add(count, std::memory_order_relaxed);
    tx_cv_.notify_one();
}

void AssistantManager::end_remote_turn(bool failed) {
    if (!remote_turn_.load()) return;
    failed = failed || remote_samples_.load(std::memory_order_relaxed) == 0;
    {
        std::lock_guard<std::mutex> lk(tx_mu_);
        remote_recording_.store(false);
        remote_end_pending_.store(!failed);
    }
    if (failed) {
        LOGW("Assistant", "Remote microphone unavailable");
        set_error("Микрофон пульта недоступен или не передал звук", false);
        if (cb_.show_screen_text) cb_.show_screen_text("НЕТ МИКРОФОНА ПУЛЬТА", 255, 80, 80, 3000);
        stop_session("remote_microphone_failed");
    }
    tx_cv_.notify_all();
}

bool AssistantManager::cancel_empty_remote_turn() {
    if (!remote_turn_.load() || remote_samples_.load(std::memory_order_relaxed) > 0) return false;
    {
        std::lock_guard<std::mutex> lk(tx_mu_);
        remote_recording_.store(false);
        remote_end_pending_.store(false);
    }
    // The remote's "END" for this press may still arrive: with no turn open it is ignored instead
    // of being reported as a dead microphone.
    remote_turn_.store(false);
    LOGI("Assistant", "Push-to-talk released before the remote microphone sent audio (tap)");
    stop_session("remote_tap");
    tx_cv_.notify_all();
    return true;
}

bool AssistantManager::toggle_session() {
    if (is_active()) {
        stop_session("toggled_off");
        return false;
    }
    return trigger_session("button");
}

void AssistantManager::handle_voice_stop(bool bare_stop, uint64_t expected_epoch) {
    std::lock_guard<std::mutex> stop_lock(voice_stop_mu_);
    if (expected_epoch != UINT64_MAX && expected_epoch != quick_epoch_.load()) return;
    AssistantConfig c;
    { std::lock_guard<std::mutex> lock(cfg_mu_); c = cfg_; }
    if (!running_ || mic_muted_ || !c.enabled || !is_voice_mode(c.mode)) return;
    const auto st = state_.load();
    const bool reply_pending = st == AssistantState::Speaking || st == AssistantState::Thinking ||
                               st == AssistantState::Connecting;
    const bool playback = cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active();
    const bool idle = st == AssistantState::Idle || st == AssistantState::Error;
    const bool reply_tail = allow_voice_reply_tail(idle, playback, c.voice_commands_enabled(), session_abort_.load());
    if (steady_now_ms() < wake_suppress_until_ms_.load() && !reply_tail) return;
    if (idle && cb_.is_alarm_ringing && cb_.is_alarm_ringing() && cb_.quick_command) {
        cb_.quick_command({QuickCommand::AlarmStop, 0, {}});
        return;
    }
    const auto target = voice_stop_target(reply_pending, playback, is_active(),
        c.voice_commands_enabled(), c.quick_commands && local_asr_ready_.load(), bare_stop,
        steady_now_ms() < named_reply_stop_until_ms_.load(), initial_wake_command_.load());
    if (target == VoiceStopTarget::Ignore) return;
    // Cancel cloud processing as well as local audio, including a follow-up
    // window. One recognized stop has exactly one target.
    stop_session(target == VoiceStopTarget::Assistant ? "voice_stop_reply" : "voice_stop_music");
    wake_suppress_until_ms_.store(steady_now_ms() + 800);
    if (target == VoiceStopTarget::Assistant) {
        LOGI("Assistant", "Voice stop target: assistant (music unchanged)");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(quick_pcm_mu_);
        quick_stop_pending_ = true;
    }
    quick_pcm_cv_.notify_one();
}

void AssistantManager::stop_session(const std::string& reason) {
    initial_wake_command_.store(false);
    session_abort_.store(true);
    invalidate_full_barge();
    if (reason != "wake_word_interrupt") preserve_dialogue_on_exit_.store(false);
    interrupt_context();
    {
        std::lock_guard<std::mutex> lock(quick_pcm_mu_);
        quick_epoch_.fetch_add(1);
        quick_pending_pcm_.clear();
    }
    session_abort_.store(true);
    tx_cv_.notify_all();
    if (cb_.clear_playback) {
        cb_.clear_playback();
    }
    if (is_active()) {
        LOGI("Assistant", "Stop session requested (%s)", reason.c_str());
    }
}

bool AssistantManager::send_text_prompt(const std::string& text) {
    std::string clean = trim_str(text);
    if (clean.empty()) return false;

    AssistantConfig c;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        c = cfg_;
    }
    if (!c.enabled || !is_voice_mode(c.mode)) {
        set_error("Ассистент отключён в настройках", false);
        return false;
    }
    if (uses_openai(c) && active_api_key(c).empty()) {
        set_error(std::string(active_provider_label(c)) + " API ключ не задан", true);
        return false;
    }
    if (!uses_openai(c) && is_active() && (c.routing != "live" || c.gemini_api_key.empty())) {
        stop_session("new_text");
        return start_session_internal(TriggerSource::Text, clean, "text");
    }
    if (is_active()) {
        invalidate_full_barge();
        if (cb_.clear_playback) cb_.clear_playback();
        {
            std::lock_guard<std::mutex> lk(tx_mu_);
            tx_texts_.push_back(clean);
            tx_pcm_.clear();
        }
        tx_cv_.notify_one();
        append_history("user", clean, false); // memory records it when actually sent
        emit_event("message", "user", clean);
        return true;
    }

    return start_session_internal(TriggerSource::Text, clean, "text");
}

void AssistantManager::abort_active_session_locked() {
    session_abort_.store(true);
    invalidate_full_barge();
    tx_cv_.notify_all();
    if (session_thread_.joinable()) {
        if (session_thread_.get_id() == std::this_thread::get_id()) {
            session_thread_.detach();
        } else {
            session_thread_.join();
        }
    }
}

bool AssistantManager::announce_update(const std::string& text) {
    if (trim_str(text).empty()) return false;
    return start_session_internal(TriggerSource::Text, text, "update_announcement");
}

void AssistantManager::set_profile_override(const AssistantProfile& profile) {
    {
        std::lock_guard<std::mutex> lk(profile_mu_);
        profile_override_ = profile;
        profile_override_active_ = true;
    }
    LOGI("Assistant", "Profile override: id=%s name=%s voice=%s temp=%.2f followUp=%d",
         profile.id.c_str(), profile.name.c_str(), profile.voice_name.c_str(),
         profile.temperature, profile.follow_up_sec);
    // A voice/persona change only takes effect on a new Live setup. From a tool call the
    // running session reconnects with the new profile; otherwise the session is ended.
    if (t_in_session_tool_call) {
        profile_reload_requested_.store(true);
    } else if (is_active()) {
        stop_session("profile_change");
    }
}

void AssistantManager::clear_profile_override() {
    bool was_active = false;
    {
        std::lock_guard<std::mutex> lk(profile_mu_);
        was_active = profile_override_active_;
        profile_override_active_ = false;
        profile_override_ = AssistantProfile{};
    }
    if (was_active) {
        LOGI("Assistant", "Profile override cleared (config.json untouched)");
        if (t_in_session_tool_call) {
            profile_reload_requested_.store(true);
        } else if (is_active()) {
            stop_session("profile_clear");
        }
    }
}

bool AssistantManager::has_profile_override() const {
    std::lock_guard<std::mutex> lk(profile_mu_);
    return profile_override_active_;
}

json::Value AssistantManager::get_profile_override_json() const {
    using json::Value;
    Value out = Value::make_obj();
    AssistantConfig current;
    { std::lock_guard<std::mutex> lk(cfg_mu_); current = cfg_; }
    const auto effective = apply_session_profile(current, false, SessionStyle::Normal);
    std::lock_guard<std::mutex> lk(profile_mu_);
    out["effectiveVoiceName"] = Value::make_str(active_voice(effective));
    out["voiceAdapted"] = Value::make_bool(profile_override_active_ && !profile_override_.voice_name.empty() &&
                                            active_voice(effective) != profile_override_.voice_name);
    out["active"] = Value::make_bool(profile_override_active_);
    out["id"] = Value::make_str(profile_override_.id);
    out["name"] = Value::make_str(profile_override_.name);
    out["voiceName"] = Value::make_str(profile_override_.voice_name);
    out["temperature"] = Value::make_num(profile_override_.temperature);
    out["followUpSec"] = Value::make_int(profile_override_.follow_up_sec);
    return out;
}

bool AssistantManager::announce_text(const std::string& text, const std::string& mode) {
    const std::string clean = trim_str(text);
    if (clean.empty()) return false;
    if (mode != "alert" && mode != "announcement" && mode != "home") return false;
    if (!running_.load()) return false;

    {
        std::lock_guard<std::mutex> lk(announce_mu_);
        // Coalesce duplicates: same text queued or spoken within the last 10 s.
        if (clean == last_announce_text_ && steady_now_ms() - last_announce_ms_ < 10000) return true;
        for (const auto& item : announce_queue_) {
            if (item.first == clean) return true;
        }
        if (announce_queue_.size() >= 8) announce_queue_.pop_front();
        announce_queue_.emplace_back(clean, mode);
    }
    announce_cv_.notify_one();
    LOGI("Assistant", "Announcement queued (%s): %s", mode.c_str(), clean.c_str());
    return true;
}

bool AssistantManager::preview_voice(const std::string& voice, const std::string& text) {
    const std::string clean = trim_str(text);
    if (voice.empty() || clean.empty()) return false;
    if (!running_.load()) return false;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        if (!voice_known(uses_openai(cfg_) ? "openai" : "gemini", voice)) return false;
    }
    // A preview is its own one-shot session; never start it from inside a live tool call.
    if (t_in_session_tool_call) return false;
    {
        std::lock_guard<std::mutex> lk(profile_mu_);
        preview_voice_name_ = voice;
    }
    return start_session_internal(TriggerSource::Text,
                                  "Произнеси дословно, ровно один раз, без добавлений: " + clean,
                                  "voice_preview", 0, nullptr, SessionStyle::Preview);
}

bool AssistantManager::greet_persona(const std::string& greeting) {
    const std::string clean = trim_str(greeting);
    if (clean.empty()) return false;
    if (!running_.load()) return false;
    if (t_in_session_tool_call) {
        // Inside a live dialog: the reconnect after this tool call greets in the new voice.
        {
            std::lock_guard<std::mutex> lk(profile_mu_);
            pending_persona_greeting_ = clean;
        }
        profile_reload_requested_.store(true);
        return true;
    }
    return start_session_internal(TriggerSource::Text,
                                  "Поприветствуй пользователя и скажи: " + clean,
                                  "persona_greet", 0, nullptr, SessionStyle::Greet);
}

void AssistantManager::start_announcement_worker() {
    if (announce_thread_.joinable()) return;
    announce_thread_ = std::thread(&AssistantManager::announcement_worker_loop, this);
}

void AssistantManager::announcement_worker_loop() {
    // Failed starts (assistant disabled, a race with a new dialog) are retried
    // for ~10 s, then the item is dropped instead of being retried forever.
    constexpr int kMaxStartAttempts = 20;
    int failed_starts = 0;
    while (!announce_stop_.load()) {
        std::pair<std::string, std::string> item;
        {
            std::unique_lock<std::mutex> lk(announce_mu_);
            announce_cv_.wait_for(lk, std::chrono::milliseconds(250), [this] {
                return announce_stop_.load() || !announce_queue_.empty();
            });
            if (announce_stop_.load()) break;
            if (announce_queue_.empty()) continue;
            // Never interrupt a live dialog: wait for a natural pause. The predicate above is
            // already true while the queue is non-empty, so sleep here instead of spinning.
            if (is_active() || !running_.load()) {
                announce_cv_.wait_for(lk, std::chrono::milliseconds(300), [this] { return announce_stop_.load(); });
                continue;
            }
            item = announce_queue_.front();
            announce_queue_.pop_front();
            last_announce_text_ = item.first;
            last_announce_ms_ = steady_now_ms();
        }
        const SessionStyle style = item.second == "home" ? SessionStyle::Home :
                                   item.second == "alert" ? SessionStyle::Alert : SessionStyle::Announcement;
        const char* wake_kw = (style == SessionStyle::Alert) ? "alert_announce" : "system_announce";
        if (start_session_internal(TriggerSource::Text, item.first, wake_kw, 0, nullptr, style)) {
            failed_starts = 0;
            continue;
        }
        if (++failed_starts >= kMaxStartAttempts) {
            LOGW("Assistant", "Announcement dropped after %d failed starts: %s", failed_starts, item.first.c_str());
            failed_starts = 0;
            continue;
        }
        {
            // Keep it for a later attempt; never sleep while holding the queue lock.
            std::lock_guard<std::mutex> lk(announce_mu_);
            announce_queue_.push_front(item);
        }
        std::unique_lock<std::mutex> lk(announce_mu_);
        announce_cv_.wait_for(lk, std::chrono::milliseconds(500), [this] { return announce_stop_.load(); });
    }
}

bool AssistantManager::start_session_internal(TriggerSource src,
                                              const std::string& initial_text,
                                              const std::string& wake_kw,
                                              uint64_t interrupted_session,
                                              const RecoveredWake* recovered,
                                              SessionStyle style) {
    if (!running_.load()) return false;
    const bool announcement =
        src == TriggerSource::Text &&
        (wake_kw == "update_announcement" || wake_kw == "alert_announce" ||
         wake_kw == "system_announce" || wake_kw == "voice_preview");

    AssistantConfig c;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        c = cfg_;
    }
    if (!c.enabled || !is_voice_mode(c.mode)) {
        set_error("Ассистент отключён или выбран режим Wyoming", false);
        return false;
    }
    if (!uses_openai(c) && style == SessionStyle::Preview && (c.gemini_api_key.empty() ||
        c.routing == "offline" || c.routing == "pc" || c.routing == "cloud")) return false;
    if (src != TriggerSource::Text && mic_muted_.load()) {
        set_error("Микрофон выключен (MUTE)", true);
        return false;
    }
    if (uses_openai(c) && style != SessionStyle::Home && active_api_key(c).empty()) {
        set_error(std::string("Не задан ") + active_provider_label(c) + " API ключ (настройте в Web UI -> Алиса)", !announcement);
        if (!announcement && cb_.show_screen_text) cb_.show_screen_text("НЕТ КЛЮЧА", 255, 80, 80, 2800);
        return false;
    }

    std::lock_guard<std::mutex> ctrl_lk(session_ctrl_mu_);
    // stop() may have joined the session thread while we waited for the lock; don't spawn an unjoined one.
    if (!running_.load()) return false;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        if (!cfg_.enabled || cfg_.mode != c.mode || (!uses_openai(c) &&
            (cfg_.routing != c.routing || cfg_.listener != c.listener)))
            return false;
    }
    if (announcement && is_active()) return false;
    if (recovered && (src != TriggerSource::WakeWord || is_active() || mic_muted_ ||
                      recovered->epoch != quick_epoch_.load())) return false;
    // Validate the captured interval before touching the current session.
    if (recovered) {
        std::lock_guard<std::mutex> plk(pre_mu_);
        if (recovered->end_sample > pre_end_sample_ ||
            pre_end_sample_ - recovered->end_sample > pre_count_) return false;
    }
    if (interrupted_session != 0) {
        invalidate_full_barge();
        const bool playback = cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active();
        const bool reply_tail = allow_voice_reply_tail(!is_active(), playback, c.voice_commands_enabled(), session_abort_.load());
        if (!c.voice_commands_enabled() || session_seq_.load() != interrupted_session || (!is_active() && !reply_tail) ||
            mic_muted_.load() || remote_turn_.load()) return false;
        // An established OpenAI conversation has a native cancel/truncate protocol.
        // Keep its socket, items and tools: a wake name is a new turn, not a new conversation.
        if (uses_openai(c) && !session_abort_.load()) {
            std::lock_guard<std::mutex> handoff(native_interrupt_mu_);
            if (native_session_open_) {
                std::lock_guard<std::mutex> playback_lock(playback_mu_);
                name_interrupt_pending_.store(true);
                initial_wake_command_.store(false);
                named_reply_stop_until_ms_.store(steady_now_ms() + 5000);
                if (cb_.clear_playback) cb_.clear_playback();
                tool_abort_.store(true);
                wake_suppress_until_ms_.store(0);
                wake_input_phase_.store(true);
                uncommitted_speech_.store(true);
                last_voice_ms_.store(steady_now_ms());
                last_speech_ms_.store(last_voice_ms_.load());
                {
                    std::lock_guard<std::mutex> plk(pre_mu_);
                    std::lock_guard<std::mutex> tlk(tx_mu_);
                    tx_pcm_.clear();
                    if (!pre_ring_.empty()) {
                        const size_t take = std::min(pre_count_, size_t(wake_capture_preroll_ms(c.pre_roll_ms)) * 16);
                        const size_t start = (pre_head_ + pre_ring_.size() - take) % pre_ring_.size();
                        for (size_t i = 0; i < take; ++i)
                            tx_pcm_.push_back(pre_ring_[(start + i) % pre_ring_.size()]);
                    }
                }
                set_state(AssistantState::Listening);
                barge_in_seq_.fetch_add(1, std::memory_order_release);
                tx_cv_.notify_one();
                LOGI("Assistant", "Wake-name keeps conversation #%llu", static_cast<unsigned long long>(interrupted_session));
                return true;
            }
        }
        preserve_dialogue_on_exit_.store(true);
        stop_session("wake_word_interrupt");
    } else if (src == TriggerSource::WakeWord && is_active()) {
        return false;
    }
    preserve_dialogue_on_exit_.store(interrupted_session != 0);
    abort_active_session_locked();
    const auto replay_context = announcement ? std::vector<ContextTurn>() : snapshot_context();
    preserve_dialogue_on_exit_.store(false);
    cur_hold_id_.store(0);
    name_interrupt_pending_.store(false);
    // Preserve the name+stop target across the provider-independent restart
    // too. Ordinary new sessions must not inherit the previous reply target.
    named_reply_stop_until_ms_.store(interrupted_session ? steady_now_ms() + 5000 : 0);
    // The old reply's shutdown suppresses trailing echo for 800ms. This is a
    // verified new user turn: keeping that guard would swallow "name, stop".
    if (interrupted_session != 0) wake_suppress_until_ms_.store(0);
    {
        std::lock_guard<std::mutex> blk(barge_mu_);
        barge_in_.reset();
    }
    // Speech heard before this session (wake phrase, talking while a prompt was typed) is
    // not an uncommitted turn of the new one.
    uncommitted_speech_.store(false);
    speech_run_frames_.store(0);
    wake_input_phase_.store(src == TriggerSource::WakeWord);
    initial_wake_command_.store(src == TriggerSource::WakeWord && interrupted_session == 0);
    if (interrupted_session != 0 && cb_.clear_playback) cb_.clear_playback();

    remote_end_pending_.store(false);
    remote_samples_.store(0);
    remote_turn_.store(src == TriggerSource::Remote);
    remote_recording_.store(src == TriggerSource::Remote);
    if (announcement) c.follow_up_sec = 0;

    c = apply_session_profile(c, announcement, style);

    // A name and its following command are one utterance. Do not clear the
    // KWS queue/continuation at the boundary between the old and new session.
    if (pause_wake_for_session_start(src == TriggerSource::WakeWord, c.voice_commands_enabled()))
        wake_word_.set_paused(true);
    quick_epoch_.fetch_add(1); // an in-flight ASR result cannot wake the next idle period
    session_abort_.store(false);
    uint64_t sid = session_seq_.fetch_add(1) + 1;
    sessions_count_.fetch_add(1);

    {
        std::lock_guard<std::mutex> lk(hist_mu_);
        last_error_.clear();
        last_route_.clear();
        live_user_text_.clear();
        live_model_text_.clear();
        last_user_text_.clear();
        last_model_text_.clear();
        last_trigger_reason_ =
            interrupted_session != 0       ? ("wake_interrupt:" + wake_kw)
            : recovered                      ? ("wake_recovery:" + wake_kw)
            : (src == TriggerSource::WakeWord) ? ("wake:" + wake_kw)
            : (src == TriggerSource::Text)     ? "text"
                                               : (wake_kw.empty() ? "manual" : wake_kw);
    }

    // Prepare initial audio queue
    {
        std::vector<int16_t> snap_pre;
        if (src == TriggerSource::WakeWord) {
            std::lock_guard<std::mutex> plk(pre_mu_);
            if (recovered && (mic_muted_ || pre_count_ == 0)) {
                session_abort_.store(true);
                wake_word_.set_paused(mic_muted_.load());
                return false;
            }
            if (pre_count_ > 0 && !pre_ring_.empty()) {
                if (recovered) {
                    snap_pre = recovered->pcm;
                    if (!append_wake_recovery_tail(snap_pre, recovered->end_sample,
                                                   pre_end_sample_, pre_ring_, pre_head_, pre_count_)) {
                        // Capture state changed (e.g. mute) during session setup.
                        session_abort_.store(true);
                        wake_word_.set_paused(mic_muted_.load());
                        return false;
                    }
                } else {
                    const size_t take = std::min(pre_count_,
                        static_cast<size_t>(wake_capture_preroll_ms(c.pre_roll_ms)) * 16U);
                    snap_pre.reserve(take);
                    size_t cap = pre_ring_.size();
                    size_t start_idx = (pre_head_ + cap - take) % cap;
                    for (size_t i = 0; i < take; ++i) {
                        snap_pre.push_back(pre_ring_[(start_idx + i) % cap]);
                    }
                }
            }
            pre_head_ = 0;
            pre_count_ = 0;
        } else {
            std::lock_guard<std::mutex> plk(pre_mu_);
            pre_head_ = 0;
            pre_count_ = 0;
        }

        std::lock_guard<std::mutex> tlk(tx_mu_);
        if (!snap_pre.empty() && src == TriggerSource::WakeWord) {
            // A recognized wake phrase is real speech, even if the whole request
            // finished before the callback. Preserve its evidence across connect.
            uncommitted_speech_.store(true);
            last_voice_ms_.store(steady_now_ms());
            last_speech_ms_.store(last_voice_ms_.load());
            LOGI("Assistant", "Wake audio preserved: %zu ms", snap_pre.size() / 16);
        }
        tx_pcm_ = std::move(snap_pre);
        tx_texts_.clear();
        if (src == TriggerSource::Text && !initial_text.empty()) {
            tx_texts_.push_back(initial_text);
        }
    }

    set_state(AssistantState::Connecting); // capture the command before playing the chime
    if (src != TriggerSource::Text && interrupted_session == 0 && c.chime_enabled && cb_.play_wake_chime) {
        cb_.play_wake_chime();
    }

    set_state(AssistantState::Connecting);
    // Service prompts are not user messages; remember ordinary text only after it is sent.
    if (src == TriggerSource::Text && !initial_text.empty() &&
        !announcement && style == SessionStyle::Normal) {
        append_history("user", initial_text, false);
        emit_event("message", "user", initial_text);
    }

    session_thread_ = std::thread(&AssistantManager::session_worker, this, sid, src, initial_text, c, announcement, replay_context, style);
    return true;
}

void AssistantManager::set_state(AssistantState st) {
    AssistantState prev = state_.exchange(st);
    if (prev == st) return;

    if (cb_.set_visual_state) {
        switch (st) {
            case AssistantState::Connecting:
            case AssistantState::Listening:
                cb_.set_visual_state(VoiceVisualState::Listening);
                break;
            case AssistantState::Thinking:
                cb_.set_visual_state(VoiceVisualState::Thinking);
                break;
            case AssistantState::Speaking:
                cb_.set_visual_state(VoiceVisualState::Speaking);
                break;
            case AssistantState::Idle:
            case AssistantState::Error:
                cb_.set_visual_state(VoiceVisualState::Idle);
                break;
        }
    }
    emit_event("state");
}

std::vector<ContextTurn> AssistantManager::snapshot_context() {
    std::lock_guard<std::mutex> lk(hist_mu_);
    conversation_.refresh_played(cb_.played_hold_frames_48k);
    return conversation_.snapshot();
}

void AssistantManager::interrupt_context() {
    const uint32_t tag = cur_hold_id_.load();
    const uint64_t played = cb_.played_hold_frames_48k ? cb_.played_hold_frames_48k(tag) : 0;
    std::lock_guard<std::mutex> lk(hist_mu_);
    conversation_.refresh_played(cb_.played_hold_frames_48k);
    conversation_.interrupt(tag, played);
}

uint64_t AssistantManager::append_history(const std::string& role, const std::string& text, bool remember) {
    std::string clean = trim_str(text);
    if (clean.empty()) return 0;
    std::lock_guard<std::mutex> lk(hist_mu_);
    history_.push_back(DialogEntry{role, clean, now_hhmmss()});
    const uint64_t id = remember ? conversation_.append(role, clean, role == "model" ? cur_hold_id_.load() : 0) : 0;
    while (history_.size() > 30) history_.pop_front();
    return id;
}

void AssistantManager::emit_event(const std::string& kind, const std::string& role, const std::string& text) {
    if (!cb_.broadcast_event) return;
    using json::Value;
    Value msg = Value::make_obj();
    msg["type"] = Value::make_str("assistant_event");
    msg["kind"] = Value::make_str(kind);
    msg["state"] = Value::make_str(state_str(state_.load()));
    if (!role.empty()) msg["role"] = Value::make_str(role);
    if (!text.empty()) msg["text"] = Value::make_str(text);
    {
        std::lock_guard<std::mutex> lk(hist_mu_);
        msg["liveUser"] = Value::make_str(live_user_text_);
        msg["liveModel"] = Value::make_str(live_model_text_);
        msg["lastUser"] = Value::make_str(last_user_text_);
        msg["lastModel"] = Value::make_str(last_model_text_);
        msg["lastError"] = Value::make_str(last_error_);
    }
    cb_.broadcast_event(msg);
}

void AssistantManager::set_error(const std::string& msg, bool play_chime) {
    LOGE("Assistant", "%s", msg.c_str());
    {
        std::lock_guard<std::mutex> lk(hist_mu_);
        last_error_ = msg;
    }
    if (play_chime && cb_.play_error_chime) {
        AssistantConfig c;
        {
            std::lock_guard<std::mutex> lk(cfg_mu_);
            c = cfg_;
        }
        if (c.chime_enabled) {
            wake_suppress_until_ms_.store(steady_now_ms() + 1200);
            cb_.play_error_chime();
        }
    }
    set_state(AssistantState::Error);
    emit_event("error", "", msg);
    // Reset cleanly back to Idle so future wake words still trigger
    set_state(AssistantState::Idle);
}

bool AssistantManager::is_male_voice_name(const std::string& voice_name) {
    return openstation::is_male_voice_name(voice_name);
}

std::string AssistantManager::personalize_system_prompt(std::string custom_sp,
                                                        const std::string& raw_name,
                                                        bool is_male_voice) {
    return personalize_assistant_system_prompt(std::move(custom_sp), raw_name, is_male_voice);
}

AssistantConfig AssistantManager::apply_session_profile(AssistantConfig c, bool announcement, SessionStyle style) const {
    std::lock_guard<std::mutex> lk(profile_mu_);
    const char* provider = uses_openai(c) ? "openai" : "gemini";
    if (profile_override_active_) {
        if (!trim_str(profile_override_.name).empty()) c.name = trim_str(profile_override_.name);
        if (!announcement) c.follow_up_sec = std::clamp(profile_override_.follow_up_sec, 4, 18);
        const auto& requested = profile_override_.voice_name;
        if (!requested.empty()) {
            std::string voice = requested;
            if (!voice_known(provider, voice)) {
                const char* source = voice_known("gemini", voice) ? "gemini" : "openai";
                if (voice_known(source, voice)) voice = default_voice_for_gender(provider, voice_is_male(source, voice));
                else voice = active_voice(c);
            }
            if (uses_openai(c)) c.openai_voice = voice;
            else c.voice_name = voice;
        }
    }
    if (style == SessionStyle::Preview && voice_known(provider, preview_voice_name_)) {
        if (uses_openai(c)) c.openai_voice = preview_voice_name_;
        else c.voice_name = preview_voice_name_;
    }
    if (style == SessionStyle::Greet) c.follow_up_sec = std::max(c.follow_up_sec, 8);
    if (style == SessionStyle::Preview) c.follow_up_sec = 0;
    return c;
}

std::string AssistantManager::build_session_prompt(const AssistantConfig& c, SessionStyle style) const {
    const AssistantConfig effective = c;
    AssistantProfile profile;
    bool profile_active = false;
    {
        std::lock_guard<std::mutex> lk(profile_mu_);
        profile_active = profile_override_active_;
        if (profile_active) profile = profile_override_;
    }
    const bool male = is_male_voice(active_voice(effective), uses_openai(effective) ? "openai" : "gemini");
    std::string sys_text = build_system_prompt_text(effective, male,
        cb_.get_runtime_context ? cb_.get_runtime_context() : std::string(),
        cb_.get_plugin_instructions ? cb_.get_plugin_instructions() : std::string(),
        std::time(nullptr)) + kConversationReplayInstructions;
    if (profile_active && !profile.system_prompt.empty()) {
        sys_text += "\n\nХАРАКТЕР ПЕРСОНАЖА:\n" + profile.system_prompt + "\n";
        if (!profile.human_speech) sys_text += "Говори кратко и по делу, без лишних эмоций.\n";
    }
    switch (style) {
        case SessionStyle::Alert:
            sys_text += "\n\nЭКСТРЕННОЕ ОПОВЕЩЕНИЕ. Произнеси текст оповещения дословно. Никаких шуток, комментариев, вопросов и инструментов. Одна короткая фраза.\n";
            break;
        case SessionStyle::Announcement:
            sys_text += "\n\nСИСТЕМНОЕ ОБЪЯВЛЕНИЕ. Произнеси текст объявления дословно и нейтрально. Без шуток и лишних пояснений.\n";
            break;
        case SessionStyle::Preview:
            sys_text += "\n\nПРОСЛУШИВАНИЕ ГОЛОСА. Произнеси заданный текст дословно, ровно один раз. Ничего не добавляй.\n";
            break;
        case SessionStyle::Greet:
            sys_text += "\n\nПОПРИВЕТСТВУЙ пользователя одной короткой фразой в своём характере. Микрофон остаётся открытым — продолжай беседу.\n";
            break;
        case SessionStyle::Home:
        case SessionStyle::Normal:
            break;
    }
    if (c.speaker_recognition && (style == SessionStyle::Normal || style == SessionStyle::Greet)) {
        SpeakerProfileSnapshot sp_snap;
        {
            std::lock_guard<std::mutex> slk(speaker_mu_);
            sp_snap = speaker_classifier_.snapshot();
        }
        const int64_t age_ms = steady_now_ms() - sp_snap.updated_ms;
        if (sp_snap.category != SpeakerCategory::Unknown && sp_snap.confidence >= 0.65f &&
            age_ms >= 0 && age_ms <= 20000) {
            sys_text += "\n\nАкустический профиль собеседника сейчас: " +
                  std::string(speaker_category_ru(sp_snap.category)) + " голос (~" +
                  std::to_string(static_cast<int>(std::lround(sp_snap.pitch_hz))) + " Гц). ";
            if (sp_snap.category == SpeakerCategory::Child) {
                sys_text += "Похоже, говорит ребёнок: отвечай особенно дружелюбно, просто, понятно и бережно.\n";
            } else {
                sys_text += "Учитывай это для естественного тона, не упоминая анализ голоса напрямую.\n";
            }
        }
    }
    return sys_text;
}

json::Value AssistantManager::build_setup_json(const AssistantConfig& c, bool announcement, bool manual_activity,
                                               SessionStyle style) const {
    using json::Value;
    AssistantConfig effective = apply_session_profile(c, announcement, style);
    AssistantProfile profile;
    bool profile_active = false;
    {
        std::lock_guard<std::mutex> lk(profile_mu_);
        profile_active = profile_override_active_;
        if (profile_active) profile = profile_override_;
    }
    const std::string sys_text = build_session_prompt(effective, style);
    Value decls = build_tool_decls(effective, "gemini",
        cb_.get_plugin_tools ? cb_.get_plugin_tools() : Value::make_arr());
    Value msg = build_gemini_setup(effective, announcement, manual_activity, sys_text, decls);
    auto& setup = msg["setup"];
    std::string model = effective.gemini_model.empty() ? "gemini-3.8-live" : effective.gemini_model;
    if (model.rfind("models/", 0) != 0) model = "models/" + model;
    setup["model"] = Value::make_str(model);
    if (profile_active) {
        auto& generation = setup["generationConfig"];
        generation["temperature"] = Value::make_num(std::clamp(profile.temperature, 0.3, 1.4));
        const bool native_audio_25 = model.find("gemini-2.5-flash-native-audio") != std::string::npos;
        if (profile.affective_dialog && native_audio_25 && !affective_dialog_disabled_.load())
            generation["enableAffectiveDialog"] = Value::make_bool(true);
    }
    std::vector<std::string> vocab;
    auto add_vocab = [&](const std::string& word) {
        if (word.empty() || vocab.size() >= 60) return;
        if (std::find(vocab.begin(), vocab.end(), word) == vocab.end()) vocab.push_back(word);
    };
    add_vocab(trim_str(c.name));
    add_vocab("смени персонажа");
    add_vocab("позови");
    if (profile_active) {
        add_vocab(trim_str(profile.name));
        for (const auto& word : profile.vocabulary) add_vocab(word);
    }
    auto& transcription = setup["inputAudioTranscription"];
    const auto* old_vocab = transcription.get("customVocabulary");
    if (old_vocab && old_vocab->is_arr())
        for (const auto& word : old_vocab->arr_val) add_vocab(word.as_str());
    Value words = Value::make_arr();
    for (const auto& word : vocab) words.push(Value::make_str(word));
    transcription["customVocabulary"] = words;
    transcription["adaptationPhrases"] = std::move(words);
    return msg;
}

void AssistantManager::clear_dialog() {
    std::lock_guard<std::mutex> lk(hist_mu_);
    history_.clear();
    conversation_.clear();
    last_user_text_.clear();
    last_model_text_.clear();
    live_user_text_.clear();
    live_model_text_.clear();
    last_error_.clear();
    last_route_.clear();
}

std::string AssistantManager::capture_local(TriggerSource src) {
    std::string err;
    auto stream = local_asr_.open_stream(err);
    if (!stream) return {};
    set_state(AssistantState::Listening);
    const auto start = steady_now_ms();
    int64_t last_word = 0;
    const bool remote = src == TriggerSource::Remote;
    while (running_ && !session_abort_ && !mic_muted_) {
        std::vector<int16_t> batch;
        bool end = false;
        {
            std::unique_lock<std::mutex> lk(tx_mu_);
            tx_cv_.wait_for(lk,std::chrono::milliseconds(60),[&] {
                return !tx_pcm_.empty() || remote_end_pending_ || session_abort_ || !running_;
            });
            batch.swap(tx_pcm_);
            end = remote_end_pending_.load();
        }
        if (!batch.empty()) stream->accept(batch.data(),batch.size());
        const auto now = steady_now_ms();
        if (remote) {
            if (end) break;
            if (now-start > 20000) return {};
            continue;
        }
        const auto activity = last_speech_ms_.load();
        if (activity >= start) last_word = std::max(last_word,activity);
        if (last_word && now-last_word >= 550 && now-start >= 750) break;
        if ((!last_word && now-start >= 4400) || now-start >= 12500) break;
    }
    if (!running_ || session_abort_ || mic_muted_) return {};
    return trim_str(stream->finish());
}

std::string AssistantManager::chat_completion(const AssistantConfig& cfg, const std::string& text) {
    const bool hosted = cfg.routing == "cloud";
    HttpClientRequest request;
    if (!local_voice::make_chat_request(cfg, text, request))
        return hosted ? "Проверьте провайдера, модель и ключ API." : "Укажите адрес ПК с портом и название модели.";
    request.abort_req = &session_abort_;
    auto response = http_perform(request);
    if (hosted) {
        if (response.status_code == 401 || response.status_code == 403)
            return "Провайдер отклонил запрос. Проверьте ключ и доступ к модели.";
        if (response.status_code == 429 || response.status_code == 402)
            return "Проверьте лимиты и баланс у провайдера.";
        if (response.status_code == 400 || response.status_code == 404)
            return "Проверьте название модели и поддержку Chat Completions.";
    }
    if (!response.ok || response.status_code != 200 || response.truncated)
        return hosted ? "Облачная модель недоступна." : "Модель на ПК недоступна. Проверьте адрес, порт и название модели.";
    json::Value value;
    if (json::Parser::parse(response.body, value)) {
        auto answer = trim_str(local_voice::chat_answer(value));
        if (!answer.empty()) return answer;
    }
    return "Модель не вернула текст ответа.";
}

// Return false only for an explicitly selected Gemini route. A local or PC turn
// never falls through to the cloud on timeout, unrecognized speech or cancellation.
bool AssistantManager::route_turn(uint64_t sid, TriggerSource& src, std::string& text,
                                  AssistantConfig& cfg, bool announcement, SessionStyle style) {
    using namespace local_voice;
    auto route = [&](const std::string& label) {
        std::lock_guard<std::mutex> lk(hist_mu_);
        last_route_=label;
    };
    // Home events stay local. Other OpenAI requests bypass saved Gemini routing.
    if (uses_openai(cfg) && style != SessionStyle::Home) {
        route("live");
        return false;
    }
    const bool service = announcement || style!=SessionStyle::Normal;
    const bool gemini = !cfg.gemini_api_key.empty() && (cfg.routing=="hybrid" || cfg.routing=="live");
    if (gemini && style!=SessionStyle::Home && (cfg.routing=="live" || service)) {
        route("live");
        return false;
    }
    for (unsigned turn=0; turn<6 && running_ && !session_abort_; ++turn) {
        route("local");
        std::string answer;
        if (service) {
            answer=text;
            if (style==SessionStyle::Greet) {
                const std::string prefix="Поприветствуй пользователя и скажи: ";
                if (answer.find(prefix)==0) answer.erase(0,prefix.size());
            }
        } else {
            if (src!=TriggerSource::Text) {
                if (!local_asr_.is_ready()) {
                    answer="Локальное распознавание ещё не готово. Проверьте модель речи.";
                } else {
                    text=capture_local(src);
                    if (text.empty()) answer="Не расслышала команду.";
                }
                if (session_abort_ || !running_ || mic_muted_) return true;
                if (!text.empty()) {
                    append_history("user",text,false);
                    emit_event("message","user",text);
                }
            }
            if (answer.empty()) {
                if (short_voice_stop(text,cfg.kws_keywords) && steady_now_ms() < named_reply_stop_until_ms_.load()) {
                    stop_session("local_stop_reply");
                    return true;
                }
                initial_wake_command_.store(false);
                set_state(AssistantState::Thinking);
                { std::lock_guard<std::mutex> lk(hist_mu_); last_user_text_=text; }
                const auto lower=utf8_to_lower_ru(text);
                const auto name=cfg.wake_phrase=="yandex" && is_alisa_name(cfg.name) ?
                    std::string("яндекс") : utf8_to_lower_ru(cfg.name);
                auto intent=parse(lower,name);
                if (intent.kind==Kind::Remember) {
                    const auto pos=lower.rfind(intent.text);
                    if (pos!=std::string::npos) intent.text=text.substr(pos,intent.text.size());
                }
                if (session_abort_ || !running_) return true;
                if (intent.kind==Kind::Media) {
                    if (uses_internet(intent.media.command) && !gemini && cfg.routing!="cloud") answer="Эта команда требует интернета.";
                    else if (cb_.quick_command) { cb_.quick_command(intent.media); answer="Готово"; }
                } else if (intent.kind==Kind::Invalid) answer=intent.text;
                else if (intent.kind!=Kind::Unknown && cb_.local_command) answer=cb_.local_command(intent);
                if (session_abort_ || !running_) return true;
                if (answer.empty() && (cfg.routing=="pc" || cfg.routing=="cloud")) {
                    route(cfg.routing);
                    answer=chat_completion(cfg,text);
                } else if (answer.empty() && gemini) {
                    // Only the finalized text goes into this one-shot Gemini session.
                    route("gemini_text");
                    { std::lock_guard<std::mutex> lk(tx_mu_);
                      tx_pcm_.clear(); tx_texts_.clear(); tx_texts_.push_back(text); }
                    src=TriggerSource::Text;
                    remote_recording_.store(false);
                    remote_end_pending_.store(false);
                    remote_turn_.store(false);
                    cfg.follow_up_sec=0;
                    return false;
                } else if (answer.empty()) {
                    answer="Локально доступны громкость, таймеры, музыка с колонки, заметки и устройства Zigbee.";
                }
            }
        }
        if (!running_ || session_abort_) return true;
        if (!service) {
            { std::lock_guard<std::mutex> lk(hist_mu_); last_model_text_=answer; }
            append_history("model",answer,false);
            emit_event("message","model",answer);
        }
        if (cb_.show_screen_text) {
            auto line=answer;
            utf8_truncate(line,100);
            cb_.show_screen_text(line,0,220,235,3500);
        }
        if (answer=="Готово" || !cb_.speak_local) return true;
        initial_wake_command_.store(false);
        set_state(AssistantState::Speaking);
        const uint64_t id=sid*8+turn+1;
        if (cb_.speak_local(id,answer,cfg.routing=="pc" || cfg.routing=="cloud")) {
            std::unique_lock<std::mutex> lk(tx_mu_);
            tx_cv_.wait_for(lk,std::chrono::seconds(40),[&] {
                return !running_ || session_abort_ || speech_done_==id || state_==AssistantState::Listening;
            });
        }
        if (speech_done_!=id && cb_.clear_playback) cb_.clear_playback();
        if (service || session_abort_ || !running_ || state_!=AssistantState::Listening) return true;
        src=TriggerSource::Manual;
        text.clear();
    }
    return true;
}

void AssistantManager::session_worker(uint64_t sid,
                                      TriggerSource src,
                                      std::string initial_text,
                                      AssistantConfig cfg_snap,
                                      bool announcement,
                                      std::vector<ContextTurn> replay_context,
                                      SessionStyle style) {
    reroute_speech_.store(false);
    for (;;) {
        run_turn(sid, src, std::move(initial_text), cfg_snap, announcement, std::move(replay_context), style);
        hybrid_reply_.store(false);
        if (!reroute_speech_.exchange(false)) break;
        if (!running_ || session_abort_ || mic_muted_) {
            set_state(AssistantState::Idle);
            wake_word_.set_paused(mic_muted_.load());
            break;
        }
        // Keep the buffered beginning of the interruption. The old socket is closed.
        src = TriggerSource::Manual;
        initial_text.clear();
        set_state(AssistantState::Listening);
    }
}

void AssistantManager::run_turn(uint64_t sid, TriggerSource src, std::string initial_text,
                                AssistantConfig cfg_snap, bool announcement, std::vector<ContextTurn> replay_context, SessionStyle style) {
    const bool openai = uses_openai(cfg_snap);
    bool initial_service_text_pending = src == TriggerSource::Text && style != SessionStyle::Normal;
    const char* prov = active_provider_label(cfg_snap);
    LOGI("Assistant", "Session #%llu started (src=%s, provider=%s, model=%s, voice=%s)",
         static_cast<unsigned long long>(sid),
         src == TriggerSource::WakeWord ? "wake" : (src == TriggerSource::Text ? "text" : "manual"),
         prov,
         active_model(cfg_snap).c_str(),
         active_voice(cfg_snap).c_str());

    const bool routed_text = !openai && cfg_snap.routing != "live" && !announcement && style == SessionStyle::Normal;
    if (route_turn(sid, src, initial_text, cfg_snap, announcement, style)) {
        if (remote_recording_.exchange(false) && cb_.stop_remote_capture) cb_.stop_remote_capture();
        remote_end_pending_.store(false);
        remote_turn_.store(false);
        { std::lock_guard<std::mutex> lk(tx_mu_); tx_pcm_.clear(); tx_texts_.clear(); }
        invalidate_full_barge();
        initial_wake_command_.store(false);
        if (!preserve_dialogue_on_exit_.load()) {
            std::lock_guard<std::mutex> lk(hist_mu_);
            conversation_.clear();
        }
        wake_suppress_until_ms_.store(steady_now_ms()+450);
        wake_word_.set_paused(mic_muted_.load());
        set_state(AssistantState::Idle);
        return;
    }
    hybrid_reply_.store(routed_text);
    TlsWsClient ws;
    WsUpgradeInfo upgrade_info;
    std::string ws_path = openai ? openai_rt::ws_path(cfg_snap)
                                 : std::string(kGeminiWsPathPrefix) + url_encode_query(cfg_snap.gemini_api_key);
    const std::vector<std::pair<std::string, std::string>> extra_headers =
        openai ? openai_rt::handshake_headers(cfg_snap)
               : std::vector<std::pair<std::string, std::string>>();
    std::string err;

    // Wait-and-abort helper loop? Call connect in blocking call up to 7s, monitoring abort thread?
    // Even cleaner: spawn a tiny watcher or rely on connect timeout, while stop_session calls sock_abort via ws_?
    // Let's keep pointer / fd abortable via small helper lambda? Actually let's check session_abort_ before & during!
    std::atomic<bool> session_alive{true};
    // Runs for the whole session: an aborted session must keep tool_abort_ set while
    // the remaining tools of the batch are skipped, and the tool budget (OpenAI: a
    // synchronous tool must not starve WebSocket keepalives) must keep ticking even
    // after the socket was pulled.
    std::thread abort_watcher([&]() {
        while (session_alive.load()) {
            if (session_abort_.load() || !running_.load()) {
                ws.request_abort();
                tool_abort_.store(true);
            }
            const int64_t deadline = tool_deadline_ms_.load();
            if (deadline != 0 && steady_now_ms() >= deadline) {
                tool_abort_.store(true);
                tool_deadline_ms_.store(0);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    });

    auto cleanup_watcher = [&]() {
        session_alive.store(false);
        if (abort_watcher.joinable()) abort_watcher.join();
    };

    // OpenAI has no relay until proxy_selector learns a target host: direct route only.
    const bool has_proxy_cfg = openai ? false : !cfg_snap.gemini_proxy_host.empty();
    if (openai && !cfg_snap.openai_proxy_host.empty()) {
        LOGW("Assistant", "openaiProxyHost '%s' is not supported in this build; using the direct route",
             cfg_snap.openai_proxy_host.c_str());
    }
    bool cur_use_proxy = openai ? false : (use_proxy_host_.load() && has_proxy_cfg);
    bool cur_google_search = openai ? false : (cfg_snap.google_search && !search_quota_unsupported_.load());
    bool retried_route = false;
    bool retried_search = false;
    // OpenAI wire adapter: one per connection, recreated after every reconnect.
    std::unique_ptr<openai_rt::Session> proto;
    uint32_t seen_barge_seq = barge_in_seq_.load();
    uint64_t cur_hold_start_48k = 0;   // engine total when the current response's first chunk was queued
    uint64_t prev_hold_start_48k = 0;  // ... of the previous response (0 = none pending)
    uint32_t prev_hold_id = 0;

    // Search runs off-thread. The session remains the sole WebSocket reader and
    // preserves every data/terminal frame until normal event dispatch resumes.
    struct DeferredFrame { WsRecvStatus status; WsFrame frame; std::string error; };
    std::deque<DeferredFrame> search_frames;
    size_t search_frame_bytes = 0;
    auto receive_frame = [&](WsFrame& frame, int timeout, std::string& error) {
        if (search_frames.empty()) return ws.recv_frame(frame, timeout, error);
        auto item = std::move(search_frames.front());
        search_frames.pop_front();
        search_frame_bytes -= item.frame.payload.size();
        frame = std::move(item.frame);
        error = std::move(item.error);
        return item.status;
    };
    auto execute_search = [&](const std::string& name, const json::Value& args) {
        auto task = std::async(std::launch::async, [&]() {
            SessionToolCallScope tool_scope;
            if(name=="__short_music") return cb_.short_music_command
                ? cb_.short_music_command(args.get("action")->as_str(),args.get("dialogueContext")->as_bool(),&tool_abort_)
                : json::Value::make_obj();
            return cb_.execute_tool ? cb_.execute_tool(name, args, &tool_abort_) : json::Value::make_obj();
        });
        while (task.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            if (session_abort_.load() || name_interrupt_pending_.load() || !running_.load())
                tool_abort_.store(true);
            WsFrame frame;
            std::string error;
            // recv_frame answers ping control frames internally. No concurrent TLS readers.
            const auto status = ws.recv_frame(frame, 20, error);
            if (status == WsRecvStatus::Timeout) continue;
            search_frame_bytes += frame.payload.size();
            search_frames.push_back({status, std::move(frame), std::move(error)});
            if (status == WsRecvStatus::Closed || status == WsRecvStatus::Error ||
                search_frame_bytes > 4 * 1024 * 1024 || search_frames.size() > 256) {
                tool_abort_.store(true);
                break;
            }
        }
        try { return task.get(); }
        catch (...) {
            auto failure = json::Value::make_obj();
            failure["ok"] = json::Value::make_bool(false);
            failure["error"] = json::Value::make_str("Поиск сейчас недоступен.");
            return failure;
        }
    };

    bool retried_affective = false;
    bool affective_in_setup = false;

    bool setup_complete = false;
    bool model_turn_done = false;
    bool awaiting_playback_drain = false;
    bool stop_after_turn = false;
    bool self_stop_requested = false;
    bool had_interaction = false;
    std::string search_question; // current user turn only; never use a stale previous question
    uint64_t active_context_turn = 0; // the sent/transcribed user request, not a queued UI prompt
    std::vector<std::pair<std::string, std::string>> pending_context_receipts;
    CommandTranscriptGate command_gate;
    bool command_has_context = !replay_context.empty();
    // Keep the interruption target for the entire ASR turn, even if the final
    // transcript arrives later than the short acoustic stop grace window.
    bool input_interrupted_reply = steady_now_ms()<named_reply_stop_until_ms_.load();
    auto begin_context_input = [&]() {
        if(openai) command_gate.reset();
        {std::lock_guard<std::mutex> lock(hist_mu_);command_has_context=!conversation_.snapshot().empty();}
        search_question.clear();
        active_context_turn = 0;
        pending_context_receipts.clear();
    };
    bool go_away_received = false;
    QuietSpeech quiet_speech;
    bool reply_started = false;
    bool response_tag_open = false;
    int64_t model_audio_ms = 0; // last audio chunk from the model in this session
    int64_t turn_closed_ms = 0; // when the client closed the user's turn; 0 while open

    auto session_start_tp = std::chrono::steady_clock::now();
    auto setup_deadline_tp = session_start_tp + std::chrono::seconds(10);
    auto listen_idle_since = session_start_tp;
    auto listen_unconfirmed_since = session_start_tp;
    auto last_pcm_flush_tp = session_start_tp;
    int64_t initial_speech_ms = last_speech_ms_.load();
    int64_t initial_voice_ms = last_voice_ms_.load();
    bool audio_sent_since_end = false;
    const int64_t initial_audio_boundary_ms = steady_now_ms() -
        (src == TriggerSource::WakeWord ? wake_capture_preroll_ms(cfg_snap.pre_roll_ms) : 0);
    int64_t last_audio_end_ms = initial_audio_boundary_ms;

    // OpenAI adapter frames go out in order; the first failed send stops the batch.
    auto send_frames = [&](std::vector<std::string>& frames) -> bool {
        for (auto& f : frames) {
            if (!ws.send_text(f)) return false;
        }
        return true;
    };

    MusicSpeechGate music_speech;
    auto send_client_text = [&](const std::string& t) -> bool {
        music_speech.reset();
        music_speech.transcript(t);
        if (openai) {
            if (!proto) return false;
            std::vector<std::string> tx;
            proto->send_text(t, tx);
            return send_frames(tx);
        }
        using json::Value;
        Value part = Value::make_obj();
        part["text"] = Value::make_str(t);
        Value parts = Value::make_arr();
        parts.push(std::move(part));
        Value turn = Value::make_obj();
        turn["role"] = Value::make_str("user");
        turn["parts"] = std::move(parts);
        Value turns = Value::make_arr();
        turns.push(std::move(turn));
        Value cc = Value::make_obj();
        cc["turns"] = std::move(turns);
        cc["turnComplete"] = Value::make_bool(true);
        Value msg = Value::make_obj();
        msg["clientContent"] = std::move(cc);
        return ws.send_text(msg.dump(-1));
    };

    auto send_audio_pcm = [&](const int16_t* samples, size_t n) -> bool {
        if (!samples || n == 0) return true;
        if (openai) {
            if (!proto) return false;
            std::vector<std::string> tx;
            proto->on_audio_16k(samples, n, tx);
            return send_frames(tx);
        }
        using json::Value;
        std::string b64 = b64::encode(reinterpret_cast<const uint8_t*>(samples), n * sizeof(int16_t));
        Value aud = Value::make_obj();
        aud["data"] = Value::make_str(std::move(b64));
        aud["mimeType"] = Value::make_str("audio/pcm;rate=16000");
        Value ri = Value::make_obj();
        ri["audio"] = std::move(aud);
        Value msg = Value::make_obj();
        msg["realtimeInput"] = std::move(ri);
        return ws.send_text(msg.dump(-1));
    };

    // Gemini Live keeps an automatic-VAD turn open indefinitely unless the client
    // explicitly ends the audio stream after silence. OpenAI manual turn mode:
    // commit the user's audio and ask for the response (deferred while one is active).
    auto send_audio_stream_end = [&]() -> bool {
        if (openai) {
            if (!proto) return false;
            std::vector<std::string> tx;
            // Before the first reply there is no assistant speech to echo. Do not
            // make the initial command depend on the asynchronous ASR deadline.
            const bool gate = had_interaction && cfg_snap.openai_transcription;
            LOGI("Assistant", "OpenAI voice commit: audio=%lldms gate=%d",
                 static_cast<long long>(proto->appended_ms()), gate ? 1 : 0);
            music_speech.reset();
            proto->end_turn(tx, gate);
            for (const auto& frame : tx) {
                json::Value msg;
                if (json::Parser::parse(frame, msg) && msg.get("type") &&
                    msg.get("type")->as_str() == "input_audio_buffer.commit") begin_context_input();
            }
            return send_frames(tx);
        }
        using json::Value;
        Value ri = Value::make_obj();
        ri["audioStreamEnd"] = Value::make_bool(true);
        begin_context_input();
        Value msg = Value::make_obj();
        msg["realtimeInput"] = std::move(ri);
        return ws.send_text(msg.dump(-1));
    };

    std::string live_user_item_id, last_user_item_id;
    auto flush_live_user = [&]() {
        std::string u;
        {
            std::lock_guard<std::mutex> lk(hist_mu_);
            u = trim_str(live_user_text_);
            if (!u.empty()) {
                last_user_text_ = u;
                last_user_item_id = live_user_item_id;
            }
            live_user_text_.clear();
        }
        if (!u.empty()) {
            active_context_turn = append_history("user", u, !announcement);
            if (active_context_turn && !pending_context_receipts.empty()) {
                std::lock_guard<std::mutex> hlk(hist_mu_);
                for (const auto& receipt : pending_context_receipts)
                    conversation_.record_tool_receipt(active_context_turn, receipt.first, receipt.second);
                pending_context_receipts.clear();
            }
            emit_event("message", "user", u);
            if (cb_.on_final_user_text) cb_.on_final_user_text(u);

            // Fast local Bluetooth intent trigger
            std::string ul = utf8_to_lower_ru(u);
            self_stop_requested = is_assistant_stop_request(ul);
            if (self_stop_requested) stop_after_turn = true;
            if (ul.find("включи блютуз") != std::string::npos ||
                ul.find("включить блютуз") != std::string::npos ||
                ul.find("подключи телефон") != std::string::npos ||
                ul.find("режим блютуз") != std::string::npos ||
                ul.find("вруби блютуз") != std::string::npos ||
                ul == "блютуз" || ul == "bluetooth") {
                if (cb_.execute_tool) {
                    json::Value bargs = json::Value::make_obj();
                    bargs["action"] = json::Value::make_str("discoverable");
                    cb_.execute_tool("bluetooth_control", bargs, nullptr);
                }
            } else if (ul.find("выключи блютуз") != std::string::npos ||
                       ul.find("отключи блютуз") != std::string::npos ||
                       ul.find("выруби блютуз") != std::string::npos) {
                if (cb_.execute_tool) {
                    json::Value bargs = json::Value::make_obj();
                    bargs["action"] = json::Value::make_str("disable");
                    cb_.execute_tool("bluetooth_control", bargs, nullptr);
                }
            }
        }
    };

    auto flush_live_model = [&]() {
        std::string m;
        {
            std::lock_guard<std::mutex> lk(hist_mu_);
            m = trim_str(live_model_text_);
            if (!m.empty()) last_model_text_ = m;
            live_model_text_.clear();
        }
        if (!m.empty()) {
            append_history("model", m, !announcement);
            emit_event("message", "model", m);
        }
    };

    bool fatal_error = false;
    std::string pending_voice_greeting, command_error_reply;
    bool command_error_mode=false;
    bool command_retry_requested=false, retry_prompt_active=false;
    while (running_.load() && !session_abort_.load()) {
        AssistantConfig eff_cfg = cfg_snap;
        eff_cfg.google_search = cur_google_search;
        std::string setup_json_str;
        affective_in_setup = false;
        if (!openai) {
            const json::Value setup_msg = build_setup_json(
                eff_cfg, announcement || command_error_mode, src == TriggerSource::Remote, style);
            if (const auto* setup = setup_msg.get("setup"); setup && setup->is_obj()) {
                if (const auto* gc = setup->get("generationConfig"); gc && gc->is_obj()) {
                    const auto* ad = gc->get("enableAffectiveDialog");
                    affective_in_setup = ad && ad->as_bool(false);
                }
            }
            setup_json_str = setup_msg.dump(-1);
        }
        std::string connect_host = cur_use_proxy ? cfg_snap.gemini_proxy_host : "";
        err.clear();
        bool connected;
        if (openai) {
            connected = ws.connect(openai_rt::kHost, openai_rt::kPort, ws_path, kCaBundlePath, err, 8000,
                                   "", false, extra_headers, &upgrade_info, /*fetch_error_body=*/true);
        } else {
            connected = cur_use_proxy
                ? connect_best_proxy(ws, connect_host, ws_path, kCaBundlePath, err, 8000)
                : ws.connect(kGeminiHost, kGeminiPort, ws_path, kCaBundlePath, err, 8000);
        }
        if (!connected) {
            if (session_abort_.load() || !running_.load()) {
                break;
            }
            if (!retried_route && has_proxy_cfg) {
                retried_route = true;
                cur_use_proxy = !cur_use_proxy;
                LOGW("Assistant", "Gemini connect via '%s' failed (%s); retrying via '%s'",
                     connect_host.empty() ? kGeminiHost : connect_host.c_str(),
                     err.c_str(),
                     cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost);
                continue;
            }
            if (openai && upgrade_info.status != 0) {
                // The edge answered with an HTTP error instead of the upgrade: classify by
                // the body code first (geo block vs key vs quota vs Cloudflare).
                const auto ei = openai_rt::classify_upgrade_failure(upgrade_info, err);
                LOGW("Assistant", "OpenAI upgrade rejected (HTTP %d, kind=%d): %s",
                     upgrade_info.status, static_cast<int>(ei.kind), ei.detail.c_str());
                set_error(ei.text, src != TriggerSource::Text);
            } else {
                set_error(std::string("Подключение к ") + prov + ": " +
                              (openai ? openai_rt::scrub_secrets(err) : err),
                          src != TriggerSource::Text);
            }
            fatal_error = true;
            break;
        }

        if (openai) {
            // No client setup frame: the server speaks first (session.created), the
            // adapter answers with session.update once it sees it.
            openai_rt::SessionParams params;
            params.voice = cfg_snap.openai_voice;
            params.announcement = announcement || command_error_mode;
            params.transcription = cfg_snap.openai_transcription;
            params.turn_mode = cfg_snap.openai_turn_mode;
            params.vad_silence_ms = cfg_snap.vad_silence_ms;
            params.instructions = build_session_prompt(cfg_snap, style);
            params.tools = openai_rt::convert_tool_decls(build_tool_decls(cfg_snap, "openai",
                                                                          cb_.get_plugin_tools ? cb_.get_plugin_tools() : json::Value::make_arr()));
            if(command_error_mode) params.instructions="Произнеси только переданную короткую фразу ошибки, дословно. Не добавляй объяснений.";
            params.keywords = openai_rt::clean_keywords(transcription_keywords(cfg_snap));
            params.event_id_prefix = "evt" + std::to_string(sid);
            proto.reset(new openai_rt::Session(params));
            proto->reset_resampler();
            seen_barge_seq = barge_in_seq_.load();
            LOGI("Assistant", "OpenAI Realtime connected wss://%s%s (voice=%s)",
                 openai_rt::kHost, ws_path.c_str(), cfg_snap.openai_voice.c_str());
        } else {
            // Send BidiGenerateContentSetup
            if (!ws.send_text(setup_json_str)) {
                ws.close();
                if (!session_abort_.load() && running_.load() && !retried_route && has_proxy_cfg) {
                    retried_route = true;
                    cur_use_proxy = !cur_use_proxy;
                    LOGW("Assistant", "Failed to send Gemini setup; retrying via '%s'",
                         cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost);
                    continue;
                }
                if (!session_abort_.load() && running_.load()) {
                    set_error("Не удалось отправить setup в Gemini Live", src != TriggerSource::Text);
                    fatal_error = true;
                }
                break;
            }
        }

        setup_complete = false;
        bool retry_alternate = false;
        bool retry_without_search = false;
        bool retry_without_affective = false;
        bool switch_voice_now = false;
        bool switch_persona_now = false;
        bool profile_switch = false; // persona/profile override changed by a plugin tool
        bool silent_turn = false;
        bool session_done = false;
        model_turn_done = false;
        awaiting_playback_drain = false;
        stop_after_turn = false;
        had_interaction = false;
        go_away_received = false;

        session_start_tp = std::chrono::steady_clock::now();
        setup_deadline_tp = session_start_tp + std::chrono::seconds(10);
        listen_idle_since = session_start_tp;
        listen_unconfirmed_since = session_start_tp;
        last_pcm_flush_tp = session_start_tp;
        initial_speech_ms = last_speech_ms_.load();
        initial_voice_ms = last_voice_ms_.load();
        audio_sent_since_end = false;
        last_audio_end_ms = initial_audio_boundary_ms; // do not erase speech recorded during TLS/setup

        // Provider-neutral dispatch of one LiveEvent. Returns false to stop
        // processing the rest of the frame (the legacy handlers' early returns).
        auto reset_after_interrupt = [&]() {
            input_interrupted_reply = reply_started || had_interaction ||
                steady_now_ms()<named_reply_stop_until_ms_.load();
            command_gate.reset();
            command_error_reply.clear();
            command_retry_requested=false;retry_prompt_active=false;
            music_speech.reset();
            if (cb_.clear_playback) cb_.clear_playback();
            flush_live_user();
            flush_live_model();
            interrupt_context();
            response_tag_open = false;
            model_turn_done = false;
            awaiting_playback_drain = false;
            stop_after_turn = false;
            self_stop_requested = false;
            silent_turn = false;
            quiet_reply_active_.store(false);
            quiet_speech = {};
            reply_started = false;
            audio_sent_since_end = false;
            last_audio_end_ms = openai && uncommitted_speech_.load()
                ? last_voice_ms_.load() - 1 : steady_now_ms();
            listen_idle_since = std::chrono::steady_clock::now();
            listen_unconfirmed_since = listen_idle_since;
            turn_closed_ms = 0; // the mic is open again after an interruption
            set_state(AssistantState::Listening);
        };

        auto dispatch_event_raw = [&](const live::LiveEvent& ev) -> bool {
            using json::Value;
            switch (ev.kind) {
            case live::LiveEvent::Kind::Error: {
                if (openai) {
                    const std::string detail = proto ? proto->last_error_detail() : std::string();
                    if (ev.error_kind == live::ErrorKind::None) {
                        LOGI("Assistant", "OpenAI benign error: %s", detail.c_str());
                        return true;
                    }
                    if (ev.fatal) {
                        LOGW("Assistant", "OpenAI fatal error: %s", detail.c_str());
                        set_error(ev.text, src != TriggerSource::Text);
                        return false;
                    }
                    LOGW("Assistant", "OpenAI recoverable error: %s", detail.c_str());
                    {
                        std::lock_guard<std::mutex> lk(hist_mu_);
                        last_error_ = ev.text;
                    }
                    emit_event("error", "", ev.text);
                    return true;
                }
                const std::string& em = ev.text.empty() ? std::string("Gemini API error") : ev.text;
                // Two independent hints, as in the legacy handler: a message may match both.
                const bool geo_hint = contains_ci(em, "location") || contains_ci(em, "region") ||
                                      contains_ci(em, "country") || contains_ci(em, "unavailable");
                const bool quota_hint = contains_ci(em, "quota") || contains_ci(em, "billing") ||
                                        contains_ci(em, "plan");
                if (!setup_complete && !retried_route && has_proxy_cfg && geo_hint) {
                    LOGW("Assistant", "Pre-setup JSON error (%s); retrying via '%s'",
                         em.c_str(), !cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost);
                    retry_alternate = true;
                    return false;
                }
                if (!setup_complete && !retried_search && cur_google_search && quota_hint) {
                    LOGW("Assistant", "Pre-setup quota error (%s); retrying without googleSearch", em.c_str());
                    retry_without_search = true;
                    return false;
                }
                set_error(em, src != TriggerSource::Text);
                return false;
            }
            case live::LiveEvent::Kind::GoingAway: {
                LOGW("Assistant", "Gemini goAway received (timeLeft=%s)", ev.text.c_str());
                go_away_received = true;
                return true;
            }
            case live::LiveEvent::Kind::ToolCalls: {
                std::string turn_user_snap;
                std::string last_user_snap;
                {
                    std::lock_guard<std::mutex> hlk(hist_mu_);
                    turn_user_snap = live_user_text_;
                    last_user_snap = last_user_text_;
                }
                flush_live_user();
                had_interaction = true;
                model_turn_done = false;
                set_state(AssistantState::Thinking);
                if (!openai && ev.calls.empty()) return true; // legacy: no functionCalls array -> nothing to answer
                if (proto) proto->mark_tools_running(true);

                json::Value fresps = json::Value::make_arr();
                std::vector<std::pair<std::string, json::Value>> results;
                bool tool_error_seen = false;
                for (const auto& call : ev.calls) {
                    const std::string& id = call.id;
                    const std::string& name = call.name;
                    json::Value args = call.args;
                    if (name == "web_search" && !search_question.empty())
                        args["original_question"] = json::Value::make_str(search_question);
                    LOGI("Assistant", "ToolCall: %s(%s)", name.c_str(), args.dump(-1).c_str());
                    emit_event("tool_call", "tool", name);

                    json::Value res;
                    const bool req_mic_mute = (name == "set_mic_mute") &&
                        (!args.get("muted") || args.get("muted")->as_bool(true));
                    if (retry_prompt_active) {
                        // This response only asks for another input; it must not
                        // execute an invented or stale tool before that input.
                        res = json::Value::make_obj();
                        res["ok"] = json::Value::make_bool(false);
                        res["error"] = json::Value::make_str("Сейчас только произнеси просьбу повторить или уточнить. Дождись нового запроса.");
                    } else if (block_power_tool_for_stop(self_stop_requested, name)) {
                        res = json::Value::make_obj();
                        res["ok"] = json::Value::make_bool(false);
                        res["error"] = json::Value::make_str("Пользователь просит завершить диалог, а не выключать устройство.");
                        res["stopSession"] = json::Value::make_bool(true);
                    } else if (req_mic_mute && !should_allow_ai_mic_mute(true, turn_user_snap, last_user_snap)) {
                        LOGW("Assistant", "Blocked spontaneous set_mic_mute(true) without explicit microphone command");
                        res = json::Value::make_obj();
                        res["ok"] = json::Value::make_bool(false);
                        res["error"] = json::Value::make_str("Отключать микрофон можно только по прямой просьбе выключить микрофон.");
                    } else {
                        // OpenAI: calls beyond the per-session budget, or with unparsable
                        // arguments, are answered instead of executed.
                        const bool budgeted = openai && (args.get("__over_budget") != nullptr);
                        const bool bad_args = openai && (args.get("__invalid_args") != nullptr);
                        if (budgeted || bad_args) {
                            res = json::Value::make_obj();
                            res["ok"] = json::Value::make_bool(false);
                            res["error"] = json::Value::make_str(budgeted ? "лимит вызовов за сессию"
                                                                           : "invalid arguments JSON");
                        } else if (session_abort_.load() || name_interrupt_pending_.load() || !running_.load()) {
                            // The user stopped the session while an earlier tool of this
                            // batch was running: later tools must not start.
                            res = json::Value::make_obj();
                            res["ok"] = json::Value::make_bool(false);
                            res["error"] = json::Value::make_str("session aborted");
                        } else {
                            SessionToolCallScope tool_scope;
                            // Search services keepalives while waiting; other tools retain their existing budget.
                            const bool cancellable = openai || name == "web_search";
                            if (cancellable) {
                                tool_abort_.store(false);
                                if (name_interrupt_pending_.load()) tool_abort_.store(true);
                                tool_deadline_ms_.store(steady_now_ms() + (name == "web_search" ? 25000 : 10000));
                            }
                            res = name == "web_search" ? execute_search(name, args) :
                                (cb_.execute_tool ? cb_.execute_tool(name, args, cancellable ? &tool_abort_ : nullptr)
                                                  : json::Value::make_obj());
                            if (cancellable) tool_deadline_ms_.store(0);
                        }
                    }
                    if (profile_reload_requested_.exchange(false)) {
                        // A plugin switched the persona/profile from this tool call.
                        // Reconnect only after the tool response has been sent.
                        switch_persona_now = true;
                        profile_switch = true;
                    }
                    res = ma_reply_policy(name, args, std::move(res));
                    // Store the outcome before a silent action closes the connection.
                    // UI transcripts stay unchanged; replay receives inert receipts only.
                    if (!announcement) {
                        std::lock_guard<std::mutex> hlk(hist_mu_);
                        const std::string receipt = ConversationContext::tool_receipt(name, args, res);
                        if (active_context_turn) conversation_.record_tool_receipt(active_context_turn, id, receipt);
                        else if (pending_context_receipts.size() < 16) pending_context_receipts.emplace_back(id, receipt);
                    }
                    if (music_mutation_tool(name, args) &&
                        !(res.get("silent") && res.get("silent")->as_bool())) {
                        music_speech.allow_reply();
                        tool_error_seen = true; // includes unconfirmed/pending: another success cannot hide it
                    }
                    if (const auto* ss = res.get("stopSession"); ss && ss->as_bool(false)) {
                        stop_after_turn = true;
                        if (name == "set_mic_mute") {
                            mic_muted_.store(true);
                        }
                    }
                    const auto* tool_ok = res.get("ok");
                    const auto* tool_error = res.get("error");
                    tool_error_seen |= (tool_ok && tool_ok->is_bool() && !tool_ok->as_bool()) ||
                                       (tool_error && !tool_error->as_str().empty());
                    if (const auto* sl = res.get("silent"); sl && sl->as_bool(false)) {
                        silent_turn = true;
                        stop_after_turn = true;
                        if (cb_.clear_playback) cb_.clear_playback();
                    }
                    if (const auto* rv = res.get("reloadVoice"); rv && rv->as_bool(false)) {
                        switch_voice_now = true;
                    }
                    if (const auto* rp = res.get("reloadPersona"); rp && rp->as_bool(false)) {
                        switch_persona_now = true;
                    }

                    json::Value fr = json::Value::make_obj();
                    if (!id.empty()) fr["id"] = json::Value::make_str(id);
                    fr["name"] = json::Value::make_str(name);
                    json::Value resp_wrap = json::Value::make_obj();
                    resp_wrap["output"] = res;
                    fr["response"] = std::move(resp_wrap);
                    fresps.push(std::move(fr));
                    results.emplace_back(id, res);
                }

                // A successful silent action must not swallow another tool's failure.
                if (tool_error_seen) { silent_turn = false; music_speech.allow_reply(); }
                if (openai) {
                    if (proto) proto->mark_tools_running(false);
                    const bool continue_turn = !(silent_turn && stop_after_turn) &&
                                               !switch_voice_now && !switch_persona_now &&
                                               !session_abort_.load() && !name_interrupt_pending_.load() && running_.load();
                    std::vector<std::string> tx;
                    if (proto) proto->send_tool_results(results, continue_turn, tx);
                    if (!send_frames(tx)) {
                        return false;
                    }
                } else {
                    json::Value tr_body = json::Value::make_obj();
                    tr_body["functionResponses"] = std::move(fresps);
                    json::Value tr_msg = json::Value::make_obj();
                    tr_msg["toolResponse"] = std::move(tr_body);
                    if (!ws.send_text(tr_msg.dump(-1))) {
                        set_error("Соединение с Gemini разорвалось при отправке ответа инструмента");
                        return false;
                    }
                }
                if (switch_voice_now || switch_persona_now) {
                    if (cb_.clear_playback) cb_.clear_playback();
                    return false;
                }
                if (silent_turn && stop_after_turn) {
                    if (cb_.clear_playback) cb_.clear_playback();
                    session_done = true;
                    return false;
                }
                return true;
            }
            case live::LiveEvent::Kind::Interrupted: {
                LOGI("Assistant", "Server signaled interruption -> clearing playback");
                reset_after_interrupt();
                return true;
            }
            case live::LiveEvent::Kind::UserTextDelta: {
                const std::string& delta = ev.text;
                if (!delta.empty()) {
                    silent_turn = false;
                    had_interaction = true;
                    listen_idle_since = std::chrono::steady_clock::now();
                    listen_unconfirmed_since = listen_idle_since;
                    if (!ev.item_id.empty() && ev.item_id != live_user_item_id) {
                        flush_live_user();
                        live_user_item_id = ev.item_id;
                    }
                    {
                        std::string to_emit = delta;
                        {
                            std::lock_guard<std::mutex> lk(hist_mu_);
                            // OpenAI transcribes every item twice: streaming deltas and then the
                            // final transcript (.completed). The final text replaces what the deltas
                            // built up (equal, longer or re-punctuated), it never appends to it.
                            if (ev.user_text_final && live_user_text_.empty()) {
                                if ((!ev.item_id.empty() ? ev.item_id == last_user_item_id : same_words(delta, last_user_text_))) to_emit.clear(); // same item, not merely same words
                                else live_user_text_ = delta;
                            } else if (ev.user_text_final) {
                                if (delta.size() >= live_user_text_.size() &&
                                    delta.compare(0, live_user_text_.size(), live_user_text_) == 0) {
                                    to_emit = delta.substr(live_user_text_.size());
                                } else {
                                    to_emit.clear(); // differs from the stream: the history keeps the final text
                                }
                                live_user_text_ = delta;
                            } else {
                                live_user_text_ += delta;
                            }
                            if (!live_user_text_.empty()) {
                                last_user_text_ = trim_str(live_user_text_);
                                search_question = last_user_text_;
                            } else if (ev.user_text_final) search_question = delta;
                        }
                        if (!to_emit.empty()) emit_event("transcript_delta", "user", to_emit);
                    }
                }
                return true;
            }
            case live::LiveEvent::Kind::ModelTurnBegin: {
                initial_wake_command_.store(false);
                flush_live_user();
                had_interaction = true;
                model_turn_done = false;
                if (openai || !response_tag_open) {
                    std::lock_guard<std::mutex> lk(hist_mu_);
                    conversation_.refresh_played(cb_.played_hold_frames_48k);
                    // Tag every chunk of this response so the engine can tell how much of it was written.
                    prev_hold_start_48k = cur_hold_start_48k;
                    prev_hold_id = cur_hold_id_.load();
                    cur_hold_start_48k = cb_.total_hold_written_48k ? cb_.total_hold_written_48k() : 0;
                    cur_hold_id_.store(++hold_seq_);
                    conversation_.begin_reply(cur_hold_id_.load());
                    response_tag_open = true;
                }
                return true;
            }
            case live::LiveEvent::Kind::ModelAudio: {
                std::lock_guard<std::mutex> playback_lock(playback_mu_);
                if (name_interrupt_pending_.load() || session_abort_.load()) return true;
                { std::lock_guard<std::mutex> lk(tx_mu_); if (pending_full_.active) return true; }
                wake_input_phase_.store(false);
                std::vector<uint8_t> pcm_bytes = ev.audio;
                const int rate = ev.audio_rate;
                if (!silent_turn && rate > 0 && !pcm_bytes.empty() && cb_.play_pcm) {
                    size_t frames = pcm_bytes.size() / 2;
                    if (frames > 0 && !session_abort_.load()) {
                        if (!reply_started) {
                            if (cfg_snap.echo_guard) {
                                std::lock_guard<std::mutex> input_lock(tx_mu_);
                                if (!name_interrupt_pending_.load() && full_protected_epoch_.load() == 0) tx_pcm_.clear();
                            }
                            quiet_reply_active_.store(cfg_snap.quiet_whisper_reply && quiet_speech.detected());
                            LOGI("Assistant","Reply audio: quiet=%d gain=%.2f active=%d voiced=%d unvoiced=%d",
                                 quiet_reply_active_.load()?1:0,quiet_reply_active_.load()?0.35:1.0,
                                 quiet_speech.active_frames(),quiet_speech.voiced_frames(),quiet_speech.unvoiced_frames());
                            reply_started = true;
                            if (openai) {
                                // A new response is about to play: re-arm the barge-in gate (the
                                // latch from the previous reply must not survive the tail).
                                std::lock_guard<std::mutex> blk(barge_mu_);
                                barge_in_.reset();
                            }
                        }
                        model_audio_ms = steady_now_ms();
                        turn_closed_ms = 0;
                        set_state(AssistantState::Speaking);
                        if (quiet_reply_active_) {
                            // Change only this response, before it reaches the speaker and echo reference.
                            for (size_t i = 0; i < frames; ++i) {
                                int16_t sample = 0;
                                std::memcpy(&sample, pcm_bytes.data() + i * 2, 2);
                                sample = static_cast<int16_t>(sample * 0.35f);
                                std::memcpy(pcm_bytes.data() + i * 2, &sample, 2);
                            }
                        }
                        cb_.play_pcm(reinterpret_cast<const int16_t*>(pcm_bytes.data()), frames, rate, 1,
                                     cur_hold_id_.load());
                        std::lock_guard<std::mutex> lk(hist_mu_);
                        conversation_.audio(cur_hold_id_.load(), uint64_t(frames) * 48000 / rate);
                    }
                }
                return true;
            }
            case live::LiveEvent::Kind::ModelTextDelta: {
                const std::string& delta = ev.text;
                if (!delta.empty()) {
                    flush_live_user();
                    had_interaction = true;
                    {
                        std::lock_guard<std::mutex> lk(hist_mu_);
                        live_model_text_ += delta;
                        last_model_text_ = trim_str(live_model_text_);
                    }
                    emit_event("transcript_delta", "model", delta);
                }
                return true;
            }
            case live::LiveEvent::Kind::TurnDropped: {
                // The adapter refused to answer the committed turn (an echo of the station's
                // own reply or silence): nothing was created, the microphone stays open.
                flush_live_user();
                flush_live_model();
                model_turn_done = true;
                turn_closed_ms = 0;
                audio_sent_since_end = false;
                last_audio_end_ms = steady_now_ms();
                // Empty/echo input is not a new conversation turn. Preserve the
                // deadline anchored to playback end instead of granting another window.
                set_state(AssistantState::Listening);
                if (!ev.text.empty()) LOGI("Assistant", "OpenAI turn dropped: %s", ev.text.c_str());
                return true;
            }
            case live::LiveEvent::Kind::TurnDone: {
                {
                    std::lock_guard<std::mutex> lk(hist_mu_);
                    conversation_.complete(cur_hold_id_.load());
                }
                response_tag_open = false;
                flush_live_user();
                flush_live_model();
                model_turn_done = true;
                turn_closed_ms = 0;
                awaiting_playback_drain = !silent_turn;
                silent_turn = false;
                audio_sent_since_end = false;
                last_audio_end_ms = steady_now_ms();
                listen_idle_since = std::chrono::steady_clock::now();
                // OpenAI only: an empty reply must not keep the microphone held; the turn end
                // is also the activity confirmation (transcripts only arrive after a commit).
                if (openai) {
                    // The common completion path already reopened the mic.
                    listen_unconfirmed_since = listen_idle_since;
                    if (!ev.text.empty()) {
                        LOGW("Assistant", "OpenAI response ended: %s", ev.text.c_str());
                        std::lock_guard<std::mutex> lk(hist_mu_);
                        last_error_ = "OpenAI: ответ не получен (" + ev.text + ")";
                    }
                }
                return true;
            }
            case live::LiveEvent::Kind::Ready:
            case live::LiveEvent::Kind::Closed:
                break;
            }
            return true;
        };

        auto flush_music_speech = [&]() -> bool {
            for (const auto& ev : music_speech.release()) if (!dispatch_event_raw(ev)) return false;
            return true;
        };
        auto dispatch_music_event = [&](const live::LiveEvent& ev) -> bool {
            using Kind = live::LiveEvent::Kind;
            if (ev.kind==Kind::UserTextDelta) {
                // Gemini has no final flag; use the accumulated transcript at reply start.
                if (ev.user_text_final) music_speech.transcript(ev.text);
                if (!dispatch_event_raw(ev)) return false;
                return music_speech.holding() || flush_music_speech();
            }
            if (ev.kind==Kind::ModelTurnBegin && !openai) {
                std::lock_guard<std::mutex> lock(hist_mu_);
                if (!live_user_text_.empty()) { music_speech.reset(); music_speech.transcript(live_user_text_); }
            }
            if (ev.kind==Kind::ToolCalls) {
                music_speech.tools(ev.calls);
                if (!music_speech.holding() && !flush_music_speech()) return false;
            }
            if (ev.kind==Kind::ModelAudio || ev.kind==Kind::ModelTextDelta) {
                if (music_speech.holding()) {
                    if (music_speech.stash(ev)) return true;
                    set_error("Слишком длинный ответ перед выполнением команды", false);
                    session_done=true;
                    return false;
                }
                if (!flush_music_speech()) return false;
            }
            // A response without a tool is a question/clarification or an ordinary answer.
            if (ev.kind==Kind::TurnDone && !flush_music_speech()) return false;
            if (ev.kind==Kind::Interrupted || ev.kind==Kind::TurnDropped || ev.kind==Kind::Error)
                music_speech.discard();
            return dispatch_event_raw(ev);
        };

        auto route_short_command = [&](const std::string& text) -> bool {
            if(announcement || command_error_mode || (!cb_.short_music_command && !cb_.execute_tool)) return false;
            if(short_voice_stop(text,cfg_snap.kws_keywords)) {
                const bool stop_reply=input_interrupted_reply ||
                    (!initial_wake_command_.load() && cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active());
                flush_live_user();music_speech.discard();
                if(!stop_reply && cb_.is_alarm_ringing && cb_.is_alarm_ringing() && cb_.quick_command) {
                    cb_.quick_command({QuickCommand::AlarmStop, 0, {}});
                } else if(!stop_reply) {
                    json::Value args=json::Value::make_obj();
                    args["action"]=json::Value::make_str("stop");
                    tool_abort_.store(session_abort_.load()||name_interrupt_pending_.load());
                    tool_deadline_ms_.store(steady_now_ms()+10000);
                    const auto result=execute_search("music_control",args);
                    tool_deadline_ms_.store(0);
                    LOGI("Assistant","Transcript stop music: ok=%d",result.get("ok")&&result.get("ok")->as_bool());
                }
                LOGI("Assistant","Transcript stop target: %s",stop_reply?"assistant (music unchanged)":"music");
                stop_session(stop_reply?"transcript_stop_reply":"transcript_stop_music");
                silent_turn=true;session_done=true;return true;
            }
            input_interrupted_reply=false;
            initial_wake_command_.store(false);
            const auto volume=parse_volume_command(text,cfg_snap.kws_keywords);
            if(volume.operation!=VolumeOperation::None && cb_.execute_tool) {
                flush_live_user();music_speech.discard();
                if(cb_.clear_playback)cb_.clear_playback();
                json::Value result=json::Value::make_obj();
                const auto args=volume_command_args(volume);
                if(volume.operation==VolumeOperation::Clarify) {
                    command_error_reply="Уточни громкость: до какого процента или на сколько изменить?";
                    command_retry_requested=true;
                } else {
                    tool_abort_.store(session_abort_.load()||name_interrupt_pending_.load());
                    tool_deadline_ms_.store(steady_now_ms()+10000);
                    result=execute_search("__voice_volume",args);
                    tool_deadline_ms_.store(0);
                    if(session_abort_.load()||name_interrupt_pending_.load())return true;
                    const bool ok=result.get("ok")&&result.get("ok")->as_bool();
                    LOGI("Assistant","Transcript volume: args=%s ok=%d applied=%lld",args.dump(-1).c_str(),ok,
                        static_cast<long long>(result.get("volumePercent")?result.get("volumePercent")->as_int():-1));
                    if(!ok)command_error_reply="Не удалось изменить громкость.";
                }
                {
                    std::lock_guard<std::mutex> lock(hist_mu_);
                    live_model_text_.clear();
                    if(active_context_turn && result.get("ok"))conversation_.record_tool_receipt(active_context_turn,"local-volume",
                        ConversationContext::tool_receipt("set_volume",args,result));
                }
                // Discard the model's speculative number, audio and tool calls.
                // Success is visible on the volume OSD; only errors need speech.
                silent_turn=true;session_done=true;return true;
            }
            if(!cb_.short_music_command)return false;
            const auto command=short_music_command(text,cfg_snap.kws_keywords);
            if(command==ShortMusicCommand::None) return false;
            json::Value args=json::Value::make_obj();
            args["action"]=json::Value::make_str(short_music_action(command));
            args["dialogueContext"]=json::Value::make_bool(command_has_context);
            tool_abort_.store(session_abort_.load()||name_interrupt_pending_.load());
            tool_deadline_ms_.store(steady_now_ms()+10000);
            auto result=execute_search("__short_music",args);
            tool_deadline_ms_.store(0);
            if(session_abort_.load()||name_interrupt_pending_.load()) return true;
            if(result.get("handled") && !result.get("handled")->as_bool()) return false;
            flush_live_user();
            music_speech.discard();
            if(cb_.clear_playback)cb_.clear_playback();
            {
                std::lock_guard<std::mutex> lock(hist_mu_);
                live_model_text_.clear();
                if(active_context_turn)conversation_.record_tool_receipt(active_context_turn,"local-short",
                    ConversationContext::tool_receipt("music_control",args,result));
            }
            const bool ok=result.get("ok")&&result.get("ok")->as_bool();
            LOGI("Assistant","State-aware command: action=%s ok=%d context=%d",short_music_action(command),ok,command_has_context);
            if(!ok) command_error_reply=result.get("shortReply")?result.get("shortReply")->as_str():"Не удалось выполнить команду.";
            silent_turn=true;session_done=true;
            return true;
        };
        auto resolve_command_gate = [&]() -> bool {
            if(command_gate.resolved)return true;
            if(!command_gate.ready(openai,steady_now_ms())) {
                if(!command_gate.expired(steady_now_ms()))return true;
                command_error_reply="Не расслышала команду. Повтори, пожалуйста.";
                command_retry_requested=true;
                command_gate.reset();music_speech.discard();session_done=true;
                return false;
            }
            command_gate.resolved=true;
            if(route_short_command(command_gate.text)){command_gate.held.clear();return !session_done&&!session_abort_.load();}
            auto pending=std::move(command_gate.held);
            command_gate.bytes=0;
            for(const auto& event:pending){
                if(!dispatch_music_event(event))return false;
                if(event.kind==live::LiveEvent::Kind::TurnDone&&!openai){command_gate.reset();command_has_context=true;}
            }
            return true;
        };
        auto dispatch_event = [&](const live::LiveEvent& ev) -> bool {
            using K=live::LiveEvent::Kind;
            const bool gate_enabled=!announcement&&!command_error_mode&&(cb_.short_music_command||cb_.execute_tool)&&(!openai||cfg_snap.openai_transcription);
            if(ev.kind==K::Interrupted||ev.kind==K::TurnDropped)command_gate.reset();
            if(gate_enabled&&ev.kind==K::UserTextDelta){
                command_gate.input(ev,steady_now_ms());
                if(!dispatch_music_event(ev))return false;
                return resolve_command_gate();
            }
            if(gate_enabled&&!command_gate.resolved&&CommandTranscriptGate::output(ev.kind)){
                if(!command_gate.stash(ev,steady_now_ms())){
                    command_error_reply="Не расслышала команду. Повтори, пожалуйста.";
                    command_retry_requested=true;
                    session_done=true;return false;
                }
                return resolve_command_gate();
            }
            const bool ok=dispatch_music_event(ev);
            if(ev.kind==K::TurnDone && !openai){command_gate.reset();command_has_context=true;}
            return ok;
        };

        auto handle_server_json = [&](const std::string& raw) -> bool {
            std::vector<live::LiveEvent> events;
            if (openai) {
                if (!proto) return false;
                std::vector<std::string> tx;
                events = proto->on_server_frame(raw, steady_now_ms(), tx);
                if (!send_frames(tx)) return false;
            } else {
                events = parse_gemini_server_json(raw);
                if (events.empty()) {
                    // Legacy behaviour: only a non-JSON frame is worth a warning; valid
                    // frames without recognised fields are ignored silently.
                    json::Value probe;
                    if (!json::Parser::parse(raw, probe) || !probe.is_obj()) {
                        LOGW("Assistant", "Non-JSON server frame (%zu bytes)", raw.size());
                    }
                    return true;
                }
            }
            for (const auto& ev : events) {
                if (ev.kind == live::LiveEvent::Kind::Ready) {
                    if (setup_complete) continue; // duplicate Ready must not replay history
                    setup_complete = true;
                    if (!announcement && !command_error_mode && !replay_context.empty()) {
                        if (openai) {
                            std::vector<std::string> tx;
                            proto->restore_context(replay_context, tx);
                            if (!send_frames(tx)) return false;
                        } else {
                            const std::string seed = gemini_context_frame(replay_context);
                            if (!seed.empty() && !ws.send_text(seed)) return false;
                        }
                        LOGI("Assistant", "Conversation context restored: %zu turns", replay_context.size());
                    }
                    {
                        std::lock_guard<std::mutex> handoff(native_interrupt_mu_);
                        native_session_open_ = openai && !announcement && !command_error_mode;
                    }
                    if (src == TriggerSource::Remote && !openai) {
                        using json::Value;
                        Value ri = Value::make_obj();
                        ri["activityStart"] = Value::make_obj();
                        Value start = Value::make_obj();
                        start["realtimeInput"] = std::move(ri);
                        if (!ws.send_text(start.dump(-1))) {
                            set_error("Ошибка начала записи с пульта", false);
                            return false;
                        }
                    }
                    use_proxy_host_.store(cur_use_proxy);
                    had_interaction = (src == TriggerSource::Text) || !pending_voice_greeting.empty();
                    listen_idle_since = std::chrono::steady_clock::now();
                    listen_unconfirmed_since = listen_idle_since;
                    last_pcm_flush_tp = listen_idle_since;
                    LOGI("Assistant", "%s session ready (via=%s, voice=%s)", prov,
                         cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : "direct",
                         active_voice(cfg_snap).c_str());
                    if (!pending_voice_greeting.empty()) {
                        set_state(AssistantState::Thinking);
                        send_client_text(pending_voice_greeting);
                        pending_voice_greeting.clear();
                        if(command_error_mode || retry_prompt_active){
                            stop_after_turn=command_error_mode;
                            music_speech.allow_reply();command_gate.resolved=true;
                        }
                    } else if (src == TriggerSource::Text) {
                        set_state(AssistantState::Thinking);
                    } else {
                        set_state(AssistantState::Listening);
                    }
                    return true;
                }
                if (!dispatch_event(ev)) return false;
            }
            return true;
        };

        // A handler asked to stop: only a real protocol/send failure is fatal (an
        // aborted session or a pending reconnect is not).
        auto fail_frame = [&]() {
            if (!retry_alternate && !retry_without_search && !retry_without_affective &&
                !switch_voice_now && !switch_persona_now && !session_done && !silent_turn &&
                !session_abort_.load()) {
                // Every legacy Gemini failure called set_error() first; the OpenAI send
                // paths only return false, so report it here (set_error already put the
                // assistant back to Idle when it ran: no duplicate chime then).
                if (openai && running_.load() && state_.load() != AssistantState::Idle) {
                    set_error(std::string("Соединение с ") + prov + " потеряно", src != TriggerSource::Text);
                }
                fatal_error = true;
            }
        };

        // Protocol side of a local interruption. Gemini is interrupted by its server
        // (START_OF_ACTIVITY_INTERRUPTS); OpenAI manual turn mode needs an explicit
        // response.cancel plus truncation of the audio the user did not hear. The
        // reset block is the legacy serverContent.interrupted handler; it also clears
        // the listening timers, so a barge-in seen right before step 4 can never trip
        // the listening deadline with stale timers.
        auto run_barge_in_handler = [&]() -> bool {
            reset_after_interrupt();
            if (cb_.clear_playback) cb_.clear_playback();
            if (!openai || !proto) return true;
            if (!proto->cancel_pending()) {
                // Frames this response got written = engine total at its start + the per-tag
                // counter (the tag starts counting at the response's first written chunk).
                uint64_t written_cur = 0;
                if (cb_.played_hold_frames_48k && cur_hold_id_.load() != 0) {
                    written_cur = cb_.played_hold_frames_48k(cur_hold_id_.load());
                }
                const uint64_t written_total = cur_hold_start_48k + written_cur;
                std::vector<std::string> tx;
                proto->on_local_barge_in(written_total, cur_hold_start_48k, prev_hold_start_48k, tx,
                                         prev_hold_id != 0);
                if (!send_frames(tx)) return false;
            }
            return true;
        };

        auto poll_barge_in = [&]() -> bool {
            uint32_t full_sequence = 0;
            uint64_t full_epoch = 0;
            int64_t full_trigger_ms = 0;
            {
                std::lock_guard<std::mutex> lk(tx_mu_);
                if (setup_complete && pending_full_.active && pending_full_.published &&
                    pending_full_.sid == sid && pending_full_.epoch == full_capture_epoch_.load()) {
                    full_sequence = pending_full_.sequence;
                    full_epoch = pending_full_.epoch;
                    full_trigger_ms = pending_full_.trigger_ms;
                    pending_full_.published = false; // this worker owns the handoff
                }
            }
            if (full_sequence) {
                if (full_epoch != full_capture_epoch_.load() || session_abort_.load()) return true;
                auto advance_activity = [full_trigger_ms](std::atomic<int64_t>& stamp) {
                    auto previous = stamp.load();
                    while (previous < full_trigger_ms && !stamp.compare_exchange_weak(previous, full_trigger_ms)) {}
                };
                advance_activity(last_voice_ms_);
                advance_activity(last_speech_ms_);
                if (openai) uncommitted_speech_.store(true);
                if (openai && proto) {
                    std::vector<std::string> tx;
                    proto->clear_input_buffer(tx);
                    if (!send_frames(tx)) { invalidate_full_barge(); return false; }
                }
                if (!run_barge_in_handler()) { invalidate_full_barge(); return false; }
                {
                    std::lock_guard<std::mutex> lk(tx_mu_);
                    if (pending_full_.active && pending_full_.sid == sid &&
                        pending_full_.epoch == full_epoch && full_epoch == full_capture_epoch_.load() &&
                        !session_abort_.load() && !mic_muted_.load() && !remote_turn_.load()) {
                        tx_pcm_ = std::move(pending_full_.pcm);
                        pending_full_ = {};
                        full_protected_epoch_.store(tx_pcm_epoch_.load());
                        seen_barge_seq = full_sequence;
                    }
                }
            }
            if (!openai) return true;
            const uint32_t seq = barge_in_seq_.load();
            if (seq == seen_barge_seq) return true;
            seen_barge_seq = seq;
            // Drop old input before sending the preserved name + continuation.
            const bool named = name_interrupt_pending_.exchange(false);
            // Full-mode sequences are owned by their durable pending ticket above.
            // A cancelled ticket must never become an unowned late interruption.
            if (!named) return true;
            if (proto) {
                std::vector<std::string> tx;
                proto->clear_input_buffer(tx);
                if (!send_frames(tx)) return false;
            }
            return run_barge_in_handler();
        };

        // OpenAI adapter timers: ToolCalls after the transcript wait, cancel and response watchdogs.
        auto process_due = [&]() -> bool {
            if(!resolve_command_gate())return false;
            if (!openai || !proto) return true;
            std::vector<std::string> tx;
            auto due = proto->take_due(steady_now_ms(), tx);
            if (!send_frames(tx)) return false;
            for (const auto& ev : due) {
                if (!dispatch_event(ev)) return false;
            }
            return true;
        };

        while (running_.load() && !session_abort_.load() && !reroute_speech_.load() && ws.is_connected()) {
            // 1. Poll / read incoming frames cleanly without stalling outgoing TX
            if (!poll_barge_in()) {
                fail_frame();
                break;
            }
            WsFrame frame;
            std::string rerr;
            WsRecvStatus rst = receive_frame(frame, 20, rerr);
            while (!reroute_speech_.load()) {
                if (rst == WsRecvStatus::Frame) {
                    if (frame.opcode == 0x01 || frame.opcode == 0x02) {
                        // A barge-in that fired while this frame was already queued must be
                        // handled first, otherwise a late delta of the cancelled reply plays.
                        if (!poll_barge_in()) {
                            fail_frame();
                            break;
                        }
                        if (!handle_server_json(frame.payload)) {
                            fail_frame();
                            break;
                        }
                    }
                    // Drain any buffered decrypted frames immediately with 0ms timeout
                    rst = receive_frame(frame, 0, rerr);
                    continue;
                }
                if (rst == WsRecvStatus::Closed) {
                    std::string close_reason = (frame.payload.size() > 2) ? frame.payload.substr(2) : "";
                    if (!frame.close_reason.empty()) close_reason = frame.close_reason;
                    if (openai) {
                        const auto ei = openai_rt::classify_close(frame.close_code, close_reason, !setup_complete);
                        LOGI("Assistant", "OpenAI WebSocket closed (code=%u, reason=%s, kind=%d, fatal=%d)",
                             frame.close_code, close_reason.c_str(), static_cast<int>(ei.kind), ei.fatal ? 1 : 0);
                        if ((ei.fatal || !setup_complete) && !session_abort_.load() && running_.load()) {
                            set_error(ei.text, src != TriggerSource::Text);
                            fatal_error = true;
                        } else if (ei.kind != live::ErrorKind::None && !session_abort_.load()) {
                            LOGW("Assistant", "OpenAI close: %s", ei.detail.c_str());
                            {
                                std::lock_guard<std::mutex> lk(hist_mu_);
                                last_error_ = ei.text;
                            }
                            emit_event("error", "", ei.text);
                        }
                        session_done = true;
                        break;
                    }
                    LOGI("Assistant", "Gemini WebSocket closed cleanly (code=%u, reason=%s)",
                         frame.close_code, close_reason.c_str());
                    bool can_fallback =
                        !setup_complete && !retried_route && has_proxy_cfg &&
                        !session_abort_.load() && running_.load() &&
                        (frame.close_code == 1007 || frame.close_code == 1006 || frame.close_code == 0 ||
                         contains_ci(close_reason, "location") || contains_ci(close_reason, "region") ||
                         contains_ci(close_reason, "country"));
                    // 1007 right after a setup that carried enableAffectiveDialog: retry once
                    // without the field instead of failing the live session.
                    if (!setup_complete && affective_in_setup && !retried_affective &&
                        frame.close_code == 1007 && !session_abort_.load() && running_.load()) {
                        retried_affective = true;
                        affective_dialog_disabled_.store(true);
                        LOGW("Assistant", "Gemini 1007 with enableAffectiveDialog; retrying without it");
                        // Same route, setup without the field (works without a proxy too).
                        retry_without_affective = true;
                        break;
                    }
                    if (can_fallback) {
                        LOGW("Assistant", "Pre-setup close (code=%u) via '%s'; retrying via '%s'",
                             frame.close_code,
                             cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost,
                             !cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost);
                        retry_alternate = true;
                        break;
                    }
                    bool can_disable_search =
                        !setup_complete && !retried_search && cur_google_search &&
                        !session_abort_.load() && running_.load() &&
                        (frame.close_code == 1011 ||
                         contains_ci(close_reason, "quota") || contains_ci(close_reason, "billing") ||
                         contains_ci(close_reason, "plan"));
                    if (can_disable_search) {
                        LOGW("Assistant", "Pre-setup close (code=%u, reason=%s); retrying without googleSearch",
                             frame.close_code, close_reason.c_str());
                        retry_without_search = true;
                        break;
                    }
                    if (!setup_complete || (frame.close_code != 1000 && frame.close_code != 0)) {
                        set_error("Gemini close " + std::to_string(frame.close_code) +
                                      (close_reason.empty() ? "" : (": " + close_reason)),
                                  src != TriggerSource::Text);
                        fatal_error = true;
                    }
                    session_done = true;
                    break;
                }
                if (rst == WsRecvStatus::Error) {
                    if (!setup_complete && !retried_route && has_proxy_cfg && !session_abort_.load() && running_.load()) {
                        LOGW("Assistant", "Pre-setup WebSocket read error (%s); retrying via '%s'",
                             rerr.c_str(), !cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost);
                        retry_alternate = true;
                        break;
                    }
                    if (!session_abort_.load() && running_.load()) {
                        set_error("WebSocket чтение: " + (openai ? openai_rt::scrub_secrets(rerr) : rerr),
                                  src != TriggerSource::Text);
                        fatal_error = true;
                    }
                    break;
                }
                break; // Timeout
            }
            if (!reroute_speech_ && !fatal_error && !retry_alternate && !retry_without_search && !retry_without_affective &&
                !switch_voice_now && !switch_persona_now && !session_done &&
                (!poll_barge_in() || !process_due())) {
                fail_frame();
            }
            if (reroute_speech_ || fatal_error || retry_alternate || retry_without_search || retry_without_affective ||
                switch_voice_now || switch_persona_now || session_done || session_abort_.load() ||
                !ws.is_connected()) break;

            auto now = std::chrono::steady_clock::now();

            if (!setup_complete) {
                if (now >= setup_deadline_tp) {
                    if (!retried_route && has_proxy_cfg && running_.load() && !session_abort_.load()) {
                        LOGW("Assistant", "setupComplete timeout via '%s'; retrying via '%s'",
                             cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost,
                             !cur_use_proxy ? cfg_snap.gemini_proxy_host.c_str() : kGeminiHost);
                        retry_alternate = true;
                    } else {
                        set_error(openai ? "Таймаут готовности сессии OpenAI (session.updated)"
                                         : "Таймаут setupComplete от Gemini Live",
                                  src != TriggerSource::Text);
                        fatal_error = true;
                    }
                    break;
                }
                continue;
            }

            // 2. Send pending text turns (initial UI text prompt or mid-session text turn)
            while (true) {
                std::string t;
                {
                    std::lock_guard<std::mutex> lk(tx_mu_);
                    if (tx_texts_.empty()) break;
                    t = std::move(tx_texts_.front());
                    tx_texts_.pop_front();
                }
                const bool service_text = initial_service_text_pending;
                initial_service_text_pending = false;
                model_turn_done = false;
                awaiting_playback_drain = false;
                self_stop_requested = !service_text && is_assistant_stop_request(utf8_to_lower_ru(trim_str(t)));
                if (self_stop_requested) stop_after_turn = true;
                if (openai) {
                    // Gemini interrupts the current generation on clientContent; OpenAI has to be
                    // told: cancel the speaking response (truncate its unplayed audio) and drop the
                    // half-recorded user turn so the text prompt is what gets answered.
                    if (proto && (proto->response_active() || proto->cancel_pending())) {
                        if (!run_barge_in_handler()) {
                            fail_frame();
                            break;
                        }
                    } else if (proto && proto->appended()) {
                        std::vector<std::string> tx;
                        proto->clear_input_buffer(tx);
                        if (!send_frames(tx)) {
                            fail_frame();
                            break;
                        }
                    }
                    audio_sent_since_end = false;
                }
                {std::lock_guard<std::mutex> lock(hist_mu_);command_has_context=!conversation_.snapshot().empty();}
                command_gate.reset();command_gate.resolved=true;
                if (!announcement && !service_text) {
                    std::lock_guard<std::mutex> hlk(hist_mu_);
                    pending_context_receipts.clear();
                    active_context_turn = conversation_.append("user", t);
                }
                set_state(AssistantState::Thinking);
                if (!service_text) search_question = t;
                if (!service_text && route_short_command(t)) break;
                if (!send_client_text(t)) {
                    set_error(std::string("Ошибка отправки текста в ") + prov + " Live", src != TriggerSource::Text);
                    fatal_error = true;
                    break;
                }
            }
            if (fatal_error || session_done) break;

            // 3. Send buffered 16 kHz PCM audio (chunked in ~100 ms frames)
            bool speaking_now = (cb_.is_playback_or_tail_active && cb_.is_playback_or_tail_active());
            // After the client closes the turn, hold the mic back until the model starts
            // answering (or completes/interrupts the turn): extra noise and a second
            // audioStreamEnd in that gap would cut off the just-started generation. Real
            // user speech newer than the close still goes through immediately.
            const bool waiting_reply = turn_closed_ms > 0 && model_audio_ms < turn_closed_ms &&
                                      last_voice_ms_.load() <= turn_closed_ms;
            if (waiting_reply) {
                std::lock_guard<std::mutex> lk(tx_mu_);
                if (!pending_full_.active && full_protected_epoch_.load() == 0) tx_pcm_.clear();
            }
            if (!routed_text && !announcement && !command_error_mode && !(src == TriggerSource::Text && !had_interaction) && !waiting_reply) {
                std::vector<int16_t> pcm_batch;
                uint64_t batch_epoch = 0;
                {
                    std::lock_guard<std::mutex> lk(tx_mu_);
                    bool time_due = !tx_pcm_.empty() &&
                                    (now - last_pcm_flush_tp >= std::chrono::milliseconds(110));
                    if (!pending_full_.active && (tx_pcm_.size() >= kTxChunkSamples || time_due)) {
                        batch_epoch = tx_pcm_epoch_.load();
                        pcm_batch.swap(tx_pcm_);
                        last_pcm_flush_tp = now;
                    }
                }
                if (!pcm_batch.empty()) {
                    if (cfg_snap.quiet_whisper_reply && !reply_started && !speaking_now &&
                        !remote_turn_ && src != TriggerSource::Text) {
                        quiet_speech.observe(pcm_batch.data(), pcm_batch.size(),
                                             last_noise_rms_.load(std::memory_order_relaxed));
                    }
                    size_t off = 0;
                    while (off < pcm_batch.size()) {
                        if (batch_epoch != tx_pcm_epoch_.load() || session_abort_.load() || mic_muted_.load()) break;
                        size_t n = std::min(kTxChunkSamples, pcm_batch.size() - off);
                        if (!send_audio_pcm(pcm_batch.data() + off, n)) {
                            if (cur_use_proxy && !session_abort_.load()) invalidate_proxy_selection(cfg_snap.gemini_proxy_host);
                            set_error(std::string("Ошибка отправки аудио в ") + prov + " Live", src != TriggerSource::Text);
                            fatal_error = true;
                            break;
                        }
                        off += n;
                    }
                    if (fatal_error) break;
                    if (off > 0) audio_sent_since_end = true;
                }
                if (src != TriggerSource::Remote && !remote_turn_.load()) {
                    const int64_t now_ms = steady_now_ms();
                    // Base audioStreamEnd strictly on local acoustic voice end rather than
                    // delayed inputTranscription RTT so client turn closure always leads server VAD.
                    const int64_t activity_ms = last_voice_ms_.load();
                    if (should_send_audio_stream_end(audio_sent_since_end,
                                                     state_.load() == AssistantState::Listening,
                                                     speaking_now,
                                                     activity_ms,
                                                     last_audio_end_ms,
                                                     model_audio_ms,
                                                     now_ms,
                                                     cfg_snap.vad_silence_ms)) {
                        // Manual turn mode has no server VAD to swallow a noise-triggered end
                        // (Gemini's server decides there was no speech; OpenAI would answer the
                        // previous turn again): commit only when real speech (>= 200 ms in a row)
                        // reached the mic since the last commit, otherwise drop what collected.
                        const bool speech_evidence = !openai || uncommitted_speech_.load();
                        if (!speech_evidence) {
                            if (proto && proto->appended_ms() > 2000) {
                                std::vector<std::string> tx;
                                proto->clear_input_buffer(tx);
                                if (!send_frames(tx)) {
                                    set_error(std::string("Ошибка очистки буфера ") + prov, src != TriggerSource::Text);
                                    fatal_error = true;
                                    break;
                                }
                            }
                            last_audio_end_ms = now_ms; // re-arm: no new end until fresh activity
                        } else if (send_audio_stream_end()) {
                            full_protected_epoch_.store(0);
                            if (openai && proto && proto->appended()) {
                                // The adapter refused the commit (under 100 ms reached the buffer):
                                // nothing would ever answer, so this was not a turn.
                                std::vector<std::string> tx;
                                proto->clear_input_buffer(tx);
                                if (!send_frames(tx)) {
                                    set_error(std::string("Ошибка очистки буфера ") + prov, src != TriggerSource::Text);
                                    fatal_error = true;
                                    break;
                                }
                                last_audio_end_ms = now_ms;
                                uncommitted_speech_.store(false);
                            } else {
                                last_audio_end_ms = now_ms;
                                turn_closed_ms = now_ms;
                                audio_sent_since_end = false;
                                uncommitted_speech_.store(false);
                                if (openai) {
                                    listen_unconfirmed_since = std::chrono::steady_clock::now();
                                    set_state(AssistantState::Thinking);
                                }
                            }
                        } else {
                            set_error(std::string("Ошибка закрытия аудиопотока ") + prov + " Live", src != TriggerSource::Text);
                            fatal_error = true;
                            break;
                        }
                    }
                }
                bool send_remote_end = false;
                {
                    std::lock_guard<std::mutex> lk(tx_mu_);
                    if (tx_pcm_.empty() && remote_end_pending_.exchange(false)) send_remote_end = true;
                }
                if (send_remote_end) {
                    bool sent = false;
                    if (openai) {
                        // Remote push-to-talk: the buffered speech is one user turn.
                        std::vector<std::string> tx;
                        music_speech.reset();
                        if (proto) proto->end_turn(tx);
                        if (!tx.empty()) begin_context_input();
                        if (tx.empty()) {
                            // Under 100 ms of audio the server refuses the commit: an accidental
                            // tap, not a turn (nothing would ever answer).
                            LOGI("Assistant", "Remote turn too short to commit, closing session");
                            if (proto) proto->clear_input_buffer(tx);
                            if (!send_frames(tx)) {
                                set_error("Ошибка завершения записи с пульта", false);
                                fatal_error = true;
                            } else {
                                session_done = true;
                            }
                            break;
                        }
                        sent = proto && send_frames(tx);
                    } else {
                        using json::Value;
                        Value ri = Value::make_obj();
                        ri["activityEnd"] = Value::make_obj();
                        Value msg = Value::make_obj();
                        msg["realtimeInput"] = std::move(ri);
                        sent = ws.send_text(msg.dump(-1));
                    }
                    if (!sent) {
                        set_error("Ошибка завершения записи с пульта", false);
                        fatal_error = true;
                        break;
                    }
                    uncommitted_speech_.store(false);
                    stop_after_turn = true;
                    set_state(AssistantState::Thinking);
                }
            }

            // 4. Transition Speaking -> Listening / End once speaker finishes playing
            // The mic thread may have flagged a barge-in after the drain block above: handle it
            // here so this iteration's deadline check runs with fresh timers (all backends).
            if (!poll_barge_in()) {
                fail_frame();
                break;
            }
            if (awaiting_playback_drain) {
                if (!speaking_now) {
                    awaiting_playback_drain = false;
                    quiet_reply_active_.store(false);
                    quiet_speech = {};
                    reply_started = false;
                    if(retry_prompt_active) {
                        retry_prompt_active=false;
                        LOGI("Assistant","Retry prompt finished: opening follow-up (%ds)",cfg_snap.follow_up_sec);
                    }
                    if (routed_text || stop_after_turn || go_away_received || cfg_snap.follow_up_sec <= 0) {
                        LOGI("Assistant", "Session complete after turn (stop=%d, goAway=%d)",
                             stop_after_turn ? 1 : 0, go_away_received ? 1 : 0);
                        session_done = true;
                        break;
                    }
                    if (openai && proto) {
                        turn_closed_ms = 0; // previous input has already been answered
                        // Input hygiene: speech that reached the mic while the model was speaking
                        // (or while tools ran) is the user's next turn once it has been silent for
                        // 600 ms; otherwise the noise captured during the reply is dropped. With
                        // barge-in off the gate dropped that speech before it reached the buffer:
                        // a few leftover ms are not a turn.
                        if (uncommitted_speech_.load() && proto->appended_ms() >= 200) {
                            const int64_t since_speech_ms = steady_now_ms() - last_speech_ms_.load();
                            if (since_speech_ms >= 600) {
                                std::vector<std::string> tx;
                                music_speech.reset();
                                proto->end_turn(tx, cfg_snap.openai_transcription);
                                if (!tx.empty()) begin_context_input();
                                if (!send_frames(tx)) {
                                    fail_frame();
                                    break;
                                }
                                uncommitted_speech_.store(false);
                                turn_closed_ms = steady_now_ms();
                                audio_sent_since_end = false;
                            }
                        } else {
                            uncommitted_speech_.store(false);
                            if (proto->appended()) {
                                std::vector<std::string> tx;
                                proto->clear_input_buffer(tx);
                                if (!send_frames(tx)) {
                                    fail_frame();
                                    break;
                                }
                            }
                        }
                    }
                    if (openai) {
                        // Tuning aid: the echo gain learned during this reply (mic raw rms per
                        // reference rms); a user must exceed kExcess x gain x reference_peak.
                        std::lock_guard<std::mutex> elk(echo_mu_);
                        if (echo_tracker_.gain > 0.0f) {
                            LOGI("Assistant", "Echo tracker after reply: gain=%.4f ref_peak=%.0f "
                                              "(near-end needs raw >= %.0f, learned=%d)",
                                 echo_tracker_.gain, echo_tracker_.reference_peak(),
                                 EchoTracker::kExcess * echo_tracker_.gain * echo_tracker_.reference_peak(),
                                 echo_tracker_.learned);
                        }
                    }
                    listen_idle_since = now;
                    listen_unconfirmed_since = now;
                    {
                        std::lock_guard<std::mutex> blk(barge_mu_);
                        barge_in_.reset();
                    }
                    {
                        std::lock_guard<std::mutex> plk(pre_mu_);
                        pre_head_ = 0;
                        pre_count_ = 0;
                    }
                    {
                        std::lock_guard<std::mutex> tlk(tx_mu_);
                        if (!pending_full_.active && full_protected_epoch_.load() == 0) tx_pcm_.clear();
                    }
                    initial_speech_ms = last_speech_ms_.load();
                    initial_voice_ms = last_voice_ms_.load();
                    set_state(openai && turn_closed_ms > 0 ? AssistantState::Thinking : AssistantState::Listening);
                } else {
                    listen_idle_since = now;
                }
            } else if (state_.load() == AssistantState::Listening) {
                const int64_t cur_speech_ms = last_speech_ms_.load();
                const int64_t cur_voice_ms = last_voice_ms_.load();
                const int64_t now_ms = steady_now_ms();
                if (!speaking_now && (cur_speech_ms > initial_speech_ms || (!openai && cur_voice_ms > initial_voice_ms))) {
                    initial_speech_ms = std::max(initial_speech_ms, cur_speech_ms);
                    initial_voice_ms = std::max(initial_voice_ms, cur_voice_ms);
                    listen_idle_since = now;
                    // Energy alone must never renew the absolute follow-up window.
                    // A pending utterance gets bounded time to finish below.
                }
                const bool recent_speech = (cur_speech_ms > 0 && (now_ms - cur_speech_ms) <= 3000) ||
                                           (cur_voice_ms > 0 && (now_ms - cur_voice_ms) <= 3000);
                const bool awaiting_model = turn_closed_ms > 0 && model_audio_ms < turn_closed_ms &&
                                           (now_ms - turn_closed_ms) <= 8000;
                const bool listen_expired = openai
                    ? openai_listening_deadline_expired(now - listen_idle_since, now - listen_unconfirmed_since,
                                                       cfg_snap.follow_up_sec, had_interaction,
                                                       uncommitted_speech_.load())
                    : listening_deadline_expired(now - listen_idle_since, now - listen_unconfirmed_since,
                                                 cfg_snap.follow_up_sec, had_interaction,
                                                 !speaking_now && (recent_speech || awaiting_model));
                if (!remote_recording_.load() && listen_expired) {
                    LOGI("Assistant", "Listening timeout (idle=%llds, unconfirmed=%llds), closing session",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - listen_idle_since).count()),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - listen_unconfirmed_since).count()));
                    session_done = true;
                    break;
                }
            }

            if (now - session_start_tp >= std::chrono::seconds(std::max(15, cfg_snap.max_session_sec))) {
                LOGI("Assistant", "Reached maxSessionSec (%ds), closing session", cfg_snap.max_session_sec);
                session_done = true;
                break;
            }
            // OpenAI sessions expire server-side after 60 min: leave before the server drops the socket.
            if (openai && proto && proto->expires_at() != 0 && std::time(nullptr) >= proto->expires_at() - 5) {
                LOGI("Assistant", "OpenAI session expires_at reached, closing session");
                session_done = true;
                break;
            }
        }

        if (reroute_speech_) break;
        bool name_at_close = false;
        {
            std::lock_guard<std::mutex> handoff(native_interrupt_mu_);
            native_session_open_ = false;
            name_at_close = name_interrupt_pending_.exchange(false);
        }
        if (name_at_close && running_.load() && !session_abort_.load()) {
            // A name raced a timeout/close after the last poll. Keep its captured
            // audio and restore the context on a fresh transport instead of losing it.
            flush_live_user();
            flush_live_model();
            interrupt_context();
            replay_context = snapshot_context();
            seen_barge_seq = barge_in_seq_.load();
            ws.close();
            fatal_error = false;
            continue;
        }
        if(!command_error_reply.empty() && running_.load() && !session_abort_.load()) {
            pending_voice_greeting="Произнеси дословно: «"+command_error_reply+"»";
            command_error_reply.clear();
            // A request to repeat is a normal live dialogue: keep capture,
            // configured-name interruption and the following user's tool access.
            // Terminal errors retain their previous announcement-only behavior.
            retry_prompt_active=command_retry_requested;
            command_error_mode=!command_retry_requested;
            command_retry_requested=false;
            replay_context.clear();search_frames.clear();search_frame_bytes=0;
            music_speech.reset();command_gate.reset();
            {std::lock_guard<std::mutex> lock(tx_mu_);tx_pcm_.clear();}
            ws.close();fatal_error=false;continue;
        }
        if ((switch_voice_now || switch_persona_now) && running_.load() && !session_abort_.load()) {
            flush_live_user();
            flush_live_model();
            interrupt_context();
            replay_context = snapshot_context();
            LOGI("Assistant", "Reconnecting WebSocket cleanly for live voice/persona change...");
            if (ws.is_connected()) ws.send_close(1000);
            ws.close();
            {
                std::lock_guard<std::mutex> lk(cfg_mu_);
                if (!cfg_.enabled || cfg_.mode != cfg_snap.mode || active_api_key(cfg_).empty() ||
                    (!openai && (cfg_.routing != cfg_snap.routing || cfg_.listener != cfg_snap.listener))) break;
                cfg_snap = cfg_;
            }
            cfg_snap = apply_session_profile(cfg_snap, announcement, style);
            AssistantProfile prof;
            bool prof_active = false;
            std::string prof_greeting;
            if (profile_switch) {
                std::lock_guard<std::mutex> lk(profile_mu_);
                prof_active = profile_override_active_;
                if (prof_active) prof = profile_override_;
                prof_greeting.swap(pending_persona_greeting_);
            }
            if (profile_switch && prof_active) {
                pending_voice_greeting =
                    "[Системное событие] Персонаж сменён: теперь ты — «" + prof.name + "». " +
                    (prof_greeting.empty()
                         ? std::string("Коротко поприветствуй пользователя одной фразой в новом образе.")
                         : "Поприветствуй пользователя в новом образе одной фразой, близко к этой: " + prof_greeting);
            } else if (profile_switch) {
                pending_voice_greeting =
                    "[Системное событие] Персонаж выключен, ты снова «" + cfg_snap.name +
                    "». Коротко подтверди это пользователю 1 фразой.";
            } else if (switch_voice_now && switch_persona_now) {
                pending_voice_greeting =
                    "[Системное событие] Имя ассистента изменено на «" + cfg_snap.name +
                    "», а голос переключён на " + active_voice(cfg_snap) +
                    ". Подтверди это пользователю 1–2 короткими фразами.";
            } else if (switch_persona_now) {
                pending_voice_greeting =
                    "[Системное событие] Имя ассистента изменено на «" + cfg_snap.name +
                    "» (ключевое слово отклика: «" + cfg_snap.kws_keywords +
                    "»). Коротко подтверди смену имени пользователю 1 фразой.";
            } else {
                pending_voice_greeting =
                    "[Системное событие] Голос ассистента только что переключён на " + active_voice(cfg_snap) +
                    ". Подтверди смену голоса пользователю 1–2 короткими фразами этим новым голосом.";
            }
            fatal_error = false;
            retried_route = false;
            continue;
        }
        if (retry_without_affective && running_.load() && !session_abort_.load()) {
            // affective_dialog_disabled_ is set, so the next setup omits enableAffectiveDialog.
            ws.close();
            continue;
        }
        if (retry_alternate && !retried_route && has_proxy_cfg && running_.load() && !session_abort_.load()) {
            ws.close();
            retried_route = true;
            cur_use_proxy = !cur_use_proxy;
            continue;
        }
        if (retry_without_search && !retried_search && cur_google_search && running_.load() && !session_abort_.load()) {
            ws.close();
            if (cur_use_proxy) use_proxy_host_.store(true);
            search_quota_unsupported_.store(true);
            retried_search = true;
            cur_google_search = false;
            continue;
        }
        break;
    }

    flush_live_user();
    flush_live_model();

    if (ws.is_connected()) {
        ws.send_close(1000);
    }
    if (openai && proto) {
        // Keep the last session's counters for the status JSON (usage, truncations, pings).
        std::lock_guard<std::mutex> dlk(diag_mu_);
        const auto& d = proto->diag();
        last_openai_diag_.responses = d.responses;
        last_openai_diag_.tool_calls = d.tool_calls;
        last_openai_diag_.barges = d.barges;
        last_openai_diag_.truncates = d.truncates;
        last_openai_diag_.gated_turns = d.gated_turns;
        last_openai_diag_.dropped_echo = d.dropped_echo;
        last_openai_diag_.dropped_empty = d.dropped_empty;
        last_openai_diag_.last_usage_total = d.last_usage_total;
        last_openai_diag_.last_usage_cached = d.last_usage_cached;
        last_openai_diag_.last_truncate_played_ms = d.last_truncate_played_ms;
        last_openai_diag_.last_truncate_received_ms = d.last_truncate_received_ms;
        last_openai_diag_.last_truncate_end_ms = d.last_truncate_end_ms;
        last_openai_diag_.last_rate_limits = d.last_rate_limits;
        last_openai_diag_.last_error_kind = d.last_error_kind;
        last_openai_diag_.ping_count = ws.ping_count();
        last_openai_diag_.last_ping_ms = ws.last_ping_ms();
        if (d.gated_turns != 0) {
            LOGI("Assistant", "OpenAI transcript gate: barge-in turns=%llu dropped as echo=%llu dropped as empty=%llu",
                 static_cast<unsigned long long>(d.gated_turns), static_cast<unsigned long long>(d.dropped_echo),
                 static_cast<unsigned long long>(d.dropped_empty));
        }
        if (d.truncates != 0) {
            LOGI("Assistant", "OpenAI session diag: responses=%llu toolCalls=%llu barges=%llu truncates=%llu "
                              "lastTruncate played=%lldms received=%lldms end=%lldms pings=%u",
                 static_cast<unsigned long long>(d.responses), static_cast<unsigned long long>(d.tool_calls),
                 static_cast<unsigned long long>(d.barges), static_cast<unsigned long long>(d.truncates),
                 static_cast<long long>(d.last_truncate_played_ms), static_cast<long long>(d.last_truncate_received_ms),
                 static_cast<long long>(d.last_truncate_end_ms), ws.ping_count());
        }
    }
    ws.close();
    cleanup_watcher();
    initial_wake_command_.store(false);
    invalidate_full_barge();

    remote_recording_.store(false);
    remote_end_pending_.store(false);
    remote_turn_.store(false);
    quiet_reply_active_.store(false);

    if (reroute_speech_) {
        if (cb_.clear_playback) cb_.clear_playback();
        return;
    }
    if (!preserve_dialogue_on_exit_.load()) {
        std::lock_guard<std::mutex> lock(hist_mu_);
        conversation_.clear(); // UI audit history is not supplied to the model.
        live_user_text_.clear(); live_model_text_.clear();
        last_user_text_.clear(); last_model_text_.clear();
        LOGI("Assistant", "Dialogue history cleared at session end");
    }
    if (!fatal_error) {
        set_state(AssistantState::Idle);
    }

    // Small suppression guard so trailing acoustic room reverb cannot re-trigger "алиса"
    wake_suppress_until_ms_.store(steady_now_ms() + 800);
    wake_word_.set_paused(mic_muted_.load());
    LOGI("Assistant", "Session #%llu ended cleanly", static_cast<unsigned long long>(sid));
}

json::Value AssistantManager::get_status_json() {
    using json::Value;
    Value obj = Value::make_obj();
    obj["state"] = Value::make_str(state_str(state_.load()));
    obj["active"] = Value::make_bool(is_active());
    obj["micMuted"] = Value::make_bool(mic_muted_.load());
    obj["quietReplyActive"] = Value::make_bool(quiet_reply_active_.load());
    {
        bool sp_enabled = true;
        {
            std::lock_guard<std::mutex> clk(cfg_mu_);
            sp_enabled = cfg_.speaker_recognition;
        }
        SpeakerProfileSnapshot sp_snap;
        {
            std::lock_guard<std::mutex> slk(speaker_mu_);
            sp_snap = speaker_classifier_.snapshot();
        }
        Value sp = Value::make_obj();
        sp["enabled"] = Value::make_bool(sp_enabled);
        sp["category"] = Value::make_str(sp_enabled ? speaker_category_key(sp_snap.category) : "unknown");
        sp["labelRu"] = Value::make_str(sp_enabled ? speaker_category_ru(sp_snap.category) : "выкл");
        sp["pitchHz"] = Value::make_int(static_cast<int>(std::lround(sp_snap.pitch_hz)));
        sp["confidence"] = Value::make_num(sp_snap.confidence);
        sp["voicedFrames"] = Value::make_int(sp_snap.voiced_frames);
        obj["speakerProfile"] = std::move(sp);
    }
    Value remote_mic = Value::make_obj();
    remote_mic["recording"] = Value::make_bool(remote_recording_.load());
    remote_mic["samples"] = Value::make_int(static_cast<int64_t>(remote_samples_.load()));
    obj["remoteMic"] = std::move(remote_mic);
    obj["sessionsCount"] = Value::make_int(static_cast<int64_t>(sessions_count_.load()));

    AssistantConfig c;
    {
        std::lock_guard<std::mutex> lk(cfg_mu_);
        c = cfg_;
    }

    Value ww = wake_word_.get_status_json();
    ww["recoveredDetections"] = Value::make_int(static_cast<int64_t>(recovered_wakes_.load()));
    const bool alisa_cfg = is_alisa_name(c.name);
    const bool stock_active = is_stock_wake_active(c);
    ww["engine"] = Value::make_str(stock_active ? "stock" : "kws");
    if (alisa_cfg) {
        const size_t active = stock_phrase_index(c);
        Value available = Value::make_arr();
        if (stock_alisa_available()) available.push(Value::make_str("\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0"));
        if (stock_yandex_available()) available.push(Value::make_str("\xD1\x8F\xD0\xBD\xD0\xB4\xD0\xB5\xD0\xBA\xD1\x81"));
        ww["availablePhrases"] = std::move(available);
        ww["stockFallback"] = Value::make_bool(stock_fallback_to_kws_.load(std::memory_order_relaxed));
        if (stock_active) {
            const bool stock_ready = stock_ready_.load(std::memory_order_relaxed);
            ww["ready"] = Value::make_bool(stock_ready);
            ww["paused"] = Value::make_bool(mic_muted_.load());
            ww["status"] = Value::make_str(stock_ready ? "stock_listening" : "stock_waiting");
            ww["detections"] = Value::make_int(
                static_cast<int64_t>(stock_wake_detections_.load(std::memory_order_relaxed)));
            const char* active_phrase = active == 1 ? "\xD1\x8F\xD0\xBD\xD0\xB4\xD0\xB5\xD0\xBA\xD1\x81"
                                                    : "\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0";
            ww["phrase"] = Value::make_str(active_phrase);
            Value phrases = Value::make_arr();
            phrases.push(Value::make_str(active_phrase));
            ww["phrases"] = std::move(phrases);
        }
    }
    obj["wakeWord"] = std::move(ww);

    obj["enabled"] = Value::make_bool(c.enabled);
    obj["mode"] = Value::make_str(c.mode);
    obj["quickCommandsReady"] = Value::make_bool(c.enabled && c.quick_commands && is_voice_mode(c.mode) &&
        wake_word_.is_ready() && local_asr_ready_);
    obj["provider"] = Value::make_str(c.mode);
    obj["model"] = Value::make_str(active_model(c));
    obj["profileOverride"] = get_profile_override_json();
    obj["voiceName"] = Value::make_str(active_voice(c));
    obj["proxyHost"] = Value::make_str(uses_openai(c) ? c.openai_proxy_host : c.gemini_proxy_host);
    obj["proxyActive"] = Value::make_bool(use_proxy_host_.load() &&
                                          !(uses_openai(c) ? c.openai_proxy_host : c.gemini_proxy_host).empty());
    obj["hasApiKey"] = Value::make_bool(!active_api_key(c).empty());
    {
        // Voice catalogue of the active backend plus one entry per backend, so the
        // Web UI and the launcher stop hard-coding provider voices and labels.
        const char* provider = uses_openai(c) ? "openai" : "gemini";
        auto voices_json = [&](const char* p) {
            Value arr = Value::make_arr();
            for (const auto& v : voices_for(p)) {
                Value o = Value::make_obj();
                o["id"] = Value::make_str(v.id);
                o["label"] = Value::make_str(v.label_ru);
                o["gender"] = Value::make_str(v.gender);
                o["default"] = Value::make_bool(std::strcmp(v.id, default_voice(p)) == 0);
                arr.push(std::move(o));
            }
            return arr;
        };
        obj["voices"] = voices_json(provider);
        const std::string& voice = active_voice(c);
        std::string gender = "female";
        for (const auto& v : voices_for(provider)) {
            if (voice == v.id) gender = v.gender;
        }
        obj["voiceGender"] = Value::make_str(gender);

        Value providers = Value::make_arr();
        {
            Value g = Value::make_obj();
            g["id"] = Value::make_str("gemini");
            g["label"] = Value::make_str("Gemini Live");
            Value gm = Value::make_arr();
            gm.push(Value::make_str("gemini-3.8-live"));
            g["models"] = std::move(gm);
            g["defaultModel"] = Value::make_str("gemini-3.8-live");
            g["defaultVoice"] = Value::make_str(default_voice("gemini"));
            g["keyLabel"] = Value::make_str("Gemini API Key");
            g["keyPlaceholder"] = Value::make_str("AIza... или AQ.Ab8...");
            g["keySet"] = Value::make_bool(!c.gemini_api_key.empty());
            g["routeLabel"] = Value::make_str("Соединение с Gemini");
            g["routeSupported"] = Value::make_bool(true);
            g["routeHint"] = Value::make_str("smart-auto — автоматический выбор адреса через Smart DNS. Можно указать свой сервер; пустое поле отключает запасной маршрут.");
            g["warning"] = Value::make_str("");
            g["voices"] = voices_json("gemini");
            providers.push(std::move(g));

            Value o = Value::make_obj();
            o["id"] = Value::make_str("openai");
            o["label"] = Value::make_str("ChatGPT (OpenAI Realtime)");
            Value om = Value::make_arr();
            om.push(Value::make_str(openai_rt::kDefaultModel));
            om.push(Value::make_str("gpt-realtime-2.1"));
            o["models"] = std::move(om);
            o["defaultModel"] = Value::make_str(openai_rt::kDefaultModel);
            o["defaultVoice"] = Value::make_str(default_voice("openai"));
            o["keyLabel"] = Value::make_str("OpenAI API Key");
            o["keyPlaceholder"] = Value::make_str("sk-proj-...");
            o["keySet"] = Value::make_bool(!c.openai_api_key.empty());
            o["routeLabel"] = Value::make_str("Соединение с OpenAI (свой SNI-прокси)");
            o["routeSupported"] = Value::make_bool(false); // until proxy_selector learns a target host
            o["routeHint"] = Value::make_str("");
            o["warning"] = Value::make_str("Доступ к OpenAI через VPN формально нарушает его условия — в августе 2026 массово блокировали аккаунты. Продолжайте на свой риск.");
            o["voices"] = voices_json("openai");
            providers.push(std::move(o));
        }
        obj["providers"] = std::move(providers);
    }
    {
        // Last OpenAI session diagnostics (empty counters until the first session).
        std::lock_guard<std::mutex> dlk(diag_mu_);
        Value diag = Value::make_obj();
        diag["responses"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.responses));
        diag["toolCalls"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.tool_calls));
        diag["bargeIns"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.barges));
        diag["truncates"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.truncates));
        diag["gatedTurns"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.gated_turns));
        diag["droppedEcho"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.dropped_echo));
        diag["droppedEmpty"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.dropped_empty));
        diag["lastUsageTotalTokens"] = Value::make_int(last_openai_diag_.last_usage_total);
        diag["lastUsageCachedTokens"] = Value::make_int(last_openai_diag_.last_usage_cached);
        Value tr = Value::make_obj();
        tr["playedMs"] = Value::make_int(last_openai_diag_.last_truncate_played_ms);
        tr["receivedMs"] = Value::make_int(last_openai_diag_.last_truncate_received_ms);
        tr["audioEndMs"] = Value::make_int(last_openai_diag_.last_truncate_end_ms);
        diag["lastTruncate"] = std::move(tr);
        diag["pingCount"] = Value::make_int(static_cast<int64_t>(last_openai_diag_.ping_count));
        diag["lastPingMs"] = Value::make_int(last_openai_diag_.last_ping_ms);
        diag["lastRateLimits"] = Value::make_str(last_openai_diag_.last_rate_limits);
        diag["lastErrorKind"] = Value::make_str(last_openai_diag_.last_error_kind);
        obj["diag"] = std::move(diag);
    }
    obj["localReady"] = Value::make_bool(local_asr_.is_ready());
    obj["routing"] = Value::make_str(uses_openai(c) ? "live" : c.routing);
    obj["pcConfigured"] = Value::make_bool(local_voice::valid_pc(c.pc_address) && !c.pc_model.empty());
    obj["agentMode"] = Value::make_bool(c.agent_mode);

    Value hist = Value::make_arr();
    {
        std::lock_guard<std::mutex> lk(hist_mu_);
        obj["conversationContextTurns"] = Value::make_int(conversation_.snapshot().size());
        obj["conversationContextBytes"] = Value::make_int(conversation_.bytes());
        obj["lastError"] = Value::make_str(last_error_);
        obj["lastRoute"] = Value::make_str(last_route_);
        obj["lastTrigger"] = Value::make_str(last_trigger_reason_);
        obj["liveUserText"] = Value::make_str(live_user_text_);
        obj["liveModelText"] = Value::make_str(live_model_text_);
        obj["lastUserText"] = Value::make_str(last_user_text_);
        obj["lastModelText"] = Value::make_str(last_model_text_);
        for (const auto& h : history_) {
            Value item = Value::make_obj();
            item["role"] = Value::make_str(h.role);
            item["text"] = Value::make_str(h.text);
            item["ts"] = Value::make_str(h.ts);
            hist.push(std::move(item));
        }
    }
    obj["history"] = std::move(hist);
    return obj;
}

} // namespace openstation
