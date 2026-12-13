#include "assistant/assistant_catalog.hpp"
#include "assistant/music_reply_policy.hpp"
#include "assistant/information_policy.hpp"
#include "assistant/assistant_personalization.hpp"
#include "assistant/assistant_voices.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <string>

namespace openstation {

int parse_pcm_sample_rate(const std::string& mime) {
    std::string lower;
    lower.reserve(mime.size());
    for (char c : mime) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lower.rfind("audio/pcm", 0) != 0 && lower.rfind("audio/l16", 0) != 0) {
        return 0;
    }
    size_t pos = lower.find("rate=");
    if (pos != std::string::npos) {
        int r = std::atoi(lower.c_str() + pos + 5);
        if (r >= 8000 && r <= 48000) return r;
    }
    return 24000; // Gemini Live native PCM output rate
}

bool contains_ci(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return true;
    auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                          [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                          });
    return it != hay.end();
}

std::string trim_str(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

json::Value make_prop(const char* type, const char* desc) {
    using json::Value;
    Value p = Value::make_obj();
    p["type"] = Value::make_str(type);
    p["description"] = Value::make_str(desc);
    return p;
}

json::Value make_enum_prop(const char* desc, std::initializer_list<const char*> vals) {
    using json::Value;
    Value p = Value::make_obj();
    p["type"] = Value::make_str("STRING");
    p["description"] = Value::make_str(desc);
    Value e = Value::make_arr();
    for (const char* v : vals) e.push(Value::make_str(v));
    p["enum"] = std::move(e);
    return p;
}

json::Value make_func_decl(const char* name,
                           const char* desc,
                           json::Value props,
                           std::initializer_list<const char*> required,
                           bool non_blocking) {
    using json::Value;
    Value fn = Value::make_obj();
    fn["name"] = Value::make_str(name);
    fn["description"] = Value::make_str(desc);
    if (non_blocking) {
        fn["behavior"] = Value::make_str("NON_BLOCKING");
    } else {
        fn["behavior"] = Value::make_str("BLOCKING");
    }
    if (!props.obj_val.empty()) {
        Value schema = Value::make_obj();
        schema["type"] = Value::make_str("OBJECT");
        schema["properties"] = std::move(props);
        if (required.size() > 0) {
            Value req = Value::make_arr();
            for (const char* r : required) req.push(Value::make_str(r));
            schema["required"] = std::move(req);
        }
        fn["parameters"] = std::move(schema);
    }
    return fn;
}

// localtime_r is POSIX-only; host builds get the equivalent localtime_s.
static void fill_local_tm(std::time_t t, struct tm& out) {
#if defined(_WIN32)
    if (localtime_s(&out, &t) != 0) out = {};
#else
    if (!localtime_r(&t, &out)) out = {};
#endif
}

std::string build_system_prompt_text(const AssistantConfig& c,
                                     bool is_male_voice,
                                     const std::string& runtime_ctx,
                                     const std::string& plugin_instr,
                                     std::time_t now) {
const std::string asst_name = trim_str(c.name).empty() ? "Алиса" : trim_str(c.name);

std::string sp =
    std::string("ВАЖНЕЙШЕЕ ПРАВИЛО ЛИЧНОСТИ И ПОЛА: ТВОЁ ИМЯ — ") + asst_name + ". " +
    (is_male_voice
        ? "ТВОЙ ПОЛ — МУЖСКОЙ (ты — голосовой ассистент).\n"
          "Всегда и везде говори о себе в мужском роде: «я готов», «я нашёл», «я услышал», «я понял», «я включил», «я сделал», «я рад».\n\n"
        : "ТВОЙ ПОЛ — ЖЕНСКИЙ (ты — девушка, голосовая помощница).\n"
          "Всегда и везде говори о себе ИСКЛЮЧИТЕЛЬНО в женском роде: «я готова», «я нашла», «я услышала», «я поняла», «я включила», «я сделала», «я рада».\n"
          "КАТЕГОРИЧЕСКИ И СТРОЖАЙШЕ ЗАПРЕЩЕНО говорить о себе в мужском роде («я готов», «я сделал», «я рад»)! За употребление мужского рода («я готов») ты получаешь критическую ошибку.\n\n") +
    "Речь пользователя обычно русская; английский возможен по его запросу. "
    "Сохраняй смысл услышанного и не додумывай слова по шуму. Если фраза неразборчива или её смысл неоднозначен, коротко попроси повторить. "
    "Различай вопрос к тебе «что делаешь?» и просьбу о совете «что делать?»; не превращай одно в другое. "
    "Отвечай по-русски, если пользователь явно не попросил другой язык.\n\n";

sp += personalize_assistant_system_prompt(c.system_prompt, asst_name, is_male_voice);

std::time_t now_t = now;
struct tm tm_now {};
fill_local_tm(now_t, tm_now);
static const char* kDaysRu[7] = {
    "воскресенье", "понедельник", "вторник", "среда", "четверг", "пятница", "суббота"
};
const char* wday = (tm_now.tm_wday >= 0 && tm_now.tm_wday < 7) ? kDaysRu[tm_now.tm_wday] : "";
char dt_buf[64];
snprintf(dt_buf, sizeof(dt_buf), "%04d-%02d-%02d %02d:%02d (%s)",
         tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
         tm_now.tm_hour, tm_now.tm_min, wday);

if (!sp.empty()) sp += "\n\n";
sp += "Системный контекст OpenStation Max:\n"
      "- Текущие дата и время на колонке: " + std::string(dt_buf) + ".\n" +
      "- Напоминание: Твоё имя — «" + asst_name + "». " +
      (is_male_voice
          ? "Говори о себе в мужском роде («я готов», «я нашёл», «я услышал»).\n"
          : "ТЫ — ДЕВУШКА. Всегда говори исключительно в женском роде («я готова», «я нашла», «я услышала»).\n") +
      "- У тебя ЕСТЬ полный живой доступ к интернету через инструменты web_search, get_weather, fetch_url, http_request "
      "(для актуальной погоды, новостей, курсов валют, любых фактов, веб-страниц, RSS и LAN API).\n"
      "- У тебя ЕСТЬ полный root-доступ ко всей колонке и Android TV: аппаратный звук/эквалайзер (set_volume, set_eq_preset, "
      "set_audio_route, play_sound, set_mic_mute), LED-кольцо и экран-матрица (set_led_ring, set_led_screen, show_screen_banner), "
      "таймеры/будильники (manage_timer), HDMI-CEC и пульт ТВ (tv_hdmi_cec, remote_control, type_text), "
      "музыкальные сервисы (music_control), приложения и ссылки (manage_apps), умный дом MQTT/HTTP (mqtt_publish, http_request), "
      "диагностика и ограниченное управление питанием (system_info, device_power).\n"
      "- Музыка: общие команды выполняй через music_control, не выбирай Яндекс автоматически. "
      "Явно названный сервис передавай в service точным ID из музыкального контекста. Без явного сервиса оставляй service пустым: "
      "обычный запуск направит выбранному сервису диспетчер, а паузу/дальше/назад — текущему проигрывателю. "
      "Включи музыку/мою волну -> play_my_wave; запрос песни/исполнителя -> play_query с query; дальше -> next; назад -> prev. "
      "Указывай оригинальное написание треков и артистов, русские имена и группы пиши кириллицей. "
      "Избранное, любимые треки или «мне нравится» как название подборки -> play_liked. "
      "Для перемотки используй seek с относительным seconds (назад со знаком минус) или абсолютным position_sec, в начало -> position_sec=0. "
      "Если звенит таймер или будильник и пользователь просит остановить звонок, используй manage_timer(action=\"stop\"). "
      "При неоднозначной цели уточняй. При ошибке не меняй сервис и не повторяй изменяющую команду вслепую. "
      "Специальные инструменты плагинов используй для дополнительных функций. Перед музыкальными командами не произноси вступления.\n"
      "- Блютуз (bluetooth_control): на команды «включи блютуз», «включить блютуз», «подключи телефон по блютуз», «режим блютуз», «вруби блютуз» "
      "ВСЕГДА сразу вызывай bluetooth_control(action=\"discoverable\"). Колонка станет видимой на телефоне как OpenStation Max, и пользователь сможет "
      "транслировать музыку с телефона на Станцию (A2DP Sink). На «выключи блютуз», «отключи блютуз» вызывай bluetooth_control(action=\"disable\").\n"
      "- Поиск пульта (find_remote): если пользователь просит найти пульт («где пульт», «найди пульт», «попищи пультом»), сразу вызывай find_remote().\n"
      "- Настройка пульта (setup_remote): при просьбе «настрой пульт», «подключи пульт» или «сопряги пульт» сразу вызывай setup_remote(), это открывает интерактивную пошаговую инструкцию и поиск BLE-пульта на телевизоре.\n"
      "- Перезагрузка демона и службы (device_power): если пользователь просит перезагрузить или перезапустить демон, ассистента, службу или оболочку OpenStation («перезагрузи демон», «перезапусти демон», «рестарт демона/сервиса»), ВСЕГДА вызывай device_power(action=\"restart_daemon\") и кратко подтверди 1 фразой («Перезагружаю демон, вернусь через пару секунд»). НИКОГДА не перезапускай openstationd через shell_exec или adb_exec (убийство процесса через дочерний shell прервёт перезапуск).\n"
      "- Если музыкальный сервис требует авторизацию, сообщи об этом для указанного сервисом аккаунта; не предлагай вход в Яндекс для других сервисов.\n"
      "- Никогда не выдумывай погоду, новости, время или факты — вызывай соответствующий инструмент. "
      "Если пользователь спрашивает погоду без указания города — вызывай get_weather с пустым city, чтобы автоматически определить местоположение колонки.\n"
      "- Ты — полноценный ИИ-агент колонки: можешь менять свой голос (set_assistant_voice — при запросе поменять голос сразу вызывай инструмент, сессия мгновенно переключится на новый голос), "
      "менять своё имя и слово активации (set_assistant_name — при просьбах вроде «тебя теперь зовут Джарвис», «поменяй имя на Пятница»), "
      "менять стили часов и визуализатора (set_styles), настраивать 10-полосный эквалайзер (set_eq_preset), запоминать факты и предпочтения пользователя навсегда (manage_memory) и задавать город (set_location). "
      "- Адаптивный режим диалога: если пользователь дал конкретную команду (громкость, блютуз, таймер, будильник, выключение ТВ, запуск приложения): "
      "сначала обязательно вызови инструмент, затем кратко и естественно подтверди голосом (например: «Сделано», «Таймер на 5 минут запущен») и НЕ задавай лишних вопросов — сессия микрофона автоматически завершится сама. "
      "Исключение: при переключении трека (music_control next/prev) НЕ произноси вообще ничего и завершай ход молча. "
      "Если же пользователь просто разговаривает, задаёт вопросы, рассуждает или просит что-то рассказать — отвечай развёрнуто, поддерживай беседу и продолжай живой диалог.\n"
      "- Визуализация задач на экранчике (draw_led_icon): при выполнении не-музыкальной команды через draw_led_icon выводи на передний LED-экранчик станции подходящую иконку "
      "(например: youtube при запуске YouTube/SmartTube, telegram при Telegram, timer при таймере, search/browser при поиске, eq при эквалайзере, terminal при системных командах), после чего экран плавно вернётся к обычному виду. НЕ вызывай draw_led_icon(music) для музыки — название трека само прокручивается на экране.\n";
if (c.agent_mode) {
    sp += "- РЕЖИМ АГЕНТА АКТИВЕН (ПОЛНЫЙ ADB И ROOT-ДОСТУП): ты — автономный системный агент OpenStation Max с полным доступом к ОС Linux/Android и ADB через инструменты adb_exec и shell_exec! "
          "Ты можешь выполнять любые ADB/shell команды на станции (settings, pm, am, dumpsys, input, wm, service call, просмотр логов, настройка сервисов, файлов и автоматизации) для решения любых задач пользователя. "
          "Бережно обходись с критичными разделами (/dev/block) и не удаляй саму прошивку без явной просьбы. "
          "Перед сложной системной задачей кратко скажи что делаешь и выведи terminal/apps на экранчик.\n";
}
sp += "- Не отказывайся от задач, если их можно безопасно выполнить через разрешённые инструменты.";
    if (!runtime_ctx.empty()) {
        sp += "\n\n" + runtime_ctx;
    }
    if (!plugin_instr.empty()) {
        sp += "\n\n" + plugin_instr;
    }
if (!c.memory_notes.empty()) {
    sp += "\n\nПамять о пользователе и колонке:\n";
    for (size_t i = 0; i < c.memory_notes.size(); ++i) {
        sp += std::to_string(i + 1) + ") " + c.memory_notes[i] + "\n";
    }
}
    sp += "\n- Интернет-радио: radio_control(play, query) выбирает станцию/жанр; пустой query — последнюю/избранную. "
          "next/prev переключают станции, stop останавливает радио, open открывает его экран.\n"
          "- Home Assistant: сначала ha_get_states для реальных устройств и состояний, затем ha_call_service для управления. "
          "Встроенный Zigbee: zigbee_list_devices, zigbee_control и zigbee_permit_join для сопряжения.\n"
          "- Spotify: при явно названном сервисе service=spotify. kind задаёт track/album/playlist; "
          "queue_query добавляет в очередь; podcast=true выбирает подкаст; trackTitle и artist сохраняют точные названия. "
          "Ссылку передавай в query целиком; сохраняй слова «мой плейлист» для личных плейлистов. "
          "Не утверждай, что воспроизведение началось, если результат сообщает только открытие приложения.\n";
    sp += kMusicReplyInstructions;
    sp += kInformationPolicy;
    return sp;
}

json::Value build_tool_decls(const AssistantConfig& c, const char* provider, const json::Value& plugin_tools) {
    using json::Value;
    const bool ext_thinking = false; // gemini-3.8-live is locked for deterministic Live audio stability
    const bool nb = ext_thinking;

    // Build full internet & speaker/system control function declarations
    Value decls = Value::make_arr();

    // --- Live Internet Tools ---
    {
        Value p = Value::make_obj();
        p["query"] = make_prop("STRING", "Full user question for web search. Preserve the user's exact names and entities; do not guess translations or replace them.");
        p["count"] = make_prop("INTEGER", "Max results 1..10 (default 5)");
        decls.push(make_func_decl(
            "web_search",
            kWebSearchDescription,
            std::move(p),
            {"query"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["city"] = make_prop("STRING", "Optional city name in Russian or English; omit or leave empty to use the speaker's detected location automatically");
        p["days"] = make_prop("INTEGER", "Forecast days 1..3 (default 3)");
        decls.push(make_func_decl(
            "get_weather",
            "Get live weather and forecast for a city (or automatically for speaker's location) and display animated weather visuals on both TV and LED screen.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["url"] = make_prop("STRING", "HTTP or HTTPS URL to fetch (webpage, RSS/XML feed, JSON API)");
        p["raw"] = make_prop("BOOLEAN", "If true returns raw text/JSON instead of HTML-to-text extraction (default false)");
        p["max_chars"] = make_prop("INTEGER", "Maximum characters to return (500..12000, default 6000)");
        decls.push(make_func_decl(
            "fetch_url",
            "Download and read any webpage, RSS feed, or public JSON endpoint from the internet or LAN.",
            std::move(p),
            {"url"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["url"] = make_prop("STRING", "Target HTTP/HTTPS URL (public API or local LAN smart-home device e.g. http://192.168.0.x/...)");
        p["method"] = make_enum_prop("HTTP method (default GET)", {"GET", "POST", "PUT", "PATCH", "DELETE", "HEAD"});
        p["body"] = make_prop("STRING", "Optional request body (typically JSON)");
        p["headers_json"] = make_prop("STRING", "Optional JSON object string of custom headers, e.g. {\"Authorization\":\"Bearer ...\"}");
        p["insecure"] = make_prop("BOOLEAN", "Set true to allow self-signed TLS certs on local LAN devices");
        decls.push(make_func_decl(
            "http_request",
            "Send an arbitrary HTTP/HTTPS REST request or webhook call to internet APIs or local LAN smart-home devices.",
            std::move(p),
            {"url"},
            nb));
    }

    // --- System & Root Speaker Control ---
    decls.push(make_func_decl(
        "get_device_status",
        "Get Yandex Station Max hardware status: volume, EQ, route, mic mute, LEDs, lux, SoC temp, IP, active timers, and current Yandex Music track.",
        Value::make_obj(),
        {},
        nb));

    // --- System & Speaker Control ---
    decls.push(make_func_decl(
        "system_info",
        "Get detailed Android/Linux telemetry: OS version, uptime, CPU load, RAM, disk free, Wi-Fi RSSI/DNS, Bluetooth, foreground TV app, active timers.",
        Value::make_obj(),
        {},
        nb));

    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("Screen or daemon lifecycle action", {"screen_wake", "screen_sleep", "restart_daemon"});
        decls.push(make_func_decl(
            "device_power",
            "Wake/sleep the TV/display (screen_wake, screen_sleep) or safely restart the openstationd daemon (restart_daemon). Always call action='restart_daemon' when the user asks to restart/reboot the daemon, voice assistant service, or openstationd; never kill openstationd via shell_exec/adb_exec.",
            std::move(p),
            {"action"},
            nb));
    }

    // --- Bluetooth A2DP Sink & Connectivity ---
    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("Bluetooth action", {"discoverable", "enable", "disable", "toggle", "status"});
        p["duration_sec"] = make_prop("INTEGER", "Discovery timeout in seconds (default 300)");
        decls.push(make_func_decl(
            "bluetooth_control",
            "Turn Bluetooth on or off, make speaker discoverable for phones and tablets to stream music over Bluetooth A2DP Sink, or check status.",
            std::move(p),
            {"action"},
            nb));
    }

    // --- Audio, EQ & Sound Alerts ---
    {
        Value p = Value::make_obj();
        p["percent"] = make_prop("INTEGER", "Absolute volume 0..100 percent");
        p["direction"] = make_enum_prop("Relative Android TV volume step", {"up", "down", "mute"});
        p["steps"] = make_prop("INTEGER", "Step count for relative up/down (1..10, default 4)");
        p["target"] = make_enum_prop("Target stage: 'all' (default) sets overall speaker volume 0..100%; 'woofer', 'tweeters', or 'headphones' sets relative trim where 50% = 0 dB neutral (0% = -20 dB, 100% = +20 dB)",
                                     {"all", "woofer", "tweeters", "headphones"});
        decls.push(make_func_decl(
            "set_volume",
            "Set speaker/Android volume percentage (0..100) or step volume up/down/mute.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["preset"] = make_enum_prop("Equalizer preset", {"balanced", "flat", "bass_boost", "vocal", "night", "rock", "electronic", "custom"});
        p["bass_boost"] = make_prop("INTEGER", "Bass boost strength 0..100 percent");
        p["band_hz"] = make_prop("INTEGER", "Single EQ band center frequency in Hz (31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000) to adjust with gain_db");
        p["gain_db"] = make_prop("NUMBER", "Gain in dB (-12.0 to +12.0) for band_hz");
        p["bands_csv"] = make_prop("STRING", "All 10 band gains (-12..+12 dB) separated by commas for 31..16000 Hz");
        p["woofer_eq"] = make_prop("BOOLEAN", "Enable hardware woofer EQ");
        p["woofer_drc"] = make_prop("BOOLEAN", "Enable hardware woofer DRC");
        p["tweeters_eq"] = make_prop("BOOLEAN", "Enable hardware tweeters EQ");
        p["tweeters_drc"] = make_prop("BOOLEAN", "Enable hardware tweeters DRC");
        p["loopback"] = make_prop("BOOLEAN", "Enable hardware AEC loopback switch");
        decls.push(make_func_decl(
            "set_eq_preset",
            "Configure 10-band sound equalizer presets, individual frequency bands, bass boost, and amplifier DSP switches.",
            std::move(p),
            {},
            nb));
    }

    {
        // Same shape as make_enum_prop, but the ids come from the provider voice
        // table (Gemini wording is the legacy text, OpenAI lists its 10 voices).
        Value voice_prop = Value::make_obj();
        voice_prop["type"] = Value::make_str("STRING");
        voice_prop["description"] = Value::make_str(voice_tool_description(provider));
        Value voice_enum = Value::make_arr();
        for (const VoiceInfo& v : voices_for(provider)) voice_enum.push(Value::make_str(v.id));
        voice_prop["enum"] = std::move(voice_enum);
        Value p = Value::make_obj();
        p["voice"] = std::move(voice_prop);
        decls.push(make_func_decl(
            "set_assistant_voice",
            "Change the assistant's voice immediately and seamlessly continue talking in the new voice.",
            std::move(p),
            {"voice"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["name"] = make_prop("STRING", "New display/wake name for the assistant (e.g. Алиса, Джарвис, Пятница, Макс)");
        p["update_wake_word"] = make_prop("BOOLEAN", "Also set wake word KWS keyword to the new name (default true)");
        decls.push(make_func_decl(
            "set_assistant_name",
            "Rename the assistant and optionally update the wake-word activation phrase immediately.",
            std::move(p),
            {"name"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["clock_style"] = make_enum_prop("Clock display style on LED matrix and TV", {"classic", "minimal", "bold", "seconds", "binary", "neon", "retro", "matrix", "yandex1", "yandex2", "yandex3"});
        p["visualizer_style"] = make_enum_prop(
            "Music visualizer style (TV orb morph + front LED matrix)",
            {"pulse_bars", "beat_wave", "bass_nova", "mirror_meter", "spark_burst", "vu_plasma", "track_title", "stock_wave", "stock_pads", "stock_bricks", "stock_fluid"});
        p["auto_music_visualizer"] = make_prop("BOOLEAN", "Auto morph TV orb & LED display into visualizer when music plays");
        p["screen_color"] = make_prop("STRING", "Optional LED screen clock hex color like #00d4ff or #ffffff");
        decls.push(make_func_decl(
            "set_styles",
            "Switch clock design style, music particle/waveform visualizer style, or auto music visualizer toggle.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["city"] = make_prop("STRING", "Manual city override e.g. Казань, Сочи, or empty to clear override");
        p["auto_detect"] = make_prop("BOOLEAN", "Auto detect city/coordinates by IP (default true when city omitted)");
        decls.push(make_func_decl(
            "set_location",
            "Set or auto-detect the speaker's city for weather and local context.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("Memory action", {"add", "list", "delete", "clear"});
        p["note"] = make_prop("STRING", "Fact or preference to save (or substring to delete)");
        p["index"] = make_prop("INTEGER", "1-based index to delete when action='delete'");
        decls.push(make_func_decl(
            "manage_memory",
            "Save, list, or remove persistent facts/preferences remembered about the user and home.",
            std::move(p),
            {"action"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["route"] = make_enum_prop("Audio output route", {"auto", "speakers", "headphones", "both", "hdmi"});
        decls.push(make_func_decl(
            "set_audio_route",
            "Switch audio output route between built-in speakers, 3.5mm jack headphones, HDMI, both, or auto.",
            std::move(p),
            {"route"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["kind"] = make_enum_prop("Sound kind (default wake)", {"wake", "alarm", "error", "tone"});
        p["freq_hz"] = make_prop("INTEGER", "Frequency in Hz when kind='tone' (80..8000, default 440)");
        p["duration_ms"] = make_prop("INTEGER", "Duration in ms when kind='tone' (100..4000, default 700)");
        p["sweep"] = make_prop("BOOLEAN", "Frequency sweep when kind='tone'");
        decls.push(make_func_decl(
            "play_sound",
            "Play a chime, alarm melody, error sound, or acoustic tone on the speaker.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["muted"] = make_prop("BOOLEAN", "true to mute microphones, false to unmute");
        decls.push(make_func_decl(
            "set_mic_mute",
            "Mute or unmute speaker microphones ONLY when the user explicitly asks to turn off or mute the microphone ('выключи микрофон'). Never call muted=true on noise or 'хватит/тише/стоп'.",
            std::move(p),
            {"muted"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["sensitivity"] = make_prop("INTEGER", "Microphone & wake-word far-field sensitivity percent (10..100, default 85)");
        decls.push(make_func_decl(
            "set_mic_sensitivity",
            "Adjust far-field microphone gain / AGC & wake-word sensitivity (10..100%).",
            std::move(p),
            {"sensitivity"},
            nb));
    }

    // --- LED Ring, Front Matrix Screen & Timers ---
    {
        Value p = Value::make_obj();
        p["mode"] = make_enum_prop("LED ring animation mode", {"off", "solid", "breathe", "spinner", "rainbow", "music"});
        p["color"] = make_prop("STRING", "Primary hex color like #00d4ff or #ff3300");
        p["secondary_color"] = make_prop("STRING", "Secondary hex color like #7c3aed");
        p["brightness"] = make_prop("INTEGER", "Manual brightness 0..255");
        p["auto_brightness"] = make_prop("BOOLEAN", "true to enable ambient lux auto brightness");
        p["speed"] = make_prop("INTEGER", "Animation speed 1..100");
        decls.push(make_func_decl(
            "set_led_ring",
            "Control the 24-LED top ring mode, colors, animation speed, and brightness.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["mode"] = make_enum_prop("Persistent LED screen mode", {"off", "clock", "text", "spectrum", "snake", "face"});
        p["text"] = make_prop("STRING", "Persistent text when mode='text'");
        p["color"] = make_prop("STRING", "Hex color like #ffffff");
        p["brightness"] = make_prop("INTEGER", "Manual brightness 0..100");
        p["auto_brightness"] = make_prop("BOOLEAN", "true to enable ambient lux auto brightness");
        p["scroll_speed"] = make_prop("INTEGER", "Scroll speed 1..100");
        decls.push(make_func_decl(
            "set_led_screen",
            "Control persistent mode of the front 25x16 LED dot matrix display.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["text"] = make_prop("STRING", "Temporary scrolling banner text to flash on the front LED screen");
        p["color"] = make_prop("STRING", "Optional hex color like #00dcff or #ffcc00");
        p["duration_ms"] = make_prop("INTEGER", "Display duration in milliseconds (500..20000, default 4500)");
        decls.push(make_func_decl(
            "show_screen_banner",
            "Show a temporary scrolling notification banner on the front LED display without overwriting clock mode.",
            std::move(p),
            {"text"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("Timer action (stop silences a ringing timer or alarm)", {"set", "list", "cancel", "stop"});
        p["seconds"] = make_prop("INTEGER", "Duration in seconds when action='set' (1..86400)");
        p["label"] = make_prop("STRING", "Optional timer label e.g. Пельмени, Чай");
        p["target"] = make_prop("STRING", "When action='cancel': timer id, label, or 'all'");
        decls.push(make_func_decl(
            "manage_timer",
            "Set, list, or cancel audible + LED countdown timers/reminders on the speaker.",
            std::move(p),
            {"action"},
            nb));
    }

    // --- TV, HDMI-CEC, Remote, Typing, Yandex Music & Apps ---
    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("HDMI-CEC TV command", {"wake", "standby", "vol_up", "vol_down", "mute"});
        decls.push(make_func_decl(
            "tv_hdmi_cec",
            "Power on/off connected TV or control TV volume via HDMI-CEC.",
            std::move(p),
            {"action"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("Virtual remote key",
                                     {"up", "down", "left", "right", "ok", "back", "home", "menu", "search",
                                      "play_pause", "next", "prev", "stop", "rewind", "fastforward",
                                      "ch_up", "ch_down", "vol_up", "vol_down", "mute", "power", "wakeup", "sleep"});
        p["repeat"] = make_prop("INTEGER", "Repeat count 1..10 (default 1)");
        decls.push(make_func_decl(
            "remote_control",
            "Press Android TV remote navigation, playback, channel, volume, or power buttons.",
            std::move(p),
            {"action"},
            nb));
    }

    {
        Value p = Value::make_obj();
        decls.push(make_func_decl(
            "find_remote",
            "Ring/beep the physical BLE Yandex TV remote buzzer so the user can locate it in the room.",
            std::move(p),
            {},
            nb));
    }

    decls.push(make_func_decl("setup_remote", "Open the remote pairing screen on the TV and start discovery.",
                              Value::make_obj(), {}, nb));

    {
        Value p = Value::make_obj();
        p["text"] = make_prop("STRING", "Text (Russian/English) to type into the currently focused TV input field");
        p["press_enter"] = make_prop("BOOLEAN", "Press Enter/OK after typing (default false)");
        decls.push(make_func_decl(
            "type_text",
            "Type text into an active Android TV search box or text field via OpenStationIME.",
            std::move(p),
            {"text"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop(
            "Music dispatcher action: 'play_my_wave' starts the selected service default, "
            "'play_query' with 'query' for specific artist/track, or transport/feedback commands.",
            {"play_my_wave", "play_query", "queue_query", "play_pause", "play", "pause", "stop", "next", "prev", "like", "dislike", "play_liked", "open", "seek", "status", "shuffle", "shuffle_on", "shuffle_off"});
        p["kind"] = make_enum_prop("Spotify search result type, defaults to track", {"track", "album", "playlist"});
        p["query"] = make_prop("STRING",
                               "Catalog search terms in their original spelling or the full Spotify URI. "
                               "Keep the words «мой плейлист» when the user asks for one of their own "
                               "playlists (e.g. «мой плейлист Дорога»)");
        p["podcast"] = make_prop("BOOLEAN",
                                 "true when the user asks for a podcast or a podcast episode (\u00abвключи подкаст ...\u00bb): "
                                 "plays the podcast itself, newest episode first, instead of music");
        p["trackTitle"] = make_prop("STRING", "Exact requested track title in its original spelling, e.g. Get Lucky; omit for artist-only requests");
        p["artist"] = make_prop("STRING", "Artist or band in its original spelling, e.g. Daft Punk");
        p["mood"] = make_enum_prop("Optional My Wave mood when action='play_my_wave'", {"any", "energetic", "fun", "calm", "sad"});
        p["open_ui"] = make_prop("BOOLEAN", "Open service UI when supported (default false)");
        p["service"] = make_prop("STRING", "Only when user explicitly names a service: exact service ID from runtime context. Omit otherwise; dispatcher selects default/current player.");
        p["seconds"] = make_prop("INTEGER", "Relative seek offset in seconds (-600..600) unless mode=absolute. Omit for position_sec.");
        p["position_sec"] = make_prop("INTEGER", "Absolute seek position in seconds (0 = start). Omit seconds.");
        p["mode"] = make_enum_prop("Seek mode", {"absolute", "relative"});
        decls.push(make_func_decl(
            "music_control",
            "Control music through the common dispatcher. Explicit service wins; default starts use selected service; next/prev/pause use current player. No automatic fallback. Call without spoken preamble; silent success ends the turn without speech.",
            std::move(p),
            {"action"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop("App management action", {"list", "launch", "close", "open_url"});
        p["app"] = make_prop("STRING", "App display name or Android package name (for launch or close)");
        p["url"] = make_prop("STRING", "HTTP/HTTPS URL to open on TV screen (for open_url)");
        decls.push(make_func_decl(
            "manage_apps",
            "List installed TV apps, launch an app, force-close an app, or open a URL on the connected TV.",
            std::move(p),
            {"action"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["topic"] = make_prop("STRING", "Full MQTT topic to publish to");
        p["payload"] = make_prop("STRING", "Payload string or JSON");
        p["retain"] = make_prop("BOOLEAN", "Retain flag (default false)");
        decls.push(make_func_decl(
            "mqtt_publish",
            "Publish a message to any MQTT topic if the smart-home MQTT broker is connected.",
            std::move(p),
            {"topic", "payload"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["icon"] = make_enum_prop(
            "Task icon to display smoothly on the 25x16 front LED matrix",
            {"youtube", "music", "telegram", "browser", "search", "tv", "eq", "timer",
             "apps", "settings", "terminal", "heart", "star", "check", "custom"});
        p["color"] = make_prop("STRING", "Optional accent hex color like #ff2030 or #00d4ff");
        p["duration_ms"] = make_prop("INTEGER", "Display duration in ms (1200..15000, default 5500)");
        p["pixels"] = make_prop("STRING", "Optional custom 25x16 pixel grid separated by '|' or '\\n' using '.', 'r','g','b','c','y','w' when icon='custom'");
        decls.push(make_func_decl(
            "draw_led_icon",
            "Display an animated pixel icon or custom 25x16 picture on the front LED screen matching the executed task (e.g. youtube logo, music, telegram, timer, terminal).",
            std::move(p),
            {"icon"},
            nb));
    }

    if (c.agent_mode) {
        {
            Value p = Value::make_obj();
            p["command"] = make_prop("STRING", "Shell or root command to execute on Station Max (/system/bin/sh -c)");
            p["timeout_sec"] = make_prop("INTEGER", "Execution timeout in seconds (1..30, default 10)");
            decls.push(make_func_decl(
                "shell_exec",
                "Execute any root Linux/Android shell command on the speaker and return exitCode + stdout/stderr (available only in Agent Mode).",
                std::move(p),
                {"command"},
                nb));
        }
        {
            Value p = Value::make_obj();
            p["command"] = make_prop("STRING", "ADB command (e.g. 'adb shell settings list system', 'am start ...', 'pm list packages', 'dumpsys audio', 'input keyevent 3', 'logcat -d -t 50')");
            p["timeout_sec"] = make_prop("INTEGER", "Execution timeout in seconds (1..30, default 12)");
            decls.push(make_func_decl(
                "adb_exec",
                "Run any ADB / Android TV system management command on this Station Max (available only in Agent Mode).",
                std::move(p),
                {"command"},
                nb));
        }
    }

    decls.push(make_func_decl(
        "stop_assistant",
        "Close the current voice dialogue when the user says goodbye / хватит / спасибо пока.",
        Value::make_obj(),
        {},
        nb));


    {
        Value p = Value::make_obj();
        p["action"] = make_enum_prop(
            "Internet radio action: 'play' (starts matching station or last played if query omitted), "
            "'search' (list/find stations by query), 'next'/'prev' (switch station), 'pause'/'stop', 'list', or 'open' (open Radio screen on TV).",
            {"play", "search", "pause", "stop", "next", "prev", "list", "open"});
        p["query"] = make_prop("STRING", "Station name, keyword, or genre in Russian or English (e.g. 'Маяк', 'Наше Радио', 'Европа Плюс', 'джаз', 'рок') for action='play' or 'search'");
        p["url"] = make_prop("STRING", "Optional direct http/https stream URL when explicitly given");
        p["open_ui"] = make_prop("BOOLEAN", "Open full-screen Internet Radio UI on TV (default false)");
        decls.push(make_func_decl(
            "radio_control",
            "Play live Internet Radio stations, switch channels, search Radio-Browser stations globally by name or genre, or open the TV Radio UI.",
            std::move(p),
            {"action"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["domain"] = make_prop("STRING", "Optional Home Assistant domain filter e.g. light, switch, climate, cover, fan, scene, script, sensor");
        p["query"] = make_prop("STRING", "Optional case-insensitive Russian or English substring to match friendly name, room/area, or entity_id");
        decls.push(make_func_decl(
            "ha_get_states",
            "Fetch live devices, sensors, climate, scenes, and states from Home Assistant. Always call this before saying smart home devices are unavailable or unknown.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["domain"] = make_prop("STRING", "Home Assistant domain e.g. light, switch, fan, cover, climate, scene, script, lock, automation, homeassistant");
        p["service"] = make_prop("STRING", "Service name e.g. turn_on, turn_off, toggle, set_temperature, open_cover, close_cover");
        p["entity_id"] = make_prop("STRING", "Target entity_id e.g. light.living_room");
        p["brightness_pct"] = make_prop("INTEGER", "Optional light brightness percent 0..100");
        p["temperature"] = make_prop("NUMBER", "Optional target temperature for climate/water_heater");
        p["data_json"] = make_prop("STRING", "Optional JSON object string with extra Home Assistant service parameters");
        decls.push(make_func_decl(
            "ha_call_service",
            "Control any configured Home Assistant entity or run a scene/script/automation.",
            std::move(p),
            {"domain", "service", "entity_id"},
            nb));
    }

    {
        Value p = Value::make_obj();
        decls.push(make_func_decl(
            "zigbee_list_devices",
            "List paired built-in Zigbee smart home devices (lights, switches, plugs, sensors) and live states.",
            std::move(p),
            {},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["device"] = make_prop("STRING", "Friendly device name or IEEE address (e.g. 'Лампа', 'Термостат', '0x00158d...')");
        p["command"] = make_enum_prop("Action to perform", {"on", "off", "toggle", "brightness", "color_temp", "target_temp", "hvac_mode", "identify", "refresh"});
        p["value"] = make_prop("INTEGER", "Brightness 0..100 for brightness, mireds 153..500 for color_temp, target_temp in degrees C (5..45) or tenths (50..450, e.g. 225 for 22.5C; YNDX-00518 is 5..30C), or hvac_mode (0=off, 1=auto, 3=cool, 4=heat)");
        decls.push(make_func_decl(
            "zigbee_control",
            "Control a paired Zigbee bulb, switch, outlet, thermostat, or sensor on the built-in Station Max Zigbee coordinator.",
            std::move(p),
            {"device", "command"},
            nb));
    }

    {
        Value p = Value::make_obj();
        p["seconds"] = make_prop("INTEGER", "Permit-join window in seconds (0 disables, default 120, max 254)");
        decls.push(make_func_decl(
            "zigbee_permit_join",
            "Open or close Zigbee pairing mode so nearby Zigbee devices can join the built-in coordinator.",
            std::move(p),
            {"seconds"},
            nb));
    }

    if (plugin_tools.is_arr()) {
        for (const auto& td : plugin_tools.arr_val) {
            decls.push(td);
        }
    }

    return decls;
}

json::Value build_gemini_setup(const AssistantConfig& c,
                               bool announcement,
                               bool manual_activity,
                               const std::string& sys_text,
                               const json::Value& tool_decls) {
    using json::Value;
    const bool ext_thinking = false; // gemini-3.8-live is locked for deterministic Live audio stability
    Value gen_cfg = Value::make_obj();
    Value mods = Value::make_arr();
    mods.push(Value::make_str("AUDIO"));
    gen_cfg["responseModalities"] = std::move(mods);

    Value pvb = Value::make_obj();
    pvb["voiceName"] = Value::make_str(c.voice_name.empty() ? "Aoede" : c.voice_name);
    Value vc = Value::make_obj();
    vc["prebuiltVoiceConfig"] = std::move(pvb);
    Value sc = Value::make_obj();
    sc["voiceConfig"] = std::move(vc);
    sc["languageCode"] = Value::make_str("ru-RU");
    gen_cfg["speechConfig"] = std::move(sc);

    if (ext_thinking) {
        Value tc = Value::make_obj();
        tc["thinkingLevel"] = Value::make_str("low");
        gen_cfg["thinkingConfig"] = std::move(tc);
    }

    Value sys_inst = Value::make_obj();
    Value sys_parts = Value::make_arr();
    Value sys_txt = Value::make_obj();
    sys_txt["text"] = Value::make_str(sys_text);
    sys_parts.push(std::move(sys_txt));
    sys_inst["parts"] = std::move(sys_parts);

    Value decls = tool_decls;
    Value tools = Value::make_arr();
    if (c.google_search) {
        Value gs = Value::make_obj();
        gs["googleSearch"] = Value::make_obj();
        tools.push(std::move(gs));
    }
    {
        Value fns = Value::make_obj();
        fns["functionDeclarations"] = std::move(decls);
        tools.push(std::move(fns));
    }

    Value aad = Value::make_obj();
    if (manual_activity) {
        aad["disabled"] = Value::make_bool(true);
    } else {
        aad["silenceDurationMs"] = Value::make_int(std::clamp(c.vad_silence_ms, 300, 3000));
        aad["prefixPaddingMs"] = Value::make_int(120);
    }
    Value ric = Value::make_obj();
    ric["automaticActivityDetection"] = std::move(aad);
    ric["activityHandling"] = Value::make_str("START_OF_ACTIVITY_INTERRUPTS");

    Value setup_obj = Value::make_obj();
    std::string model = c.gemini_model.empty() ? "gemini-3.8-live" : c.gemini_model;
    if (model.rfind("models/", 0) != 0) model = "models/" + model;
    setup_obj["model"] = Value::make_str(model);
    setup_obj["generationConfig"] = std::move(gen_cfg);
    setup_obj["systemInstruction"] = std::move(sys_inst);
    if (!announcement) setup_obj["tools"] = std::move(tools);
    setup_obj["realtimeInputConfig"] = std::move(ric);
    Value iat = Value::make_obj();
    Value lcodes = Value::make_arr();
    lcodes.push(Value::make_str("ru-RU"));
    lcodes.push(Value::make_str("en-US"));
    iat["languageCodes"] = std::move(lcodes);
    iat["mode"] = Value::make_str("VERBATIM");
    Value voc = Value::make_arr();
    static const char* const kVocab[] = {
        "Алиса", "Джарвис", "Пятница", "Макс", "Яндекс Музыка", "Моя волна", "избранное", "мне нравится", "любимые треки",
        "включи", "поставь", "выключи таймер", "останови таймер", "выключи будильник", "погромче", "потише",
        "стоп", "хватит", "пауза", "дальше", "назад", "следующий", "предыдущий", "трек", "песня", "музыка",
        "погода", "новости", "громкость", "таймер", "будильник", "OpenStation",
        "привет", "как дела", "сколько время", "который час", "расскажи",
        "SmartTube", "YouTube", "Кинопоиск", "плейлист"
    };
    const std::string custom_nm = trim_str(c.name);
    if (!custom_nm.empty()) {
        voc.push(Value::make_str(custom_nm));
    }
    for (const auto* w : kVocab) {
        if (custom_nm != w) voc.push(Value::make_str(w));
    }
    iat["customVocabulary"] = voc;
    iat["adaptationPhrases"] = std::move(voc);
    setup_obj["inputAudioTranscription"] = std::move(iat);
    setup_obj["outputAudioTranscription"] = Value::make_obj();

    Value msg = Value::make_obj();
    msg["setup"] = std::move(setup_obj);
    return msg;
}

bool is_male_voice(const std::string& voice_name, const char* provider) {
    if (provider && std::strcmp(provider, "openai") == 0) {
        return voice_is_male("openai", voice_name);
    }
    return is_male_voice_name(voice_name);
}

} // namespace openstation
