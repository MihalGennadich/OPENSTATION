# Система плагинов OpenStation Max (v2)

OpenStation Max использует модульную офлайн-архитектуру плагинов (`schemaVersion: 2`):

- **Встроенные нативные модули (`INativePlugin`)** компилируются в `openstationd`, работают без доступа в интернет, имеют доступ к нативному состоянию и телеметрии (`runtime`) и управляются в реальном времени через веб-интерфейс и голосового ассистента.
- **Локальные JSON-модули** можно при необходимости установить прямо в веб-пульте (`Плагины → + Локальный JSON`) через `POST /api/plugins/install`.

## Встроенные модули

- **`dsp` (`DSP Audio Studio`)** — многоступенчатый аудиопроцессор:
  1. **Android `DynamicsProcessing` (API 28, Session 0):** входной `Pre-Gain`, 3-полосный многополосный компрессор (`MBC`), 6-полосный тональный пост-эквалайзер (`PostEq` с контуром тонкомпенсации и разборчивости) и брикволл-лимитер.
  2. **Аппаратный DSP усилителей `SY6045S` (`/dev/i2c-2` @ `0x2a`/`0x2b`, 48 кГц IIR):** сабсоник-фильтр 4-го порядка, режекция 120 Гц, фазовая коррекция 260 Гц, низкочастотный и ВЧ-шельфы, а также аппаратные ALSA-переключатели EQ/DRC.
  3. **Голосовой инструмент `plugin_dsp`** для управления профилями (`studio`, `bass_punch`, `club`, `vocal_clarity`, `night`, `stock`) и параметрами с голоса.

## HTTP API (`/api/plugins`)

- `GET /api/plugins` — мгновенно возвращает все зарегистрированные модули, текущие настройки и живую телеметрию `runtime`.
- `POST /api/plugins/toggle` — `{ "id": "dsp", "enabled": true|false }` (при выключении переводит DSP в байпас и восстанавливает штатные регистры усилителя).
- `POST /api/plugins/settings` — `{ "id": "dsp", "settings": { ... } }`.
- `POST /api/plugins/action` — `{ "id": "dsp", "actionId": "...", "args": { ... } }`.
- `POST /api/plugins/install` / `POST /api/plugins/uninstall` — установка и удаление пользовательских локальных JSON-модулей (`builtin`-модули защищены от удаления).

## Host API v3 (встроенные модули)

Нативные модули (`INativePlugin`) получают `PluginHost` в `attach_host()` до `on_init()`:

- `announce(text, "alert"|"announcement")` — очередь объявлений, не прерывает диалог;
- `apply_assistant_profile(profile)` / `clear_assistant_profile()` — голос, характер, температура, пауза;
- `preview_voice(voice, text)` / `greet(text)` — разовая прослушка и приветствие;
- `assistant_state()` — состояние ассистента без секретов;
- `play_chime()` — сирена/чин перед оповещением;
- `led_animation(kind, ms)` — `bpla`, `rocket`, `wind`, `sea_storm`, `clear`, `face_classic`, `face_humanoid`, `face_cyber_demon`;
- `led_indicator(kind)` — постоянное кольцо до `led_indicator("")`;
- `kv_get(key, out)` / `kv_set(key, value)` — личное хранилище плагина (≤64 КиБ на значение, файл `0600`);
- `http(request)` — общий HTTP-клиент (таймаут ≤15 с, тело ≤1 МиБ, SSRF-фильтр для JSON-плагинов);
- `location()` — город/координаты из `config.json` (только чтение);
- `register_http(method, path, handler)` — свой маршрут строго под `/api/plugins/<id>/…`, тело ≤64 КиБ, таймаут 2 с;
- `subscribe(event, handler)` — `assistant.transcript`, `assistant.state`, `assistant.event`;
- `emit_event(event, payload)` — событие в Web UI и UDP-мост лаунчера.

Новые поля манифеста (все опциональны): `apiVersion` (3), `permissions` (см. ниже), `uiMode` (`dsp`, `personas`, `alerts`, `generic`), `builtin`.

### Permissions

| Permission | Что разрешает |
|---|---|
| `assistant.announce` | озвучка и сирена |
| `assistant.profile` | голос/характер/температура/greet |
| `assistant.preview` | разовая прослушка голоса |
| `led.animation` | LED-сцены |
| `led.indicator` | постоянная индикация |
| `storage.kv` | личное KV-хранилище |
| `net.outbound` | внешние HTTP-запросы |
| `net.local` | доступ к LAN/127.0.0.1 |
| `http.route` | собственный webhook |
| `system.shell` | shell-runner (только встроенные/явное подтверждение) |

JSON-плагинам при установке разрешены только `storage.kv` и `net.outbound`; привилегированные разрешения нельзя выдать самому себе — они зарезервированы за встроенными модулями прошивки.

### Встроенные модули

- **`live-personas`** (`uiMode: personas`) — 6 встроенных персонажей, до 20 своих, 30 голосов, LED-лица, память беседы. Выключение снимает профиль ассистента и LED-лицо.
- **`alerts`** (`uiMode: alerts`) — radar-map, open-meteo (ветер/волна), RSS МЧС, приоритеты `rocket > bpla > sea_storm > wind`, отбой, повтор, ack, `POST /api/plugins/alerts/webhook`.

Все настройки и данные модулей хранятся в `/data/local/openstation/plugins/` и переживают OTA; `config.json` не изменяется.

### Музыкальные сервисы

Необязательный `musicService` подключает плагин к общему переключателю и голосовому диспетчеру. Контракт, форматы статуса и подтверждение команд: [MUSIC_SERVICE.md](MUSIC_SERVICE.md).

`local-unreleased.json` — отдельный список локальных исходников без проверенного опубликованного архива. Он не является каталогом установки и не должен содержать фиктивные URL или SHA-256. Публикуемый `index.json` содержит только записи релизов.

Генератор проверяет локальные манифесты и хеши их файлов, но исключает из опубликованного индекса ID из `local-unreleased.json`. Запись требует `id`, совпадающую `version`, `status: "unreleased"` и `manifestPath: "<id>/plugin.json"`; `reason` необязателен. Дубликаты, отсутствующий манифест, другие пути, URL/хеши релиза и исключение встроенного плагина считаются ошибкой.
