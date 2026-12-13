# Interruption regression repair (2026-12-05)

Contract: [voice requirements](../../docs/VOICE_REQUIREMENTS.md).
The selected mode remains `commands`: a name interrupts and accepts a follow-up;
name + stop terminates the current dialog. Arbitrary speech does not interrupt.

## Confirmed defects

- Runtime logs showed two recognized `алиса` events during a reply, without an
  interruption. The manager required `last_speech_ms` to be less than 800 ms old,
  but that timestamp deliberately does not advance during playback.
- The previous false-wake calibration changed the global threshold and boost.
  Stop words shared those values, so their recognition was tightened as well.
- A shared 1500 ms keyword cooldown swallowed `стоп` immediately after a name.
- Restarting a turn after a name retained the old reply's shutdown suppression,
  creating another deaf interval exactly where the following stop could occur.
- Starting the new session briefly paused KWS and cleared its queue, losing the
  next word of the same utterance.
- The real streaming probe exposed another loss: an encoder chunk reporting the
  name could already contain the following stop. Decoder reset alone lost it.
- Playback keywords were remembered for the whole continuous reply, so an earlier
  mention of the name could block a later user interruption indefinitely.

## Repair

Dispatch recognized, reference-checked names while replying without depending on
the frozen speech timestamp. Retain mode, mute, enabled and session-generation
checks. Stop words use the pre-calibration sensitivity through Sherpa per-keyword
modifiers; idle wake settings remain unchanged. Separate name and stop cooldowns,
prioritize a stop over a pending name, and clear the previous turn's suppression
only after an explicit name interruption. Reference matches expire after 1500 ms
instead of blocking a whole long reply.

Keep KWS running across a name-triggered session start in commands mode. After a
name, replay the previous 2.5 seconds into a temporary stop-only stream of the **same
model**, alongside the normal stream for at most 1.5 seconds of captured audio.
The normal stream preserves its alignment; the temporary one recovers a stop that
was consumed in the name's chunk. No new model, API or name-specific engine is
added. The name callback is not held back for this check. Reset, pause and settings
changes dispose of the temporary stream. Remove the artificial 320 ms silence
prefix in the playback reference: it shifted encoder alignment and delayed its
stop result beyond the existing 110 ms echo-check window.

Pause/discontinuity handling recreates streams instead of only resetting Sherpa's
decoder/encoder state: the latter retains the feature buffer and frame position.
The model weights remain loaded. The digital reference also starts a fresh stream
after a playback gap, so earlier speech does not change the next comparison.

The temporary stream also accepts the whole selected-name+stop phrase (generated
from normalized name tokens, for every configured name). This preserves the name's
acoustic context instead of relying on a cropped short stop alone. These compound
phrases are never added to the normal wake stream. Standalone stop, quiet and
enough commands remain available. The capture buffer is long enough to retain the
whole short phrase when the encoder reports the name late.

Sherpa's stream API merges extra keywords with the base graph; the base contains
stop words and normal/reference streams add the selected name. See the
[upstream implementation](https://github.com/k2-fsa/sherpa-onnx/blob/v2.0.2/sherpa-onnx/csrc/keyword-spotter-transducer-impl.h).

## Validation boundaries

`wake_interrupt_policy_test` checks name/stop actions, mode restrictions, separate
cooldowns, reference expiry, tokenized stop modifiers, and music-stop targeting.
`wake_interrupt_engine_probe` runs the real streaming engine on local speech files
for Alice/Jarvis, joined name+stop, bare stop, silence commands and digital playback
reference rejection. It does not open microphones, speakers, network sessions or
paid APIs. The normal regression suite also covers existing voice/media policies.

To regenerate files on Windows, run `tests/make_interrupt_fixtures.ps1` with local
Microsoft Irina Desktop and Python available. It writes nine 16 kHz mono PCM files
without playing them. Build the probe with `src/assistant/wake_word.cpp`, C++17,
`-UNDEBUG`, the normal include paths and `-ldl`; run it on Android with access to
the installed models, passing the fixture directory as its only argument.
The callback includes a 200 ms simulated session transition. The probe checks
eleven cases: Alice/Jarvis alone, each name+stop and name+music, three standalone
stop commands, and Alice/stop in the digital playback reference. Unrelated music
requests must not emit a stop; queue overflow fails the run.

These are deterministic local checks. The final live acceptance is distinct:
interrupt a real long answer with the chosen name, then in a second answer say
name+stop without a pause and confirm silence without a new reply. Also try after
the assistant has mentioned its name. Do not equate synthetic success with a
completed real-room test.

## Result, 2026-12-05

- Android arm64 daemon build passed.
- All 20 unit/regression checks passed, including the legacy setup comparison.
- All 11 real-engine synthetic cases passed on the Station with Sherpa 2.0.2;
  no input-queue overflow. Both joined name+stop cases ended with stop as the last
  event. Name+music cases did not emit stop; both digital-reference cases emitted
  no callback. See [the recorded result](fixtures/interrupt-20261205.json).
- Live acoustic interruption of an actual assistant reply remains a user
  acceptance check; no assistant session or room recording was initiated by tests.


## Live incident and playback-tail repair (2026-12-05, Moscow time)

The user reported one missed name and one successful name+stop. Logs confirm a
name interrupt at 03:26:20.038 and stop at 03:26:22.593. They also confirm a false
idle KWS wake at 03:25:05.128; this repair does not claim to fix that acoustic match.

A status snapshot at 03:25:59 caught `state=idle` with `playingTts=true`. The old
idle/playback guard returned before feeding the microphone to KWS. Keyword routing
and the session-generation guard also rejected interruption of a completed session
whose audio was still playing. The exact timing of the user's missed call is not
available, so this is a confirmed listening gap, not proof it caused that call.

Keep the VQE microphone and playback-reference check running through an audible
reply tail in commands/full mode, route a name to interruption and a stop to reply
termination, and allow the same completed session to be interrupted while its
audio still plays. Explicit cancellation retains echo suppression. Idle silence,
commands-off, mute, remote turns and stale session generations keep their guards.
Only log an accepted interruption after session setup succeeds.

All 20 unit/regression checks and the Android daemon build passed. New assertions
cover idle+audible-reply name/stop actions, cancellation and commands-off behavior,
and stopping the assistant rather than music. The KWS engine, models, thresholds,
name selection, quick commands and recognition algorithm are unchanged. No new
room recording or cloud conversation was initiated. Live acoustic rechecking is
still required. Cumulative lag/drop counters cannot identify the missed utterance.
