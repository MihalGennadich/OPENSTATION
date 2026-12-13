# Short music command context (2026-12-05)

## Observed failure

At 23:34 Moscow the input was correctly transcribed as `Алиса, дальше.`
The OpenAI model continued an earlier story and made no tool call. Music
Assistant was playing; a read-only service check confirmed its active player.
The runtime context only supplied the native Yandex track when available;
the common service instructions listed registered services but did not require
checking actual player state before interpreting an ambiguous short utterance.

## Change

The shared music-router instructions now require `music_control(action=status)`
before interpreting short next/previous/pause requests, including after the
configured name. An active playing/paused service takes precedence over stale
story context. The subsequent transport call omits `service` so the existing
router checks current state again and retains its ambiguity/error/no-fallback
rules. Explicit story continuation remains conversational. The native track
context is labelled as Yandex rather than appearing to describe every service.

This is a provider-neutral **instruction policy**, not a deterministic transcript
interceptor. It relies on the model following the instruction. GPT and Gemini
receive the shared context, but only OpenAI was checked in a live conversation.
No recognition thresholds, interruption paths, silence policy, service adapters
or credentials were changed.

## Validation and deployment

- Android build and all 22 regression checks passed. The added router test
  checks that the status action exposes a playing plugin without executing a
  transport action.
- Source revision `c9dc43b`; installed SHA256:
  `405d7a4761a4ef6749ea93cef948ac5e8476840297bcb5a95f42b2484fe7ead6`.
- Runtime hash/process change, capture and recognizer readiness verified;
  configuration unchanged, `commands` retained. Backup:
  `/data/local/openstation/backups/music-next-20261205`.
- User repeated `Алиса, дальше.` with music playing and confirmed a silent
  track change. Logs at 23:40:37 show `music_control(status)`, followed at
  23:40:38 by `music_control(next)` routed to `plugin:music-assistant`, `ok=1`.
  Status lookup took about 110 ms; the transport reported 103 ms routing,
  114 ms execution, 0 ms extra verification. Total time from the wake log to
  completed transport was about 8.6 seconds, including voice collection,
  session setup and model processing; do not present transport time as total
  user-perceived latency.
- Session ended cleanly without a model-text reply in history; no microphone
  queue overflow in this run. Later service status showed a changed item ID
  and continuing playback. Story continuation and Gemini were not re-tested
  live during this change. Primary false wake remains a separate open issue.
