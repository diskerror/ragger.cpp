# OpenClaw Integration

Ragger integrates with [OpenClaw](https://github.com/openclaw/openclaw) as a
memory plugin via HTTP (daemon) or MCP (per-user stdio).

## Host version requirements

The native memory capability path — `api.registerMemoryCapability` with the
provider runtime, `recallToolNames`, trigger candidates and the pre-compaction
memory flush plan — requires **OpenClaw 2026.12.15 or newer**. The plugin
feature-detects the API: on an older host (e.g. 2026.5.20) it logs one info
line, skips the capability, and still loads with tools and hooks only —
capture (`agent_end`), recall injection (`before_prompt_build`) and the
session boundary (`session_end`) work as before.

### Capability path (host >= 2026.12.15)

- The plugin registers one memory capability (it holds `plugins.slots.memory`):
  a provider runtime whose `search` honours `minScore` before returning (a hit
  without a numeric score is dropped when `minScore > 0`), whose `get` answers
  `ok` / `not_found` and throws on a transport or HTTP failure (a failure is
  never turned into an empty success), whose `health` maps the daemon to
  `ready` / `degraded` / `unavailable`, whose `store` rejects empty text and
  text over 64 KiB locally without a round trip, and whose `close` releases
  only the caller's lease.
- `recallToolNames` declares the read-only lookup tools Active Memory may use
  for deep recall: `memory_search`, `document_search`, `memory_get`,
  `memory_timeline`. Trigger candidates come from the plugin's decision rows
  (enumerated via `memory_timeline`), marked eligible when their status is
  `current` or unstated.
- When the capability is registered, the plugin's own `before_prompt_build`
  injection stands down — host-driven recall wins; the hook is the fallback
  for hosts without the capability API (or with it configured off).
- A pre-compaction memory flush plan (tools arm) asks the model to batch
  durable facts, decisions and corrections into one persistence-tool call
  before the host compacts. The resolver returns `null` (skip the flush) when
  capture is off or the plugin has no connected Ragger transport.

### Capability config keys

| Key | Type | Default | Effect |
|-----|------|---------|--------|
| `registerMemoryCapability` | boolean | `true` | Set false to skip registering the native memory capability (hooks-only behaviour on any host). |
| `memoryFlush` | boolean | `true` | Set false to skip supplying the pre-compaction memory flush plan. |

### Operator upgrade steps (run by the operator, not by automation)

After upgrading OpenClaw to 2026.12.15+, the plugin registry and the installed
copy are both stale until the operator refreshes them:

1. `openclaw plugins registry --refresh` — rebuilds the plugin install
   registry (it can otherwise still record the old host contract version).
2. Re-install the plugin from this repo: copy `openclaw-plugin/` to
   `~/.openclaw/extensions/ragger/`, or run `scripts/install-openclaw.sh`.
3. Restart the OpenClaw gateway.

The manifest now declares `contracts.tools` and
`contracts.conversationAccess: ["read"]`; `openclaw plugins inspect ragger`
(read-only) is how the operator confirms the host picked them up.

## 1. Install the OpenClaw plugin

Copy the `ragger` plugin directory into `~/.openclaw/extensions/`:

```
~/.openclaw/extensions/ragger/
├── openclaw.plugin.json
└── index.ts
```

## 2. Configure OpenClaw

### Local-only (MCP, recommended for personal use)

For purely local use, MCP mode requires no daemon — just the `ragger`
binary. OC fork+execs it on demand against your own `~/.ragger/`:

```json
{
  "plugins": {
    "slots": {
      "memory": "ragger"
    },
    "entries": {
      "ragger": {
        "enabled": true,
        "config": {
          "transport": "mcp",
          "autoRecall": true,
          "autoCapture": true
        }
      }
    }
  }
}
```

This spawns `ragger mcp` on demand. No daemon, no ports, no auth tokens.

### Daemon (HTTP, required for remote or multi-user access)

If the daemon is running (`ragger start` — see [Deployment](deployment.md))
and you want to hit it over HTTP with a token, use HTTP transport:

```json
{
  "plugins": {
    "slots": {
      "memory": "ragger"
    },
    "entries": {
      "ragger": {
        "enabled": true,
        "config": {
          "transport": "http",
          "serverUrl": "http://localhost:8432",
          "autoRecall": true,
          "autoCapture": true
        }
      }
    }
  }
}
```

### Auto Transport (Fallback)

Use `"transport": "auto"` to try HTTP first, fall back to MCP:

```json
{
  "config": {
    "transport": "auto",
    "serverUrl": "http://localhost:8432",
    "autoRecall": true,
    "autoCapture": true
  }
}
```

Good for development — connects to daemon when running, spawns MCP when not.

### Transport Comparison

- **mcp** — No daemon, no auth. OC spawns its own `ragger mcp` process
  against your `~/.ragger/memories.db`. Simplest for personal use.
  Each spawn loads the embedding model, so this is wasteful when the
  daemon is already running.
- **http** — Connects to the running daemon (`ragger start`) with a
  bearer token. Required when the daemon needs to serve multiple
  users (each with their own token) or when OC runs on a different
  machine than Ragger.
- **auto** — Tries HTTP first, falls back to MCP. Uses token for
  HTTP, none for MCP fallback. Good for development.

**Recommendation:** Use `mcp` when you're the only user and don't
need a daemon. Use `http` when the daemon is already running, or
when sub-users need to connect with tokens.

## Auto-recall mode

`autoRecallMode` (plugin config) picks what the recall hook injects:
`decisions` (default) = only active decisions matched to the prompt, one line
each, `[knowledge:5] <trigger> → <ruling>`; `flat` = the legacy flat search.
A short prompt ("yes") borrows the previous user messages as its query. The
Hermes plugin does the same, driven by the daemon setting `auto_recall_mode`
(dashboard, Server section); OpenClaw reads its own plugin config.

In `decisions` mode the plugin calls `memory_search` with `split: true` and
`min_vector_score` = `autoRecallMinSimilarity` (plugin config, default 0.3, the
raw vector cosine; the Hermes plugin reads the daemon setting
`auto_recall_min_similarity`). It injects the `both` list (vector and FTS
agree) first, then `vector_only`, at most 3 lines; `fts_only` is not used. The
minimum is calibrated for the current embedding model: re-measure it after
changing the embedder. Against an older daemon without split mode it falls
back to the ungated blended results.

At startup the plugin also logs a warning if the daemon reports
`capture_turns: false` or no summarizer (see `GET /health`).

## Agent Tools

> **Caveat: stub-tested.** This plugin was ported to the Ragger 0.17 agent API
> and reconnected to the OpenClaw 2026.12.15 plugin API without a live OpenClaw
> to test against. It is exercised against a fake host api and a fake Ragger
> (`tests/plugins/test_openclaw.mjs`): every tool reaches its route, the recall
> and capture hooks fire, the memory capability (search/get/health/store/close),
> recall tool names, trigger candidates, the flush plan and the old-host
> fallback are all covered. It has not been run against a real OpenClaw host.
> Expect rough edges; reports welcome.

The tool set is the 0.17 agent API, generated from `tools/*.json`
(`scripts/gen-openclaw-tools.py`; `--check` fails when the plugin is stale):

- **memory_search**: layered search (turn summaries, episodes, knowledge); handles + snippets
- **memory_get**: full rows by typed handle, or conversation pages by session
- **memory_timeline**: newest-first lists by turn / episode / session / knowledge
- **memory_note**: note or insight (insight when `evidence` is given)
- **memory_decision**: decision with a required `trigger`
- **memory_update**: metadata-only curation (status, tags)
- **document_search**: imported documents
- **memory_store**: flat store of facts, preferences, lessons (`category: "decision"` is rejected; use `memory_decision`)
- **memory_status**: daemon status

Upgrading from the 0.16 plugin: `memory_get` used to return the memory count
(now `memory_status`), and `memory_search` was a flat semantic search.
