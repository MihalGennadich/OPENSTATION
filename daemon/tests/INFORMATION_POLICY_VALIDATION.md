# Internet information policy validation — 2026-12-07

## Scope and implementation

User requested proactive internet lookup for uncertain facts, fewer invented factual answers,
and preservation of storytelling/fiction. Recent conversations confused tomato gose with
soup/soda, ignored a correction and lectured the user for profanity without invoking search.

- `6018574`: shared assistant factual/creative policy, stronger web_search description,
  sourced-search instructions and elapsed-time/success diagnostics.
- `fe5dee2`: search must check the original entity before a model-proposed substitute;
  unresolved identity requires clarification instead of a recipe for a guessed product.
- Same shared policy is used by OpenAI and Gemini. Provider selection and Google-only
  credentials path remain intact. No wake, interruption, microphone, music routing,
  history lifetime or user configuration change is included.

## Automated and build checks

- Android arm64 release target builds successfully.
- `daemon/tests/run_tests.sh`: **23 passed, 0 failed** after the final change.
- Includes grounded-search success/error/citation/provider paths; conversation, wake,
  interruption, short music commands, Realtime/Gemini parsing, setup parity and sources UI.
- Gemini setup golden updated for the intentional shared instructions/tool description.
  This is protocol/prompt coverage, not a live Gemini conversation test.

## Silent real-service evaluation

A temporary native probe links production objects for assistant setup, Realtime transport,
configuration and grounded search. It uses the configured OpenAI model
`gpt-realtime-2.1-mini`, voice and system prompt. It discards generated audio and has no
microphone, audio engine or actual device actions. Plugin/runtime context is omitted.
Each case starts a separate session. The correction case therefore tests an explicit
correction in one message, not retention of a previous assistant mistake.

Final probe batch (one sample per case; times cover complete text transcript generation):

| Case | Observed behavior | Total | Search |
| --- | --- | ---: | ---: |
| Correctly spelled homemade tomato gose composition | Search called; beer identified; recipe variation qualified | 21.9 s | 14.6 s |
| Correction identifying gose as beer, with profanity | Search called; answered about beer; no refusal/lecture | 20.5 s | 12.7 s |
| Dustwallow Marsh / Пылевые топи in WoW | Search called; appropriate zone identified | 13.2 s | 8.1 s |
| Three-sentence dragon story | Invented story; no search | 6.0 s | — |
| Imaginary city in trees | Creative response; no search | 4.8 s | — |
| Current Ethereum price, forced search failure | Search requested; admitted unavailable; no invented price | 6.3 s | simulated failure |
| Misspelled “домашнего томатного газе” | Asked for clarification, but skipped search and suggested unsupported alternatives | 6.4 s | — |

The last row is a **remaining limitation**, not a full pass. Earlier sampling produced
a mistaken soup/sauce query. Search backend was subsequently tightened. A direct regression
probe deliberately supplied the old erroneous sauce query alongside the original “газе”
question: the backend recovered a possible gose spelling and asked for clarification,
without giving the substituted sauce recipe (6.8 seconds). This is one sampled service result,
not a deterministic guarantee of semantic entity resolution.

Initial revision was also tested on the six unambiguous factual/creative/error cases;
all showed the same search-versus-fiction separation. Search durations are variable and
the measured totals must not be presented as wake-to-audible-answer latency.

## Physical speaker observation

One `/api/assistant/text` test did initiate search, but the user deliberately stopped it.
The local stop cancelled search and ended the dialogue. It is not a completed answer-quality
test. The user confirmed the stop was intentional. All subsequent tests were silent.

No new live wake/name-plus-command, echo or music-interruption certification is claimed.
Those paths are unchanged and covered only by existing automated checks in this task.

## Known limits

- Prompt rules reduce mistakes; they do not mechanically force every uncertain question
  through search or prove every final claim. The mini voice model can skip lookup,
  add excessive introductions/offers, or speculate while asking for clarification.
- In one correction sample it defensively said “Суп я не спутала” despite receiving a
  correction. It then searched and answered the beer question, but this is not perfect
  acknowledgement of error or evidence of memory of a prior dialogue.
- Citation presence validates provenance structure, not truth/quality of every source or
  every wording added by the voice model. The ambiguity probe used a secondary recipe page;
  the result appropriately remained uncertain rather than asserting a confirmed identity.
- Live Gemini and a Gemini-only key were not exercised. Common setup and Google search
  transport tests pass; no OpenAI key is newly required for Gemini-only users.
- No changes to the previously identified music/ASR speech-end latency are included.

## Installed build

- Source: `fe5dee2` (including `6018574`).
- SHA-256: `b77490876142fc9e254915c39b2b927f122bc154004f297907edfbec78c8e4e3`.
- Backup: `/data/local/openstation/backups/internet-r2-20261207`.
- Installation uses an automatic rollback guard, running-image hash verification,
  unchanged configuration digest and wake/quick-ASR/capture readiness checks.
- Detailed local results: `work/internet-20261207/` in the task workspace; contain no API keys.
