#pragma once
#include "utils/json_min.hpp"

namespace openstation {

inline constexpr const char* kMusicReplyInstructions =
    "\n\nПравило музыкальных команд (приоритет над общим подтверждением действий): "
    "все изменяющие музыкальные команды music_control и музыкальных плагинов выполняй без вступлений и комментариев до вызова инструмента. "
    "Исключение: после подтверждённого лайка или дизлайка (ok=true и confirmationText) произнеси только confirmationText, без дополнений. Дизлайк MA уже переключает трек: не вызывай следующее переключение отдельно. При остальных успешных музыкальных командах ничего не произноси, не перечисляй трек, исполнителя и сделанное. Проверки status перед действием и после него выполняй также без речи. "
    "Если инструмент сообщил ошибку или выполнение не подтверждено, скажи одну короткую фразу по-русски, "
    "без технических подробностей и длинных советов. При authRequired назови только тот сервис, который вернул ошибку авторизации. "
    "Отвечай про название трека и исполнителя только если пользователь сам об этом спросил.";

// Do not let stale silent flags hide errors, auth failures or unfinished playback.
inline json::Value finalize_music_reply(json::Value result) {
    const auto* ok = result.get("ok");
    const auto* error = result.get("error");
    const auto* auth = result.get("authRequired");
    const auto* buffering = result.get("buffering");
    const bool success = ok && ok->is_bool() && ok->as_bool() &&
        !(error && !error->as_str().empty()) && !(auth && auth->as_bool()) &&
        !(buffering && buffering->as_bool());
    result["ok"] = json::Value::make_bool(success);
    result["silent"] = json::Value::make_bool(success);
    result["stopSession"] = json::Value::make_bool(true);
    if (!success && !(error && !error->as_str().empty())) {
        result["error"] = json::Value::make_str("Не удалось подтвердить выполнение музыкальной команды");
    }
    return result;
}

} // namespace openstation
