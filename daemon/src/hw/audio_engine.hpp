#pragma once

#include "config.hpp"
#include "hw/aec_filter.hpp"
#include "hw/room_measurement.hpp"
#include "hw/audio_recovery_policy.hpp"
#include "hw/playback_gap_policy.hpp"
#include "utils/json_min.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace openstation {

// Pure playback bookkeeping policies; AudioEngine serializes ledger access.
class PlaybackResponseLedger {
public:
    static constexpr size_t kCapacity = 8;
    void note(uint32_t id, uint64_t frames) {
        if (!id || !frames) return;
        for (auto& e : entries_) {
            if (e.first == id) { e.second += frames; return; }
        }
        if (entries_.size() == kCapacity) entries_.erase(entries_.begin());
        entries_.emplace_back(id, frames);
    }
    uint64_t written(uint32_t id) const {
        for (const auto& e : entries_) if (e.first == id) return e.second;
        return 0;
    }
private:
    std::vector<std::pair<uint32_t, uint64_t>> entries_;
};

// Device writes and queue waits both consume wall time. Silence keeps a backend
// warm but does not extend the real-audio tail or count as a heard response.
class PlaybackStreamClock {
public:
    static constexpr int kStreamedWarmKeepaliveMs = 1200;
    bool tail_reported_done = false;
    void on_real_audio(int64_t now_ms, bool streamed) {
        last_audio_ms_ = now_ms;
        elapsed_ms_ = 0;
        streamed_ = streamed;
        tail_reported_done = false;
    }
    PlaybackGapAction on_empty(int64_t now_ms) {
        elapsed_ms_ = std::max<int64_t>(0, now_ms - last_audio_ms_);
        if (elapsed_ms_ <= PlaybackKeepaliveTracker::kTailDrainMs) return PlaybackGapAction::DrainTail;
        const int limit = streamed_ ? kStreamedWarmKeepaliveMs : PlaybackKeepaliveTracker::kWarmKeepaliveMs;
        return elapsed_ms_ <= limit ? PlaybackGapAction::WarmIdle : PlaybackGapAction::CloseStream;
    }
    bool consume_tail_done_edge() {
        if (elapsed_ms_ <= PlaybackKeepaliveTracker::kTailDrainMs || tail_reported_done) return false;
        tail_reported_done = true;
        return true;
    }
private:
    int64_t last_audio_ms_ = 0;
    int64_t elapsed_ms_ = 0;
    bool streamed_ = false;
};

class AudioEngine {
public:
    // rms: level of the frame as delivered (after AGC). raw_rms: the same frame before the AGC,
    // i.e. what the microphone (+ hardware AEC) really picked up — the echo of the station's own
    // voice does not depend on it, which is what the barge-in gate needs to tell echo from speech.
    // raw_noise: the tracked noise floor of that raw signal.
    using Pcm16kCallback = std::function<void(const int16_t* samples, size_t count, float rms, bool vqe_input,
                                              float raw_rms, float raw_noise)>;
    using WsAudioCallback = std::function<void(const int16_t* samples, size_t count)>;
    using SpectrumCallback = std::function<void(const std::array<float, 24>& bands)>;
    using SpectrumNeededCallback = std::function<bool()>;
    using InputRetryAllowedCallback = std::function<bool()>;
    using HalRecoverCallback = std::function<void()>;

    AudioEngine() = default;
    ~AudioEngine();

    bool start(const AudioConfig& cfg, Pcm16kCallback pcm_cb, SpectrumCallback spec_cb,
               InputRetryAllowedCallback input_retry_allowed = {},
               HalRecoverCallback hal_recover_cb = {});
    void stop();

    void update_config(const AudioConfig& cfg);
    void set_mic_muted(bool muted);
    void set_capture_enabled(bool enabled);
    bool start_room_measurement();
    json::Value room_status();
    int64_t last_capture_ms() const { return last_capture_ms_.load(); }
    bool capture_enabled() const { return capture_enabled_.load(); }
    void request_capture_reopen(bool reset_recovery_backoff = false);

    void set_ws_audio_sink(WsAudioCallback cb);
    // Invoked once per playback chunk after start (used for first-sound startup volume ramp).
    using FirstSoundCallback = std::function<void()>;
    void set_first_sound_cb(FirstSoundCallback cb);
    void set_playback_reference_sink(WsAudioCallback cb) { playback_reference_cb_ = std::move(cb); }
    void set_spectrum_needed_cb(SpectrumNeededCallback cb);
    void push_external_spectrum(const std::array<float, 24>& bands);

    // hold=true keeps the backend warm through streamed TTS gaps (up to 1200 ms).
    // Real-audio tail/activity is tracked separately from silent warm keepalive;
    // the assistant reply-state guard protects its microphone while Thinking.
    // hold_id != 0 tags the chunk as belonging to one assistant response so the
    // caller can later ask how many 48k frames of it were already handed to the HAL.
    void play_pcm(const int16_t* samples, size_t frame_count, int sample_rate, int channels,
                  bool hold, uint32_t hold_id, bool clocked = false);
    void play_pcm(const int16_t* samples, size_t frame_count, int sample_rate, int channels, bool clocked = false) {
        play_pcm(samples, frame_count, sample_rate, channels, false, 0, clocked);
    }
    void clear_playback_queue();
    void play_test_tone(int freq_hz = 440, int duration_ms = 700, bool sweep = false);
    void play_wake_chime();
    void play_error_chime();
    void play_quick_command_chime();
    void play_timer_alarm();
    void play_startup_chime();
    void warm_up_output(int silence_ms = 70);
    void play_bt_chime(const std::string& kind);
    bool is_playing() const { return playing_active_.load(); }
    bool is_playback_or_tail_active(int tail_ms = 700) const;
    float playback_level() const { return playback_rms_.load(); }
    float processed_noise_level() const { return last_noise_floor_.load() * last_agc_gain_.load(); }

    // Frames of the given response already written to the output stream (48 kHz frames,
    // stereo). Unknown or evicted hold ids report 0. Frames still buffered inside the
    // driver are included; the caller subtracts its own estimate of the device latency.
    uint64_t played_hold_frames_48k(uint32_t hold_id) const;
    uint64_t total_hold_written_48k() const { return total_hold_written_48k_.load(); }
    // Diagnostic: AAudioStream_getFramesRead of the output stream, -1 when unavailable.
    int64_t stream_frames_read() const { return last_frames_read_.load(); }

    std::vector<uint8_t> export_recent_wav(int seconds = 5);

    static void run_cli_probe();

    json::Value get_status_json();

private:
    struct PlayChunk {
        bool clocked = false;
        uint64_t epoch = 0;
        std::vector<int16_t> samples_48k_stereo;
        bool hold = false;
        uint32_t hold_id = 0;
    };

    // Records frames of a held chunk as written; remembers where each hold id started
    // in the global written-frames counter so per-id playback can be derived.
    void note_hold_written(uint32_t hold_id, size_t frames_48k);

    void capture_loop();
    bool run_alsa_capture_session(int retry_after_seconds,
                                  int* out_errno = nullptr,
                                  const std::string& aaudio_err = "",
                                  const std::string& capture_mode = "aaudio",
                                  bool* out_live_audio = nullptr);
    bool input_retry_allowed() const;
    void playback_loop();
    void emit_playback_metrics_and_ref(const int16_t* stereo_48k, size_t frames, bool need_spec,
                                       int& reference_sum, int& reference_samples,
                                       std::vector<int16_t>& mono16k,
                                       std::vector<int16_t>& playback_reference);
    bool play_alsa_fallback(PlayChunk& chunk, bool& has_chunk, size_t& chunk_off, uint64_t active_epoch,
                            const std::string& aaudio_err = "");
    void process_frame(const int16_t* interleaved, size_t frames, int ch_count, int sample_rate,
                       bool vqe_input);

    AudioConfig cfg_;
    mutable std::mutex cfg_mu_;

    Pcm16kCallback pcm_cb_;
    SpectrumCallback spec_cb_;
    InputRetryAllowedCallback input_retry_allowed_;
    HalRecoverCallback hal_recover_cb_;
    SpectrumNeededCallback spec_needed_cb_;
    std::mutex spec_needed_mu_;
    WsAudioCallback ws_audio_cb_;
    WsAudioCallback playback_reference_cb_;
    FirstSoundCallback first_sound_cb_;
    std::mutex ws_cb_mu_;

    std::atomic<bool> running_{false};
    std::atomic<bool> capture_enabled_{true};
    std::atomic<bool> mic_muted_{false};
    std::atomic<bool> reopen_capture_{false};
    std::atomic<bool> playing_active_{false};
    std::atomic<uint64_t> playback_epoch_{0};
    std::atomic<int64_t> last_capture_ms_{0};
    std::atomic<int64_t> last_playback_end_ms_{0};
    std::atomic<int64_t> last_frames_read_{-1};
    std::atomic<float> playback_rms_{0.0f};
    std::atomic<bool> aaudio_loaded_{false};
    std::atomic<int> active_channels_{0};
    std::atomic<int> active_sample_rate_{0};
    std::atomic<int> hal_recoveries_{0};
    std::atomic<bool> hal_recovery_exhausted_{false};
    std::atomic<bool> hal_recovery_gave_up_{false};
    std::atomic<bool> manual_recovery_requested_{false};
    std::string capture_backend_ = "initializing";
    std::string capture_error_;
    std::string capture_error_detail_;
    std::string capture_busy_holder_;
    std::string playback_error_;
    std::string playback_error_detail_;
    std::string aaudio_capture_error_;
    std::string aaudio_playback_error_;
    std::string cards_summary_;
    int hw_card_index_ = -1;
    bool pcm_card_present_ = true;

    std::thread cap_thread_;
    std::thread play_thread_;

    mutable std::mutex stat_mu_;
    std::array<float, 16> ch_rms_{};
    std::array<float, 16> dc_prev_x_{};
    std::array<float, 16> dc_prev_y_{};
    float mono_rms_ = 0.0f;
    std::array<float, 24> ext_spectrum_{};
    std::chrono::steady_clock::time_point ext_spec_tp_{};

    static constexpr size_t kWavRingMax = 16000 * 10;
    std::vector<int16_t> wav_ring_;
    size_t wav_head_ = 0;
    size_t wav_filled_ = 0;
    std::mutex wav_mu_;

    Aec16kFilter aec_;
    int aec_hangover_ = 0;
    bool aec_x_clean_ = true;
    Hpf95State hp_mic_;
    Hpf95State hp_ref_;
    float agc_gain_ = 1.0f;
    float agc_noise_floor_ = 55.0f;
    int agc_hold_frames_ = 0;
    int cap_warmup_frames_ = 48;
    std::atomic<float> last_agc_gain_{1.0f};
    std::atomic<float> last_noise_floor_{55.0f};
    bool mic_spec_zero_sent_ = false;

    double resamp_phase_ = 0.0;
    double ref_resamp_phase_ = 0.0;
    std::vector<float> clean_buf_;
    std::vector<float> f48_buf_;
    std::vector<float> f48_comb_buf_;
    std::vector<float> f48_rem_;
    std::vector<float> f16_batch_buf_;
    std::vector<float> ref48_buf_;
    std::vector<float> ref48_comb_buf_;
    std::vector<float> ref48_rem_;
    std::vector<float> ref16_batch_buf_;
    std::vector<int16_t> mono_buf_;
    std::vector<int16_t> combined_buf_;
    std::vector<int16_t> out_batch_buf_;
    std::vector<float> raw_batch_buf_;   // pre-AGC samples of the current block (int16 scale)
    std::vector<int16_t> mono48k_rem_;
    std::vector<int16_t> out16k_acc_;
    // Per-sample level before the AGC, kept in lockstep with out16k_acc_ (0 while muted/warm-up).
    std::vector<float> raw16_acc_;
    size_t out16k_head_ = 0;

    static constexpr size_t kMaxPlayQueueChunks = 1024;
    RoomMeasurement room_;
    std::mutex play_mu_;
    std::condition_variable play_cv_;
    std::queue<PlayChunk> play_q_;

    mutable std::mutex hold_mu_;
    PlaybackResponseLedger hold_ledger_;
    std::atomic<uint64_t> total_hold_written_48k_{0};
};

} // namespace openstation
