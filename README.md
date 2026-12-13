<div align="center">

# OpenStation Max

**Альтернативная прошивка и оболочка для Яндекс Станции Макс (`yandexstation_2`)**

[![Release](https://img.shields.io/github/v/release/Olegu621/OPENSTATION?label=Релиз&color=6c5ce7)](https://github.com/Olegu621/OPENSTATION/releases/latest)
[![Platform](https://img.shields.io/badge/Android-9_Pie_(arm64--v8a)-00b894)](#)
[![Device](https://img.shields.io/badge/Станция_Макс-0008_%7C_00052_%7C_00053-00d2ff)](#)

Голосовой ассистент **«Алиса» (Gemini Live / OpenAI Realtime + офлайн KWS)**, нативная **Яндекс Музыка**, **Spotify / AirPlay 2**, веб-пульт управления `:8080`, **Home Assistant** (Wyoming / MQTT) и полный контроль над светом, матрицей и усилителями станции.

[Скачать OpenStationFlasher.exe и ROM](https://github.com/Olegu621/OPENSTATION/releases/latest) · [Инструкция по USB-установке](docs/INSTALLER.md) · [Ручная установка по ADB](docs/MANUAL_START.md) · [Поддержать проект](https://t.tb.ru/pm_short/57J4piiwt3D)

<br/>

<img src="docs/images/01_home_orb_ready.png" alt="OpenStation Max — Главный экран Сфера" width="85%" />

</div>

---

## OpenStation Max 2.0.1

В Home Assistant режим и уставка термостата обновляются сразу после команды. Для YNDX-00518 исправлен возврат карточки в Auto при ручном выборе нагрева или выключения. До физического срабатывания клапана может пройти время.

### Облачная модель вместо Gemini

В веб-панели откройте «Алиса» → «Обработка запросов» → «Станция + облачная модель». Выберите провайдера, укажите точный ID модели из своего кабинета и собственный ключ API. Нажмите «Сохранить модель и ключ».

Поддерживаются текстовые запросы Chat Completions через [DeepSeek](https://api-docs.deepseek.com/), [GLM от Z.ai](https://docs.z.ai/api-reference/llm/chat-completion), [Qwen от Alibaba Cloud](https://www.alibabacloud.com/help/en/model-studio/compatibility-of-openai-with-dashscope) и [OpenAI](https://developers.openai.com/api/reference/resources/chat). Для Qwen скопируйте часть адреса перед `.maas.aliyuncs.com`, например `ws-abc.ap-southeast-1`. При смене провайдера или пространства нужен новый ключ. Произвольные адреса облачных API не поддерживаются.

Станция распознаёт речь и выполняет знакомые команды локально. Для других вопросов провайдер получает текст текущего вопроса и короткую системную инструкцию с именем ассистента. Аудио, заметки и история не передаются. Голосовой ввод требует локальной модели речи, озвучка полного ответа зависит от синтезатора Android. Текст ответа доступен в панели. Это режим отдельных запросов без потокового аудио Gemini Live.

Вводите ключ только в доверенной сети. Веб-панель передаёт его станции по HTTP. Ключ хранится в конфигурации станции, исключён из статуса и резервной копии и удаляется кнопкой «Удалить ключ». Станция обращается к провайдеру по HTTPS. Запросы могут быть платными.

**Ранние YNDX-0008.** Установка поверх заводской сборки `5000001236` и полное восстановление разделов этой ревизии не подтверждены. [Сброс настроек Яндекса](https://alice.yandex.ru/support/ru/station/settings/reset-max.html) и откат файлов оболочки не дают гарантии восстановления заводского образа. Если обязателен полный возврат на сток, сохраните исходную прошивку и уточните возможность восстановления в [сервисе Яндекса](https://alice.yandex.ru/support/ru/service-center).

## Что нового в OpenStation Max 2.0.0

[Выпуск 2.0.0](https://github.com/Olegu621/OPENSTATION/releases/tag/v2.0.0) добавляет OpenStation Connect, локальные сценарии умного дома, ночной режим, редактор лиц матрицы и профили звука для музыки, кино и речи. В разделе «Система» можно сохранить резервную копию настроек и проверить обновления.

Чтобы передать музыку с компьютера, откройте «Музыка» → Connect → «Приём и ночь» и получите код. Скачайте [OpenStation Connect для ПК](https://github.com/Olegu621/OPENSTATION/releases/download/v2.0.0/OpenStation-Connect-2.0.0.html), откройте файл в Chrome или Edge и введите адрес станции с портом и код. Оба устройства должны быть в одной локальной сети.

## Яндекс Станция 1

Для **YNDX-0001 (`tulip-d1`, Android 6.0.1)** готовится экспериментальная сборка OpenStation 1 на базе `1.6.76`. Код, требования и инструкции по проверке находятся в отдельной ветке. Обновления этой модели устанавливаются отдельным пакетом через ADB, у Станции Макс свой канал OTA. [Поддержка Станции 1](https://github.com/Olegu621/OPENSTATION/blob/station-1/docs/STATION_1.md)

## Возможности

- **Голосовой ассистент (Gemini Live):** двусторонний голосовой поток, 8 голосов, настраиваемый характер, локальный офлайн Wake Word (*«Алиса»* / *«Яндекс»* через Yandex KWS или `sherpa-onnx` + `silero_vad` для любого имени), команды без обращения, «Тихий ответ на шёпот», встроенный маршрут `smart-auto` / Comss DNS.
- **OpenAI Realtime (ChatGPT):** голосовой провайдер с потоковым диалогом. Выбирается в веб-пульте «Алиса → Режим → Алиса (ChatGPT)» или в мастере настройки. Нужен отдельный ключ OpenAI API; модель и голос настраиваются отдельно от Gemini. Выбранное имя, перебивание и остановка следуют [общим требованиям голосового управления](docs/VOICE_REQUIREMENTS.md). В текущей реализации используется прямое соединение с OpenAI; поле собственного SNI-прокси не используется. Ключ хранится в локальном `config.json`; перед обновлением сохраняйте конфигурацию.
- **Tool Calling:** управление Яндекс Музыкой, громкостью, EQ, подсветкой, таймерами/будильниками, Bluetooth, HDMI-CEC ТВ, запуском приложений, погодой, веб-поиском и устройствами **Home Assistant** (`ha_get_states`, `ha_call_service`).
- **ТВ-лаунчер (`OpenStationLauncher`):** 3 экрана (*«Сфера» ↔ «Музыка и ТВ» ↔ «Станция»*), системный оверлей поверх приложений, встроенный **Маркет** приложений, 10-полосный EQ с лимитером, 4K-скринсейверы, 5-шаговый мастер настройки и OTA-обновления.
- **Музыка и стриминг:** нативная Яндекс Музыка (Моя волна, поиск, коллекция, фоновый `ExoPlayer`), **Spotify** + **Spotify Connect**, **AirPlay 2**, режим **Bluetooth-колонки (A2DP Sink)** (5 нажатий кнопки *Mute* или голос).
- **Веб-пульт (`http://<IP>:8080` / `http://station-max.local:8080`):** настройка всех параметров в реальном времени по WebSocket, сенсорный D-Pad + HDMI-CEC, ввод RU/EN текста на ТВ, мониторинг 16 каналов микрофонов, логи демона.
  > Веб-пульт работает по локальному HTTP без пароля — используйте порт `8080` только внутри доверенной домашней сети.
- **Умный дом и железо (`openstationd`):** 24 RGB LED-кольцо (`fb4`) и матричный экран 25×16 (`fb5`) с автояркостью `ltr308als01`, ранний старт анимации (`bootlogod`), управление усилителями `SY6045S`/`TAS5825M` и ЦАП `ES8156`/`PCM1774`, кнопки и поворотное кольцо, **Wyoming Satellite** (`:10700`), **MQTT Auto-Discovery**.

<details>
<summary><b>Скриншоты интерфейса ТВ и веб-пульта</b></summary>
<br/>
<table>
  <tr>
    <td width="50%" align="center"><img src="docs/images/04_screen_media_dock.png" alt="Экран Музыка и ТВ" /><br/><sub>Экран «Музыка и ТВ» с морфингом сферы в док</sub></td>
    <td width="50%" align="center"><img src="docs/images/05_screen_station_settings.png" alt="Экран Станция" /><br/><sub>Экран «Станция», QR веб-пульта и настройки железа</sub></td>
  </tr>
  <tr>
    <td width="50%" align="center"><img src="docs/images/06_yandex_music_player.png" alt="Яндекс Музыка" /><br/><sub>Нативный плеер Яндекс Музыки и Моя волна</sub></td>
    <td width="50%" align="center"><img src="docs/images/07_global_overlay_apps.png" alt="Системный оверлей" /><br/><sub>Оверлей «Алисы» поверх любых Android TV приложений</sub></td>
  </tr>
  <tr>
    <td width="50%" align="center"><img src="docs/images/09_web_remote_alice.png" alt="Веб-пульт: Алиса" /><br/><sub>Веб-пульт: настройка Gemini Live, KWS и лог диалога</sub></td>
    <td width="50%" align="center"><img src="docs/images/11_web_remote_audio_dsp.png" alt="Веб-пульт: Аудио" /><br/><sub>Веб-пульт: усилители, EQ, маршруты и ALSA Mixer</sub></td>
  </tr>
</table>
</details>

---

## Установка (Windows)

### Вариант 1 — Через сервисный USB-порт (GUI-флешер / с нуля / Unbrick)

Подходит для чистой установки и восстановления негрузящейся станции. Записывает `boot`, `dtbo`, `odm`, `product`, `vbmeta`, `vendor`, `system` и опционально `misc` (`after_ubt` отключает `avb2` и блокировку загрузчика).

1. Скачайте **`OpenStationFlasher.exe`** из [последнего релиза](https://github.com/Olegu621/OPENSTATION/releases/latest) и запустите **от имени администратора** *(или запустите [`FLASH_GUI.bat`](FLASH_GUI.bat) из репозитория)*.
2. Подключите станцию к ПК через **7-пиновый сервисный разъём** под резиновой заглушкой возле радиатора (режим USB Boot `1B8E:C003`, USB Burning Tool должен быть закрыт):
   ```text
   [AUX]   1     2     3     4     5     6     7
           DATA+ DATA- GND   ─     ─     BOOT  ─
                       └─────────────────┘ замкнуть 6 на 3 (GND), +5V USB НЕ подключать
   ```
3. Выберите ревизию платы с наклейки на дне и нажмите **«Проверить подключение и установить»**. Если ревизия неизвестна, **«Не знаю / не менять (`auto`)»** сохраняет текущий профиль платы (`aml_dt`/`hw_rev`), но записывает универсальную команду в `misc`. Этот режим не исправляет ранее неверный профиль платы. Не выбирайте обычную `0008` вместо ранней `YNDX-0008` с усилителем TI `TAS5825M`; для TI предназначен отдельный режим `0008ti` в GUI/CLI.
4. Установщик проверит драйвер WorldCup, скачает актуальный `OpenStationMax-ROM-vX.Y.Z.zip` с проверкой SHA-256, прошьёт разделы и выполнит `after_ubt`. После завершения снимите перемычку **6↔3** и перезагрузите питание.
   - Для полной очистки `/data` при прошивке по USB используйте [`FLASH_SERVICE_PORT.bat`](FLASH_SERVICE_PORT.bat) → пункт `[1]`. Подробности — в [docs/INSTALLER.md](docs/INSTALLER.md).

### Вариант 2 — Через root ADB (`FLASH_OPENSTATION.bat`)

Для станций с уже работающим root ADB по USB или Wi-Fi:

1. Скачайте репозиторий и запустите [`FLASH_OPENSTATION.bat`](FLASH_OPENSTATION.bat) (при необходимости скрипт сам скачает `adb`).
2. Выберите `[1]` (USB ADB) или `[2]` (Wi-Fi `IP:5555`). Скрипт проверит SHA-256 по `firmware/manifest.json`, сохранит резервную копию системных конфигов в `backup/`, установит `openstationd`, лаунчер, клавиатуру и перезагрузит станцию.
3. После загрузки в 5-шаговом Мастере настройки выберите голосовой провайдер и введите его API-ключ: **Google Gemini API** ([aistudio.google.com/apikey](https://aistudio.google.com/apikey)) или **OpenAI API**. Там же настраивается аккаунт Яндекс Музыки. Мастер доступен с ТВ или с телефона по QR-коду (`http://<IP>:8080/#wizard`).

### Обновления по воздуху (OTA) и откат

- **OTA:** после установки новые версии (`openstationd`, `bootlogod`, лаунчер, IME, `bootanimation.zip`, `logo.img`) загружаются и проверяются по SHA-256 с GitHub Releases прямо из экрана **«Станция»** или веб-пульта — ПК больше не нужен.
- **Откат:** после ADB-установки [`ROLLBACK_STOCK.bat`](ROLLBACK_STOCK.bat) возвращает сохранённые в `backup/` файлы оболочки Яндекса (флаг `-UninstallApps` удаляет APK и `/data/local/openstation`). Если разделы перешивались через сервисный USB-порт без бэкапа, для возврата на завод нужен полный стоковый образ для USB Burning Tool.
- **Ограничения автономности:** после настройки веб-пульт, ТВ-лаунчер, эквалайзер, таймеры, HDMI-CEC и распознавание слова активации работают локально на станции; для Gemini Live, OpenAI Realtime, Яндекс Музыки, Spotify и OTA требуется интернет.

---

## Сборка из исходников и полезные утилиты

<details>
<summary><b>Скрипты сборки, авторемонта misc и Home Assistant</b></summary>

- **Сборка прошивки (`firmware/`):** требуется JDK 17, Android SDK (`android-34`), NDK `26.3.11579264`, CMake 3.22+, Ninja, Python 3.
  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_firmware.ps1
  ```
- **Сборка сервисного ROM (`dist/OpenStationMax-ROM-vX.Y.Z.zip`):** поместите базовые образы YAOSX 1.99 в `base_rom/` (или `rom/`), подключите станцию по root ADB и выполните:
  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build_service_images.ps1 -Version "1.6.49" -DeviceSerial "<IP>:5555"
  ```
- **Деплой из PowerShell:** [`scripts/deploy.ps1`](scripts/deploy.ps1) (`-UseFirmware`, `-DeviceSerial`, `-NoReboot`, `-PrivateDnsHost`, `-GeminiApiKey`).
- **Ручной ремонт `misc` (Wi-Fi/BT/JTAG):** [`POST_FIX_MISC.bat`](POST_FIX_MISC.bat) / `scripts/post_fix_misc.ps1`.
- **Home Assistant:** добавьте интеграцию *Wyoming Protocol* (`<IP-станции>:10700`) и/или включите MQTT во вкладке *«Умный дом & Система»* веб-пульта.
- **Zigbee через MQTT (Макс, с 1.6.77).** При включённом MQTT Discovery устройства появляются в Home Assistant автоматически. Для ручного управления используйте `<база>/zigbee/<IEEE>/set`, `set_mode` и `set_temp`. Для YNDX-00518 выбирайте `auto` для регулирования по уставке 5–30 °C, `off` для отключения или `heat` для открытия клапана. Панель показывает режим по отчётам устройства.
- **Дополнительные настройки MQTT.** Зеркало `zigbee2mqtt/<имя>` и поиск устройств из HA выключены по умолчанию. Для зеркала нужен свободный префикс и уникальные имена без `/`, `+`, `#`. Если уже работает Zigbee2MQTT с этим префиксом, оставьте зеркало выключенным. При разрешённом поиске команда `ON` в `<база>/zigbee/permit_join/set` открывает поиск на 60 секунд, `OFF` останавливает его. Команды отправляйте без retain.

</details>

---

## Структура репозитория

```text
├── FLASH_GUI.bat / OpenStationFlasher.exe   # GUI-установщик через сервисный USB-порт
├── FLASH_SERVICE_PORT.bat                   # Консольный USB-флешер (с очисткой /data или без)
├── FLASH_OPENSTATION.bat                    # Установка поверх стока по root ADB (USB / Wi-Fi)
├── POST_FIX_MISC.bat / ROLLBACK_STOCK.bat   # Авторемонт misc и откат ADB-установки
├── daemon/                                  # C++17 демон openstationd + bootlogod + WebUI (:8080)
├── launcher/                                # Android TV лаунчер OpenStationLauncher + Маркет + плеер
├── ime/                                     # Экранная ТВ-клавиатура OpenStationIME
├── plugins/                                 # Каталог и система плагинов (v2 DSP)
├── service_flash/ & src_flasher/            # Python-движок прошивки Amlogic USB + C# GUI
├── firmware/ & rom/                         # Собранные бинарники/APK и манифесты (manifest.json / rom_manifest.json)
├── assets/                                  # Модели sherpa-onnx / Silero VAD, cacert.pem, ресурсы музыки
├── scripts/                                 # Скрипты сборки firmware, ROM, flasher, деплоя и отката
└── docs/                                    # Документация (INSTALLER.md, MANUAL_START.md, AGENT_GUIDE.md) и скриншоты
```
