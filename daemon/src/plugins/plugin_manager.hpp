#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/http_client.hpp"
#include "plugins/plugin_host_types.hpp"
#include "utils/json_min.hpp"
#include "web/http_ws_server.hpp"

namespace openstation {

struct PluginCallbacks {
    std::function<json::Value(const std::string& tool_name, const json::Value& args)> execute_builtin_tool;
    std::function<bool(const std::string& topic, const std::string& payload, bool retain)> mqtt_publish;
    std::function<HttpClientResponse(const HttpClientRequest& req)> http_hook;
    std::function<void()> on_plugins_changed;

    // Host API v3 bridges (wired in main.cpp to the assistant / LEDs / config).
    std::function<bool(const std::string& text, const std::string& mode)> assistant_announce;
    std::function<bool(const AssistantProfile& profile)> assistant_apply_profile;
    std::function<bool()> assistant_clear_profile;
    std::function<bool(const std::string& voice, const std::string& text)> assistant_preview;
    std::function<bool(const std::string& greeting)> assistant_greet;
    std::function<json::Value()> assistant_state;
    std::function<bool()> play_alert_chime;
    std::function<bool(const std::string& kind, int duration_ms)> led_animation;
    std::function<bool(const std::string& kind)> led_indicator;
    std::function<bool(const std::string& style)> led_face_style;
    std::function<json::Value()> location;
    std::function<void(const std::string& event, const json::Value& payload)> broadcast_event;
};

// Runtime interface implemented by built-in firmware plugins (e.g. Audio DSP).
class INativePlugin {
public:
    virtual ~INativePlugin() = default;
    virtual std::string id() const = 0;
    virtual bool default_enabled() const { return true; }
    virtual json::Value manifest_json() const = 0;
    // Host API v3: attach_host() is called before on_init(). Plugins may ignore it.
    virtual void attach_host(PluginHost host) { (void)host; }
    // Optional 1 Hz tick. Heavy work must live on the plugin's own thread.
    virtual void on_tick(int64_t now_ms) { (void)now_ms; }
    virtual bool on_init(const std::map<std::string, json::Value>& settings, bool enabled) = 0;
    virtual bool on_set_enabled(bool enabled, std::string& out_error) = 0;
    virtual bool on_settings_changed(std::map<std::string, json::Value>& io_settings,
                                     std::string& out_error) = 0;
    virtual json::Value on_action(const std::string& action_id,
                                  const json::Value& args,
                                  std::map<std::string, json::Value>& io_settings) = 0;
    virtual json::Value on_tool(const std::string& tool_name,
                                const json::Value& args,
                                std::map<std::string, json::Value>& io_settings) = 0;
    virtual json::Value get_runtime_json() const = 0;
    virtual void sync_runtime() {}
};

struct InstalledPluginRecord {
    std::string id;
    std::string source_url;
    bool builtin = false;
    bool enabled = false;
    int64_t installed_at = 0;
    int64_t updated_at = 0;
    int64_t last_run_at = 0;
    int64_t last_schedule_at = 0;
    std::string last_status;
    std::string last_error;
    std::map<std::string, json::Value> settings;
    json::Value manifest;
    std::shared_ptr<INativePlugin> native;
};

class PluginManager {
public:
    PluginManager() = default;
    ~PluginManager();

    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    // Register built-in native modules before calling init().
    bool register_native_plugin(std::shared_ptr<INativePlugin> plugin);

    bool init(const std::string& base_dir, PluginCallbacks cb = {});
    void stop();
    void set_callbacks(PluginCallbacks cb);

    static bool is_valid_plugin_id(const std::string& id);
    static bool is_valid_rel_path(const std::string& rel);
    static bool is_valid_tool_name(const std::string& name);
    static bool is_legacy_removed_plugin_id(const std::string& id);
    static bool is_known_permission(const std::string& perm);
    // JSON plugins installed from the web UI may only request this safe subset.
    static bool is_json_plugin_permission(const std::string& perm);
    static std::string normalize_voice_phrase(const std::string& text);
    static std::string sha256_hex(const uint8_t* data, size_t len);
    static std::string sha256_hex_str(const std::string& s);

    // Local plugin lifecycle (optional custom local JSON extensions alongside built-ins).
    bool install_from_url(const std::string& manifest_url, std::string& out_error,
                          const std::atomic<bool>* abort_req = nullptr,
                          const std::string& manifest_sha256 = "", std::string* installed_id = nullptr);
    bool install_from_manifest(const json::Value& manifest_obj,
                               const std::string& source_url,
                               const std::map<std::string, std::string>& preloaded_files,
                               bool preserve_enabled,
                               std::string& out_error);
    bool uninstall(const std::string& plugin_id, std::string& out_error);
    bool set_enabled(const std::string& plugin_id, bool enabled, std::string& out_error);
    bool update_settings(const std::string& plugin_id,
                         const json::Value& settings_obj,
                         std::string& out_error);

    json::Value run_action(const std::string& plugin_id,
                           const std::string& action_id,
                           const json::Value& args_obj,
                           const std::atomic<bool>* abort_req = nullptr);

    // Assistant integration helpers (enabled plugins only)
    json::Value get_music_services() const;
    json::Value music_route_for_tool(const std::string& name) const;
    bool has_tool(const std::string& tool_name) const;
    json::Value get_assistant_tool_decls() const;
    std::string get_assistant_prompt_suffix() const;
    json::Value execute_tool(const std::string& tool_name,
                             const json::Value& args,
                             const std::atomic<bool>* abort_req = nullptr);

    struct VoiceMatch {
        bool matched = false;
        std::string plugin_id;
        std::string action_id;
        std::string reply_hint;
        json::Value args = json::Value::make_obj();
    };
    VoiceMatch match_voice_phrase(const std::string& normalized_text) const;

    void tick_schedules(const std::atomic<bool>* abort_req = nullptr);
    // 1 Hz native plugin tick (throttled internally).
    void tick_natives(int64_t now_ms);
    // Deliver an event to plugins that subscribed via host.subscribe().
    void dispatch_event(const std::string& event, const json::Value& payload);
    // Plugin-registered HTTP routes (webhook). Returns false when no route matches.
    bool handle_http(const HttpRequest& req, HttpResponse& out);

    void sync_runtime_all();

    json::Value get_plugin_json(const std::string& plugin_id) const;
    json::Value get_plugins_json() const;
    json::Value get_summary_json() const;

    static std::string render_template(const std::string& tmpl,
                                       const json::Value& args,
                                       const std::map<std::string, json::Value>& settings,
                                       int mode /* 0=Plain, 1=UrlEncoded, 2=JsonString */);

private:
    struct HookWorker {
        std::thread th;
        std::shared_ptr<std::atomic<bool>> done;
    };

    struct HttpRoute {
        std::string plugin_id;
        std::string method;
        std::string path;
        PluginHost::HttpHandler handler;
    };

    using EventHandler = std::function<void(const json::Value&)>;
    struct EventSub {
        std::string plugin_id;
        std::string event;
        EventHandler handler;
    };

    // Stable per-id lifecycle locks: acquire before mu_; never hold the registry
    // mutex while waiting for a package or calling a plugin/host callback.
    std::shared_ptr<std::recursive_mutex> lifecycle_mutex(const std::string& id);
    bool load_state_locked();
    bool save_state_locked() const;
    void prune_legacy_files_locked();
    void reap_finished_hooks_locked();
    bool validate_manifest(const json::Value& manifest, std::string& out_error) const;
    json::Value serialize_record_locked(const InstalledPluginRecord& rec) const;
    json::Value execute_runner(const std::string& plugin_id,
                               const json::Value& manifest,
                               const std::map<std::string, json::Value>& settings,
                               const json::Value& runner,
                               const json::Value& args,
                               const std::atomic<bool>* abort_req);
    void record_run_status(const std::string& plugin_id, bool ok, const std::string& detail);
    HttpClientResponse perform_http(const HttpClientRequest& req) const;

    PluginHost make_host(const std::string& plugin_id);
    bool has_permission(const std::string& plugin_id, const char* perm) const;
    bool kv_read_locked_path(const std::string& plugin_id, json::Value& out) const;
    bool kv_write_path(const std::string& plugin_id, const json::Value& obj) const;
    static bool url_targets_local(const std::string& url);

    std::mutex lifecycle_registry_mu_;
    std::map<std::string, std::shared_ptr<std::recursive_mutex>> lifecycle_mutexes_;
    mutable std::mutex mu_;
    std::mutex hook_threads_mu_;
    std::vector<HookWorker> hook_workers_;
    std::atomic<bool> stopping_{false};
    std::string base_dir_;
    std::string installed_dir_;
    std::string state_path_;
    PluginCallbacks cb_;

    std::vector<std::shared_ptr<INativePlugin>> registered_natives_;
    std::vector<InstalledPluginRecord> installed_;

    mutable std::mutex route_mu_;
    std::vector<HttpRoute> http_routes_;
    std::vector<EventSub> event_subs_;
    std::mutex kv_mu_;
    std::mutex http_rate_mu_;
    std::map<std::string, std::vector<int64_t>> http_rate_;
    mutable std::mutex tick_mu_;
    int64_t last_native_tick_ms_ = 0;
};

} // namespace openstation
