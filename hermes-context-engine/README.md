# Ragger context engine — Stage 1 probe

A Hermes **context engine** (not a hook plugin — see
[`docs/hermes.md`](../docs/hermes.md) for how the two integrations differ).
Stage 1 is a probe only: it proves Hermes discovers and selects the engine,
delivers the session id at session start, and keeps one engine instance per
session. **It changes no context**: `should_compress` always returns False and
`compress()` returns the messages unchanged, logging only. It calls no daemon.

No installer handles this directory. Everything below is done by the operator.

## Deploy (operator steps)

1. Copy the directory into the Hermes plugins dir, named `ragger_context`:

   ```
   cp -R hermes-context-engine "$HERMES_HOME/plugins/ragger_context"
   ```

   (`$HERMES_HOME` defaults to `~/.hermes`.) The directory name is also the
   `context.engine` value and becomes a Python module name, so it must keep
   its underscores — never rename it to use hyphens.

2. Set the engine in `~/.hermes/config.yaml`:

   ```yaml
   context:
     engine: ragger_context
   ```

   This key selects the engine — `plugins.enabled` does not.

3. Restart the gateway.

4. Watch for the engine's INFO lines:

   ```
   tail -f ~/.hermes/logs/gateway.log | grep ragger_context
   ```

   Each new session logs one `on_session_start` line carrying its session id.
   Distinct session ids, each logged once, is the result Stage 1 exists to
   show.

## Revert

Set `context.engine: compressor` in `~/.hermes/config.yaml` and restart the
gateway. Nothing else to undo — Stage 1 changed no context and wrote nothing.
