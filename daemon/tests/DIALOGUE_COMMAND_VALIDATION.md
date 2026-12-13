# Dialogue lifecycle and state-aware short commands

Source validation, 2026-12-06. Device validation is recorded separately below.

## Scope

The worker clears ConversationContext at final exit, including explicit stop and
the follow-up deadline. Native name interruption keeps the same worker; provider
fallback preserves context before aborting/joining the worker. Configuration and
the UI audit log remain intact. Context IDs remain monotonic after clearing.

Exact short phrases are classified before speculative model speech/tools are
released. A current state lookup selects the player, and another uncached lookup
checks its required state immediately before execution. Resume requires paused;
next and pause require playing. No automatic retry or alternative service.
Short errors use a new tool-free provider connection with a single short reply.

OpenAI uses the complete input transcript (transcription enabled). Gemini uses
inputTranscription.finished when available; older responses without this marker
use a response boundary plus 500 ms without transcript changes. This legacy
fallback is a heuristic, not a provider guarantee of final transcription.
The bounded output queue expires after 4 seconds without usable transcription.
Local wake/name/stop processing is independent of this queue.

## Automated checks

23 host tests passed; full Android daemon build passed. New coverage includes
configured names, negatives/longer phrases, active/paused/idle/unknown/multiple
players, state changes between selection and execution, cancellation, silent
success, final versus partial transcripts, empty Gemini finished marker, queue
limits, clearing dialogue memory and rejecting stale receipts.
Existing wake recovery, interruption policy, stop targeting, Realtime cancel /
truncation, follow-up deadline and Gemini parser tests also pass.

These are synthetic checks. They do not prove acoustic recognition, absence of
echo triggers, or live Gemini performance. The previous known acoustic false
positives are outside this change.


## Device checks and live correction

Installed source `ace24bb`, then `69d4f2d` after a live stop failure. Final binary
SHA-256: `755ee8ed0df10ef96e70372f8715df809d07c08d7b2951e610858ab9dd0c9c9c`.
Both installs checked the running executable, wake/ASR/capture readiness and an
unchanged configuration digest. Original working backup:
`/data/local/openstation/backups/dialogue-commands-20261206`; pre-stop-fix backup:
`/data/local/openstation/backups/dialogue-commands-r2-20261206`.

Real Music Assistant integration through assistant text input:
- Idle + «продолжить»: only «Нет музыки на паузе.», no player/queue change.
- Playing + «пауза»: paused, no model reply, 3.79 s including cloud setup.
- Paused + «продолжить»: playing, same item, no model reply, 2.97 s.
- Playing + «дальше»: playing, different item, no model reply, 2.32 s.
- Fresh «Алиса стоп» with music and no voice reply: music idle, no model reply.
- Every completed turn above: context count/bytes returned to zero.
- «Который час?» answered the time without a musical action; the model still
  appended an unsolicited offer of other capabilities. General verbosity is
  not fixed by history clearing.

Live voice first confirmed joined name+story and interruption with preserved
story context: the assistant correctly identified the heroine from that story.
But final «Алиса стоп» was transcribed correctly and then produced a greeting.
This exposed a missed local stop; the old transcript handler did not consume
stop before sending the model's speculative reply to playback.

Correction `69d4f2d` consumes exact stop transcripts before output/tools. The
interrupted-reply target survives ASR delay for the whole turn; a fresh stop
without an interrupted voice reply targets music. A text interruption probe
returned idle in ~0.41 s, cleared context and left music playing. The UI can flush
the previous partial story after the queued stop entry; audit ordering alone is
not proof that a new reply was generated.

User repeated joined name+story / name+stop and confirmed normal stopping without
a new greeting. Logs show native name interruption, local `voice_stop_reply`,
music unchanged, then zero context. This live pass exercised local KWS stop;
the complete-transcript fallback was checked by unit/text integration tests.
The requested second voice stop was not present in the captured log and music
was still playing; it was subsequently stopped silently by the text integration
check. Do not count that second voice stop as an independently observed pass.

Latency concern: the final voice story over background music took approximately
10 s from wake to first speech. Wake-to-input-commit was 8.795 s; connection/setup
completed 2.169 s after wake (overlapping input capture). First playback followed
commit by approximately 1.4 s, estimated from played frames at interruption.
Most delay preceded model generation. Background music extending speech-end
detection is plausible, not proven; VAD/echo tuning was not changed in this task.

Live provider was OpenAI gpt-realtime-2.1-mini, commands mode. Gemini and alternate
names have automated coverage only. No claim of eliminating all acoustic echo
or false wake problems. Evidence: workspace `work/dialogue-commands-20261206/`.
