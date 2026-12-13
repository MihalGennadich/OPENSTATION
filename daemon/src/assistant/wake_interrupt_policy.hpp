#pragma once

#include "assistant/live_turn_policy.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <sstream>
#include <utility>
#include <vector>

namespace openstation {

inline bool pause_wake_for_session_start(bool from_name, bool commands_enabled) {
    return !from_name || !commands_enabled;
}

// A provider session can finish while already-buffered TTS is still audible.
// Explicit cancellation keeps its echo suppression; a normal playback tail does not.
inline bool allow_voice_reply_tail(bool idle, bool playback, bool commands_enabled, bool cancelled) {
    return idle && playback && commands_enabled && !cancelled;
}

enum class WakeKeywordAction { Ignore, Start, Interrupt, Stop };

// KWS has already checked the playback reference. A timestamp that deliberately
// freezes during TTS cannot be evidence against a newly recognized user keyword.
inline WakeKeywordAction wake_keyword_action(bool stop_word, bool wake_enabled,
                                             bool interrupt_enabled, bool idle,
                                             bool reply_pending) {
    if (stop_word) return (!idle || reply_pending) && interrupt_enabled ? WakeKeywordAction::Stop : WakeKeywordAction::Ignore;
    if (!wake_enabled) return WakeKeywordAction::Ignore;
    if (reply_pending) return interrupt_enabled ? WakeKeywordAction::Interrupt : WakeKeywordAction::Ignore;
    return idle ? WakeKeywordAction::Start : WakeKeywordAction::Ignore;
}

// Calibrating false idle wakes must not silently lower stop-command recall.
// Preserve the pre-calibration stop profile, using per-keyword Sherpa modifiers.
inline std::string with_voice_stop_keywords(std::string keywords, int sensitivity) {
    const float sens = std::clamp(sensitivity, 10, 100) / 100.0f;
    const float threshold = std::clamp(.20f * (.95f - sens * .35f), .09f, .35f);
    char modifiers[64];
    std::snprintf(modifiers, sizeof(modifiers), " :1.5 #%.4f", threshold);
    for (const char* word : {"стоп", "замолчи", "хватит"}) {
        keywords += '\n'; keywords += word; keywords += modifiers;
    }
    return keywords;
}

struct WakeKeywordCooldown {
    int64_t name_ms = -10000;
    int64_t stop_ms = -10000;
    bool accept(const std::string& keyword, int64_t now_ms) {
        auto& last = is_voice_stop_keyword(keyword) ? stop_ms : name_ms;
        if (now_ms - last < 1500) return false;
        last = now_ms;
        return true;
    }
};

// Inputs are normalized Sherpa token lines. Add whole name+stop phrases only to
// the temporary continuation stream; ordinary wake scoring remains unchanged.
inline std::string named_stop_continuations(const std::string& names, const std::string& stops) {
    std::istringstream name_lines(names);
    std::string line, result;
    while (std::getline(name_lines, line)) {
        std::istringstream tokens(line);
        std::string token, prefix;
        while (tokens >> token) {
            if (token[0] == ':' || token[0] == '#' || token[0] == '@') break;
            prefix += token + " ";
        }
        if (prefix.empty()) continue;
        std::istringstream stop_lines(stops);
        while (std::getline(stop_lines, line)) {
            if (!line.empty()) result += prefix + line + "\n";
        }
    }
    return result;
}

// Match nearby playback, not every word ever spoken in a long reply.
struct WakePlaybackKeywords {
    static constexpr int64_t kEchoWindowMs = 1500;
    std::vector<std::pair<std::string, int64_t>> recent;
    void clear() { recent.clear(); }
    void prune(int64_t now_ms) {
        recent.erase(std::remove_if(recent.begin(), recent.end(), [=](const auto& entry) {
            return now_ms - entry.second > kEchoWindowMs;
        }), recent.end());
    }
    void record(const std::string& keyword, int64_t now_ms) {
        prune(now_ms);
        for (auto& entry : recent) if (entry.first == keyword) { entry.second = now_ms; return; }
        recent.emplace_back(keyword, now_ms);
    }
    bool contains(const std::string& keyword, int64_t now_ms) {
        prune(now_ms);
        return std::any_of(recent.begin(), recent.end(), [&](const auto& entry) { return entry.first == keyword; });
    }
};

} // namespace openstation
