# Action receipts and false-wake regression — 2026-12-05

## Observed incident

At 17:03:33.981 (Moscow time), Sherpa accepted `алиса`; the user reports that the
word was “париться”. At 17:03:52.026 the assistant called `music_control(next)`
although the new transcript described an unrelated conversation. The restored
history contained three earlier `Алиса, дальше` requests, with no records that
those silent music actions had already completed. That missing outcome is a
confirmed representation defect and a plausible contributor to the repetition;
logs alone do not prove the model's internal reason for selecting `next`.

## Change

- Each retained user request has an internal ID. Tool outcomes attach to that ID,
  not to whichever text is most recently visible or queued in the UI.
- Successful silent operations now have explicit historical receipts. Error,
  pending/buffering and unknown results are not described as successful.
- Receipts are inert assistant text, not `function_call` or `function_call_output`
  events. Only the tool name, action and outcome category are retained, with no raw
  arguments/results. They are deleted together with their request when memory is
  pruned. Duplicate delivery of the same call ID does not duplicate its receipt.
- A delayed transcript can receive an already prepared receipt. New microphone
  commits reset attribution; UI text enters conversation memory when sent.
- Both providers receive an instruction to treat replayed history as past events,
  not a backlog. A new natural request such as “ещё”, “повтори” or “дальше” remains
  allowed; there is no global suppression of repeated actions.
- Memory remains in RAM, with the existing text budget including receipts. UI
  conversation text and silent music behavior remain unchanged. No new service or
  model call, wake delay, name restriction, KWS/VAD threshold or barge-in mode is
  introduced. This is not a deterministic prohibition on all possible model errors.

## Verification

The Android daemon builds successfully and all 21 standalone checks pass.
New cases cover successful silent commands, failure/unknown/pending results,
queued newer requests, late transcript attachment, duplicate call IDs, legitimate
repeated commands, eviction without orphan receipts, memory bounds and excluding
raw argument/result payloads. OpenAI adapter tests verify replay emits only message
items, creates no response by itself, and permits a fresh `next` tool call after a
new user request. Existing voice interruption, stop, music and dialogue tests pass.
The shared Gemini catalog's seven golden cases still match; the manager adds the
new history instruction to both providers' runtime prompts.

Separate offline Android C API replay used the installed Sherpa 2.0.2 and existing
models, effective threshold 0.20 and boost 0.5. Two synthetic Russian voices,
Irina and Pavel, spoke six variants around “париться” and seven true calls across
Алиса, Джарвис, Маруся and Вега. Each was tested clean and with deterministic short
echoes plus 12 dB white noise: 52 cases total.

| Condition | False activations / negatives | Detected / genuine calls |
| --- | --- | --- |
| Clean | 0 / 12 | 14 / 14 |
| Synthetic room/noise | 0 / 12 | 14 / 14 |

The reported acoustic confusion did **not** reproduce. These numbers are not a
room/TV false-activation rate and are not an end-to-end wake/stop latency test.
The original room audio was not available. No microphone recording, audible test
playback or cloud-assistant request was made. No wake settings are retuned based
on this negative result.

## Live checks still needed

After one completed “дальше”, let the conversation close and issue an unrelated
request; it must not repeat the track change. A new “ещё один трек” should still
work. Recheck story continuation, selected-name interruption and name+stop.
Reproduce the original “париться” utterance/source when available before choosing
an acoustic change. The existing stricter-threshold experiments already missed
genuine calls, so merely raising the threshold is not an accepted fix.
