# AirPlay volume bridge: bounded asynchronous observations

Based on qprots/station-max, revision 2104537b81f23808570b75bafe93cc1b56e253a6,
`airplay2/android/volume` (MIT, notice in LICENSE). No firmware partitions or
native receiver binaries are changed. No Music Assistant or server-specific configuration.

## Problem and change

On the tested Station Max, Android `getStreamVolume` intermittently took 690–800+ ms.
The receiver gives each volume IPC request 500 ms. It closed its socket before
Java replied, then latched the active AirPlay session closed. Java reported EPIPE.
This also happened with no assistant session running; a like did not itself send stop.

`SampledAudio` samples Android on one daemon worker every 100 ms after each read.
GET answers with the last actual observation; repeated requests do not refresh its age.
An observation older than 1500 ms, an invalid index or a Binder error fails closed.
Range is validated on initialization for the lifetime of this Binder connection.
SET is serialized with reads and waits up to 350 ms for an actual write/readback.
An expired queued SET is not executed later. An already dispatched SET timing out has
unknown outcome and closes the bridge; it is never falsely acknowledged or retried.
Existing native mute gating, peer credentials, sequence checks, IPC deadlines and
process watchdogs are retained. The freshness bound for background Android reads is
explicitly 1500 ms, rather than making synchronous 500 ms reads in every IPC request.

## Build and tests

Requires JDK with `jar --date`, Android SDK platform 34 and build-tools 35.0.0.
Set JAVA_HOME and ANDROID_SDK_ROOT, then:

```sh
python scripts/airplay-volume-bridge/build.py
```

The script runs host regression tests and builds an Android API 28 dex JAR.
Tests cover a 750 ms Binder delay, expired observations, real mute confirmation,
readback mismatch, bounded SET timeout, prevention of a late queued SET and Binder failure.
The bundled JAR was rebuilt independently with identical SHA-256:

`7537933416d39e90695cac1006445e9d54e74e0458d040d7410fb166470bf7a8`

## Deployment scope

This is a separately built replacement for `lib/volume-bridge.jar` in the optional
YA AirPlay receiver under `/data/local/tmp/ya-airplay`. Preserve the original JAR
and MANIFEST.sha256, copy the replacement atomically, update only its manifest entry,
and restart AirPlay using its existing control API. Do not change Android system files.
The rollback is the original JAR plus original manifest and an AirPlay restart.

The stock downloaded upstream AirPlay bundle is unchanged. A fresh installation or
replacement by that bundle requires applying this bridge again. The source and artifact
are prepared here; no upstream release or firmware release was published.

## Device validation — 2026-11-29

Installed JAR SHA matches the build above. After a receiver restart, real Music Assistant
playback recovered. Through the actual OpenAI agent on the station, assistant/text
“Алиса, поставь лайк” invoked `music_control({"action":"like"})` and produced
“Лайк поставлен.” with a speaking state, then returned idle. This tests agent/tool/audio
output, not microphone recognition. MA confirmed favorite=true/favorite_known=true for
Dennis Lloyd — Nevermind (Alright), previously false. Nine playback samples stayed
playing on the same queue item; elapsed position advanced from 27.968 to 47.999 seconds.
At the later check it was still playing at 144.103 seconds. Receiver reported zero volume
transport/bridge/watchdog errors and zero audio-write errors since restart, one continuous
audio generation, and no audio-write gaps over 40 ms. Acoustic confirmation was requested
from the user separately; these facts are telemetry, not a claim to have heard the room.

## Error-only diagnostics — 2026-12-01

Current bundled JAR SHA-256: `33b76d8be293d0b2e6dafaf9525a47e1198f9fb01ab62c49d8bd1bbe9b5044d1`. Adds no threads or polling. Binder calls update timing counters only; failures record a fixed reason code, operation timing, observation age, and pending SET state. Arbitrary exception messages and full stack traces are not logged. Errors also append to `run/volume-errors.log`, rotating to `.previous` at 64 KiB (128 KiB total), independent of the receiver log cap.

Device smoke test verified the journal. Instrumentation benchmark on the station: 3197 ns per begin/end pair, roughly 0.0032% of one core at ten calls per second (estimate, not a whole-service CPU measurement). Short whole-service samples were 1.10% before and 1.44% after; these noisy eight-second samples do not isolate instrumentation overhead. Playback stayed in the same audio generation, with zero write errors. Failure classification, bounded journal rotation and existing sampler regression tests passed. Original JAR/manifest backup: `/data/local/tmp/ya-airplay-before-volume-diagnostics-20261201`. The native receiver recovery fix is a separate required component; this JAR does not replace it.
