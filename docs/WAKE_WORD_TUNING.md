# Wake-word false activation calibration (2026-12-04)

Baseline daemon: `1cfb79d` (the fast-response version approved by the user).
The daemon, audio gain, VAD, acknowledgement timing, quick commands, interruption
policy and name-selection mechanism are unchanged by this calibration.

## Findings

- The configured KWS threshold `0.20` becomes `0.12` at microphone sensitivity
  100 because `wake_word.cpp` multiplies it by `0.95 - sensitivity * 0.35`.
  The old keyword boost is `1.5`. This operating point accepts several phonetic
  confusions in noisy speech where the name was not spoken.
- Sherpa 2.0.1 also contains an upstream confidence-window bug: probabilities
  belonging to earlier tokens can influence a later keyword match. Sherpa 2.0.2
  [fixes this](https://github.com/k2-fsa/sherpa-onnx/pull/3998). The update alone
  did **not** improve the reproduced false activations below; their improvement
  comes from calibration, not from attributing these examples to that bug.
- External PC/TV sound is not the Station's playback reference. Its own echo
  cancellation cannot simply subtract that external source.

## Profile for the current Station

Apply as a partial `/api/config` update, with microphone sensitivity remaining 100:

```json
{"assistant":{"kwsScore":0.5,"kwsThreshold":0.3333333333}}
```

This gives an effective threshold of `0.20`. It reduces keyword bias without
lowering microphone gain or waiting for the end of the sentence. Do not copy this
profile blindly to another acoustic environment or treat it as a new global
default for every name. Existing keyword modifiers can override global values.

Previous profile, for rollback:

```json
{"assistant":{"kwsScore":1.5,"kwsThreshold":0.2}}
```

## Offline validation

100 synthetic utterances: two Windows voices (Irina and Pavel), 60 negatives and
40 positive calls across Алиса, Джарвис, Маруся and Вега. The same clips were
tested clean and with deterministic short echoes plus 12 dB white noise.
These are synthetic regression/calibration checks, **not** measured room or TV
false-activation rates. No microphone recording, playback or paid API was used.

| Noisy corpus | Previous profile | New profile |
|---|---:|---:|
| Алиса false activations among 60 no-name clips | 6 | 2 |
| Алиса true calls detected | 8/10 | 10/10 |
| Джарвис true calls detected | 10/10 | 9/10 |
| Маруся true calls detected | 10/10 | 10/10 |
| Вега true calls detected | 9/10 | 9/10 |

All 40 clean positive calls are detected with the new profile. No clean negative
clip fires any of the four names. For the 36 noisy positive cases detected by both
profiles, the detection sample position is identical: no extra decoding window
or waiting time was introduced. The lost Джарвис case contains a noisy prefixed
call; this tradeoff must remain visible when retuning after a name change.

The two remaining **Windows/Python** false activations are `А леса...` and a distorted portion of
`Вдали слышались...`. Full local ASR itself transcribes the first as `алиса`, so
merely adding the same ASR as a slow second check would not eliminate it.

The actual Android/C API replay uses 16 selected PCM16 WAV fixtures (six previous
false activations and ten true calls across four names). At the chosen threshold
`0.20` / boost `0.5`, false activations fall from **6 to 4**, and true detections
increase from **8/10 to 10/10**. All eight shared true detections keep their exact
sample position. Full ASR transcripts and VAD speech decisions are identical
before/after the library update. The Android result takes precedence over the
more optimistic desktop result; do not report the latter as a Station outcome.

A stricter threshold `0.30` removes two more Android false activations in those
noisy fixtures, but desktop checks then miss two clean, genuine Alice calls.
Threshold `0.25` with boost `1.0` misses three clean Alice calls. These settings
were rejected; retaining responsiveness and recall has priority over optimizing
the small negative corpus. The deployed profile remains `0.20` / `0.5`.

`voice_library_probe.cpp` exercises the installed Android ABI, KWS, VAD reset and
full local ASR on WAV files, independently of the assistant. It never opens the
microphone, speaker or network. Arguments: model directory, Silero model, fixture
TSV (`id`, configured name, absolute WAV path), optional effective threshold and
boost; optional final `kws-only` skips full ASR during threshold calibration.
Use a separate process and `LD_LIBRARY_PATH` for each library version.

## Real-room acceptance still required

When offending media is available, replay the same film/game excerpt before and
after the profile change at the same volume and position. Count activations per
hour; test at least 20 real calls at usual distance, including calls over that
media, no pause between name and request, soft voice and elongated name. Compare
time from the end of the name to the chime; retain the fast baseline if recall or
response time worsens. Repeat after changing the name. Also check music, stop,
volume commands, interruption and follow-up dialogue. Recording short samples
requires the user's participation; the user could not reproduce media during
this session, so no room audio was captured.

Keep the current daemon when rolling back. Restore the backed-up Sherpa library,
apply only the two previous profile values above, and restart the voice service.
Do not roll back to the older slow daemon or overwrite unrelated current settings.
