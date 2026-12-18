# Configuration

Ragger's configuration is two layers: compiled-in defaults (generated at
build time from `default-settings.txt`) form the base, overlaid by rows
in the `settings` table inside `~/.ragger/memories.db`. The DB is the
single source of truth — there is no `settings.ini` file on disk.

## Changing settings

You don't edit a file. Settings are changed two ways:

- **Web dashboard** — `GET`/`PUT /config`, with a form per key.
- **CLI** — `ragger config get <key>` / `ragger config set <key> <value>`
  (`ragger config get -a` lists everything; `-j` for JSON).

Each key carries an edit policy in the schema (`include/lang/en.h`):
some changes apply live, some need a daemon restart, some a rebuild, and
a few are locked. The dashboard shows "restart required" where relevant;
the CLI validates the value before persisting it.

## Where config lives

The `settings` table in `~/.ragger/memories.db`. A missing/blank row for
a key means "use the compiled-in default" (`default-settings.txt`,
embedded into the binary at build time via `cmake/embed_ini.cmake` — it
is never written to disk).

Every other on-disk path Ragger uses (database, models, recipes, formats,
log, token, stats, socket) is hardcoded relative to a single base
directory, `~/.ragger` by default. None of that is independently
configurable. The only way to relocate the whole tree is the hidden
`--ragger-base <path>` CLI flag — undocumented in `--help`, meant for
tests, not for normal use. If you need Ragger's data on a different disk,
symlink `~/.ragger` there instead.

## Quick map of the sections

| Section          | Purpose                                                        |
|------------------|-----------------------------------------------------------------|
| `[server]`       | Socket/bind/port, TLS cert/key, turn-capture/build-context toggles, recipes |
| `[embedding]`    | Model, vector dimensions, on-disk precision                    |
| `[search]`       | Default limit, score floor, BM25/vector/phonetic blend |
| `[summarizer]`   | Inference endpoint used by the turn and episode background worker     |
| `[logging]`      | Log level (one unified log file — see below)                  |
| `[housekeeping]` | Retention, pass cadence, episode-idle minutes                  |
| `[import]`       | Minimum chunk size for markdown imports                        |
| `[paths]`        | Path normalization options                                     |

The tables below cover every key currently recognized by the parser.

## `[server]`

| Key              | Default         | Description |
|------------------|-----------------|-------------|
| `socket_enable`  | `true`          | AF_UNIX listener, always at `~/.ragger/ragger.sock` (path not configurable). Legacy key `socket = <path>` is still accepted for back-compat — any non-empty value enables the listener. |
| `bind`           | `(empty)`       | TCP bind address. Empty = unix socket only. Must be a valid IPv4/IPv6 literal or hostname — a malformed value fails at startup. |
| `port`           | `8432`          | TCP port (only meaningful when `bind` is set). |
| `server_name`    | `(empty)`       | Hostname used by cpp-httplib (e.g. `ragger.local`). |
| `cert`           | `(empty)`       | Path to a TLS certificate chain (PEM). Both `cert` and `key` must be set and load successfully to enable native TLS — once active, the TCP listener serves HTTPS only. Any problem (only one set, unloadable pair) is logged as a warning (stderr + `~/.ragger/logs/activity.log`) and the daemon falls back to plain HTTP rather than refusing to start. |
| `key`            | `(empty)`       | Path to a TLS private key (PEM). |
| `capture_turns`  | `true`          | **Write side.** When `true`, `capture_turn` (MCP) / `POST /turn` ingests agent-pushed turns into the `turns` table. Set `false` to make the call a no-op. |
| `build_context`  | `false`         | **Read side.** When `true`, `build_context` / `GET /session/<id>` assembles a recipe-shaped payload. Only meaningful when `capture_turns` is also on. Agent-driven `search`/`store` work either way. Not currently documented in `default-settings.txt` — code and default (`false`) remain intact if you want to opt back in by hand. |
| `default_recipe` | `natural_fading` | Recipe used when the caller doesn't name one. See [Recipes](#recipes) below. Also undocumented in the shipped template for the same reason as `build_context`; both keys are still parsed. |
| `auto_recall_min_similarity` | `0.30` | Minimum vector similarity (raw cosine, 0-1) for a memory to be injected by auto-recall. Per embedder: calibrated for the current embedding model, re-measure after changing it. `0` injects the top results regardless. Served to plugins via `GET /config`; the daemon does no injection itself. |

Both listeners can run at the same time. If `socket_enable` is false and
`bind` is empty, the daemon falls back to `bind = 127.0.0.1` so there's
always at least one listener.

`[tls]` / `[ssl]` (legacy standalone sections) are still silently
accepted with `cert`/`key` keys for back-compat with older configs —
new configs should set `cert`/`key` under `[server]` instead.

## `[embedding]`

`model + dimensions + vector_type` define the DB's vector identity and
are recorded in the `settings` table. Changing any of them once the DB
holds data requires `ragger re-embed` to re-encode everything;
mismatches abort startup with a clear error.

| Key          | Default            | Description                                                  |
|--------------|--------------------|--------------------------------------------------------------|
| `model`      | `sentence-transformers/all-MiniLM-L12-v2` | Sentence-transformer model name (the `provider/model` form is what the code resolves); looked up under `~/.ragger/models/<provider>/<model-name>/`. |
| `dimensions` | `384`              | Vector size; must match the model.                           |
| `vector_type`| `f16`              | On-disk precision. `f16` halves blob size; `f32` is full precision. In-memory math is always f32. |

Model files always live at `~/.ragger/models/<provider>/<model-name>/` — not
independently configurable; hardcoded like every other Ragger path.

## `[search]`

| Key                 | Default | Description                                                                 |
|---------------------|---------|-----------------------------------------------------------------------------|
| `default_limit`     | `5`     | Default result count.                                                       |
| `default_min_score` | `0.4`   | Cosine floor for returned results.                                          |
| `fts_enabled`      | `true`  | Blend the custom text-index score into the rank.                           |
| `fts_weight`       | `4`     | Weight for the text-index signal (ratio, not percentage; integers preferred). |
| `vector_weight`     | `8`     | Weight for the cosine signal.                                               |
| `fts_w_unigram`     | `0.3`   | Text index's internal weight for single-word (unigram) term matches.        |
| `fts_w_bigram`      | `0.7`   | Text index's internal weight for adjacent-word-pair (bigram) term matches.   |
| `fts_w_metaphone`   | `1.0`   | Weight for phonetic (Double Metaphone) term matches relative to exact stemmed-literal matches. `0` disables phonetic matching; `1` treats it as equal to literal. |
| `fts_literal_enabled` | `true` | Enable exact stemmed-literal term matching. Disable for DMP-only (phonetic-only) scoring — no reindex needed, it's a scoring-time flag. |
| `max_search_limit`  | `0`     | Ceiling on client-requested `limit` for sub-users. `0` disables the cap.    |

Weights are ratios; they're normalized internally. The default blend is
`8` vector / `4` bm25 (text-index) — meaning-first, with keyword matching
close behind. As of v0.16, keyword/BM25 scoring is done by Ragger's own
custom TF-IDF text index (unigrams + bigrams + Double Metaphone phonetic
tokens, all in one flat term table) rather than SQLite FTS5 — see
`fts_w_unigram`/`fts_w_bigram`/`fts_w_metaphone` above to tune the index's
own internal blend. `fts_weight` is still the name of the *overall*
text-index-vs-vector weight for backward compatibility.

## `[summarizer]` — the only inference endpoint

Ragger only calls inference for turn and episode summarization. There is no chat
surface. (Older versions had a separate `[inference]` block for a
general-purpose endpoint plus `[inference.<name>]` multi-endpoint
routing — both are gone from the documented config; `[summarizer]` is
the sole inference section going forward.)

| Key          | Default                       | Description |
|--------------|--------------------------------|-------------|
| `model`      | `qwen3-4b-instruct-2507`       | Model name the summarizer asks for. |
| `api_url`    | `http://localhost:1234/v1`    | OpenAI-compatible base URL. Default targets LM Studio's localhost convention. |
| `api_key`    | *(empty)*                     | Bearer key for the endpoint, if it needs one.   |
| `max_tokens` | `1024`                         | Cap for a single summarization call.            |
| `target_pct` | `40`                           | Target summary length as % of the raw turn. `0` = built-in default of 30%. |
| `max_pct`    | `60`                           | Hard cap as % of the raw turn. `0` = built-in default of 60%. |
| `prompt`     | *(built-in default)*           | System prompt sent to the summarizer. Quote it to protect `#` from being read as a comment. Two `{}` placeholders (target chars, hard cap) are required if you override it. Set to a single space `" "` to suppress the system prompt entirely. |
| `episode_prompt` | *(built-in default)* | System prompt for summarizing an episode from its turn summaries. `{N}` is replaced by the number of summaries; two `{}` (target chars, hard cap) are then required. |
| `title_prompt` | *(built-in default)* | System prompt for naming a session (Name sessions job). No placeholders; state the wanted title length in the text (the built-in default asks for 3 to 8 words). |
| `trigger_prompt` | *(built-in default)* | System prompt for drafting a decision's or insight's trigger (Back-fill triggers job). No placeholders. |

**About the built-in prompts.** The turn, episode, session-title and trigger prompts were written by a frontier model (Claude) and have **not** been tuned against any particular local model. Only the turn prompt's attribution rule ("a proposal is not a decision unless the user accepted it") answers a failure seen in real summaries; the episode, title and trigger prompts are first drafts (the episode prompt is the older LR S64 text). Small models differ in how closely they follow format instructions (title length, "output the line only", the trigger example). Test them on your own model before back-filling a whole database: run the job on a handful of rows, read the results, then adjust the prompt setting. The prompts are settings so you can change them without a rebuild. Existing summaries are never rewritten automatically. The default texts live in `include/lang/en.h` (`PROMPT_TURN_SUMMARY`, `PROMPT_EPISODE_SUMMARY`, `PROMPT_SESSION_TITLE`, `PROMPT_KNOWLEDGE_TRIGGER`).

**Choosing a model.** Summarization is a short, low-complexity task —
model quality matters far less than model speed.

- **Best choice: a small non-thinking MLX model** (e.g. `qwen3-4b`,
  `gemma-4-e2b-it-mlx`). MLX models run on Apple Silicon's Neural
  Engine / GPU, load instantly, and average **~1 second per summary**
  with no context-window issues.
- **Avoid thinking/reasoning models** (DeepSeek-R1, Gemma-4-E4B, Qwen3
  with reasoning enabled, etc.). They spend 200–300 tokens on internal
  chain-of-thought before writing a single output token — summaries
  take 30–60× longer for no quality gain on this task.
- **Keep `max_tokens` at 1024 or below.** The summarizer targets a
  fraction of the source length and caps well under it. 1024 tokens is
  generous for any single turn. Requesting more wastes KV cache and
  will crash GGUF models loaded in LM Studio with `parallel > 1`
  (each slot's budget is `context_length / parallel`; requesting more
  than that causes LM Studio to drop the connection with no error body).
- **If using a GGUF model, set `parallel = 1` in LM Studio.** Ragger's
  summarizer never runs concurrent requests, so there is no benefit to
  parallel slots — and each slot you add divides the KV budget.

**Fallback behaviour.** When the endpoint is unreachable, the turn
simply stays unsummarized. The worker retries with exponential backoff
(5 min base, doubling, capped at 6 h) and the housekeeping catch-up
pass resumes the backlog automatically once inference is available —
no manual catch-up needed. Trivial turns are marked even while
inference is down, so they never enter the backlog.

## `[housekeeping]`

| Key                     | Default | Description                                                                        |
|-------------------------|---------|------------------------------------------------------------------------------------|
| `housekeeping_interval` | `60`    | Seconds between background passes. `0` disables; values under 10 are clamped to 10.|
| `episode_idle_minutes`  | `15`    | Idle gap (minutes) that closes an episode of work within a session, and drives session/project rollups. Any positive integer. |
| `summary_pause_minutes` | `20`    | Deprecated alias for `episode_idle_minutes` — honored only when `episode_idle_minutes` is unset. |
| `catch_up_batch_size`   | `10`    | Per-tick cap on unsummarized turns enqueued at once. Keeps a manual resummarize (nulling `summary_model_id` on a batch of `turn_summaries` rows via direct SQL) to a small, deliberate slice per housekeeping tick instead of redoing hundreds of inference calls at once. Any positive integer. |

The same housekeeping loop catches turns that landed without a
summary (e.g. captured via MCP while the daemon was down) and resumes
the summarizer's backoff-deferred retries when inference comes back.

## `[logging]`

All three take effect only after a daemon restart: the logger is set up once at startup. The dashboard marks them "restart required".

| Key                | Default | Description                                                              |
|--------------------|---------|----------------------------------------------------------------------------|
| `log_level`        | `warn`  | One of `trace`, `debug`, `info`, `warn`, `error`, `critical`.            |
| `log_max_size_mb`  | `1`     | Rotate `activity.log` → `activity.log.<timestamp>` once it reaches this size (MB). `0` disables size-based rotation. Built into Ragger itself — no external tool (logrotate/newsyslog) or root privilege needed; behaves identically on macOS, Linux, and Windows. |
| `log_max_age_days` | `14`    | Delete rotated backups older than this many days. Never touches the live `activity.log`. `0` disables age-based cleanup (backups accumulate forever). Checked right after each rotation. |

Everything — queries, HTTP, MCP, general daemon activity — goes to one
log file, hardcoded at `~/.ragger/logs/activity.log`. There are no
separate per-stream log files or toggles (older versions had `log_dir`,
`query_log`, `http_log`, `mcp_log`, `debug_log` — all removed; a single
unified log replaces them). The `logs/` directory and the log file
itself are created automatically at daemon startup if missing.

Each log call opens the file, appends its line, and closes it again —
rather than holding the file open for the daemon's entire life — so
rotation can safely rename the file out from under the process at any
time without special coordination (no SIGHUP-triggered reopen needed).

## `[paths]`

| Key              | Default | Description                                         |
|------------------|---------|------------------------------------------------------|
| `normalize_home` | `true`  | Replace `/Users/<you>` (or `/home/<you>`) with `~` in stored text. |

## `[import]`

| Key                   | Default | Description                            |
|-----------------------|---------|-----------------------------------------|
| `minimum_chunk_size`  | `300`   | Minimum characters per chunk when importing markdown/text. |

## Recipes

A recipe is a JSON file in `~/.ragger/recipes/` that describes how
`build_context` should assemble the payload for an agent. Each recipe is
a list of layers walked back from the latest turn:

```json
{
  "name": "natural_fading",
  "description": "Default: recent raw → turn summaries → session → project → decisions",
  "layers": [
    { "kind": "raw_turn",        "limit": 2 },
    { "kind": "turn_summary",    "limit": 5 },
    { "kind": "session_summary", "limit": 1 },
    { "kind": "project_summary", "limit": 1 },
    { "kind": "decisions",       "limit": 3 }
  ],
  "max_tokens": 8000,
  "chars_per_token": 4.0
}
```

Available layer kinds: `raw_turn`, `turn_summary`, `session_summary`,
`project_summary`, `decisions`. `limit` is per-layer (`0` = unlimited
for that layer). The legacy field name `"count"` is still accepted for
backward compatibility but deprecated — use `"limit"` in new recipes.
`max_tokens` is a ceiling; assembly trims from the
oldest end if it would be exceeded. See `recipes/natural_fading.json`
in the source tree for the canonical example, and the four others
(`reconnect`, `deep_recall`, `tldr`, `raw_only`) for different
intents.

**Resolution order for the active recipe** (each step falls through
to the next on miss):

1. The `recipe` argument on the `build_context` MCP tool or the
   `?recipe=` query param on `GET /session/<id>`.
2. DB `settings.recipe` (set by `ragger recipe`). The sentinel value
   `default` means "track the configured `default_recipe`" — pick it
   to revert.
3. The configured `default_recipe` (compiled-in default, overlaid by
   the `settings` table).
4. The first built-in if all of the above miss.

The DB lookup happens once per `build_context` call; changing your
choice with `ragger recipe` takes effect on the next request, no
daemon restart needed.

Note: `build_context`/`default_recipe` are still functional (code and
recipes are fully intact) but no longer documented in the shipped
`default-settings.txt` template — set them by hand if you want the
feature; the default remains off (`build_context = false`).

## OpenAI-compatible compaction endpoint

Ragger can stand in for the "LLM" behind any OpenAI-client host's
compaction path (Hermes, OpenClaw, Claude Code). Two routes, both
behind the same bearer token as the rest of the HTTP API:

- `POST /v1/chat/completions` — returns the session's `build_context`
  bands wrapped as a chat-completion payload. **No LLM inference runs
  here**; the whole value is a sub-100 ms DB lookup. The `messages`
  array is deliberately ignored (a normal host sends the full
  conversation for an LLM to summarise — nothing here summarises, so
  parsing it would be pure cost), as are `temperature`, `tools`,
  `response_format` and the other OpenAI params. `"stream": true` gets
  the same non-streaming payload; there is no generation to stream.
- `GET /v1/models` — lists the available recipes as models, for the
  startup probe many OpenAI clients make.

**Session resolution**, in order:

1. The `user` field in the request body (the standard OpenAI field).
2. The `X-Ragger-Session-Id` header (for clients that don't populate
   `user`).
3. Neither present → HTTP 400.

**Recipe selection** via the `model` field: any Ragger recipe name; an
unknown name is a 400. Missing or empty resolves to the compaction
ladder (a cached recipe named `compaction`, else the built-in one) —
*not* `default_recipe`, which is the per-turn inject ladder. This is
how the host picks the band mix: one knob, in the host's own config.

The response is a standard chat completion whose
`choices[0].message.content` is the chunks rendered as Markdown (oldest
first), plus a `ragger` object carrying `session_id`, `recipe`,
`trigger`, `chunk_kinds`, `dropped_episodes` and `truncated`. Every
response also carries an `X-Ragger-Elapsed-Ms` header so hosts can
watch the latency budget without parsing the body.

**503 when disabled.** If `[server] build_context` (or
`capture_turns`) is off, the endpoint answers HTTP 503 with
`{"error": {"code": "context_disabled", ...}}`. 503 is deliberate:
OpenAI-client hosts treat it as "upstream temporarily unavailable" and
fall back to their configured fallback chain, rather than treating it
as a permanent client error.

Hermes-side config (`~/.hermes/config.yaml`):

```yaml
compression:
  provider: ragger
  model: compaction              # any Ragger recipe name
  base_url: http://127.0.0.1:8432/v1
  api_key: <contents of ~/.ragger/token>
```

## Ceilings for sub-users

When the daemon serves additional users over HTTP (each with their own
bearer token), the owner can cap the parameters those clients send.
Today the only ceiling is `max_search_limit` (in `[search]`). A value
of `0` disables it.

For a personal install with no sub-users, leave ceilings at `0`.

## Reloading without a restart

`ragger reload` sends `SIGHUP` to the daemon, which re-reads the config
(compiled-in defaults re-overlaid by the `settings` table) and applies
hot-reloadable keys in place. Keys that require a restart
(e.g. `port`, `socket_enable`, `bind`, `tls_cert`, `tls_key`,
`embedding_model`, `embedding_dimensions`, `embedding_vector_type`) log
a warning instead of silently being ignored.

## Build-time instrumentation: retrieval stats (`RAGGER_STATS`)

This one is **not** a config key — it's a *compile-time* flag, off by
default. It exists for studying how retrieval behaves (focused vs. associative
hits, how results shift as the corpus grows), not for normal operation.

```bash
# Normal build — flag off, zero overhead, byte-for-byte unaffected:
cmake -S . -B build
cmake --build build --target ragger -j4

# Instrumented build — flag on:
cmake -S . -B build-stats -DRAGGER_STATS=ON
cmake --build build-stats --target ragger -j4
```

When **off** (the default) the logging code compiles to nothing; a normal
binary has no stats behavior at all. When **on**, every search appends a row
to a **separate, discardable** database at `~/.ragger/stats.db`. It is never
touched by — and never touches — `memories.db`. Logging is best-effort: if the
stats write fails for any reason, the search itself is unaffected. To stop
collecting, rebuild without the flag and (optionally) delete `stats.db`; to
start fresh, just delete it and it's recreated on the next run.

### Reading the stats

There is intentionally **no built-in viewer or report.** `stats.db` is a plain
SQLite database with two tables — `lookups` (one row per search) and `hits`
(the top-ranked results for each lookup, linked by `lookup_id`). Getting useful
information out requires **basic SQL skills**; anyone comfortable with a
`SELECT ... JOIN ... ORDER BY` can shape it however they like. A starting
point:

```sql
-- The top hits for the most recent searches, with the per-signal breakdown:
SELECT l.id, l.query, h.rank,
       ROUND(h.score,3)      AS cos,    -- raw cosine (the reported score)
       ROUND(h.vec_score,3)  AS vec,    -- normalized vector contribution
       ROUND(h.bm25_score,3) AS bm25,   -- normalized text-index contribution
       ROUND(h.blended,2)    AS blend,  -- final weighted ranking score
       h.collection, h.snippet
FROM lookups l
JOIN hits h ON h.lookup_id = l.id
ORDER BY l.id DESC, h.rank
LIMIT 30;
```

### Per-signal ranking breakdown

Each `hits` row records not just the final rank but **how each search signal
contributed**, so you can judge whether a weight (`vector_weight`,
`fts_weight`) needs tuning — or whether a signal earns its keep
at all:

| column | meaning |
|--------|---------|
| `score` | Raw vector cosine similarity — the absolute "how close in meaning" number, also what the API reports. |
| `vec_score` | The **min-max-normalized** cosine that actually fed the blend (how it competed *within this result set*). |
| `bm25_score` | Normalized custom-text-index contribution (TF-IDF over stemmed unigrams/bigrams, blended with Double Metaphone phonetic matches internally — see `fts_w_metaphone`), or **NULL** when `fts_enabled = false`. |
| `phon_score` | **Retired as an independent signal in v0.16** — always `NULL`/`-1`, kept only for schema/API compatibility with older `stats.db` rows. The phonetic contribution now lives *inside* `bm25_score` (see `fts_w_metaphone`). |
| `blended` | The final weighted ranking value: `vector_weight·vec + fts_weight·bm25`. This is what actually ordered the results. |

A **NULL** in `bm25_score` means that signal was switched off for
the search (so you can `AVG()`/filter without a sentinel skewing the numbers); a
real **0.0** means the signal was active but contributed nothing for that row.
Because each signal is normalized to `[0,1]` before weighting, the columns are
directly comparable — e.g. a hit with a low `vec` but a high `bm25` won mostly
on keyword/phonetic matching rather than semantic similarity. Example
dissections:

```sql
-- Hits where the text-index signal was the strongest contributor:
SELECT l.query, h.rank, h.vec_score, h.bm25_score
FROM lookups l JOIN hits h ON h.lookup_id = l.id
WHERE h.bm25_score IS NOT NULL
  AND h.bm25_score > h.vec_score
ORDER BY l.id DESC;

-- Average contribution of each signal across all logged hits:
SELECT ROUND(AVG(vec_score),3)  AS avg_vec,
       ROUND(AVG(bm25_score),3) AS avg_bm25
FROM hits;
```

The schema is deliberately small and obvious — open it with `sqlite3
~/.ragger/stats.db` and `.schema` to see every column, then slice it to answer
whatever question you're chasing.

> **Upgrading an existing `stats.db`:** the four breakdown columns
> (`vec_score`, `bm25_score`, `phon_score`, `blended`) are added automatically
> via in-place `ALTER TABLE` the next time an instrumented binary opens the
> database — rows logged before the upgrade simply carry `NULL` for them. No
> manual migration or reset needed.

## Related

- [Getting Started](getting-started.md) — Install + first run
- [Deployment](deployment.md) — Daemon lifecycle, sub-users
- [HTTP API](http-api.md) — Endpoints, including `/turn` and `/session/<id>`
- [Agent integration](agent-integration.md) — How agents use capture and `build_context`
