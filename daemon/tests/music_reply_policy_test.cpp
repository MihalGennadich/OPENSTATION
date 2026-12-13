#include "assistant/music_reply_policy.hpp"
#include <cassert>

int main() {
    using namespace openstation;
    for (const char* action : {"play_my_wave", "play_query", "play_liked", "play_pause", "play", "pause", "stop", "next", "prev", "like", "dislike", "open"}) {
        auto result = json::Value::make_obj();
        result["action"] = json::Value::make_str(action);
        result["ok"] = json::Value::make_bool(true);
        auto success = finalize_music_reply(result);
        assert(success.get("silent")->as_bool());
        assert(success.get("stopSession")->as_bool());
        // Generic errors, auth failures, missing success and buffering stay audible,
        // even if an older tool path accidentally set silent=true.
        for (int failure = 0; failure < 5; ++failure) {
            auto bad = result;
            bad["silent"] = json::Value::make_bool(true);
            if (failure == 0) bad["error"] = json::Value::make_str("network error");
            if (failure == 1) bad["authRequired"] = json::Value::make_bool(true);
            if (failure == 2) bad.obj_val.erase("ok");
            if (failure == 3) bad["ok"] = json::Value::make_bool(false);
            if (failure == 4) bad["buffering"] = json::Value::make_bool(true);
            bad = finalize_music_reply(bad);
            assert(!bad.get("silent")->as_bool());
            assert(!bad.get("ok")->as_bool());
            assert(bad.get("stopSession")->as_bool());
            assert(!bad.get("error")->as_str().empty());
        }
    }
}
