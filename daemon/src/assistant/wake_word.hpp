#pragma once

#include "utils/json_min.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace openstation {

struct WakeWordSettings {
    bool enabled = true;
    bool kws_enabled = true;
    std::string keywords = "\xE2\x96\x81\xD0\xB0 \xD0\xBB\xD0\xB8 \xD1\x81\xD0\xB0 @\xD0\xB0\xD0\xBB\xD0\xB8\xD1\x81\xD0\xB0";
    float threshold = 0.20f;
    // Separate graph for the brief stop continuation after a name interruption.
    // The model is shared; no additional inference engine is loaded.
    std::string stop_keywords;
    float score = 1.5f;
    int num_threads = 1;
    int mic_sensitivity = 85;
    bool quick_commands = false;
};

class WakeWordEngine {
public:
    using WakeCallback = std::function<void(const std::string& keyword)>;
    using QuickCallback = std::function<void(const std::vector<int16_t>&, uint64_t end_sample)>;

    WakeWordEngine() = default;
    ~WakeWordEngine();

    bool start(const WakeWordSettings& settings, WakeCallback cb, QuickCallback quick_cb = {});
    void stop();
    void restart(const WakeWordSettings& settings);

    void update_settings(const WakeWordSettings& settings);
    void set_paused(bool paused);
    bool is_paused() const { return paused_.load(); }
    bool is_ready() const { return ready_.load(); }

    void feed_audio_16k(const int16_t* samples, size_t count, float noise_rms, bool during_reply, uint64_t end_sample = 0);

    void feed_playback_16k(const int16_t* samples, size_t count);
    json::Value get_status_json();
    // Validate an ASR recovery candidate using a fresh stream of the existing
    // keyword model. Never emits a wake callback and never modifies live streams.
    bool confirm_recovery(const std::vector<int16_t>& pcm, const std::string& keyword);

private:
    void worker_loop();
    struct RecoveryCheck {
        std::vector<float> pcm;
        std::string keyword;
        std::chrono::steady_clock::time_point deadline;
        std::atomic<bool> cancelled{false};
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool accepted = false;
    };
    std::shared_ptr<RecoveryCheck> recovery_pending_; // guarded by q_mu_

    WakeWordSettings settings_;
    std::mutex cfg_mu_;
    bool settings_dirty_ = false;

    WakeCallback cb_;
    QuickCallback quick_cb_;

    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> ready_{false};
    std::atomic<float> noise_rms_{50.0f};
    std::atomic<bool> during_reply_{false};
    std::atomic<bool> vad_speech_active_{false};
    std::atomic<uint64_t> detections_{0};
    std::string status_str_ = "uninitialized";
    std::mutex stat_mu_;

    std::mutex q_mu_;
    std::mutex lifecycle_mu_;
    std::condition_variable q_cv_;
    std::vector<float> pcm_q_;
    std::vector<float> playback_q_;
    bool reset_req_ = false;
    uint64_t queued_end_sample_ = 0;
    int64_t queued_received_ms_ = 0;
    std::atomic<uint64_t> queue_generation_{0};
    std::atomic<uint64_t> dropped_samples_{0};
    std::atomic<uint64_t> queue_overflows_{0};
    std::atomic<int64_t> audio_lag_ms_{0};
    std::atomic<int64_t> max_audio_lag_ms_{0};
    std::atomic<int64_t> max_window_work_ms_{0};

    std::thread worker_;
};

} // namespace openstation
