# Retry listening and follow-up window — 2026-12-09

## Evidence from the reported episodes (Moscow time)

- 13:13:11.784 wake; 13:13:16.664 voice input committed; 13:13:18.179 currency
  web_search started; 13:13:35.384 completed successfully in 17,204 ms; answer
  appears in history at 13:13:38. Most of the delay was web search, not listening.
  User clarified that the requested reduction concerns the post-answer listening
  window, not the web-search deadline. Search limits are therefore unchanged.
- 13:02:11.458 an explicit “тише” command reduced volume by four points to 16.
  No intervening volume change was found before the currency answer.
  `quietWhisperReply` is enabled and can scale response PCM to 0.35. The old build
  did not log its per-response decision, so its involvement in this exact quiet
  answer is **unproven**. Added quiet decision/gain and aggregate detector counters
  to diagnostics; no amplification or whisper-detector behavior change.
- 19:51:34.236 recovered-wake input was committed. Transcript-gate timeout caused
  a reconnect and “Не расслышала команду. Повтори, пожалуйста.” at 19:51:41.
  The error announcement closed with `stop=1` at 19:51:46.877. It never reopened
  input; the next command needed a fresh wake at 19:52:09.748.
- In the earlier currency dialogue, empty transcripts at 13:13:59 and 13:14:04
  reset listening timers, extending the nominal five-second window.

## Changes

Source commit `2a986ff`:

- Retry/clarification prompts use a normal live session and reopen listening
  after playback. Microphone and configured-name interruption remain available.
- Tools requested while the retry prompt itself is active are blocked, preventing
  stale/model-invented actions before new input. Actual subsequent input regains
  normal tool access. Terminal errors retain their prior announcement-and-close path.
- Empty/echo `TurnDropped` events no longer renew listening deadline anchors.
- Quiet response diagnostics log the decision, scale and aggregate frame counts;
  no raw audio or credentials are recorded by this addition.
- Device setting `assistant.followUpSec` changed from 5 to **3**, as explicitly
  selected by the user. Other config fields and volume verified unchanged.
  Speech already started can finish under the existing bounded-input policy.

## Checks

- Android arm64 release build succeeded; host suite **24 passed, 0 failed**.
  Added three-second boundary/noise-anchor cases; existing wake, interruption,
  stop, volume, music, protocol and setup tests passed.
- Isolated native probe links the actual production AssistantManager objects and
  uses the configured OpenAI service. It discards PCM and simulates playback
  duration; no microphone, hardware output or real tool mutations are connected.
  Wake/quick ASR are disabled only in this isolated process to avoid competing
  capture engines. Production retains `commands` mode and ready wake/quick ASR.
- Ambiguous volume input exercised the same retry path as missing transcription:
  prompt completed → Listening; silence → Idle in **3011 ms**.
- Another prompt → following text command without a name executed once through
  the private volume callback. Unexpected tool mutations: **0**.
- A terminal music error still closed after its response.
- These are actual manager/provider tests with injected text, not a physical
  microphone/echo certification. Gemini was not tested live. A real missing-ASR
  event was diagnosed from logs; its retry routing is shared with the tested
  clarification path.

## Installed build

- SHA-256: `192882e1839c9d5f815d765be8fb0cdc4bf4930b9b9b21948b3e9bda54949b12`.
- Backup: `/data/local/openstation/backups/reply-20261209`.
- Guarded deployment verified running-image hash, unchanged config before the
  intentional follow-up setting edit, microphone capture and wake/quick ASR readiness.
- Task evidence: `work/reply-20261209/` in the workspace.

The search latency and the exact cause of the historical quiet response are not
claimed fixed. The new diagnostics allow separating general volume, automatic
quiet scaling and provider-generated speech on the next observed example.
