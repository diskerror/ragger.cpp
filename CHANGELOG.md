# Changelog

## v0.17.1.3

Model downloading: stop offering models that cannot be downloaded, and stop
leaving wreckage behind when one fails.

### Model download
- **The HuggingFace search now filters on the repo's actual files.** HF accepts
  `library=onnx` and then ignores it once a search term is present, so the list
  was offering GGUF, FP8, NVFP4 and plain safetensors repos — none of which the
  internal engine can load. Results are now checked for a real `.onnx` file and
  the rest are dropped.
- **A download is pre-flighted before anything is written.** The repo's file
  list decides whether an ONNX export exists; if it does not, the error says so
  ("this repository has no ONNX export") instead of "failed to download
  model.onnx", which read like a network fault.
- **A failed download no longer leaves a half-model.** Previously the metadata
  files landed first, so a repo without ONNX left a directory holding
  `config.json`, `tokenizer.json` and an empty `onnx/` — enough to look like a
  model, not enough to be one. The destination is now removed unless every
  required file arrived.
- **Models over 2 GB work.** ONNX stores weights above that limit in a
  `.onnx_data` sidecar; only the stub was being fetched. The sidecar is now
  downloaded with it, and a missing one is an error rather than a model that
  loads and fails at inference.
- Variant-only repos (`model_fp16.onnx`, `model_quantized.onnx`, no plain
  `model.onnx`) are reported with the variants named, rather than one being
  chosen silently — the choice changes precision and belongs to the user.

## v0.17.1.2

Finishes the configuration surface around the 0.17.1 episode work: the idle gap
becomes a choice you can make in words, two settings that never had a reason to
be off are retired, and the summarizer field suggests models that were actually
measured.

### Work Pace
- The dashboard offers `episode_idle_minutes` as named work-pace presets —
  Fast (20), Medium (50) and Slow (90) — while the setting itself stays a
  plain integer number of minutes. The names live only in the dashboard's own
  code: the API, the CLI and the settings row know nothing but integers, so a
  stored value is always readable by an older build, and changing what a pace
  means is a one-line edit in one file. A value that matches no preset (set by
  API or CLI) is shown as `Custom (N min)` rather than being silently
  overwritten.
  **The shipped default moves from 15 to 50** — anyone who never set the key
  gets different episode segmentation from this release. A value already
  stored in the DB is untouched.

### Search
- `fts_enabled` and `fts_literal_enabled` are retired; both signals are always
  on. Stored rows for them are ignored.

### Summarizer
- A recommended-model list on the Summarizer page.

### Embedding
- The Desired Model list marks the models this engine has actually been run
  with (`all-MiniLM-L12-v2`, `all-MiniLM-L6-v2`) as **tested**. Everything
  found in the models directory stays selectable — the mark is guidance, not
  a whitelist. The internal engine sends three ONNX inputs and mean-pools
  unconditionally, so a model expecting CLS pooling (BGE), a different
  architecture (nomic) or query/passage prefixes (E5) returns well-formed but
  wrong vectors rather than an error; the help text now says so. Use the
  external engine for those, where pooling is the remote server's job.

## 0.17.1.1

Completes 0.17.1: the episode prompt it was meant to ship, and the boundary
rule that prompt was measured against.

### Episode boundaries
- **The sliding similarity threshold is retired.** A boundary now fires on either
  of two independent signals: the idle gap reaching `episode_idle_minutes` (the
  sitting ended), or average similarity at or below `episode_threshold` (the
  subject changed). The old rule nudged the similarity bar upward with idle time;
  measured adjacent-turn similarity over the live corpus is **unimodal**, so there
  is no valley for a scaled threshold to find and the rule added tuning surface
  without adding information. Idle time now cuts outright.
- `episode_threshold_base` is renamed **`episode_threshold`**, and
  `episode_threshold_cap`, `episode_threshold_step` and `episode_step_minutes` are
  gone. A database written before the rename keeps its tuned value: the old row is
  adopted when the new key is unset, so an upgrade cannot silently restore the
  shipped default.
- `episode_threshold` is **embedder-specific** — cosine scales differ between
  embedding models, so it should be set from a percentile of the corpus's own
  adjacent-turn similarities rather than copied from another model. Measured on the
  live corpus, the shipped behaviour sits near the 21st percentile.

### Summarizer
- The episode prompt drops **"write one sentence for each distinct thing the text
  covers"** in favour of merging related points. Measured over 300 trials on 60
  real episodes (10 per member-count band): member coverage holds level with the
  shipped prompt (+0.3, 95% CI [-4.9, +5.8]) while output is **25% shorter** (1129
  vs 1495 characters) and defects halve — over-length 10 to 5, repeated sentences
  9 to 5, preamble and scaffolding to zero. The clause produced a disconnected bag
  of sentences; a one-member episode summarized under it repeated the same point in
  ten separate sentences.
- Also measured and rejected: inverting the identifier ban (+1.2 coverage, CI spans
  zero, 18 over-length outputs against 10), and opening with a topic label (-5.6,
  CI [-9.8, -1.5], the only arm whose interval excludes zero).


## v0.17.1
A summarizer release: new turn and episode prompts, length handling that no longer
discards work, verbs to re-summarize what is already stored, and an embedding window
that matches the model instead of the file it shipped with.

**Agent-plugin code in this release is present but NOT yet supported.** The Hermes
plugin rewrite, the Hermes context engine, the OpenClaw reconnect and the
OpenAI-compatible compaction endpoint are all included so the tree is one testable
whole, but none is announced or supported here: they are groundwork for **0.17.2**
(Hermes and OpenClaw plugins), with conversation importing to follow in **0.17.3**.
The new Hermes plugin is inert by default — `inject_recipe` defaults to `empty` —
and the integrations are stub-tested only, not run against a live host. Treat them
as unreleased code that happens to be in the tarball.

### Summarizer
- Turn summaries are generated from a new prompt, chosen over five measured rounds
  against 35 real turns: it names the subject first, bans openings that describe the
  text, and marks only the exceptional outcome (`proposed`, `rejected`) rather than
  tagging every statement. The prompt it replaces carried an example that the model
  copied into its answers — fabricated content reached **10.4%** of live rows, and
  16.5% of rows whose source ran past 4,000 characters.
- Episode summaries use a new topic-level prompt with a five-sentence budget and a
  per-member token budget. The rule that copied a one-member episode's text verbatim
  is withdrawn: every episode is now summarized.
- **A reply cut off at the token limit is retried instead of discarded.** The old
  behaviour threw the text away and failed the row — 788 such entries sit in the
  activity log. The summarizer now retries once, re-sending the original source (never
  the truncated draft) with a sentence budget derived from the character cap. The cap
  is never stated to the model, so asking for fewer sentences is the only lever that
  works; a smaller `max_tokens` would truncate sooner. Only truncation is retried —
  a connection failure or an API error still fails on the first attempt. Verified
  against a live model on four rows that had failed: all four produced complete
  summaries under the cap.
- The derived per-call token budget has a 512-token floor. A short source produced a
  cap so small that replies came back truncated and were discarded, failing 11% of a
  full regeneration.
- **Re-summarize verbs.** `ragger backfill turn-summary-regenerate` and the new
  `episode-regenerate` each take `--all`, `--model <name>` or `--ids`. An explicit
  filter is required; neither runs by default. Rows marked `bad` are excluded in every
  mode, and `episode-regenerate` skips open episodes, whose membership is not final.
- Rule-made verbatim copies are stamped with the model name `verbatim` rather than the
  turn's model, so a copy is no longer indistinguishable from generated text. The
  rebuild verb restamps `summarized_on` as each row is written (rule D-8), and an
  episode's `modified_on` now moves only when its text actually changes.
- A finished summary under 10% of its source is logged at warn. Measurement only — it
  never fails a row; the fix for a collapsed large source is splitting it.
- `-V` prints the version and vendor library versions instead of the help screen.
- README: how to choose and set up a summarizer model, with measured guidance (quality
  plateaus near 5 bits; 4-bit quants drop file names and numbers; avoid reasoning
  models).

- Summarizer prompts and length knobs retired as settings: the four summarizer prompts (turn, episode, session title, trigger) and the four length numbers (target 30%, hard cap 70%, collapse alarm 10%, min-words floor 1) are now fixed in `lang/en.h`; the eight `summarizer_*` settings are retired and their rows are deleted from existing databases at next open. Because the cleanup runs while the database is being opened — before the logger exists — each non-empty value is written to `<base>/retired-settings-<timestamp>.txt` instead of being logged. The Summarizer tab keeps Model, API URL and API Key Variable.

### Embeddings
- **The model's full trained window is used, not the 128 tokens the tokenizer file
  ships with.** The window and padding are now set in memory at load time from the
  model's own `config.json` (`max_position_embeddings`), so re-downloading a model
  cannot silently revert it, and a different embedder adopts its own real limit.
  Padding becomes `BatchLongest`, a no-op at the batch size of 1 this code uses. If
  the model's config cannot be read, the shipped settings are left alone.
- **Re-embed after upgrading** (`ragger re-embed all`). On a live corpus 65.7% of turn
  summaries and 70.1% of episodes ran past 128 tokens and were being matched on a
  truncated prefix. Text that already fit re-embeds to bit-identical vectors, so only
  the clipped rows change.

### Also in this release
- Hermes context engine: `hermes-context-engine/` is a new Hermes **context engine** shipped as a Stage 1 probe. It proves Hermes discovers and selects the engine, delivers the session id at session start, and keeps one engine instance per session. It compacts nothing and calls no daemon: `should_compress` always returns False and `compress()` returns the messages unchanged, logging only. It is selected by `context.engine: ragger_context` in `~/.hermes/config.yaml` — not by `plugins.enabled` — and is a separate integration from the `hermes-plugin/` hook plugin; both can be installed at once. Deploy and revert steps: `hermes-context-engine/README.md`; how the two differ: `docs/hermes.md`.
- OpenClaw plugin: reconnected to the OpenClaw 2026.12.15 plugin API (the 2026.5.20 API the plugin was written against is removed on that host). The manifest declares `contracts.tools` (all nine registered tools) and `contracts.conversationAccess: ["read"]`. Capture fixes: the turn's model (`ctx.modelId`) rides on every `/message` payload; `run_stopped` marks interrupted runs so the stopped run's later `agent_end` is still captured; `session_end` can repair missed captures from the host's ended transcript (bounded `readTail`; skipped entirely on shutdown/restart). On hosts >= 2026.12.15 the plugin registers the native memory capability: provider runtime (`search` honours `minScore` before returning; `get` never turns a failure into an empty success; `health` maps ready/degraded/unavailable; `store` rejects empty or over-64 KiB text locally; `close` releases only the caller's lease), read-only `recallToolNames`, trigger candidates from active decisions, and a tools-arm pre-compaction memory flush plan (skipped when capture is off or no transport is connected). The plugin feature-detects the capability API and still loads tools+hooks only on older hosts. New config keys `registerMemoryCapability` and `memoryFlush` (both boolean, default true). Operator steps after upgrading OpenClaw — `openclaw plugins registry --refresh`, re-install the plugin, restart the gateway — are the operator's, not automation's; see `docs/openclaw.md`.
- Hermes plugin: hook-only architecture. The plugin no longer registers as a Hermes memory provider; capture, recall and compaction all flow through Hermes's hook surface. `pre_llm_call` stashes the turn and injects recipe-based context (new `inject_recipe` setting, default `empty`, also provides `last_session_titles`); `post_llm_call` commits the completed turn (user + assistant assembled from the full `conversation_history`); `on_session_end` salvages interrupted/failed turns from the stash; `post_compaction` closes the old session's episode on manual compaction, guarded by a `_self_triggered` threading-local so a Ragger-initiated compaction does not double-close. New public API `trigger_compaction(session_id, *, focus)` uses Hermes's own `GatewayConnection.shared().call('session.mutate', operation='compress', …)` seam — same path a user `/compress` reaches Hermes with — sanity-tested only, no production caller yet.
- Hermes plugin: `scripts/install-hermes.sh` no longer patches Hermes core files. A `heal` step strips any stale Ragger edits a prior version left in `hermes-agent/turn_context.py`, then stops. The `memory.provider: ragger` setting in `~/.hermes/config.yaml` has no effect on Ragger integration — the plugin is active whenever it is installed and the daemon is reachable. See `docs/hermes.md` for the hook list, capture/inject/compaction flow diagrams, and the recipe API.
- Dashboard: 'Backup now' button added under Server > Maintenance jobs. CLI 'ragger help' now lists the backup command with its flags.
- Backup v2: `ragger backup` now writes a safety snapshot (sqlite3 online backup + gzip -9) then VACUUMs the live DB in place. VACUUM status is reported; a VACUUM failure does not fail the backup. The history/ tarball is dropped — those files are append-only plain text and belong to the user's system backup.
- Episodes: open episodes (span_end NULL) created on the first user message per session; close is now an UPDATE; late replies grow span_end bounded by the no-overlap rule. db_version unchanged (0.17); existing episodes.span_end NOT NULL is relaxed in place at startup.
- Evidence: memory_note / memory_decision accept 'episode:current' and 'document:<N>#<chunk>' handles. Document evidence now writes to knowledge_document_evidence; chunk presence is enforced by the write path (DDL unchanged).
- Knowledge: writes now carry the producing model (parsed from the request, or resolved from the session as a fallback). Earlier rows have NULL model_id; run 'ragger backfill-knowledge-model-id' to fill them.
- Import: multi-source conversation importers (OpenClaw JSONL, Hermes SQLite, Gemini CLI JSON) removed from this branch; the work will resume on `dev-imports`. `dev-plugins` carries only agent-plugin work for merge to master.
- Docs: added the agent-integration index — a per-host table (installer, what is captured per message, manual-compaction boundary support, known gaps, tested status), a not-supported list (Claude Desktop, ZeroClaw, grip-ai) with the reason per host, and a deferred list (Nanobot, NanoClaw, IronClaw). States that tool calls and reasoning are never captured and that the old `/turn` path remains for imports; marks every new integration stub-tested only, not run against a live host. `install-bin.sh` now prints closing hints for Claude Code, Gemini CLI, OpenCode and Codex CLI.
- Removed the Claude Desktop integration. Claude Desktop (the chat app) has no hooks, so Ragger cannot capture its conversations and no integration is shipped; `scripts/install-claude-desktop.sh` is gone. The Claude Code desktop app uses the Claude Code integration.

### Added
- Server tab: "Use Ragger Compaction" and "Auto Compact on Cache Expiry"
  hint toggles for agent-framework plugins (daemon ignores; plugins honour).
- ConfigMeta.depends_on: dashboard greys child rows when their parent bool
  is false. Applied to Build Context (parent: Capture Turns) and the two
  new toggles (parent: Build Context).
- OpenAI-compatible compaction endpoint. `POST /v1/chat/completions` and
  `GET /v1/models` let any OpenAI-client host (Hermes, OpenClaw, Claude
  Code) point its compaction model at Ragger. Ragger returns
  `build_context` bands as the response — no LLM inference runs here.
  Session comes from the `user` field or the `X-Ragger-Session-Id`
  header; the `model` field names the recipe; the `messages` payload is
  deliberately ignored. Returns 503 when Build Context is disabled so
  hosts fall back cleanly.

### Changed
- Reverted the Server-tab `override_compaction` and `auto_compact`
  toggles (added briefly in dev). The OpenAI-compatible compaction
  endpoint makes them redundant: pointing the host's
  `compression.base_url` at Ragger is the single, unambiguous choice.

## v0.17.0.6
- `import-conversations` now folds a stray **fragment** into the turn it belongs to. The host merges two consecutive user messages into one turn; the export lists them separately, so the second matched no stored `user_text` and was inserted as a new turn carrying a byte-identical copy of the reply. When the user side finds no match, the importer now looks for a stored turn with the same assistant text (exact, 80 characters or more, inside the time window) and splices the fragment into it. Measured over the full archive: 83 fragments fold, 66 of which would have been pure duplicates; inserts drop from 807 to 717.
- Fix: the tool-output stripper never fired on a fenced block. The gateway renders a command inside ```` ```shell ```` *before* the status line, so the first line is a fence rather than the pictograph the scanner looked for, and the whole preamble was imported as if the user had typed it. A fence is now consumed together with the status lines that follow it; an unclosed fence is left alone rather than swallowing the rest of the message.
- Fix: splicing could double a formatting marker. Normalization hides `*`, so the markers flanking a match stayed in the imported prefix while the stored text supplied its own, turning `**bold**` into `****bold**`. The match now widens over flanking markers.
- The Hermes plugin no longer stores host machinery as if it were the user's prompt. Three shapes are recognized: a finished async delegation batch (seen live at 73,426 characters, with the real prompt at 99.7% of the way in), a background job completion carrying the command and its captured stdout, and a bare gateway notification. Each collapses to a short marker and any text the user actually typed alongside it survives. The marker is deliberately not an empty string: a turn whose user text cleans away to nothing is dropped, and that would discard a real assistant response with it.

## v0.17.0.5
- `import-conversations` now supplies a turn's missing `started_on`. The export stamps a turn with the *user's* message time, which is exactly what `started_on` means (`created_at` is when the reply finished), and capture almost never recorded it: 4,397 of 4,432 turns had none. The value is written ONLY into a NULL — a stored timestamp is never corrected, per the rule that a turn's own timestamps do not move — and only when it precedes `created_at`, since a start after the reply finished means the match is wrong and the row is left alone.
- A `started_on` fill is not a content change: it does not re-embed the turn, does not flag the turn summary stale, and does not touch the episode. Only a text splice does those. It is also not reported: the fill happens on most matched turns, so counting it would swamp the number that actually matters, which is how much text the run recovered.
- Measured over seven months of Telegram history: 2,055 `started_on` values recovered, no row left with `started_on >= created_at`, and the resulting turn durations are plausible (minimum 1 s, mean 149 s, maximum 58 min).

## v0.17.0.4
- `import-conversations` now **grows** a turn it recognizes instead of skipping it. A stored exchange whose text is contained in the incoming copy is spliced: only the missing text is added, and the stored bytes are never rewritten. This repairs the turns truncated by the capture bug fixed in 0.17.0.3, which v0.17.0.3's own changelog said could not be repaired — the splice is what makes it possible. Measured on seven months of Telegram history: 782 of 4,431 turns grow, recovering 585 KB; 33 of them grow on the *user* side, where the host dropped a steering or follow-up message.
- The splice tests containment in **either direction**, not a common prefix. The capture bug kept the LAST assistant block, so a stored reply is typically a *suffix* of the full one and a prefix test rejects exactly the rows worth repairing. Text outside the match is recovered at both ends. No containment means no write — the importer never guesses, and it never shrinks a turn, so the usual case of a captured user side holding *more* than the export (the host splices in its routing envelope and steering labels) correctly does nothing.
- For matching, bold and italic markers are normalized away but **backticks are kept**: a code span's boundary is meaning, not decoration, and a stored command must not be silently merged with prose. Whitespace is collapsed.
- What moves when a turn grows: the turn is re-embedded, its turn summary is flagged stale so the catch-up regenerates it, and the episode holding it gets a fresh `modified_on`. What does not move: `turns.created_at`, `turns.started_on` and `episodes.span_*` — the exchange's identity and the episode's membership are unchanged by finding more of its text.
- `import-conversations --dry-run` reports what would change (per-turn byte counts, and the totals line) and writes nothing — no inserts, no embeddings, no session rows. Use it before importing over live data.
- Fix: the Telegram reader ignored `text_entities`. Newer exports (and every full-account export) put a RENDERED plain string in `text` and the formatting spans in a parallel `text_entities` array, so the Markdown rebuild added in 0.17.0.2 silently did nothing and imported replies came back as flat text — measured against a captured copy, similarity 0.90 with no shared substring, which also defeated the dedup. The reader now prefers `text_entities`, which carries the same `{type, text}` objects the inline form uses. With it, an imported reply is byte-identical to the captured one.

## v0.17.0.3
- Fix: the Hermes plugin captured only the **last** assistant message of a turn. Hermes hands a memory provider `final_response`, so a reply that spoke, called tools, then spoke again was stored with everything before the closing block missing — on a long working turn that is most of the answer. The provider now rebuilds the turn from the message transcript, joining every assistant text block in order. Thinking and tool calls are still never captured: content parts typed `thinking` / `redacted_thinking` and the top-level `reasoning` / `reasoning_content` / `reasoning_details` keys are ignored, as are `tool_use` and `tool_result` blocks.
- The cause was a silent one worth knowing about: Hermes forwards the transcript **only** to providers whose `sync_turn` signature accepts a `messages` parameter. Ours did not, so the argument was dropped with no error and no warning. `sync_turn` now matches the base signature (`messages`, `turn_author`), and a test fails if either parameter is removed again. `messages` is the whole conversation rather than a per-turn slice, so the rebuild scans back to the most recent user message and keeps only what follows.
- **Turns captured before this release stay truncated, and re-importing does not repair them.** The missing text was never stored, and no import can put it back: `import-conversations` skips a turn it recognizes as already captured, and the merge path that extends a stored assistant reply (`Backend::Impl`, `merge_assistant_text`) runs only for live capture — it is explicitly skipped when a row carries a historical `source_timestamp`, which every imported row does. Measured on a day of real traffic: 25 of 27 exchanges skipped as duplicates, and a known-truncated turn was left byte-for-byte unchanged.
- What re-importing a Telegram export *does* add is exchanges that were never captured at all, such as a turn interrupted before it finished. `ragger import-conversations <result.json> --self "<your display name>"` (format auto-detected; `--self` tells your messages from the assistant's, `--since YYYY-MM-DD` limits the pass). A full-account export works as well as a single-chat one. Back up first — `semqlite ~/.ragger/memories.db ".backup ~/memories-before-import.db"` — and rehearse against the copy with `ragger --ragger-base <dir> --port 59999 import-conversations ...`: an import can also insert a second copy of a reply whose stored turn has different user text, which is easier to see on a copy than to undo on live data.

## v0.17.0.2
- Fix: a database migrated by a pre-release 0.17 dev build keeps the old `episodes` shape (`supersedes`, `created_at` instead of `modified_on`), so the summarizer failed with `no such column: modified_on`. Opening the database now rebuilds the table into the released shape, preserving every row and the id sequence; it refuses rather than drop a non-null `supersedes` value, and aborts if the rebuild would add a foreign-key violation. Fresh and already-correct databases are untouched.
- Fix: `import-conversations --format=telegram` stored assistant replies that did not match what live capture had stored for the same exchange. Three causes: Markdown was lost (the export holds rendered text plus entity spans, now rebuilt into Markdown — code, fenced blocks with language, links, bold, italic, strikethrough, spoiler, blockquote); the gateway's status preamble sits inside the same chat message as the reply, since the message is edited while the turn runs (leading tool-progress lines, provider warnings and truncated continuations are now stripped, detected by glyph shape rather than a fixed emoji list); and the agent's reply to a user message dropped as a command was glued onto the previous turn.
- Fix: imported turns duplicated turns Ragger had already captured. The dedup window was symmetric around the time the user's message was sent, but a captured turn is stamped when the reply finished, minutes later; the window now reaches back 90 seconds and forward an hour. Text matching also allows for mid-turn steering, where the captured prompt is the imported message plus the steering text, with the host's routing envelope spliced between them: a captured turn matches on equality, on starting with the imported message, or on a shared 120-character prefix.
- `import-conversations` now files an imported turn under the real session that was current at that time; a synthetic `telegram-import-NNNN` session is only a fallback. A session's effective start is the earlier of `started_on` and the timestamp in its guid, so a session whose opening turns were never captured still claims the turns an import is filling in. A session that ended more than a day before the turn is not a match.
- `import-conversations --format=telegram` joins consecutive messages from the same sender with a blank line instead of a single newline, matching what capture stores.
- Hermes plugin: the host's scaffolding is removed from a captured prompt — the mid-turn steering label, the gateway routing envelope (`Gateway message origin` and its JSON), and `[OUT-OF-BAND USER MESSAGE]` markers. The user's statements are joined with a blank line.

## v0.17.0.1
- Fix: a database migrated by a pre-release 0.17 dev build is stamped 0.17 but has no `episodes.locked` column, so the summarizer failed with `no such column: e.locked` (critical log, summarizer stopped). Opening the database now adds the column when it is missing (`ALTER TABLE episodes ADD COLUMN locked INTEGER NOT NULL DEFAULT 0`); fresh and already-correct databases are unchanged.
- Fix: `import-conversations --since=20261125` silently matched nothing ("No turns matched."): dates were compared as text against `YYYY-MM-DD`. `--since`, `--until` and `--date` now accept `YYYY-MM-DD`, `YYYYMMDD` and `YYMMDD` (century 20) and reject malformed or impossible dates with an error. `--date=YYYYMMDD` used to be stored as the raw string in the timestamp column.

## v0.17.0
- `memory_search` gains opt-in **split mode** (`split: true`, with optional `min_vector_score` / `min_fts_score`): two separate runs (vector, FTS), each its top `limit` above a per-type minimum, returned as three disjoint lists `groups.both` / `groups.vector_only` / `groups.fts_only` with native scores only (`vector_score` = raw cosine, `fts_score` = raw keyword score, absent = `null`) — no blended `score`, no `matched_by`. The blended default is unchanged; `vector_available: false` when no embedder is ready. The blended number is min-max normalized per pool and cannot separate on-topic from off-topic hits (measured 2026-11-16); raw cosine can (0.38+ vs 0.20-).
- Auto-recall now defaults to **decisions only**: new setting `auto_recall_mode` (`decisions` | `flat`, dashboard Server section, live). Plugins inject active decisions matched to the prompt as `[knowledge:5] <trigger> → <ruling>` (status appended when not `current`); short prompts borrow the previous user messages. `flat` keeps the old behavior; `auto_recall = false` still turns recall off. The Hermes plugin reads the setting from the daemon; the OpenClaw plugin has `autoRecallMode` in its own config.
- New setting `auto_recall_min_similarity` (float, dashboard Server section, live, default `0.30`): the minimum raw-cosine vector similarity for a memory to be injected by auto-recall; `0` injects the top results regardless. The default sits inside the gap measured 2026-11-16 across 10 prompts — best off-topic hit 0.20, weakest on-topic top hit 0.38 — so it drops weaker secondary hits (0.27 seen) without cutting on-topic ones. It is a per-embedder calibration, not a tuned optimum: re-measure after changing the embedding model. Hal wires the Hermes and OpenClaw plugins to read it.
- Hermes and OpenClaw auto-recall (`decisions` mode) now query `memory_search` with `split: true` and `min_vector_score` = the similarity setting (OpenClaw: `autoRecallMinSimilarity`), injecting `both` then `vector_only`; the blended score is no longer used for the gate. Older daemons fall back to ungated results.
- A model reply cut off at the token limit (`finish_reason` `length`, Anthropic `stop_reason` `max_tokens`) is now a failed call, not a stored summary: the row is retried like any other failure. The check is per format (`response_finish_reason` / `finish_truncated` in `formats/*.json`); a format file without them gets the OpenAI shape, and an older installed `anthropic.json` is not checked until `formats/` is refreshed by the installer.
- New settings on the Summarizer page: `summarizer_title_prompt` (session titles, the Name sessions job; no placeholders, the title length is stated in the text, default 3 to 8 words) and `summarizer_trigger_prompt` (the Back-fill triggers job; no placeholders). Empty prompt uses the built-in default.
- `log_level`, `log_max_size_mb` and `log_max_age_days` are now marked restart-required (they always were: the logger is built once at startup; the dashboard said Live).
- Removed the `embed_timeout_ms`, `embed_retries` and `embed_max_workers` settings and the `[embed]` INI section, with `EmbedExecutor` and its test: nothing had created an EmbedExecutor since the import path stopped using it, so the settings had no effect. Old INI `[embed]` keys and saved setting rows are ignored.
- Fix: saving `summarizer_model`, `summarizer_api_url`, `summarizer_api_key`, `summarizer_max_tokens` or an `inference_*` setting on the dashboard (or `PUT /config`) now rebuilds the inference client at once. Before, the daemon kept calling the old model and endpoint until a restart or SIGHUP, although the settings are marked Live.
- New setting `summarizer_episode_prompt` (Episode Prompt): `{N}` is the member count, then two `{}` for target and cap. The Summarizer page lists the prompts in the order turn, episode, session title, knowledge trigger. All four built-in defaults moved to `lang/en.h` (`PROMPT_*`), out of `config.h` and `summarizer.cpp`.
- New built-in prompts. Turn summary: keeps who said what and says a proposal is not a decision unless the user accepted it in that exchange. Session title: 3 to 8 words, title only. Trigger: phrased as the future question, must not state the answer, one example included. Existing summaries are not rewritten; use the Regenerate back-fill on a sample to compare first.
- **FTS naming.** The keyword/text-index signal is now called FTS everywhere it is named: config keys `fts_enabled` / `fts_weight` (the old `bm25_enabled` / `bm25_weight` are still read), `matched_by` value `"fts"` (was `"lexical"`), `SearchResult::fts_score`. The scoring is TF-IDF, not BM25. The `stats.db` column `bm25_score` keeps its name (existing files).
- **Layer numbers retired.** The early L1–L6 labels are gone from the code, docs and messages: they said "turn summary" (L2), "episode" (L3), "documents" (L5) and "knowledge" (L6), and the project layer (L4) no longer exists. The back-fill kinds are now `turn-summary-null`, `turn-summary-empty` and `turn-summary-regenerate` (were `l2-null`, `l2-empty`, `l2-regenerate`); internal names followed (`backfill_turn_summary`, `stale_turn_summary_candidates`, `TurnSummaryRefresh`, ...). Older changelog entries keep their original wording.
- `GET /health` and the MCP `status` tool report `capture_turns` (bool), `summarizer_model` / `summarizer_engine` (strings; empty = not configured) and `summarizer_reachable` (bool: the summarizer endpoint answers `GET /v1/models`; 1 s timeout, cached 15 s). The Hermes and OpenClaw plugins log a warning once when capture is off or no summarizer is configured.
- OpenClaw plugin ported to the 0.17 agent API: `memory_search` (layered), `memory_get` (typed handles), `memory_timeline`, `memory_note`, `memory_decision`, `memory_update`, `document_search`, plus `memory_store` and `memory_status`. The old count tool (`memory_get` returning a number) is gone. Tool definitions are generated from `tools/*.json` by `scripts/gen-openclaw-tools.py` (`--check` in `scripts/test.sh`). **Untested against a live OpenClaw** (stub-server run only); README and `docs/openclaw.md` say so.
- `store` (HTTP, MCP, CLI) rejects `category: "decision"`: a decision needs a trigger, so every decision goes through `memory_decision` / `POST /decision`; `ragger decision add` requires `--trigger`. The Hermes plugin rejects it locally with a pointer to `memory_decision`, and the OpenClaw plugin gains a `memory_decision` tool (HTTP `/decision`, MCP `memory_decision`). `docs/agent-memory-instructions.md` no longer suggests `store` for decisions; re-run `install-bin.sh` and the plugin installers to pick up the new files (an edited instructions copy is kept, the shipped one is written beside it as `.new`).
- removed: `cleanup_max_age_hours` and the retention purge of raw turns. Honest history has no opt-out; turns are never auto-deleted. A `cleanup_max_age_hours` row left in the `settings` table by an older release is an unknown key and is silently dropped. The MCP-mode housekeeping thread (whose only job was the purge) is gone; the housekeeping pass keeps the summarizer catch-up and the embedding backfill
- `semqlite_config` moves into Ragger's database as the shared facts-about-the-file table SemanticSQLite reads. The embedding identity stamps (`embedding_model`, `vector_type`, `dimensions`) now live there under SemanticSQLite's names (`embedding_model`, `embedding_vector_type`, `embedding_dims`); Ragger also publishes `embedding_embedder` (`onnx`, or `http://host:port` for an external engine), `embedding_offset` (0: 0.17 stores bare vectors, the version is a column) and `embedding_api_key_env`. `semqlite memories.db` then runs `EMBED()` with no setup. Ragger's change-management state (`desired_*`, `embedding_version`, `reembedding*`) stays in `settings`
- The legacy `settings` stamp rows move over once, idempotently, whenever the user schema is created (not tied to `db_version`, so an already-stamped 0.17 file is fixed on next open). A stamp already present in `semqlite_config` wins. Nothing is published while embeddings are degraded
- With an external engine the recorded identity model is the endpoint's own model name (`embedding_external_model`), so `semqlite_config.embedding_model` is usable by the http embedder
- API keys are environment variables. `embedding_external_api_key` and `summarizer_api_key` settings are replaced by `embedding_api_key_env` and `summarizer_api_key_env`, which hold only the variable NAME (validated as an identifier, so a pasted key is rejected). The dashboard no longer sends a key, the daemon reads its own. A launchd daemon does not inherit the shell environment: set the variables in the plist. Import scripts read the same variable
- Views: only the date-conversion views remain (9). Dropped the two `knowledge_*_evidence_view` passthroughs and the five `<table>_terms_view` junction views; they are dropped by name from existing files on open. The view-coverage test now checks every remaining view converts a date
- Agent instructions rewritten for the full tool set (quick vs layered tools, which tool for decisions vs notes, `trigger` phrasing, supersede/evidence, curation, per-host tool names, when to write an insight). The Hermes plugin now puts the whole file in the system prompt (static fallback if missing). Every frontend installer (Hermes, OpenClaw, Claude Code, Claude Desktop, install-bin) installs it if absent and, when your copy differs from the shipped one, keeps yours and writes `.new` beside it
- Docs/tests: `semqlite_config` migration test (model-free), API-key environment test

**Schema**
- One `knowledge` table (kind: decision | insight | note) replaces `decisions`, `insights` and note summaries; typed handles are `knowledge:N` — `decision:N` / `insight:N` are rejected with a pointer to the new form
- `episodes` is a real table; membership is recorded on turn summaries (`episode_id`)
- `episodes` has no `supersedes`: episode text is derived and replaced in place, so there is no supersede chain. The column, `idx_episodes_supersedes` and the `episodes_view` column are gone; the unique key on `(session_id, span_start)` now covers every episode (it used to exempt superseded copies)
- `episodes.created_at` is now `modified_on`: the time the episode's text was last written — stamped on insert and on every in-place replace. The old rule `created_at = span_end` is gone (the span already says when the turns happened). The agent API keeps its `created` key for episodes; it now reports that write time. `scripts/rebuild-check.sql` checks `episodes_modified_before_span_end` instead of the old equality check
- `episodes` gains `locked` (INTEGER NOT NULL DEFAULT 0): 1 means the episode can no longer be rebuilt from its source (its turn summaries were culled). A locked episode is never re-summarized and never receives late turn summaries — the catch-up scan skips it, the regeneration handler returns without a write, and a late row covered only by locked episodes stays unattached (until the late-turn rule turns it into a new episode). Nothing sets the flag yet; the cull feature that does comes later. No API field, no dashboard control
- `turns` gains `started_on` (nullable INTEGER, last column): the time the user prompt arrived, sent by the capture hook as `started_at` on `POST /turn` / `capture_turn` (epoch seconds or a `YYYY-MM-DD HH:MM:SS` timestamp; rejected if malformed, more than a day in the future, or after the turn's own time). NULL = unknown, which keeps today's behaviour. Episode boundary timing now measures the gap from the END of one turn to the START of the next (a long reply is no longer idle time); on a same-exchange merge the earlier of stored and new value wins. The idle-close timer is unchanged (it still measures from the newest stored turn). The Hermes and OpenClaw plugins send `started_at` after this release; until then every turn stores NULL
- The `summaries` and `projects` tables are removed; sessions group only, and "project" is a tag (`project:<name>`)
- `sessions` gains `started_on` / `ended_on`, maintained from the session's turns on write
- Migration is 0.16→0.17 only; databases older than 0.16 are refused untouched — upgrade to v0.16.2.3 first

**Summarizer / episodes**
- Every new turn captured via `/turn` is enqueued to the summarizer immediately instead of waiting for the next catch-up tick
- No-daemon rule (accepted behavior, not a bug): an install that runs only `ragger mcp` — without a daemon — stores turns and knowledge but builds no summaries — turn summaries and episodes are created when a daemon with a configured summarizer endpoint next runs its catch-up; writes from the `ragger mcp` process do not invalidate a running daemon's caches, and the MCP process does not signal the daemon
- A turn that merges additional data after it was summarized carries a `stale` counter (merges not yet reflected in its summary text); the periodic catch-up refreshes the summary in place — text, embedding and index — and clears the counter only when no newer merge landed meanwhile
- Failing turns back off (5 min, doubling to 6 h) instead of retrying every tick
- Episodes close when a session has been idle past `episode_idle_minutes`, split on embedding-similarity boundaries (the existing rule), with membership recorded

**API**
- `store` with `metadata.category=decision` goes through one validated path on every transport (HTTP, MCP, CLI); decision-path responses carry `kind` instead of `table`, and `/memory/search` accepts `kinds`
- `chat()` requests carry a whole-request timeout, so a stalled endpoint can no longer freeze the summarizer worker

**Fixes**
- Embedder padding fix: short texts are no longer pooled over `[PAD]` positions — all stored embeddings must be rebuilt (see Upgrade notes)
- Shipped default settings actually apply on fresh installs
- Config is now an immutable snapshot; reloads publish a new snapshot instead of mutating strings under readers
- Turn summaries with NULL text are normalized and re-queued
- Write paths check statement results; failures throw instead of silently dropping writes or reporting wrong counts
- `ragger reindex` runs in one transaction — a mid-run failure leaves the old index intact
- CLI verbs (`import-docs`, `delete-doc`, `reindex`, `config set`, `recipe`) write audit lines to `activity.log`; `config set` signals the daemon to reload
- `import-docs` embeds in-process instead of spawning one model-loading subprocess per chunk

**Logic review 0.17 (capture quality, search, surfaces)**
- Episodes are stamped with their last member's time (`created_at` = span end); turn summaries keep their turn's time
- An interrupted turn merges into the stored turn instead of overwriting it
- Short exchanges are stored as real turn summaries (the source text copied, no model call at or under `summarizer_min_words`, default 20) — the empty `(skipped)` marker rows are gone; a poison-abandoned turn is the only empty row (model `bad`)
- A summary longer than its source is replaced by the source (a tie keeps the source); a copied summary records the original's model
- Episode summaries get their own prompt: the model is told the input is N consecutive summaries of one conversation span and must write standalone text without headers or wrapping quotes
- New back-fill verbs: `ragger backfill <kind>` (`turn-summary-null`, `turn-summary-empty`, `turn-summary-regenerate`, `triggers`, `stranded`, `session-names`) with `--dry-run`; they repair pre-rule rows, draft missing decision triggers, re-attach stranded summaries, and name untitled sessions
- `DELETE /memory/<id>` and `POST /delete_batch` left the HTTP surface (now 404); rows are retired by status (`memory_update`), not deleted
- `memory_note` accepts `trigger` (insights only — a plain note with a trigger is rejected) and `session` provenance
- `ragger decision set-status` goes through the same update path and validation as `memory_update`
- `memory_search` defaults to turn summaries, episodes and knowledge; documents have their own verb `document_search` (the `document` layer is rejected); raw `turn` text and session titles are searched only when named
- Sessions are searchable by title (lexical-only corpus)
- `memory_search` scores each requested corpus against its own candidate pool, so a weak corpus can no longer crowd another one's hits out of the results
- Both search verbs take `mode` (`hybrid` | `semantic` | `keyword`) and a `tags` filter (AND rule; arrays accepted everywhere, not just comma strings)
- Episode hits carry their session and span, and episodes satisfy the session filters
- History paging carries each turn's `turn_summary_id` and `episode_id`; `expand=context` returns neighbouring turns in session order; `expand=sources` walks knowledge → episodes → summaries → turn; `memory_timeline` gained `granularity=knowledge`
- Evidence points at episodes (`episode:<id>` or bare ids) on every transport; turn-summary handles are rejected with a pointer to the right form
- `memory_review` left the agent tool lists (MCP and plugin): there is no CLI `memory_review` verb; curation stays user-driven — the HTTP route `POST /memory/review` remains, and from the CLI the pending queue is reached with `ragger decision list --status pending` + `ragger decision set-status`
- Tool definitions live in `tools/*.json` — one source of truth compiled into the binary; new `GET /tools` serves the same gated array as MCP `tools/list`
- Every maintenance verb is dry-runnable (`--dry-run`), reports progress, is cancellable between batches, and resumable; `ragger reindex all` stays atomic
- The daemon gained a single-flight maintenance job runner (`POST /jobs/<name>`, `POST /jobs/cancel`, `GET /jobs`, progress as SSE `job` events) and the dashboard a Maintenance card; re-embedding stays a CLI operation the user runs

**Upgrade notes**
- Back up the database before upgrading (the migration leg makes its own pre-migration backup too — take one anyway)
- Run `ragger reindex all` — the tokenizer changes land in this cycle; stored term rows are stale
- Run `ragger re-embed all` — embeddings stored before the padding fix are degraded, and some rows' embed text changed
- Import your conversation history (e.g. Telegram) so the back-fill below runs against realistic data
- Repair episode times once through `semqlite`: `UPDATE episodes SET created_at = span_end WHERE created_at <> span_end;`, then `ragger reload-cache`
- Run `ragger backfill <kind> --dry-run` for each kind, then for real
- `ragger housekeeping` (or the daemon's normal pass) closes new episodes with the corrected time
- Run `scripts/rebuild-check.sql` and read the counts
- If your stored `summarizer_prompt` is wrapped in double quotes (older installs), fix it with `ragger config set`

## v0.16.2.6
- Follow c_lib's new library layout: `diskerror_double_metaphone` and `diskerror_stemmer_snowball` were merged into one `diskerror_search` target, so `ragger_core` links that instead. Pinned fallback c_lib bumped to `76eada1` (sources in `src/`, SQLite 3.54.1, merged search library)
- No behavior change; the DB schema stays 0.16

## v0.16.2.5
- Hermes plugin: hooks now actually register. `register()` used `@ctx.hook(...)`, which is not a Hermes API; it raised `AttributeError` on every load (logged as "Memory provider 'ragger' raised after registering (hook)") and left both hooks dead since they were written. They now use `ctx.register_hook(name, callback)`: `post_tool_call` forwards the built-in `memory` tool's add/replace calls to `/store`, and `post_turn_finalized` captures interrupted turns
- `install-hermes.sh` patches Hermes core to fire `post_turn_finalized` from `finalize_turn()` (upstream has no hook that carries message text on an interrupted turn: hermes-agent#108808). Idempotent; re-run after every `hermes update`
- `install-hermes.sh` restores the core patch that passes `model=` to `on_turn_start()`. Upstream never shipped it; the installer dropped it on a false belief that it had, and after a `hermes update` stashed the local edit (2026-09-15) every turn was stored with a NULL `model_id`. Handles both known call shapes
- Dropped the pinned `CMAKE_OSX_DEPLOYMENT_TARGET` of 26.0 (it caused "built for newer macOS" link warnings on newer hosts)

## v0.16.2.4
- Linux builds now prefer clang: when neither `CC`/`CXX` nor `-DCMAKE_CXX_COMPILER` is set, CMake picks `clang++`/`clang` (unversioned, then 21 down to 16 — Debian installs it as e.g. `clang++-19`). This matches c_lib, whose `WAVE.h` relies on a clang-accepted layout that GCC rejects, and matches macOS, where `gcc` is already Apple clang. No effect on macOS
- Fixed ambiguous `Stmt::bind(int, long long)` overload errors on Linux, where `int64_t` is `long` (macOS: `long long`); `util/sqlite.h` gains a `long long` overload enabled only where the two differ
- Verified: full build + all 18 tests pass on Debian 13 (clang 19), both with c_lib fetched from GitHub and with a sibling `../c_lib`
- Fetched dependencies are now pinned and cloned/downloaded at configure time instead of living in (or being silently missing from) the tree: `tokenizers-cpp` is fetched at the commit in `cmake/pins.cmake` (previously a git-ignored local copy, so a fresh clone could not build); c_lib's GitHub fallback is pinned the same way; ONNX Runtime archives are verified against pinned SHA-256 checksums
- `-DDEPS_LATEST=ON` tracks each upstream's newest commit for development and records what it used in `build/deps-resolved.cmake`; `scripts/pin-deps.sh` writes those commits into `cmake/pins.cmake` before tagging; `update_deps` target refreshes on demand
- README/getting-started corrected: tokenizers-cpp was documented as vendored in the repo

## v0.16.2.3
- README: clone `master` for the stable release (`dev` is the default branch)

## v0.16.2.2
- SQLite now comes from c_lib's vendored build (`diskerror_sqlite3`, SQLite 3.54.0) with `SQLITE_DEFAULT_FOREIGN_KEYS=1` — FK rules are enforced on every connection by default; `PRAGMA foreign_keys = OFF` still works for migrations. `-DRAGGER_SYSTEM_SQLITE=ON` links the system library instead
- Startup integrity check: every DB open verifies `PRAGMA foreign_keys` is actually on and refuses to run otherwise (`ERR_FOREIGN_KEYS_OFF`)
- c_lib is linked as prebuilt, optimized libraries from `../c_lib/build` (built by c_lib's `build_libs.sh`, run automatically and incrementally before each build; never cleaned by Ragger). A Ragger clean rebuild no longer recompiles c_lib or SQLite. Falls back to fetching c_lib from GitHub without a local checkout
- Version/commit/date are generated at build time (`cmake/build_info.cmake` → `build_info.cpp`): a new commit or tag recompiles one file instead of needing a reconfigure or full rebuild. Commit shows `-dirty` for uncommitted changes
- System `sqlite3` dev package no longer required to build

## v0.16.2
- SQLite backend reorganized: moved into `src/sqlite/`, `include/sqlite/`, namespaced `ragger::sqlite`; the 4,900-line `Impl` struct split into 8 cohesive files (schema, admin, cache, write, search, maintenance); classes renamed `SqliteBackend` → `sqlite::Backend`, `SqliteTextIndex` → `sqlite::TextIndex`
- Fixed `terms.term_id` AUTOINCREMENT leak; `reset_terms_table()` now drops+recreates `terms` and its junction tables instead of `DELETE FROM`, scoped to `reindex all`
- Tokenizer: stop digits, stray dashes, possessive `'s`, and `0x`/`x`-prefixed hex literals over 4 digits from being indexed as terms
- CLI backups (`re-embed`, `reindex`) now tar.gz the full DB file set (`.db`/`-wal`/`-shm`); pre-migration backup bundles `stats.db` too
- Fixed `reindex`'s live progress counter never activating; backup message now prints before the archiving step
- `rebuild-embeddings` renamed to `re-embed`; added `<table|all>` scope and per-table progress

## v0.16.1
- Refactored main.cpp.
- Altered stop-word lists. Single letters are stopped, Digits converted to words.
- Switched out Porter Stemmer for Snowball Stemmer.

## v0.16.0
- FTS5 retired entirely; replaced with a hand-rolled inverted index (flat `terms` table + five `<t>_terms` junction tables) for full control over tokenization, bigrams, and weighting
- TF-IDF scoring with live document frequency; four tunable weights (`fts_w_unigram`, `fts_w_bigram`, `fts_w_metaphone`, `fts_literal_enabled`); dead `phon_weight` setting removed
- Index engine extracted into `TextIndex`/`SqliteTextIndex`, out of `sqlite_backend.cpp`
- Tokenizer: Porter stemmer added to c_lib; two divergent stopword lists (unigram/bigram); n't contractions map to `not`; digits promoted to words; math symbols normalized to English
- Migration 0.15 → 0.16: text tables rebuilt (not ALTERed) to retire the `phon` column and add count columns; dangling `session_id` refs nulled; `ragger reindex [table|all]` replaces `rebuild_phon`
- Views: unconditional DROP-then-CREATE instead of `IF NOT EXISTS`; new `<t>_terms_view` per junction table; `scripts/refresh_views.sh` added
- Fixed `--host`/`--port` being ignored by `count`/`store`/`search`; fixed 289 assertions silently erased by `-DNDEBUG` across three test files; `CMAKE_OSX_DEPLOYMENT_TARGET` 14.0 → 26.0

## v0.15.1
- Embedding model filter: tightened e5 hint to `e5-`, widened external-model name filter with plausibility check
- StorageBackend gap closed for user/settings + schema introspection
- Plain-field INI keys driven through schema tables
- Server: new `respond_json()` helper collapses 27 duplicated sites
- New `util::HttpClient` RAII wrapper; refactored curl call sites
- New `IEmbedProvider` interface for Embedder and EmbedExecutor

## v0.15.0
- Documents table normalized into `document_sources`; in-process migration, schema update, 
  store/search rewired — the flat `documents` table couldn't express provenance (which file a doc came from) or multiple sources per document
- Settings.ini fully retired — DB is the only config source; onboarding removed. The INI was "half-live": read as base layer at startup with DB overlaid, so it was stale for every key the dashboard had written and still authoritative for keys it hadn't. `bootstrap_user_config()` would recreate a default settings.ini whenever missing, so deleting it just brought back a stale layer next launch
- Onboarding removed because it was the only writer of settings.ini — and wrote *only* there, never to the DB. Any key the dashboard had touched silently discarded its answer on re-run
- `auto_recall` promoted to first-class setting
- MCP: read-only `get_config` and `status` tools added so agents can introspect their own memory server
- db_version 0.15: embedding_version column, offset-based EmbeddingCodec, poison-abandon retry. Version tag moved out of the blob into a dedicated column so old blobs (offset=1) still decode correctly until rebuild-embeddings; new rows use offset=0
- `reset_abandoned_turn_summaries()` re-enqueues poison-abandoned turns once whatever caused failures is fixed — without it, one bad model would permanently strand those turns
- install.sh renamed to install-bin.sh (base binary+daemon installer)
- Import scripts fixed for schema 0.12 writes; read config from DB; take source paths
- Loose-ends cleanup: dead lang constants removed, Config::resolve_model() no-op deleted, whitespace-normalize declaration dropped, DB scan loops fail loud on mid-scan errors (silent partial scans were masking real failures)

## v0.14.4
- Onboarding and file-based config removed — settings table is the only store (see v0.15.0 for full rationale; this was the precursor commit that actually did it, with 0.15.0 following up on cleanup)
- Fixed silent partial re-embeds; degrade instead of dying on a bad model. A single malformed turn shouldn't take down the daemon

## v0.14.3
- Auto-heal legacy bare embedding_model to canonical provider/model form at config-overlay time — users who had `all-MiniLM-L6-v2` in their DB from before the convention was established now get `sentence-transformers/all-MiniLM-L6-v2` without manual intervention
- Embedding-model config: dynamic-enum validation + canonical provider/model form

## v0.14.2
- Embedding engine selection: internal (ONNX) / external (/v1/embeddings). Lets users with a fast GPU inference endpoint skip the ONNX path entirely
- Dashboard: field reorder, model dropdown, served-model mismatch check; README rewrite

## v0.14.1
- Filter null-text marker rows from turn_summaries read paths — these sentinel rows were internal bookkeeping leaking into search results

## v0.14.0
- Embedding storage dtype expanded (bf16 + int8 user-selectable); DB schema unchanged at 0.12
- Graceful degradation on embedding drift; recovery + audit logging added. Drift between configured model and stored vectors used to be a hard failure — now logged and recoverable
- c_lib moved to CMake FetchContent, replacing vendor symlink; include/ragger/ flattened to include/. Symlinked subprojects leak into `cmake --install` in irregular ways (tokenizers-cpp pulling msgpack-cxx); FetchContent keeps the install tree clean
- Logger and ProgramOptions relocated into c_lib — they had no Ragger-specific logic and belonged with the other shared utilities
- Vector quant benchmark: int4/binary simulation + two-stage rerank pass. Findings documented as evaluated-not-shipped: raw recall@10 drops to 0.88 (int4) / 0.63 (binary), too lossy for direct ranking; two-stage rerank recovers them but requires keeping f32 vectors around, defeating the storage win on Ragger's small brute-force corpus
- Home directory collapsed to `~/` in stored document import paths — full paths leaked into search results and broke portability when a user renamed their home dir
- Stale v2/v3/v4 schema reference SQL, episode-bloat cleanup script, offline migration removed

## v0.13.0
- Single-source decision-capture policy loaded at runtime from `docs/agent-memory-instructions.md`. Previously the wording was hand-copied into both plugin installers; changing the policy meant editing two files and re-running installs. Now edit one file, re-run installer (or copy), restart host — no code changes
- Web dashboard added; DB-backed config replaces settings.ini as source of truth. Two faces over one metadata source: CLI (`ragger config get/set`) and HTTP dashboard, both reading schema from `include/ragger/lang/en.h` and values from the DB settings table
- import-docs: strip leading `[ #]` and trailing spaces from stored document text — markdown artifacts were polluting search results

## v0.12.1
- Episode close uses sliding avg-similarity threshold to split sessions into multiple episodes. Replaces single-episode-per-close with per-turn boundary detection: cosine similarity of consecutive turn embeddings averaged with turn-summary embedding similarity, compared against a threshold that rises with idle time between turns. A long session about two unrelated topics now produces two episodes instead of one muddy summary
- Datetime added to turn_summary search metadata

## v0.12.0
- Summary status field dropped; `turn_summaries` table split out from the general summaries table — different lifecycle, different query patterns
- Unix-epoch timestamps throughout (replaces mixed string/integer representations)
- Session/project summaries: running-upsert replaced with boundary-detection. Redesign per Reid's clarified usage model: sessions and projects don't need a running summary rewritten in place — they need one immutable record per closed "run" of consecutive activity. A session run closes the instant a turn with a different session_id arrives; a project run closes on a time gap (default 7 days). Boundary detection is housekeeping-driven only, with a persisted watermark so failed/skipped closes are retried

## v0.11.1
- Poison turns abandoned after `max_turn_failures` (default 3). Summarizer now tracks consecutive inference failures per turn; after the threshold, stamps the placeholder with model 'bad' so it leaves the unsummarized queue permanently. Prevents one bad turn from blocking the entire pipeline — the root cause of a two-week backfill stall

## v0.11.0
- Schema v4 migration: column reorder to canonical `(id, keys, data, timestamps, embedding, phon)` layout, lookup timestamps added, version stamp in settings table. The old schema had inconsistent column ordering across tables; v4 makes it uniform for easier codegen and maintenance

## v0.10.2
- Built-in log rotation — daemon used to grow unbounded on activity.log
- Configurable catch-up batch size; newest-first summarization (oldest-first was starving recent turns)
- UTF-8 sanitization at tokenizer FFI boundary — malformed sequences crashed the tokenizer
- Portable deploy script + path-portability fix

## v0.10.1
- Telegram fuzzy dedup widened to 90s; inline tool-call trace text stripped from Claude import (tool traces were polluting summaries)
- Decisions: roadmap status, decision CLI verb, dedup/prefix fixes
- `import-conversations`: flat Markdown memory-log import + dedup fix

## v0.10.0
- Chat feature dropped entirely per project decision — Ragger is a memory server only; conversation lives in the agent. Removed ~90 lines of dead lang/en.h strings with zero live call sites
- Native TLS enforced via httplib::SSLServer (was just parsed and logged as unsupported). Every failure path falls back to working plain HTTP rather than refusing to start — a reachable daemon beats one that won't come up
- All paths consolidated under `--ragger-base`; settings.ini simplified
- timestamp→created_at rename; summaries columns reordered, updated_at NOT NULL
- Episode layer added (level='episode', boundary-triggered). Phase 1 was additive alongside the existing running-L3 path so behavior could be validated before removing per-turn churn in Phase 2
- Phase 2: session/project become boundary-triggered running rollups — removes the per-turn upsert overhead that made L3 generation O(turns) instead of O(closed runs)
- Conversation importer for Telegram/Claude — replaces a Python script with native C++ so it shares the same schema/codec paths as live capture
- Dual build dirs per RAGGER_STATS flag (`build/` off, `build-stats/` on); default OFF. Stats instrumentation adds measurable overhead; keeping two separate builds means release users pay nothing
- `install --stats` selects build-stats/ binary; drop build-stats.sh wrapper

## v0.9.12
- Phonetic "dolphining" sounds-like search (Double Metaphone) — catches typos and alternate spellings that exact-match misses
- RAGGER_STATS=ON default in build.sh; test both flag states

## v0.9.11
- Capture interrupted turns via `post_turn_finalized` hook — previously only completed turns were captured, losing context on user aborts
- Opt-in RAGGER_STATS retrieval instrumentation (StatsLogger unit-tested)

## v0.9.10
- L2 summarization deferred to housekeeping tick — running it inline at capture made store_turn slow; deferring keeps the write path fast while still producing summaries shortly after
- Housekeeping uses main memory backend for cleanup, not a separate SqliteBackend — two open handles on the same DB caused lock contention

## v0.9.9
- L6 decision write path + unified context-table embeddings

## v0.9.8
- Summarizer: strip_thinking, quality knobs, junk filters, import pipeline
- Search perf: normalize cache rows once at build, GEMV at query time — per-query normalization was a hot path
- Embedding blobs decoded by size, not the store_f16_ flag — the flag could drift from actual blob contents after manual DB edits; decoding by size is self-correcting
- `min_score` applied before top-k selection (was after, so low-scoring results displaced high-scoring ones in some cases)
- Daemon graceful SIGTERM/SIGINT — hard exit was losing in-flight summaries
- Raw placeholder L2 written at capture; NULL model_id = unsummarized sentinel. Makes "not yet summarized" queryable without a separate status column

## v0.9.7
- Layered running summaries: L3 from L2s, L4 from L3s — building session summaries directly from raw turns was expensive and lossy; the hierarchy compresses incrementally
- Summarizer size limits switched to percentages (target_pct / max_pct) — absolute char limits broke on long sessions
- `[inference.memory]` renamed to `[summarizer]`; prompt moved into settings.ini. The old name implied a separate inference endpoint for memory, which wasn't the case; making the prompt user-editable lets users tune summary style without recompiling
- Capture strips system-injected note from user text at capture time — notes like "[This response was interrupted...]" were polluting stored turns
- `-n/--num` added to search; default 3 results

## v0.9.6
- **Fading-memory schema (v2)** — separate `turns`, `summaries`, `documents`, `decisions` tables, each with FTS5 index; BM25 path removed. The single `memories` table couldn't distinguish between different content types, and BM25 didn't handle CJK or mixed-language text well
- Daemon-resident summarizer worker for L2/L3 generation — moving off the request thread means a slow inference call doesn't block other requests
- Recipe-based context assembly (`build_context`) with five built-in recipes. Different tasks need different context shapes: `natural_fading` for general conversation, `deep_recall` for exhaustive search, `tldr` for quick status, etc. Recipes are user-extensible via `~/.ragger/recipes/`
- New `ragger onboard` verb — guided first-run setup (later removed in v0.14.4 when DB became the only config store)
- Cross-platform build: Apple/Linux conditional, ONNX auto-fetch, install.sh fetches model
- Conversation importer ported to C++ (Telegram/Claude); L4 summaries import added
- f16 embedding storage halves blob size; drift guards on dtype/model/dimensions with empty-DB re-adopt path. Guards refuse to mix dtypes/models in the same table, which would silently corrupt search quality
- `rebuild-embeddings` covers all four embedded tables (previously just summaries)
- Summaries never longer than source; trivial turns skip inference — post-check rejects bloat from non-compliant models
- Reasoning-content fallback in api_formats for thinking models that return the visible answer in `choices[0].message.reasoning_content` instead of `.content`
- RAII `Stmt` wrapper for SQLite prepared statements — eliminates ~40 manual prepare/step/finalize sequences
- HTTP routes wrapped in single `guarded()` adapter for auth + error handling — was duplicated across every route handler
- Daemon/service control extracted into daemon_control.cpp — the main loop was 800+ lines; this isolated lifecycle management
- RaggerClient backed by libcurl instead of raw sockets — raw socket code didn't handle HTTP/1.1 keep-alive or redirects correctly
- **Removed**: chat REPL, web interface, LM proxy mode (replaced by `capture_turn`). The agent owns the conversation; Ragger owns the memory
