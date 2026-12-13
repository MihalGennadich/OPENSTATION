// Runs against installed Sherpa/models, but NEVER opens microphones, playback,
// assistant sessions, or network connections. Input is generated digital silence.
#include "assistant/wake_word.hpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

int main() {
    using namespace openstation;
    using namespace std::chrono_literals;
    WakeWordEngine engine;
    WakeWordSettings settings;
    settings.keywords = "Марвин";
    settings.mic_sensitivity = 100;
    std::atomic<int> hits{0};
    assert(engine.start(settings, [&](const std::string&) { ++hits; }));
    for (int i=0; i<300 && !engine.is_ready(); ++i) std::this_thread::sleep_for(100ms);
    if (!engine.is_ready()) {
        std::puts(engine.get_status_json().dump().c_str());
        return 2;
    }
    std::vector<int16_t> silence(64000, 0);
    engine.feed_audio_16k(silence.data(), silence.size(), 50, false, 64000);
    for (int i=0;i<30;++i) std::this_thread::sleep_for(50ms);
    auto status=engine.get_status_json();
    assert(status.get("queueOverflows")->as_i64() == 1);
    assert(status.get("droppedQueuedAudioMs")->as_i64() == 2500);
    assert(status.get("queuedAudioMs")->as_i64() <= 1500);
    assert(hits == 0);
    // Switch names while there is input, then pause/resume. No old detection
    // may escape; the same engine must remain usable with the new name.
    settings.keywords = "Джарвис";
    settings.kws_enabled = false;
    engine.update_settings(settings);
    auto wait_status = [&](const char* wanted, bool ready = true) {
        for (int i=0; i<300; ++i) {
            const auto s = engine.get_status_json();
            if (s.get("ready")->as_bool() == ready && s.get("status")->as_str() == wanted) return true;
            std::this_thread::sleep_for(100ms);
        }
        std::puts(engine.get_status_json().dump().c_str());
        std::fflush(stdout);
        return false;
    };
    assert(wait_status("disabled", false));
    settings.kws_enabled = true;
    engine.update_settings(settings);
    assert(wait_status("listening"));
    engine.set_paused(true);
    engine.feed_audio_16k(silence.data(), silence.size(), 50, false, 128000);
    assert(engine.get_status_json().get("queuedAudioMs")->as_i64() == 0);
    engine.set_paused(false);
    for (int i=0;i<20;++i) {
        engine.feed_audio_16k(silence.data(), 320, 50, false, 128000+(i+1)*320);
        std::this_thread::sleep_for(20ms);
    }
    assert(engine.is_ready() && hits == 0);
    std::puts(engine.get_status_json().dump().c_str());
    engine.stop();
    std::puts("PASS: real Sherpa loads; bounded overflow, rename, pause/resume; no activation on silence");
}
