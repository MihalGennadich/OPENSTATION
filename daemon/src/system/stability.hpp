#pragma once

#include "config.hpp"
#include <cstdint>
#include <string>

namespace openstation::stability {
using json::Value;

// A short outage is normal during route changes. Stop retrying an unhealthy
// component until it has actually recovered for a full minute.
struct RecoveryBudget {
    int64_t failed_since = -1;
    int64_t healthy_since = -1;
    int64_t retry_at = 0;
    int consecutive = 0;
    int total = 0;

    bool tick(int64_t now, bool eligible, bool healthy) {
        if (!eligible) {
            failed_since = healthy_since = -1;
            return false;
        }
        if (healthy) {
            failed_since = -1;
            if (healthy_since < 0) healthy_since = now;
            if (now - healthy_since >= 60) {
                consecutive = 0;
                retry_at = 0;
            }
            return false;
        }
        healthy_since = -1;
        if (failed_since < 0) failed_since = now;
        if (now - failed_since < 20 || now < retry_at || consecutive >= 3) return false;
        retry_at = now + (30 << consecutive);
        ++consecutive;
        ++total;
        return true;
    }
};

// Export only portable preferences. Keys, network destinations, microphone
// mute, live output levels and board-specific calibration stay on the device.
inline Value preferences(const DaemonConfig& cfg) {
    auto all = cfg.to_json();
    auto out = Value::make_obj();
    auto copy = [&](const char* section, std::initializer_list<const char*> names) {
        for (auto name : names) out[section][name] = all[section][name];
    };
    copy("audio", {"outputRoute","wooferTrim","tweetersTrim","headphoneTrim","wooferEq",
        "wooferDrc","tweetersEq","tweetersDrc","eqPreset","eqBands","bassBoost","aecEnable",
        "nsEnable","micSensitivity","startupVolume","startupMaxVolume","captureMode"});
    copy("ledRing", {"mode","color","secondaryColor","brightness","autoBrightness",
        "minAutoBrightness","maxAutoBrightness","speed"});
    copy("ledScreen", {"mode","clockStyle","visualizerStyle","autoMusicVisualizer",
        "faceStyle","faceBackground","faceGlitches","faceEmotions","faceEffects",
        "sleepShowClock","timerCountdown","text","color","brightness","autoBrightness","scrollSpeed"});
    copy("input", {"rotaryInvert","rotaryStep","actionShort","actionLong","remoteShort",
        "remoteLong","remoteDouble","remoteLeftLong","remoteRightLong","remoteBackLong","remotePlayDouble"});
    copy("assistant", {"name","wakePhrase","voiceName","quickCommands","kwsKeywords",
        "kwsThreshold","kwsScore","chimeEnabled","echoGuard","voiceBargeInMode","freeBargeIn","openaiVoice","quietWhisperReply",
        "speakerRecognition","preRollMs","followUpSec","maxSessionSec","vadSilenceMs"});
    out["night"] = all["night"];
    out["ledScreen"]["pixelFrames"] = Value::make_str(cfg.led_screen.pixel_frames);
    out["alarms"] = all["alarms"];
    return out;
}

using Hash = std::string (*)(const void*, size_t);
inline Value backup(const DaemonConfig& cfg, const std::string& version, Hash hash) {
    Value file = Value::make_obj();
    file["format"] = Value::make_str("openstation-max-settings-v1");
    file["device"] = Value::make_str("yandexstation_2");
    file["firmware"] = Value::make_str(version);
    file["settings"] = preferences(cfg);
    const auto body = file["settings"].dump(-1);
    file["sha256"] = Value::make_str(hash(body.data(), body.size()));
    return file;
}

inline bool restore(const Value& file, DaemonConfig& candidate, Hash hash) {
    const auto* fmt = file.get("format");
    const auto* device = file.get("device");
    const auto* data = file.get("settings");
    const auto* sum = file.get("sha256");
    if (!fmt || fmt->as_str() != "openstation-max-settings-v1" ||
        !device || device->as_str() != "yandexstation_2" || !data || !data->is_obj() ||
        !sum || sum->as_str().size() != 64) return false;
    const auto body = data->dump(-1);
    if (hash(body.data(), body.size()) != sum->as_str()) return false;
    // Round-trip before committing: malformed, incomplete or extra fields
    // (including private settings) cannot be silently merged into the config.
    auto next = candidate;
    next.from_json(*data);
    auto expected = preferences(next);
    // Upstream v1 backups only have freeBargeIn. Compare the legacy field
    // without enabling full speech interruption on import.
    if (const auto* ast=data->get("assistant"); ast && ast->is_obj()) {
        if (!ast->get("openaiVoice")) expected["assistant"].obj_val.erase("openaiVoice");
        if (!ast->get("voiceBargeInMode")) {
            expected["assistant"].obj_val.erase("voiceBargeInMode");
            if (const auto* flag=ast->get("freeBargeIn"); flag && flag->is_bool())
                expected["assistant"]["freeBargeIn"]=*flag;
        }
    }
    // Backups before 1.7.1 have no face group. Keep the existing face in that case.
    const auto* screen = data->get("ledScreen");
    if (screen && !screen->get("faceStyle")) {
        for (const auto* key : {"faceStyle","faceBackground","faceGlitches","faceEmotions","faceEffects"})
            expected["ledScreen"].obj_val.erase(key);
    }
    // 1.x exports predate the night schedule, the custom matrix and sunrise alarms.
    if (!data->get("night")) expected.obj_val.erase("night");
    if (screen && !screen->get("pixelFrames")) {
        if (screen->get("faceStyle") && screen->get("faceStyle")->as_str()=="pixels") return false;
        expected["ledScreen"].obj_val.erase("pixelFrames");
    }
    const auto* alarms=data->get("alarms");
    auto& entries=expected["alarms"].arr_val;
    if (alarms && alarms->is_arr() && alarms->arr_val.size()==entries.size()) {
        for (size_t i=0;i<entries.size();++i)
            if (!alarms->arr_val[i].get("morning")) entries[i].obj_val.erase("morning");
    }
    if (expected.dump(-1) != body) return false;
    candidate = std::move(next);
    return true;
}

struct Snapshot {
    int revision = 0;
    bool ti = false;
    int ti_total = 0;
    int ti_online = 0;
    int ti_mixer_mask = -1;
    int sy_bound = 0;
    int sy_total = 0;
    bool mixer = false;
    bool ti_controls = false;
    bool sy_controls = false;
    bool muted = false;
    bool capturing = false;
    int64_t frame_age = -1;
    bool lux_valid = false;
    bool screen = false;
    bool ring = false;
    bool zigbee_enabled = false;
    bool zigbee_present = false;
    bool zigbee_ready = false;
    bool bt_enabled = false;
    bool bt_ready = false;
    bool launcher = false;
    bool booted = false;
    bool trial = false;
    bool rollback_error = false;
    int capture_retries = 0;
    int launcher_retries = 0;
    int screen_retries = 0;
};

// This object is the entire shareable report. Never forward a raw status,
// configuration, device name, address, audio sample, command or log message.
inline Value report(const Snapshot& s, const std::string& version) {
    Value out = Value::make_obj();
    out["format"] = Value::make_str("openstation-max-health-v1");
    out["firmware"] = Value::make_str(version);
    out["revision"] = Value::make_int(s.revision);
    const bool conflict = (s.ti && (s.sy_bound || s.sy_controls)) || (s.sy_bound && s.ti_controls);
    const char* family = conflict ? "conflict" : s.ti ? "TI TAS5825M" :
        s.sy_bound ? "Silergy SY6045S" : s.ti_controls ? "TI (ALSA)" :
        s.sy_controls ? "Silergy (ALSA)" : "unknown";
    out["family"] = Value::make_str(family);
    const bool ti_candidate = s.ti || s.ti_controls || (!s.sy_bound && !s.sy_controls &&
        (s.ti_total || (s.revision > 0 && s.revision <= 2)));
    if (ti_candidate) {
        auto& ti = out["ti"];
        ti["detected"] = Value::make_int(s.ti_total);
        ti["bound"] = Value::make_int(s.ti_online);
        ti["alsaMask"] = Value::make_int(s.ti_mixer_mask);
        ti["card"] = Value::make_bool(s.mixer);
        ti["profile"] = Value::make_bool(s.ti_controls);
    }
    auto& checks = out["checks"];
    auto check = [&](const char* name, const char* status) { checks[name] = Value::make_str(status); };
    check("amplifiers", conflict ? "conflict" : !s.mixer ? "no_card" :
        ti_candidate && s.ti_total > s.ti_online ? "partial" :
        ti_candidate && s.ti_mixer_mask >= 0 && (s.ti_mixer_mask & 63) != 63 ? "ti_controls" :
        s.ti ? "ok" : s.sy_total > s.sy_bound ? "partial" : s.sy_bound ? "ok" : "unknown");
    check("microphone", s.muted ? "muted" : !s.capturing ? "idle" :
        s.frame_age >= 0 && s.frame_age <= 5 ? "ok" : "no_frames");
    check("zigbee", !s.zigbee_enabled ? "off" : s.zigbee_ready ? "ok" :
        s.zigbee_present ? "waiting" : "missing");
    check("bluetooth", !s.bt_enabled ? "off" : s.bt_ready ? "ok" : "waiting");
    check("light", s.lux_valid ? "ok" : "missing");
    check("screen", s.screen ? "ok" : "missing");
    check("ring", s.ring ? "ok" : "missing");
    check("launcher", !s.booted ? "starting" : s.launcher ? "ok" : "waiting");
    check("ota", s.trial ? "trial" : s.rollback_error ? "ota_error" : "ok");
    out["retries"]["microphone"] = Value::make_int(s.capture_retries);
    out["retries"]["launcher"] = Value::make_int(s.launcher_retries);
    out["retries"]["screen"] = Value::make_int(s.screen_retries);
    return out;
}
} // namespace openstation::stability
