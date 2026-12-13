# Volume command validation — 2026-12-08

## Reported failure and fix

At 19:56 the input history said “громкость пятнадцать процентов”, but the voice
model called `set_volume({"percent":57})`. Repeating it produced 15. At 19:48
“громче на пятнадцать процентов” selected absolute 15 instead of an increment.
At 15:34 two valid down commands produced contradictory spoken confirmations.
No volume command was recorded at 15:44 (two unrecognized local ASR segments).

Source commit: `b670183`. The shared command transcript gate now routes supported
volume phrases before releasing model audio/text/tool calls. Any speculative 57
is discarded when the final transcript requests 15. Text commands use the same
router. Successful commands are silent, with the volume OSD showing the result.

- Absolute: “громкость X”, “поставь громкость на X”, “уменьши громкость до X”.
- Relative: “громче/тише на X”, “увеличь/уменьши громкость на X”. X means percentage
  points on the 0–100 control, not multiplication of the current number by X%.
- Bare louder/quieter uses a fixed four-point step, matching the prior named-command
  default on this speaker's 100-step Android scale. Existing no-name quick controls
  retain their previous behavior.
- Integers in digits or Russian words; results bounded to 0–100. Signed/fractional
  or conflicting quantities ask for clarification rather than silently rounding.
- Explicit stage adjustments, multipliers and compound requests retain the general
  assistant tool path. This patch does not guarantee their free-form interpretation.
- Wake-name selection, stop, music state routing, history lifetime, capture, echo
  filters, EQ and existing public `set_volume` capabilities are unchanged.

## Automated coverage

Android arm64 release build passed. Full host suite: **24 passed, 0 failed**.
New tests exhaust every integer 0–100 in words and digits across five forms,
including absolute and relative operations. Additional cases cover case/punctuation,
custom wake names, bounds, negatives/fractions, conflicting numbers, no partial
execution of compound requests, and retention of stage-specific requests.
The transcript-gate regression queues a speculative model call for 57 until final
ASR says 15; Gemini finished transcription and existing stop/music classification
are checked too. Existing interruption, wake, music, protocol and golden tests pass.

## Installed-device checks

Build SHA-256: `9224c3554304b7ef8506cac4759c38843e09b5e6d190a51e05402a9b18f639c6`.
Backup: `/data/local/openstation/backups/volume-20261208`.
Installed with automatic rollback guard; running image hash verified, configuration
digest unchanged, microphone capture, wake and quick ASR ready, barge mode `commands`.

Text injected through `/api/assistant/text` on the real configured OpenAI session:

| Request | Expected and observed | Spoken output | Completion |
| --- | --- | --- | --- |
| Алиса, громкость пятнадцать процентов | 15 | None | 4.6 s |
| А если громче на один процент? | 16 | None | 2.9 s |
| Алиса, тише на один процент | 15 | None | 2.2 s |
| Алиса, уменьши громкость до 15 процентов | 15 | None | 3.6 s |

Read-only status and `Transcript volume` log entries independently confirm the
applied values. Initial 15 restored. No high-volume boundary test ran on the speaker.
The timings include opening the provider connection, not microphone recognition.

## Limits of this validation

These are real daemon execution tests with text input, not a new physical wake,
microphone, echo or interruption certification. The live Gemini service was not
exercised; shared routing and finished-transcript behavior were tested locally.
The deterministic guarantee depends on the final recognized text: if speech
recognition itself returns the wrong number, this parser cannot infer the original.
OpenAI voice routing requires transcription enabled (the installed configuration
has it enabled); legacy no-transcription mode retains its previous model tool path.
Local evidence is in the task workspace under `work/volume-20261208/`.
