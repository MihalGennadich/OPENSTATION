# Архив проверок предыдущих версий Music Assistant

Записи ниже сохранены как история для указанных в них версий плагина, прошивки
и сервера MA. Они не являются новой проверкой или приёмкой пакета 1.9.1 на
объединённой прошивке на базе OpenStation Max 2.0.3. Подготовка документации не запускала устройство,
не устанавливала пакет и не повторяла эти замеры.

Актуальные условия совместимости и незакрытые приёмочные сценарии перечислены
в [RELEASE_1.9.1.md](RELEASE_1.9.1.md). Новые результаты следует сохранять отдельно
с точными версиями, хешами пакета и логами; исторический PASS не переносится на
новую сборку автоматически.

---

## Историческая проверка 1.9.0 от 10 декабря 2026 года

В журнале версии 1.9.0 из коммита `2c3e025` зафиксирована проверка на Станции
Макс с MA 2.11.0rc3. По текстовой команде «Дизлайк» изменились оценка и трек.
Обработчик вызвал переход один раз. После проверки автор восстановил исходную
оценку. Микрофон и качество звука в этом сценарии не проверялись.

# Проверка 1.1.0 на реальном MA и OpenStation — 29.11.2026

Станция Макс, OpenStation 1.6.46. Установлен только пакет плагина через штатный
URL-install с проверкой хешей. Настройки существующего MA сохранены. Код и
бинарники прошивки не менялись. Идентификаторы сервера/плеера и токены не публикуются.

## Ответы без обрезания

- players: три реальных устройства, валидный JSON с точными ID и available.
- status: прежний полный ответ MA 8–9 КБ преобразован в 440–520 байт.
- В обоих случаях shell runner вернул exitCode=0, ok=true и поле json.
- Поиск Rammstein Sonne: три кандидата из подключённых источников, 765 байт,
  точные URI, названия и исполнители. Нет сырых metadata/streamdetails.

## Реальные действия через установленный плагин

| Действие | Наблюдение |
| --- | --- |
| play_default | accepted за 13.02 с; через 3 с state=playing, Aberdeen is Dead — Greenhorn |
| pause | accepted за 0.86 с; state=paused |
| resume | accepted за 3.87 с; state=playing, тот же трек |
| next | accepted; текущий трек сменился, state=playing |
| previous | accepted; при проверке трек остался прежним, поэтому возврат на предыдущий трек НЕ подтверждён |
| search | Три полных компактных результата |

## Настоящий ассистент, текстовый вход

«Продолжи музыку через Music Assistant»:
лог станции содержит plugin_ma_status → plugin_ma_resume; ассистент сообщил
о возобновлении. Последующий status подтвердил state=playing.

«Поставь музыку через Music Assistant на паузу»:
лог содержит plugin_ma_pause; независимый status через пять секунд показал paused;
ассистент подтвердил паузу. После проверки диалог остановлен, музыка оставлена на паузе.

Это реальный настроенный разговорный backend станции, не имитация tool calling.
Микрофон, wake word, распознавание живой речи и слышимость ответа человеком этим
НЕ проверены. Также не проверены общие фразы без указания MA, лайки/снятие,
избранный плейлист, добавление в очередь, группы, другие серверы и TLS.

## Автоматические проверки

14 тестов успешно: семь проверок пакета, две проверки каталога, пять на настоящем
установленном Android runner. Последние проверяют players/status и отказ на
неизвестном media_type, отсутствующем URI и небиблиотечном ID снятия лайка.
Ни один из негативных тестов не меняет медиатеку или воспроизведение.

Дефект обрезания ответа устранён обработчиком плагина. Полная приёмка всех
голосовых сценариев и всех поддерживаемых конфигураций не объявляется завершённой.


## 1.2.0: приглушение на реальной колонке, 2026-11-29

Проверено на том же MA/AirPlay и Станции Макс. Прошивка не изменялась.
- При реальном ответе OpenAI Realtime музыка оставалась playing. На активной
  сессии AirPlay readback DynamicsProcessing менялся 0 → −18 → 0 дБ.
- AudioFlinger показал эффект плагина на музыкальной сессии и отдельную сессию
  TTS без этого эффекта. Системная громкость оставалась 20% на протяжении ответа.
- Повторный явно обозначенный тест: Sonne с позиции около 1:10, затем фраза
  «Это контрольная проверка приглушения музыки…». Пользователь подтвердил:
  «работает». Ранее полученный отрицательный ответ пользователь уточнил как
  возможный ответ на неактуальный вопрос; он не заменяет эту финальную проверку.
- Отключение опции во время ответа завершало процесс и возвращало gain_db=0.
  Промежуточные значения shutdown-огибающей в status не публикуются, поэтому
  отдельный тест, требовавший их в файле, не прошёл; конечное восстановление прошло.
- После проверки диалог завершён, музыка поставлена на паузу, опция включена.
- Gemini, перезагрузка устройства и другие модели колонок отдельно не проверены.

На Android 9 для app_process необходим контекст ActivityThread до AudioEffect JNI.
Доступен frequency-resolution вариант DynamicsProcessing; time-resolution здесь
не поддерживается. Оба ограничения учтены в плагине. Общая эквализация session 0
остаётся в звуковом тракте; измерение АЧХ не проводилось.


## 1.3.0: управление очередью и библиотекой, 2026-11-29

Проверено через установленный runner на реальной Станции Макс и MA 2.10.13:
- Таймер: установить, прочитать, отменить; короткий таймер действительно остановил поток.
- Абсолютная перемотка на 70 секунд и относительная −20 секунд: проверены позиции.
- Повтор one/all/off и shuffle true/false: прочитаны подтверждённые состояния очереди.
- Добавление next/add, просмотр, перемещение следующим, запуск элемента по ID и
  удаление по ID: проверены очередь и текущий элемент.
- Создан отдельный тестовый плейлист; добавление/удаление трека и сохранение очереди
  завершились status=success. Проверены содержимое плейлиста и история.
- Защита удаления: неверный expected_uri дал playlist_changed_refresh_tracks,
  содержимое сохранилось; правильный URI позволил удалить тестовую песню.
- Реальный OpenAI Realtime получил текстовую команду запуска «Моя волна», вызвал
  play_default; затем MA показала playing и продвижение позиции в очереди из 25 треков.
- Отдельная команда с точным именем тестового плейлиста вызвала playlists → play_uri →
  status; воспроизведение подтверждено. Это проверка агента через /assistant/text,
  не проверка микрофонного распознавания каждой новой фразы.
- В логах есть вызовы repeat(one), shuffle(false), sleep_timer(set,600) от агента.
  Пользователь во время проверки остановил музыку: итог объединённого сценария
  не объявляется непрерывным сквозным тестом; прямые проверки runner прошли ранее.
- После проверки музыка остановлена, таймер отменён, repeat=off, shuffle=false.
  Два созданных тестовых плейлиста удалены после сверки их точных имён и ID.
- Перенос/группировка не запускались. Gemini отдельно не тестировался.


## 1.3.1: короткая команда «дальше», 2026-11-29

В пользовательских логах одна распознанная команда вызвала plugin_ma_next,
а следующая «Алиса, дальше» в новом сеансе вызвала music_control(next) Яндекса
и получила ошибку авторизации. Это ошибочный выбор сервиса, не сбой MA next.
Прямой next на реальном MA сменил индекс 4 → 5 и URI текущего трека.
В assistantHint и описаниях next/status добавлены явные синонимы и проверка
активного MA в новом сеансе. seek отделён от переключения трека.

Отдельно в голосовых логах обнаружены отбрасывания empty transcript после
voice commit (включая аудио 1020, 6140, 11720 мс). Это путь голосового движка до
плагина: пустая/ошибочная транскрипция не допускается к ответу. По одним логам
нельзя отличить потерянную человеческую команду от срабатывания на музыку.
Прошивка и настройки распознавания не изменялись. Исправление маршрутизации
не объявляется исправлением микрофонного распознавания.

После установки 1.3.1 два отдельных текстовых сеанса «Алиса, дальше» и «Дальше»
вызвали plugin_ma_next и status, сменив индексы 5 → 6 → 7. Затем пользователь
произнёс «Алиса, дальше» микрофоном на фоне музыки: wake-сеанс #21 сохранил
распознанный текст, вызвал plugin_ma_next и status; пользователь подтвердил
«Трек переключился». 19 автоматических тестов прошли. Отдельные старые wake-сеансы
#17/#18 завершились listening timeout без voice commit: причины пропуска входной
речи не установлены и этим изменением не исправлялись.


## 1.4.1 — favorites verification, 2026-11-29

- The reported voice command reached MA and returned success. Independent MA
  library lookup confirmed the original track in favorites, while the queue's
  cached media item still reported false. There was no error for the assistant
  to announce in that invocation.
- The plugin now verifies the original URI against the library after adding a
  favorite, rather than marking an accepted request confirmed unconditionally.
- On-device regression fixture tested: confirmed write, accepted write without
  effect, failed verification read, and stale queue favorite corrected by library.
  See `plugins/tests/test_ma_favorites.py` (stdlib HTTP fixture + adb reverse;
  no real tokens, library writes, or playback changes).
- A temporary manifest-discovered service returned a real tool error to OpenAI.
  The station entered speaking state and said it could not save the like because
  the service refused. No fallback occurred; the fixture was removed.
- 20 package, Android protocol, ducking and live MA tests passed with no skips.
- A separate attempt to replay the original already-favorited track for an
  idempotent voice-success retest did not reach that track; MA was playing the
  following queue item. That retest was aborted before issuing another like.
  No additional real favorites were added or removed by the test.
- Firmware unchanged for this fix. Installed plugin is 1.4.1; source, jar hashes
  and plugin index are synchronized. The MA frontend's own queue cache is outside
  this plugin; this fix corrects verification and the plugin's status output.

## 1.5.1 — dialogue ducking and percent settings (2026-11-29)

Root cause: installed plugin 1.5.0 retained MaDucking VERSION=1.4.1, so
refreshConfiguration stopped the worker. Live status was running=false. The worker
now captures the installed manifest version at startup and detects subsequent upgrades
without a duplicated version literal.

Installed 1.5.1 with duck_enabled=true and duck_percent=90; attack=250 ms,
release=700 ms. Active AirPlay session found. Real assistant trigger (webui) produced
connecting then listening with dialog_active=true, remaining_percent=10 and Android
readback_db=-20. Explicit test-session stop restored readback_db=0 and remaining=100.
A real assistant/text response “проверка приглушения завершена” exercised speaking,
thinking and follow-up listening: all retained the same -20 dB session effect.
Natural session end restored 0 dB/100%. No global/session-zero or voice effect is used.
Acoustic confirmation requested separately; telemetry does not prove subjective audibility.

17 checks passed: 16 package/installed read-only MA checks plus the Java ducking
harness (session isolation, ramps, percent conversion, dialogue states). One initial
service_status returned worker_unavailable during cold startup after the JAR update;
subsequent installed reads all passed. Firmware was not changed for this fix.

## 1.5.2 — hold through audible reply, independently of session state

The user's long reply revealed a separate early-release bug: assistant state went idle
after its 5-second follow-up deadline while audio.engine.playingTts remained true.
Ducking now continues for active dialogue OR actual voice playback, with an 800 ms
tail before the configured release ramp. The audio flag is never gated by assistant.active.

Real long-response test reproduced the distinction: at 13.88 s assistant=listening
with playingTts=true; at 17.12 s assistant=idle but playingTts=true. The plugin held
Android readback at -20 dB throughout 33.52 s of sampled voice playback; zero sampled
voice intervals were unducked. At 48.68 s voice had ended and readback returned to
0 dB / remaining_percent=100. User explicitly confirmed music stayed quiet until
the final words and returned only after them. All 16 package/live read-only checks
and the ducking policy/ramp harness passed. Installed version 1.5.2. No firmware changes.

## 1.5.3 — lost launch response reconciliation

Observed incident: user's play_my_wave invocation returned ok=0 after 13685 ms
of execution, verify=0; MA logged AirPlay streaming before that return and its
queue was playing afterwards. Exact original transport error payload was not retained
in the daemon log, so the exception type is not asserted. Previously any execution
error bypassed the router's status verification.

The plugin now captures pre-launch queue identity, sends play_media once, and reserves
time for read-only reconciliation after ambiguous transport failures/HTTP 5xx.
A new playing queue item confirms success; an unchanged item or unavailable state
stays explicitly unknown. Permission/TLS errors are not reclassified as success.
Android fixture verifies dropped reply, real 14-second HTTP read timeout, unchanged
old playback, failed status reads, HTTP 401, HTTP 503; one mutation per case.

Version 1.5.3 verified installed before final live checks. Real assistant/text
“Алиса, включи музыку” invoked common music_control/play_my_wave, started new
MA playback and ended silently. Repeated from a stopped player: new Rammstein —
Ich Will queue item playing, no new model error utterance. These checks exercise
the real agent, MA and AirPlay; microphone recognition was not retested.

## 1.5.5 — random library voice command (2026-11-30)

Inspected installed MA builtin provider: Infinite Mix (library) selects random
library tracks in dynamic batches; the separate Random tracks playlist is capped
at 500 and uses random_play_count. Existing playlist discovery and play_uri tools
are sufficient; no player/server ID or playlist URI added to the distributed code.
The agent instruction maps “моя библиотека вперемешку” and “моя коллекция музыки
в случайном порядке” to discovery of Infinite Mix (library), then plays returned URI.
No default source or selected service change. Missing/ambiguous mix must be reported.

Intermediate live test exposed accepted-without-confirmed on direct play_uri;
startPlayback now verifies normal success replies as well as ambiguous failures.
Android protocol test covers normal successful response in addition to lost replies,
14-second timeout, permission failure, old unchanged playback and unreadable status.
All 16 package/live read checks and the playback protocol test passed.
Final real OpenAI agent test on installed 1.5.5 called playlists(query=Infinite Mix),
then play_uri with the discovered URI, ended silently, MA state playing with a new
library queue item. No extra shuffle call or clarification. Voice instruction was
submitted through assistant/text; microphone recognition was not part of this check.


## 1.6.0 — opt-in local AirPlay startup (2026-11-30)

Package installed on Station Max; version verified through plugins API and duck_status.
With default false, receiver_status reported zero attempts. Stopped the installed
receiver using the standard API, enabled airplay_autostart, and waited for the
plugin schedule (no direct start call). Status: started, attempts=1, complete=true;
standard API: running. Stopped receiver manually again and waited 15 seconds:
receiver remained stopped. Restored receiver with the standard API.
No firmware/system files changed; whole-station reboot was not performed.
Policy harness covers disabled/completed/exhausted states and retry intervals;
9 package checks passed; 7 optional read-only live tests were not rerun in this check.
MA resume reported success but queue subsequently remained idle after transport
restart; explicitly started the configured music source to restore playback.
