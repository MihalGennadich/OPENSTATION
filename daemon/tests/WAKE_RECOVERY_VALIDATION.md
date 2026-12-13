# Acoustic confirmation of ASR recovery, 2026-12-05

## Fault and change

The quick-command ASR could transcribe unrelated speech as a phrase beginning
with the configured name. `wake_recovery` previously trusted that text and
started a session even when the primary keyword recognizer had not detected
the name. Two observed transcripts were `алиса платёж` and `алиса тебе`;
the actual room recordings were not retained, so they cannot be replayed.

Recovery now requires the existing Sherpa keyword model to confirm the selected
name acoustically near the beginning of the original PCM segment. A fresh stream
shares the loaded model and tokenizer. A later name mention does not validate
an ASR prefix hallucination (first token must start within 950 ms, including the
quick segment's 256 ms lead-in). No separate name-specific detector is introduced.

Live microphone, reference and stop streams run before recovery; each worker
iteration performs at most one recovery encoder step. Recovery has a 2-second
deadline, never emits primary wake callbacks, and is refused during playback,
pause, shutdown or after a name change. The manager rechecks session generation,
age, mute and playback before accepting it. Existing original-PCM/tail replay
preserves the words spoken after the name and while verification ran.

The primary wake/interrupt/stop policy, its thresholds, cooldowns, commands mode,
music routing and cloud-provider code are unchanged. Extra latency applies only
to the ASR recovery path. Both ASR and KWS remain fallible: this is independent
acoustic evidence, not proof that a real spoken name came from the user rather
than a television.

## Reproducible tests

- Android arm64 daemon build succeeds; 22 host regression checks pass.
- `make_recovery_fixtures.ps1` generates 12 silent Microsoft Irina fixtures
  (no sound playback) in `recovery-fixtures`, plus raw 16 kHz mono PCM.
- Build `wake_recovery_engine_probe.cpp` with `src/assistant/wake_word.cpp`, C++17,
  `-UNDEBUG`, normal include paths and `-ldl`. Run on Android with access to the
  installed Sherpa libraries/models and pass the fixture directory.
- All 12 synthetic cases passed on the device: 7 selected-name utterances
  (Alice/Jarvis, joined name+command, name+stop), and 5 unrelated/later-name
  utterances. Accepted recovery took 348–882 ms in the initial runs. Negative
  cases returned at the 2-second deadline; this proves refusal within the budget,
  not that the recognizer finished decoding every negative recording.
- Additional assertions cover playback/pause rejection, changed-name rejection,
  shutdown cancellation, no synthetic primary callbacks, and verification while
  a live silence feed continues without input-queue overflow. Cancellation after
  playback began completed in 1 ms in the final run (asserted below 500 ms).

## Initial release gate: synthetic interruption/reference failures

The unchanged `wake_interrupt_engine_probe` was run with the new implementation
and with `HEAD`'s old implementation, using identical fixtures and device.
The initial new run recognized all 9 speech cases, but failed both playback
reference cases and accumulated a queue overflow. The old implementation also
recognized all 9 speech cases, failed both reference cases and overflowed.
A second new run additionally missed stop in one joined Alice+stop case while
overflowing. Its cumulative overflow counter makes later cases fail as well;
the final failure count is not a count of independently missed commands.

The old wake source matches the previously successful interruption
repair, so this is not evidence that recovery introduced the reference failure.
However, the repeated failures and the missed stop prevent claiming stable
interruption under the current test conditions. The extra probe runs alongside
the real daemon/music/audio processes; a load sample had 5.93 load average on
four cores. Load is a hypothesis, not a proven sole cause.

The initial build was withheld because of those failures. The user subsequently
explicitly requested installation; see the deployment and live checks below.
Do not treat these synthetic results as a real-room acceptance test or claim
that the previously observed false activations can no longer happen.

Remaining work: isolate the synthetic interruption/reference failures without
relaxing the selected-name/stop requirements, and separately address false
primary-detector activations from background speech. Live checks below do not
replace these outstanding stress/echo checks.


## Deployment and live checks (Moscow, 2026-12-05)

The user explicitly requested installation after another false activation.
The 22:12:12 activation was a primary `Triggered wake word: алиса`, not
`wake_recovery`. Recovery count remained 2. This patch does not close that
separate primary-detector failure path.

Revision `f3d34eb` was installed with an automatic rollback guard, saved binaries
and configuration, runtime executable hash validation, a changed daemon PID,
ready recognizers/capture and an unchanged configuration digest. It did not
reboot Android. Backup: `/data/local/openstation/backups/recovery-20261205`.

The user then confirmed a real joined `Алиса расскажи длинную сказку` followed
by `Алиса стоп`: the story started on the first attempt and stopped. The log
confirmed a name interruption and a stop 1.25 seconds later, with no input queue
loss. However, the stop was incorrectly routed to music after the name had
already cleared the voice playback and changed the session to Listening.

Revision `025e7ea` retains the interrupted-reply stop target for 5 seconds after
a name interruption, while that session remains active. Both native OpenAI
interruption and provider-independent session restart retain this context.
Ordinary new sessions clear it; an inactive session or expired window keeps
normal music-stop behavior. The policy regression reproduces the observed
Speaking -> name -> Listening -> stop transition. All 22 regression checks and
the Android build pass. No wake recognition thresholds or mode were changed.

Live verification applies to the actual scenarios observed, not a proof of
absence of future false activations or comprehensive echo protection. Do not
hide the synthetic reference failures above.


Final revision `025e7ea` was installed and verified running:
`c4f9c83f682d33fbfe4d5ded0cdf0db201b5055d6d8f097635890185c2f26c5f`.
Rollback backup: `/data/local/openstation/backups/recovery-r2-20261205`.
The configuration digest stayed unchanged; commands mode and both recognizers
remain enabled. The daemon restarted, Android did not reboot.

At 22:19 Moscow, the user repeated the joined story command and name+stop while
music played, and confirmed: the answer stopped and music continued. Logs showed
name interruption, then stop 1.899 seconds later, `voice_stop_reply` and
`Voice stop target: assistant (music unchanged)`, followed by clean session exit.
No input queue overflow or dropped samples occurred in that run. The device
changed its timezone to UTC+10 at daemon restart, so raw log 05:19 on December 6
corresponds to 22:19 Moscow on December 5. No system time setting was changed.

The observed 22:12 primary false wake is still unresolved. No post-deployment
ASR recovery candidate was observed during this short live check, so do not claim
that the acoustic recovery filter has been validated against that real episode.
