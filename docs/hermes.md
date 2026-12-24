# Hermes integration

Ragger's Hermes plugin lives at `hermes-plugin/` and is copied into
`~/.hermes/plugins/ragger/` by `scripts/install-hermes.sh`. On Hermes
start, the plugin's `register(ctx)` wires itself to Hermes's hook surface
and does **not** register as a memory provider — all capture, recall and
compaction interactions flow through hooks only (this changed in
0.17.1; see below).

## Hooks it registers

| Hook | What the plugin does |
|---|---|
| `pre_llm_call` | Stash the turn's user text + turn id for commit later; call the configured injection recipe (`inject_recipe` in `plugin.yaml`) and return its context string, which Hermes appends to the user message for that turn. |
| `post_llm_call` | Commit the completed turn to Ragger as two `/message` POSTs (user, then assistant — assembled from the full `conversation_history`, not just the final block). Pop the pre_llm_call stash so `on_session_end` won't salvage the same turn twice. |
| `on_session_end` | Salvage any pre_llm_call stash still outstanding (i.e. interrupted or failed turns) and POST it to Ragger with the user text alone, so an incomplete turn is not lost. |
| `post_compaction` | Close the open episode on the pre-compaction session when a `manual` compaction fires — **unless** `_self_triggered.flag` is True on the calling thread, in which case the compaction was initiated by Ragger itself (see below) and the closure already happened on the Ragger side. |

The plugin also exposes `trigger_compaction(session_id, *, focus=None)`
as a module-level public API. It uses Hermes's own gateway seam
(`GatewayConnection.shared().call('session.resume' …; 'session.mutate'
operation='compress' …)`) — the same path a user-triggered `/compress`
reaches Hermes with — guarded by a `threading.local` flag so the
`post_compaction` hook knows not to double-close.

## What the plugin does **not** do (changed in 0.17.1)

Before 0.17.1 the plugin registered as a Hermes memory provider via
`ctx.register_memory_provider(provider)` and relied on the
memory-provider interface (`sync_turn`, `on_turn_start`, `on_turn_end`,
`prefetch`, `on_session_switch`) to see each turn. That required
Hermes's `memory.provider` config key to be set to `ragger`, and the
installer patched `hermes-agent/`'s `turn_context.py` to forward the
model name into `on_turn_start`.

All of that is gone:

- The plugin no longer calls `ctx.register_memory_provider(...)`.
- The five memory-provider methods are removed from the plugin.
- The installer no longer patches `turn_context.py` — a `heal` step
  strips any stale Ragger edits a prior version might have left behind,
  then stops touching Hermes core files.
- Setting `memory.provider: ragger` in `~/.hermes/config.yaml` has no
  effect on Ragger integration. The plugin loads and wires itself
  purely from Hermes's plugin discovery path.

## Capture flow

```
Hermes turn T                                         Ragger plugin
----------------------------------                    -----------------------------------
user types prompt
├─ pre_llm_call(user_message=…,                       stash[turn_id] = {
│                turn_id=…, is_first_turn=…) ───────▶   user_message, model,
│                                                        session_id, started_ms }
│                                                     return recipe(kwargs, provider)
│                                                     ───▶ injected into user message
│
├─ LLM runs, may call tools, may interrupt
│
└─ post_llm_call(user_message=…,                      stash.pop(turn_id)
   assistant_response=…,                              assistant_text = full text
   conversation_history=[…],                            assembled from history
   turn_id=…, session_id=…, model=…) ───────────────▶ POST /message (user, started_ms)
                                                     POST /message (assistant, now)

If the turn is interrupted or fails (no post_llm_call fires):
  on_session_end(turn_id=…, interrupted=…, failed=…) ▶ salvage stash[turn_id]
                                                       POST /message (user only)
```

## Injection flow (recipes)

`pre_llm_call` calls one of `_INJECT_RECIPES[name]` where `name` is the
`inject_recipe` setting in `plugin.yaml` (default `"empty"`).

Baseline recipes:

- `empty` — returns `""`. No injection.
- `last_session_titles` — on the first turn only, POSTs
  `/memory/timeline?granularity=session` to the daemon and returns a
  "Recent sessions:" block of titles. Silent `""` if the daemon is
  unreachable or returns no items.

A recipe is a function `(hook_kwargs: dict, provider) -> str`. Register
a new one by inserting into `_INJECT_RECIPES` before `register()` runs.
Exceptions inside a recipe are logged and swallowed — the hook always
returns a safe string (or `None`) so a buggy recipe never breaks a turn.

## Compaction flow

```
User runs /compress in Hermes
├─ Hermes compacts the session
└─ post_compaction(reason='manual', old_session_id=…, …) ───▶ close episode on old session

Ragger decides to proactively trim (no production caller yet):
└─ ragger.trigger_compaction(session_id='…')
   ├─ _self_triggered.flag = True
   ├─ gateway.call('session.resume', …)
   ├─ gateway.call('session.mutate', operation='compress', …)
   │  └─ Hermes runs its compaction, fires post_compaction
   │     └─ plugin sees _self_triggered.flag=True → returns, no double-close
   └─ _self_triggered.flag = False  (finally)
```

## Two Hermes integrations — do not confuse them

Ragger ships two separate Hermes plugins in two separate directories. Both
can be installed at the same time.

| | `hermes-plugin/` | `hermes-context-engine/` |
|---|---|---|
| What it is | A **hook** plugin | A **context engine** |
| Surface | `pre_llm_call` inject, `post_llm_call` commit, `post_compaction` close | `on_session_start`, `update_from_response`, `should_compress`, `compress` |
| Relationship to context | Hooks observe and add — they never replace the message list | Whatever `compress()` returns **becomes** the context |
| Lifecycle | Hermes calls its hooks when they fire | Hermes owns the engine's lifecycle and hands it the session id at session start |
| Selected by | `plugins.enabled` (discovery path) | `context.engine: ragger_context` in `config.yaml` |

`hermes-context-engine/` is currently a Stage 1 probe: it proves discovery,
selection, session-id delivery and per-session isolation. It compacts nothing
and calls no daemon. See `hermes-context-engine/README.md` for the operator
deploy procedure.

## Related

- [Agent integration](agent-integration.md) — per-host install table
- [Capture](capture.md) — what Ragger stores and when
- [HTTP API](http-api.md) — `/message`, `/memory/timeline`, auth
