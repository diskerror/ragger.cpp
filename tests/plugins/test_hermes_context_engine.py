#!/usr/bin/env python3
"""CE1: Hermes context-engine Stage 1 probe.

Runs under ~/.hermes/hermes-agent/venv/bin/python when present (re-execs
itself there). If ~/.hermes/hermes-agent is absent, prints a skip message
and exits 0 — the host package must never be pip-installed by a test, and
the live config.yaml is never read.

The engine module is loaded by path from the repo's
hermes-context-engine/__init__.py; nothing is installed anywhere.

Checks (CE1):
  1. RaggerContextEngine is a subclass of agent.context_engine.ContextEngine
     and instantiating it raises nothing (no abstract method was missed);
  2. engine.name == "ragger_context";
  3. fresh instance: session_id == "" and all six token attributes == 0;
  4. register(ctx) called twice hands the ctx two distinct engine objects
     (no module-level singleton);
  5. on_session_start("sess-A") / ("sess-B") on those two instances: each
     keeps its own session id, neither clobbers the other;
  6. on_session_start("sess-A", platform="telegram") with a capturing log
     handler: one INFO record whose message contains "sess-A";
  7. update_from_response({prompt/completion/total}) copies the three counts;
  8. update_from_response({}) straight after: values unchanged, no exception;
  9. update_from_response({"prompt_tokens": "nope"}): no exception, value
     still 1000;
 10. should_compress() and should_compress(999_999) are both False;
 11. compress(msgs) on a 3-element message list returns a list equal to
     msgs, length 3, and msgs itself is unchanged afterwards;
 12. compress(msgs, current_tokens=10, focus_topic="x", force=True,
     memory_context="m") — same result: every optional parameter accepted.
"""

import copy
import importlib.util
import logging
import os
import sys
from pathlib import Path

# --- interpreter gate: the host package must exist for a real run ---------

_AGENT = Path.home() / ".hermes" / "hermes-agent"
if not _AGENT.exists():
    print("SKIP test_hermes_context_engine.py: ~/.hermes/hermes-agent not "
          "found (the test never installs packages)")
    sys.exit(0)

_VENV = _AGENT / "venv" / "bin" / "python"
if _VENV.exists() and Path(sys.executable).resolve() != _VENV.resolve():
    os.execv(str(_VENV), [str(_VENV), str(Path(__file__).resolve()), *sys.argv[1:]])

# Import the real host base class (never vendored, never stubbed).
sys.path.insert(0, str(_AGENT))
from agent.context_engine import ContextEngine  # noqa: E402

REPO = Path(__file__).resolve().parents[2]

_spec = importlib.util.spec_from_file_location(
    "ragger_context_engine_probe", REPO / "hermes-context-engine" / "__init__.py")
engine_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(engine_mod)

_TOKEN_ATTRS = ("last_prompt_tokens", "last_completion_tokens", "last_total_tokens",
                "threshold_tokens", "context_length", "compression_count")


def check(cond, what):
    if not cond:
        raise AssertionError(what)


class FakeCtx:
    """Minimal ctx: records what register_context_engine was handed."""

    def __init__(self):
        self.engines = []

    def register_context_engine(self, engine):
        self.engines.append(engine)


try:
    # --- 1. subclass + instantiable (no abstract method missed) -----------
    check(issubclass(engine_mod.RaggerContextEngine, ContextEngine),
          "RaggerContextEngine must subclass agent.context_engine.ContextEngine")
    try:
        engine = engine_mod.RaggerContextEngine()
    except Exception as exc:
        raise AssertionError(f"instantiating RaggerContextEngine raised: {exc!r}")

    # --- 2. name -----------------------------------------------------------
    check(engine.name == "ragger_context",
          f'name must be exactly "ragger_context", got {engine.name!r}')

    # --- 3. fresh instance state -------------------------------------------
    check(engine.session_id == "", f"fresh session_id must be '', got {engine.session_id!r}")
    for attr in _TOKEN_ATTRS:
        check(getattr(engine, attr) == 0,
              f"fresh {attr} must be 0, got {getattr(engine, attr)!r}")

    # --- 4. register() twice -> two distinct engines ------------------------
    ctx = FakeCtx()
    engine_mod.register(ctx)
    engine_mod.register(ctx)
    check(len(ctx.engines) == 2, f"ctx must have captured 2 engines, got {len(ctx.engines)}")
    a, b = ctx.engines
    check(a is not b, "register() must construct a NEW engine every call (no singleton)")

    # --- 5. per-session ids do not clobber ----------------------------------
    a.on_session_start("sess-A")
    b.on_session_start("sess-B")
    check(a.session_id == "sess-A", f"a.session_id must be 'sess-A', got {a.session_id!r}")
    check(b.session_id == "sess-B", f"b.session_id must be 'sess-B', got {b.session_id!r}")

    # --- 6. on_session_start logs INFO with the session id verbatim ---------
    logger = logging.getLogger(engine_mod.__name__)
    records = []

    class _Capture(logging.Handler):
        def emit(self, record):
            records.append(record)

    handler = _Capture()
    old_level = logger.level
    logger.addHandler(handler)
    logger.setLevel(logging.INFO)
    try:
        probe = engine_mod.RaggerContextEngine()
        probe.on_session_start("sess-A", platform="telegram")
    finally:
        logger.removeHandler(handler)
        logger.setLevel(old_level)
    info_hits = [r for r in records
                 if r.levelno == logging.INFO and "sess-A" in r.getMessage()]
    check(len(info_hits) == 1,
          f"expected exactly one INFO record containing 'sess-A', got {len(info_hits)} "
          f"of {[(r.levelno, r.getMessage()) for r in records]}")

    # --- 7. update_from_response copies the three counts --------------------
    engine.update_from_response({"prompt_tokens": 1000, "completion_tokens": 200,
                                 "total_tokens": 1200})
    check(engine.last_prompt_tokens == 1000,
          f"last_prompt_tokens must be 1000, got {engine.last_prompt_tokens!r}")
    check(engine.last_completion_tokens == 200,
          f"last_completion_tokens must be 200, got {engine.last_completion_tokens!r}")
    check(engine.last_total_tokens == 1200,
          f"last_total_tokens must be 1200, got {engine.last_total_tokens!r}")

    # --- 8. empty usage dict leaves values unchanged ------------------------
    try:
        engine.update_from_response({})
    except Exception as exc:
        raise AssertionError(f"update_from_response({{}}) must not raise: {exc!r}")
    check((engine.last_prompt_tokens, engine.last_completion_tokens,
           engine.last_total_tokens) == (1000, 200, 1200),
          f"empty usage dict must leave values at 1000/200/1200, got "
          f"{engine.last_prompt_tokens}/{engine.last_completion_tokens}/{engine.last_total_tokens}")

    # --- 9. non-integer value ignored, no raise -----------------------------
    try:
        engine.update_from_response({"prompt_tokens": "nope"})
    except Exception as exc:
        raise AssertionError(f"non-integer prompt_tokens must not raise: {exc!r}")
    check(engine.last_prompt_tokens == 1000,
          f"non-integer value must be ignored, got {engine.last_prompt_tokens!r}")

    # --- 10. should_compress is always False in Stage 1 ---------------------
    check(engine.should_compress() is False, "should_compress() must be False")
    check(engine.should_compress(999_999) is False, "should_compress(999_999) must be False")

    # --- 11. compress returns the list unchanged, no mutation ---------------
    msgs = [{"role": "user", "content": "one"},
            {"role": "assistant", "content": "two"},
            {"role": "user", "content": "three"}]
    before = copy.deepcopy(msgs)
    out = engine.compress(msgs)
    check(isinstance(out, list) and out == msgs, "compress(msgs) must return a list equal to msgs")
    check(len(out) == 3, f"returned list must have length 3, got {len(out)}")
    check(msgs == before, "compress() must not mutate the list it was given")

    # --- 12. every optional parameter accepted ------------------------------
    out2 = engine.compress(msgs, current_tokens=10, focus_topic="x",
                           force=True, memory_context="m")
    check(isinstance(out2, list) and out2 == msgs and len(out2) == 3,
          "compress() with all optional parameters must return a list equal to msgs")
    check(msgs == before, "compress() with optional parameters must not mutate msgs")

except AssertionError as exc:
    print(f"FAIL: {exc}")
    sys.exit(1)

print("OK")
