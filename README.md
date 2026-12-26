# Ragger

Ragger is local-first semantic memory for AI agents — and for the humans working with them. Think of
it as **running compaction with tiered recall**: every turn your agent has gets captured and
summarized in the background while it stays warm, then served back as a layered "what just
happened?" payload that fades the way a person's memory fades — while keeping the verbatim
transcript a single query away. Embeddings run locally by default (ONNX, no network); an external
engine is optional for those who'd rather point at their own inference server. The whole database is
one SQLite file you own.

C++ port of the original Python [Ragger Memory](https://github.com/diskerror/ragger), diverged at v0.9.4 — now the sole focus.

## Project Goals
- RAG database accessible by agent through MCP (stdio, socket, and tcp). ***done***
- Automatic capture of all conversations so that good decisions can be repeated and bad ones 
  avoided. ***done***
- Automatic local (roll your own!) or remote summarizing at various levels of detail at once in 
  the background. 
  ***done***
- Auto-insert stored details into context based on user's prompt.  ***done***
- Auto-build new contexts on the fly when the provider cache is known to have expired. This will 
  use the "fading memory" paradigm based on the user's chosen recipe, ie. # of most recent turns,
  then # of summarized turns, then a summary of the remainder of the session.
- Improve capture of stored decisions and skill.
- Discovery and auto-summarizing recurring threads.
- Constant improvements in importing conversations from other sources. *(in progress)*
- Multi-user sharing of RAG documents.
- Search GUI for fine-tuning of search parameters.

## What you get

- **Captured turns, summarized live.** Turns land in the DB as they happen; an in-daemon worker
  writes per-turn summaries immediately and closes episodes on idle, all without blocking the
  agent. The agent never waits on inference it didn't ask for.
- **Hybrid search.** A custom TF-IDF inverted index (stemmed unigrams + bigrams and
  DoubleMetaphone "sounds-like" codes sharing one flat term table) blended with dense vector
  cosine via Eigen3. Configurable weights; all signals normalized before blending.
- **Local or external embeddings.** Internal engine runs an ONNX model on disk (default
  `all-MiniLM-L12-v2`, 384-dim); external engine calls any OpenAI-compatible
  `/v1/embeddings` endpoint (llama.cpp, llama-swap, LM Studio, OpenAI). Stored as IEEE half (f16) by
  default; in-memory math stays f32. Storage type can be `f32`, `f16`, `bf16`, and `int8`. Re-encode
  any time with
  `ragger re-embed` or the dashboard's "Update now".
- **HTTP and MCP, same data.** Daemon serves a REST API; `ragger mcp`
  speaks JSON-RPC over stdio. Bearer-token auth on remote requests; unix-socket and loopback are
  pre-authenticated. Running MCP-only (no daemon) stores turns and knowledge but builds no
  summaries — the daemon's catch-up fills them in later; see
  [Agent integration](docs/agent-integration.md).
- **Markdown-aware import.** Heading-aware chunking; Claude Code and claude.ai conversation archives
  import with original timestamps.

Single binary. Single-user out of the box. No external services required; internal embeddings mean
no network calls once the model is on disk.

## Swappable by design

Three seams are built to be replaced without touching the rest of the code:

- **Storage backend.** All memory storage goes through the abstract
  `StorageBackend` interface (`include/storage_backend.h`); `sqlite::Backend`
  is the only implementation today. Dropping in another engine — MariaDB, MongoDB, or a dedicated
  vector DB for large corpora — means implementing that one interface.
- **Interface language.** All CLI and daemon strings — help, status, progress, warnings, errors —
  live in one file, `include/lang/en.h`. To localize, copy it to `xx.h`, translate the values, and
  include that instead in `lang.h`. Caveat: the browser dashboard carries its own inline English
  (`web/dashboard.html`) and isn't covered by this, so a full translation is currently two files.
- **Context recipes (fading memory).** How a session's past is rebuilt into a context payload is not
  hardcoded — it's a JSON recipe that layers raw turns → turn summaries → episodes
  → decisions, walking the latest prompt backward so recent detail stays sharp while older
  context fades to summary. `build_context` reads it; five recipes ship (`natural_fading`,
  `reconnect`, `deep_recall`, `tldr`, `raw_only`) and you can drop your own in `~/.ragger/recipes/`
  to tune the fade curve without recompiling.

## Quick start

> **Note:** the default branch (`dev`) holds in-progress work. For the latest stable release, clone `master`
> (as below) or check out a release tag.

Per-user, no sudo (binary → `~/.local/bin`, data → `~/.ragger/`):

```bash
git clone -b master https://github.com/diskerror/ragger.cpp.git && cd ragger.cpp
./scripts/build.sh        # check deps, build
./scripts/install-bin.sh  # install binary + user service unit + recipes
ragger start              # start the daemon
```

`install-bin.sh` — re-run after a rebuild to refresh the binary, the service unit, and the shipped
recipes. Your config, database, and any custom recipe files are preserved.

Pass `--stats` to `build.sh` and `install-bin.sh` to enable retrieval-stats instrumentation
(`RAGGER_STATS`, logged to `~/.ragger/stats.db`); it builds into a separate `build-stats/` tree so a
stats and non-stats binary can coexist.

```bash
ragger store "The deploy script needs Node 18+"
ragger search "deployment requirements"
ragger import-docs notes.md

ragger recipe                # interactive picker over available recipes
ragger recipe reconnect      # set the active recipe (persisted in the DB)

ragger start | stop | restart | status
```

Dev build (manual cmake):

```bash
cmake --preset dev && cmake --build build -j8
./build/ragger version
```

## Layout

Every on-disk path is hardcoded relative to a single base directory (`~/.ragger` by default).
There's no per-path config — the only way to relocate the whole tree is the hidden
`--ragger-base <path>` flag (testing only; not documented in `--help`). Symlink `~/.ragger` or a
sub-directory elsewhere if you need the data on a different disk.

| What                           | Where                                                                                   |
|--------------------------------|-----------------------------------------------------------------------------------------|
| Binary                         | `~/.local/bin/ragger`                                                                   |
| Config                         | `settings` table in `~/.ragger/memories.db` (edit via dashboard or `ragger config set`) |
| Database                       | `~/.ragger/memories.db`                                                                 |
| Embedding models               | `~/.ragger/models/<provider>/<model>/`                                                  |
| Recipes                        | `~/.ragger/recipes/`                                                                    |
| Inference formats              | `~/.ragger/formats/`                                                                    |
| Log                            | `~/.ragger/logs/activity.log`                                                           |
| Bearer token                   | `~/.ragger/token`                                                                       |
| Unix socket                    | `~/.ragger/ragger.sock`                                                                 |
| Retrieval stats (opt-in build) | `~/.ragger/stats.db`                                                                    |

## Embedding models

Ragger supports two embedding engines, switchable from the dashboard or
`ragger config set` (`embedding_engine` / `desired_embedding_engine`):

- **internal** — ONNX models on disk under `~/.ragger/models/<provider>/<model>/`, e.g.
  `sentence-transformers/all-MiniLM-L12-v2/`. `install-bin.sh` downloads a starter set from
  HuggingFace; the dashboard's Embedding tab can search HuggingFace and download additional ONNX
  models directly.
- **external** — any OpenAI-compatible `/v1/embeddings` endpoint. The dashboard queries `/v1/models`
  and auto-probes the selected model with a test embedding to determine its actual dimensions.

**Caveat with LM Studio as an external endpoint:** LM Studio does not reliably honor the `model`
field on `/v1/embeddings` requests — it may silently serve whichever embedding model is already
loaded, regardless of what you asked for, instead of returning an error. Ragger's probe compares the
model it requested against the model the server actually reports back and surfaces a mismatch
warning in the dashboard when they differ. If you see this warning, either load the desired
embedding model explicitly in LM Studio first, or point the external engine at a stricter endpoint
(llama.cpp / llama-swap honor per-request model selection correctly). The embedder choice menu is
populated by a subset of models that either have the "embed" flag or who's name contains words
common to embedding models.

## Summarizer model

Summarizing is a separate job from embedding, and it needs a chat model on an OpenAI-compatible
`/v1/chat/completions` endpoint (llama.cpp, llama-swap, LM Studio, or a remote API). Set it from the
dashboard or `ragger config set`.

Ragger's built-in prompts were tuned against **Llama 3.2 3B Instruct at Q6_K**, which is the
recommended starting point: it is small enough to stay resident beside an embedding model on a
32 GB machine and fast enough that a turn is summarized in seconds. Other models work — the prompts
are plain instructions with no model-specific syntax — and so do other sizes and quantizations.
Measured on this workload, quality plateaus at about 5 bits, so Q5_K_M through Q8_0 are
interchangeable and there is little reason to run Q8 of a small model; 4-bit quants measurably drop
file names and numbers from summaries. A larger model is not automatically better at this narrow
task. Avoid reasoning models: their thinking output inflates latency and the prompts do not expect
it.

See [this gist](https://gist.github.com/diskerror/2ee9944540971a682ef74ac5f5ff0c6f) for how the model was chosen.

## Build dependencies

- **System:** Eigen3, Boost (program_options), OpenSSL, libcurl, Rust (for tokenizers-cpp;
  rustup stable is fine).
- **c_lib** ([diskerror/c_lib](https://github.com/diskerror/c_lib), shared C++ utilities + the
  vendored SQLite, foreign keys on by default): with a sibling checkout at `../c_lib`, Ragger links
  its prebuilt libraries from `../c_lib/build` and runs `../c_lib/build_libs.sh` (incremental) before
  each build; without one, it is fetched from GitHub and built as a subproject.
- **Auto-fetched at configure time** (needs network + `git` on the first configure; cached in the
  build dir): tokenizers-cpp (cloned at the commit pinned in `cmake/pins.cmake`) and ONNX Runtime
  (release archive for your platform, SHA-256 verified). Drop a matching `vendor/onnxruntime/` in
  place, or pass `-DFETCHCONTENT_SOURCE_DIR_TOKENIZERS_CPP=/path`, for an offline build.
- **Vendored** (checked in): cpp-httplib, nlohmann/json.
- **Dependency pinning:** configure with `-DDEPS_LATEST=ON` (or set it in your local
  `CMakeUserPresets.json`) to track upstream's newest commits while developing; before tagging, run
  `scripts/pin-deps.sh` and commit `cmake/pins.cmake`. `cmake --build build --target update_deps`
  re-fetches on demand.

```bash
# macOS — MacPorts
sudo port install boost eigen3 rust openssl curl cmake

# macOS — Homebrew
brew install boost eigen openssl@3 curl cmake rustup-init && rustup-init -y

# Debian / Ubuntu
sudo apt install build-essential cmake pkg-config \
                 libboost-program-options-dev libeigen3-dev \
                 libssl-dev libcurl4-openssl-dev
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y

# Fedora / RHEL
sudo dnf install gcc-c++ cmake pkgconf-pkg-config \
                 boost-devel eigen3-devel \
                 openssl-devel libcurl-devel
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y
```

Then:

```bash
./scripts/build.sh          # check deps, configure, build
./scripts/install-bin.sh    # places binary + downloads starter ONNX embedding models
```

### Dev build (local c_lib)

Check out [diskerror/c_lib](https://github.com/diskerror/c_lib) next to this repo (`../c_lib`).
It is picked up automatically: c_lib builds its optimized libraries once into `../c_lib/build`
and Ragger links them. Cleaning Ragger never touches them; to rebuild c_lib from scratch, run
`../c_lib/build_libs.sh --clean`. c_lib's own tests: `../c_lib/build_tests.sh`.

The build script auto-detects this file and passes the variable to cmake. CLion also picks up the
`dev` preset from its CMake profile dropdown.

Manual cmake (without the build script):

```bash
cmake --preset dev            # or: cmake -B build
cmake --build build -j8
./build/ragger version
```

macOS (arm64 and x86_64) and Linux (x86_64 and aarch64) are supported. Windows needs porting
(`fork()`, the bash/launchctl/systemd install scripts).

## Documentation

| Guide                                                          |                                                                |
|----------------------------------------------------------------|----------------------------------------------------------------|
| [Getting started](docs/getting-started.md)                     | Setup and first run                                            |
| [Configuration](docs/configuration.md)                         | Config keys reference (DB-backed)                              |
| [Search & RAG](docs/search-and-rag.md)                         | How hybrid search works                                        |
| [What capture records](docs/capture.md)                        | What the plugin sends and merges; what never enters           |
| [HTTP API](docs/http-api.md)                                   | REST endpoints, MCP, auth, `/turn` and `/session/<id>?recipe=` |
| [Importing conversations](docs/importing-conversations.md)     | Claude Code / claude.ai history                                |
| [Deployment](docs/deployment.md)                               | Daemon lifecycle, sub-users, reverse proxy                     |
| [TLS setup](docs/tls-setup.md)                                 | HTTPS via reverse proxy or native cert/key                     |
| [Agent integration](docs/agent-integration.md)                 | MCP and agent hooks                                            |
| [Agent memory instructions](docs/agent-memory-instructions.md) | Guidance served to agents over MCP                             |
| [OpenClaw](docs/openclaw.md)                                   | OpenClaw plugin setup (**stub-tested**, see caveat in the doc)  |
| [Testing your install](docs/testing-your-install.md)           | End-to-end smoke check                                         |

> **OpenClaw caveat:** the OpenClaw plugin (`openclaw-plugin/`) was ported to
> the 0.17 agent API and reconnected to the OpenClaw 2026.12.15 plugin API
> without a live OpenClaw to test against. It is exercised against a fake host
> api and a fake Ragger daemon (`tests/plugins/test_openclaw.mjs`), not a real
> OpenClaw host. The native memory capability path needs OpenClaw >= 2026.12.15;
> older hosts load the plugin with tools and hooks only. The Hermes and Claude
> Code integrations are the tested ones.

> Claude Desktop (the chat app) has no hooks, so Ragger cannot capture its
> conversations and no integration is shipped. The Claude Code desktop app uses
> the Claude Code integration.

## Agent integrations

Ragger captures each agent conversation **per message**: one user message and
one assistant reply are sent as two `POST /message` records (MCP:
`capture_message`) and Ragger assembles the turn. Install the daemon first
(`scripts/install-bin.sh`), then run the installer for each host you use. Every
host installer is idempotent, takes `--uninstall`, and writes a dated backup
before editing any host config. See
[Agent integration](docs/agent-integration.md) for the full table with
manual-compaction boundary support and known gaps.

| Host | Installer | Captured (per message) | Session end → boundary |
|------|-----------|------------------------|------------------------|
| Hermes | `scripts/install-hermes.sh` | user + assistant via `sync_turn` | `post_compaction` (manual) + `on_session_switch` (reset) |
| OpenClaw | `scripts/install-openclaw.sh` | user + assistant via `agent_end` (deduped) | `session_end` (reason `new`/`reset`) |
| Claude Code | `scripts/install-claude-code.sh` | user `UserPromptSubmit` + assistant `Stop` | none (no source checkout to verify a safe reason) |
| Gemini CLI | `scripts/install-gemini-cli.sh` | user `BeforeAgent` + assistant `AfterAgent` | `PreCompress` (manual) + `SessionEnd` (reason `clear`) |
| OpenCode | `scripts/install-opencode.sh` | user `prompt` + assistant `experimental.idle` (deduped) | `session.compaction.started` (reason `manual`) |
| Agent Zero | `scripts/install-agent-zero.sh` | user `monologue_start` + assistant `monologue_end` (root agent only) | none (`reset` keeps the same session id — no boundary target) |
| Codex CLI | `scripts/install-codex.sh` | user `UserPromptSubmit` + assistant `Stop` | none (`SessionEnd` reason is always `other`, fires on idle/teardown) |

A boundary hard-closes the **old** session's open turn (`POST /session/<id>/boundary`,
MCP `session_boundary`), fire-and-forget. A plain process restart that resumes
the same session never sends one.

**Not supported** (no hook captures every message without a model decision):

- **Claude Desktop** (the chat app) — MCP only, no hooks; no integration is
  shipped. The Claude Code desktop app uses the Claude Code integration.
- **ZeroClaw** — assistant replies are filtered out on purpose.
- **grip-ai** — its `HooksManager` is never instantiated; the SDK `Stop` hook
  is hard-coded.

**Deferred:** Nanobot (capture needs a one-line host source patch), NanoClaw
(per-group `settings.json` + container network egress; no install to test
against), IronClaw (a compiled-in Rust memory provider, not a plugin).

Tool calls, tool results and reasoning/thinking are **never** captured. The old
`/turn` path remains for imports. Codex CLI needs a one-time step after install:
open Codex, run `/hooks`, and trust the two Ragger hooks. Every integration was
exercised against the stub Ragger in `tests/plugins/`; only Hermes and Claude
Code have run against a live host, and that was on the older turn-based path —
the new per-message paths are **stub-tested only, not run against a live host**.

## Tests

```bash
cd build && ctest --output-on-failure   # 22 suites (23 with stats)
```

## License

GPL v3. Commercial (non-GPL) licenses available — contact
[reid@diskerror.com](mailto:reid@diskerror.com).
