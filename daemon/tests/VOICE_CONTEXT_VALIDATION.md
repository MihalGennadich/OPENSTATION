# Conversation continuity — 2026-12-05

## Confirmed failure

In the recorded dialogue, the story request at 03:32:43 was answered with a story
about a town and four colored lamps. Wake-name callbacks at 03:32:48.959 and
03:32:50.496 replaced session #4 with #5 and #6. The user's “Продолжи” at 03:32:56
therefore reached a fresh provider conversation. UI history still showed the story,
but it was never replayed to the provider. This was transport-driven context loss,
not evidence that the model forgot a supplied story.

## Behavior

- An accepted wake-name interrupt in a ready OpenAI session clears playback and
  cancels/truncates the existing response in the same conversation. It preserves
  the name and following request from the microphone pre-roll. Commands mode and
  the existing name+stop continuation remain in effect; no KWS tuning is included.
- Truncate completed generation too when queued audio has not finished playing.
  A racing completion of a cancelled response must not close the new input turn.
- A new provider connection is seeded once with recent user/assistant text before
  new input, without `response.create` (OpenAI) or `turnComplete:true` (Gemini).
  Tool calls, tool results and update announcements are not replayed. A reconnect
  after a name/voice change also restores the conversation.
- Memory is in RAM, separate from the UI log, bounded to 30 entries / 24 KB of
  text (at most about 8 KB per entry). It survives session timeout/reconnect, not a
  daemon/device restart. No audio files or new paid services are introduced.
- The live OpenAI conversation is truncated using the existing output-frame
  counters. Across a new connection, only text is replayable: interrupted drafts
  explicitly include played/received duration and an unknown word boundary. Their
  full text is not represented as fully heard speech. Exact word-level continuation
  after reconnection is not guaranteed. Hardware output counters measure accepted
  frames, not a microphone measurement of what the listener heard.
- Gemini retains its existing wake-interrupt reconnect path, now with text history.

Protocol references: [OpenAI client events](https://developers.openai.com/api/reference/resources/realtime/client-events/)
and [Realtime conversations](https://developers.openai.com/api/docs/guides/realtime-conversations).
History uses `input_text` for user and `output_text` for assistant messages. Assistant
audio cannot be injected into a fresh conversation, and the API does not provide a
precisely word-aligned transcript for locally truncated audio.

## Automated validation

Android arm64 daemon build passed. All 21 standalone checks passed, including:

- Story context replay, role/content schema, no automatic response, no tool replay,
  no duplicate seeding, and a new connection restoring the same memory.
- Generated-but-unplayed audio: partial truncation, wholly unheard deletion,
  fully heard history preservation, repeated interruption, continuation in the
  same protocol session and completion racing cancellation.
- Memory limits, UTF-8 clipping, heard/unfinished distinction, interruption before
  transcript flush, frozen playback accounting and metadata across tool-only turns.
- Existing wake-name/stop, alternative-name, commands/off, audio-tail, echo,
  quick-command, music and turn-deadline policy regressions.
- Gemini setup golden frames remain identical across all seven configurations.

Tests run without a microphone recording, sound playback or a cloud conversation.
They verify protocol/state behavior, not live recognition or the model's narrative
quality. No live acoustic result is claimed.

## Live acceptance (pending user)

1. Ask for a story; during the answer say “Алиса, продолжи”. Expect immediate
   interruption followed by the same story. Logs should keep the same session
   number and show `Wake-name keeps conversation`, not a new TLS setup.
2. Repeat after a long generated answer has finished arriving but is still audible.
   Expect truncation at the played boundary, with no cancelled-response error.
3. After the follow-up window closes, say “Алиса, продолжи сказку”. Expect restored
   context and continuity; a short repeated bridge is acceptable after a partial
   answer because exact word alignment is unavailable across connections.
4. Say the name alone, then continue the request; say name+stop without a pause.
   The former retains the conversation; the latter ends it without a new answer.
5. Repeat with another selected name, music active, and ordinary background speech.
   Preserve existing commands mode, music, name selection and wake speed.
