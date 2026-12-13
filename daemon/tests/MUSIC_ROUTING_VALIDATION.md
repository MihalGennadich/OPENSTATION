# Music routing validation — 2026-11-29

## Implemented

- Manifest-discovered music services with a versioned, validated contract.
- Shared dispatcher for voice tools, plugin transport tools and local quick music commands.
- Dynamic web selector, retained Yandex UI and Spotify iframe, generic plugin controls.
- Persistent selection, explicit service priority, current-player transport, no error fallback.
- Confirmed silent results for both voice backends; MA verifies transport in its existing process.
- Separate route/execute/verify timing, no credentials or track queries in timing logs.

## Executed on the test station

- 16 C++ tests compiled using Android NDK and run as standalone station processes:
  routing, cancellation, ambiguity, unavailable selected service, no fallback,
  silence, existing voice/turn/audio policies, Gemini/OpenAI declarations and golden setup.
- 19 plugin tests with Android SDK/JDK and live MA, including payload hashes,
  DEX, argument validation, existing extension reads and ducking isolation/ramps.
- A temporary generic service (not MA) was discovered without firmware changes.
  Foreign-tool binding was rejected. Its error did not change selection; disabling
  it while selected produced an unavailable-service error. The fixture was removed.
- With Yandex selected and MA playing, next/pause/resume went to MA. Explicit
  Yandex/Spotify commands returned their authentication errors without changing selection.
- OpenAI and Gemini both called `music_control(action=next)` without specifying
  a service; the queue item changed and sessions ended without model speech.
  The owner also confirmed an actual microphone command switched silently.
- Ordinary OpenAI “включи музыку” called `play_my_wave` without `service` and
  started the selected MA default source, silently.
- The final DEX was also run on Android with empty settings: it returned `ok:true, configured:false, available:false, state:idle`, so an unconfigured MA does not block other players.
- OpenAI was restored after the Gemini test. MA remains the selected service.
- Before optimization, two microphone sessions spent 3.18/3.25 seconds in the
  music-command stage. After in-process MA confirmation, one Gemini sample spent
  1.009 seconds routing + 0.982 executing + 0 verifying externally (1.991 total).
  An OpenAI sample spent 1.149 + 3.048 + 0 seconds. These are individual samples,
  not a guaranteed latency: source preparation and cloud connection remain variable.

## Limits and rollback

Yandex and Spotify were not authenticated on this station. Their legacy endpoints,
UI code and explicit authentication-error routing were checked; successful account
playback was not live-tested. JavaScript syntax passed; a full visual browser check could not be completed: the embedded browser failed to initialize and the isolated headless Chrome probe timed out.
Silence after a confirmed tool call is enforced by the common assistant handler;
pre-tool speech remains dependent on the model following its instruction.

The daemon was deployed with SHA-256 verification. On-device backups are
`openstationd.pre-music-router-20261129.bak` and
`openstationd.directamp.pre-music-router-20261129.bak` in the installation directory.
The selected-service file is separate from Spotify credentials. No repository push
or public release was performed. Other pre-existing working-tree edits were retained.

## Quick-command sound acknowledgement (2026-11-29)

Local quick commands now queue a distinct 100 ms success tone after successful
completion. Music commands use the common router's confirmed result, with no
service-specific branch. Routing errors produce only the existing error tone;
unknown phrases produce neither. Volume changes acknowledge completion of the
existing local volume helper. Android/video actions acknowledge successful event
dispatch, not remote UI completion (those interfaces have no completion callback).
The tone uses AudioEngine PCM playback without an assistant session or audio-focus
request. Explicit assistant music commands retain their previous silent/like policy.

Release build succeeded; all 17 station C++ checks passed including quick media
commands, routing and reply policy. Deployed daemon SHA-256:
`6e0274ae05db8eee58c1b4890052a5adf9a76388a0571e936efe968acdebd63c`.
MA remained playing after daemon restart. Microphone/acoustic confirmation is pending.

Live microphone check observed: `Quick command feedback: command=3 result=success`.
The local Next command advanced MA to ZABOTA — Burn Your Shoes (Original Mix);
state remained playing. Success PCM was queued; user audibility confirmation is pending.

### Updated UX: acknowledgement at recognition, not completion

Supersedes the success-tone timing described above. The same 100 ms tone is now
queued once as the recognized local quick command enters its handler, before routing,
network requests or volume changes. `None` remains silent. Success only logs completion;
there is no second tone. Failure still plays the distinct error tone. The tone means
“command recognized”, not “operation succeeded”. Source ordering and Release build checked.

Recognition-tone build installed on station; SHA-256: `5313df855e01277ed5d2511e50bc6de71df2ba68cadf82778a81c89e71cb22f5`.
