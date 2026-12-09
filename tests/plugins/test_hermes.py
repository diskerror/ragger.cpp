#!/usr/bin/env python3
"""X57: Hermes plugin per-message capture.

Runs under ~/.hermes/hermes-agent/venv/bin/python when present (re-execs
itself there); otherwise prints a skip message and exits 0 — the plugin's
host package must never be pip-installed by a test.

The plugin is imported with HOME pointed at a temp dir holding a fake
~/.ragger/token, and pointed at tests/plugins/fake_ragger.py (a stand-in
daemon). The live HOME and the live daemon are never touched.

Checks (X57):
  * post_llm_call posts exactly two /message POSTs — user then assistant,
    same session_guid, created_ms non-decreasing — and never /turn;
  * empty user text -> no user POST;
  * two provider instances interleaving sync_turn -> each POST carries its
    own instance's session id;
  * empty session_id -> two POSTs with session_guid "";
  * fake --fail: no exception escapes, 2 payloads land in the spool tagged
    with their path; after the fake recovers, replay posts them in order;
  * a legacy spool line (no path tag) still replays to /turn;
  * the X71 boundary hooks: post_compaction(reason="manual") -> one
    POST /session/<old>/boundary (old_session_id, else session_id); automatic
    or missing reason -> nothing; on_session_switch(reset=True) -> boundary for
    parent_session_id, reset=False -> nothing; no pre_command hook registered;
    the hook returns immediately while a slow daemon delays.
"""

import importlib.util
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

# --- interpreter gate: run under the Hermes venv when it exists ----------

_VENV = Path.home() / ".hermes" / "hermes-agent" / "venv" / "bin" / "python"
if not _VENV.exists():
    print("SKIP test_hermes.py: ~/.hermes/hermes-agent/venv/bin/python not "
          "found (the test never installs packages)")
    sys.exit(0)
if Path(sys.executable).resolve() != _VENV.resolve():
    os.execv(str(_VENV), [str(_VENV), str(Path(__file__).resolve()), *sys.argv[1:]])

REPO = Path(__file__).resolve().parents[2]

# --- fake HOME before any plugin import (the plugin reads Path.home()) ----

_HOME = tempfile.mkdtemp(prefix="x57-hermes-home-")
os.makedirs(os.path.join(_HOME, ".ragger"))
(Path(_HOME) / ".ragger" / "token").write_text("test-token\n", encoding="utf-8")
os.environ["HOME"] = _HOME
os.environ["USERPROFILE"] = _HOME

# The venv carries the real host package; stub only if it cannot be found.
try:
    import agent.memory_provider  # noqa: F401
except ImportError:
    import types
    _agent = types.ModuleType("agent")
    _mp = types.ModuleType("agent.memory_provider")

    class MemoryProvider:
        pass

    _mp.MemoryProvider = MemoryProvider
    _agent.memory_provider = _mp
    sys.modules.setdefault("agent", _agent)
    sys.modules["agent.memory_provider"] = _mp

_spec = importlib.util.spec_from_file_location(
    "ragger_plugin", REPO / "hermes-plugin" / "__init__.py")
plugin = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(plugin)

FAKE = REPO / "tests" / "plugins" / "fake_ragger.py"


def check(cond, what):
    if not cond:
        raise AssertionError(what)


# --- fake daemon management ----------------------------------------------

def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Fake:
    def __init__(self, log_path, fail=False, delay=0.0):
        self.port = free_port()
        self.log_path = log_path
        cmd = [sys.executable, str(FAKE), str(self.port), log_path]
        if fail:
            cmd.append("--fail")
        if delay:
            cmd += ["--delay", str(delay)]
        self.proc = subprocess.Popen(cmd)
        # Up = the port accepts a TCP connection. A plain connect (not an HTTP
        # probe) is delay-independent: a --delay fake sleeps before answering
        # even /health, so an HTTP probe would never confirm it.
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=1.0):
                    return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("fake_ragger.py did not start")

    def stop(self):
        self.proc.terminate()
        self.proc.wait(timeout=10)


def posts(log_path, since=0):
    """POST requests logged so far (POSTs only, GETs dropped), from the
    `since`-th POST."""
    try:
        lines = Path(log_path).read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        lines = []
    out = []
    for line in lines:
        rec = json.loads(line)
        if rec["method"] == "POST":
            out.append((rec["path"], json.loads(rec["body"])))
    return out[since:]


def make_provider(fake, session_id):
    p = plugin.RaggerMemoryProvider()
    # initialize() spawns a one-shot /health warning thread; suppress it so
    # it cannot race the base-url override toward the default port.
    p._flags_warned = True
    p.initialize(session_id)
    p._socket_enable = False
    p._base_url = f"http://127.0.0.1:{fake.port}"
    return p


LOG = os.path.join(_HOME, "requests.jsonl")
fake = Fake(LOG)

# --- ctx-wired provider: register() builds one, we point it at the fake ---
# Hook-based capture (0.17.1): sync_turn is a noop and the real commit path
# is _h_post_llm_call. Tests fire pre_llm_call + post_llm_call through
# the registered hooks via drive_turn() below.

class FakeCtx:
    def __init__(self):
        self.hooks = {}
        self.provider = None

    def register_hook(self, name, cb):
        self.hooks.setdefault(name, []).append(cb)

def point_at_fake(p, fake_port):
    p._flags_warned = True
    p._socket_enable = False
    p._base_url = f"http://127.0.0.1:{fake_port}"

def make_ctx(fake):
    ctx = FakeCtx()
    # 0.17.1 step 2b: register() no longer calls ctx.register_memory_provider,
    # so capture the provider by intercepting its constructor. Hooks close over
    # the one instance; the test needs the same object to point at the fake.
    captured = {}
    real_init = plugin.RaggerMemoryProvider.__init__

    def _capture(self, *a, **kw):
        real_init(self, *a, **kw)
        captured.setdefault("p", self)

    plugin.RaggerMemoryProvider.__init__ = _capture
    try:
        plugin.register(ctx)
    finally:
        plugin.RaggerMemoryProvider.__init__ = real_init
    ctx.provider = captured["p"]
    point_at_fake(ctx.provider, fake.port)
    return ctx

_turn_counter = [0]

def drive_turn(ctx, user, assistant, *, session_id="",
               conversation_history=None, model="test-model"):
    """Fire pre_llm_call + post_llm_call as Hermes would for one completed turn.

    The provider's _model and _turn_started are set inside _h_post_llm_call
    (from the hook kwargs + stash); the test does not touch them directly.
    Returns the turn_id so tests that care can drive a matching on_session_end.
    """
    _turn_counter[0] += 1
    turn_id = f"t-{_turn_counter[0]:04d}"
    for cb in ctx.hooks.get("pre_llm_call", []):
        cb(user_message=user, turn_id=turn_id, session_id=session_id,
           model=model, platform="test", is_first_turn=(_turn_counter[0] == 1))
    for cb in ctx.hooks.get("post_llm_call", []):
        cb(user_message=user, assistant_response=assistant,
           conversation_history=conversation_history,
           turn_id=turn_id, session_id=session_id, model=model, platform="test")
    return turn_id

try:
    ctx = make_ctx(fake)
    p = ctx.provider
    # --- 1. initialize: zero POSTs ---------------------------------------
    check(len(posts(LOG)) == 0, "initialize must not POST capture")

    # --- 2. post_llm_call: exactly two /message POSTs, user then assistant ----
    drive_turn(ctx, "hello", "hi there", session_id="sess-A")
    got = posts(LOG)
    check(len(got) == 2, f"expected exactly 2 POSTs, got {len(got)}: {got}")
    (path_u, user), (path_a, asst) = got
    check(path_u == "/message" and path_a == "/message",
          f"both POSTs must go to /message, got {path_u!r}, {path_a!r}")
    check(user["role"] == "user" and user["text"] == "hello", f"user msg: {user}")
    check(asst["role"] == "assistant" and asst["text"] == "hi there", f"asst msg: {asst}")
    check(user["session_guid"] == asst["session_guid"] == "sess-A",
          "both messages carry the same session_guid")
    check(user["agent"] == "hermes" and asst["agent"] == "hermes", "agent=hermes")
    check(user.get("model") == "test-model", "model from post_llm_call flows through")
    check(isinstance(user["created_ms"], int) and isinstance(asst["created_ms"], int)
          and user["created_ms"] <= asst["created_ms"],
          f"created_ms must be non-decreasing ints: {user['created_ms']}, {asst['created_ms']}")
    check(user["created_ms"] == p._turn_started,
          "user created_ms is the pre_llm_call arrival time (ms) carried via the stash")
    check(all(path != "/turn" for path, _ in got), "no /turn on the live path")

    # --- 2b. X73: memory_note / memory_decision carry the active model ------
    # p._model was set to "test-model" by _h_post_llm_call above.
    n = len(posts(LOG))
    p.handle_tool_call("memory_note", {"text": "x73 note"})
    new = posts(LOG, n)
    check(len(new) == 1 and new[0][0] == "/memory/note",
          f"memory_note posts one /memory/note, got {new}")
    check(new[0][1].get("model") == "test-model",
          f"x73_memory_note_includes_model: body={new[0][1]}")

    n = len(posts(LOG))
    p.handle_tool_call("memory_decision",
                       {"text": "x73 decision", "trigger": "when x"})
    new = posts(LOG, n)
    check(len(new) == 1 and new[0][0] == "/decision",
          f"memory_decision posts one /decision, got {new}")
    check(new[0][1].get("model") == "test-model",
          f"x73_memory_decision_includes_model: body={new[0][1]}")

    # --- 3. empty user text: no user POST ---------------------------------
    n = len(posts(LOG))
    drive_turn(ctx, "", "only reply", session_id="sess-A")
    new = posts(LOG, n)
    check(len(new) == 1 and new[0][1]["role"] == "assistant",
          f"empty user text must skip only the user POST, got {new}")

    # --- 4. two ctx-wired plugins interleaving keep their own session ids ---
    # Separate ctx = separate provider = separate hook bindings. Mirrors two
    # independent Hermes sessions capturing concurrently through the same
    # fake daemon.
    ctxA = make_ctx(fake)
    ctxB = make_ctx(fake)
    n = len(posts(LOG))
    drive_turn(ctxA, "ua", "aa", session_id="S-A")
    drive_turn(ctxB, "ub", "ab", session_id="S-B")
    drive_turn(ctxA, "ua2", "aa2", session_id="S-A")
    drive_turn(ctxB, "ub2", "ab2", session_id="S-B")
    new = posts(LOG, n)
    check(len(new) == 8, f"4 turns x 2 messages = 8 POSTs, got {len(new)}")
    for path, body in new:
        expect = {"ua": "S-A", "aa": "S-A", "ua2": "S-A", "aa2": "S-A",
                  "ub": "S-B", "ab": "S-B", "ub2": "S-B", "ab2": "S-B"}[body["text"]]
        check(body["session_guid"] == expect,
              f"text {body['text']!r} must carry {expect!r}, got {body['session_guid']!r}")

    # --- 5. empty session_id: still posts, session_guid "" ----------------
    n = len(posts(LOG))
    drive_turn(ctx, "u9", "a9", session_id="")
    new = posts(LOG, n)
    check(len(new) == 2 and all(b["session_guid"] == "" for _, b in new),
          f"empty session_id -> 2 POSTs with session_guid '', got {new}")

    # --- 6. boundary hooks: post_compaction + on_session_switch (X71) -----
    def wait_posts(log_path, n, timeout=5.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if len(posts(log_path)) >= n:
                return True
            time.sleep(0.05)
        return False

    reg = ctx.provider   # already ctx-wired above; alias used by compaction tests below

    # X71: the pre_command boundary is gone; post_compaction replaces it.
    def ck(name, ok, detail=""):
        if not ok:
            raise AssertionError(f"{name}: {detail}")

    ck("pre_command hook is NOT registered (X71)",
       "pre_command" not in ctx.hooks, f"hooks={list(ctx.hooks)}")
    post = ctx.hooks.get("post_compaction", [])
    ck("register() registers one post_compaction hook", len(post) == 1, f"got {len(post)}")
    hook = post[0]

    # manual compaction with a rotated session -> boundary for the OLD id.
    n = len(posts(LOG))
    hook(session_id="sess-new", old_session_id="sess-old", reason="manual")
    ck("post_compaction manual posts one boundary for old_session_id",
       wait_posts(LOG, n + 1), f"got {posts(LOG, n)}")
    new = posts(LOG, n)
    ck("boundary path is /session/sess-old/boundary",
       len(new) == 1 and new[0][0] == "/session/sess-old/boundary", f"got {new}")

    # empty old_session_id -> boundary for session_id.
    n = len(posts(LOG))
    hook(session_id="sess-live", old_session_id="", reason="manual")
    ck("empty old_session_id falls back to session_id",
       wait_posts(LOG, n + 1) and posts(LOG, n)[0][0] == "/session/sess-live/boundary",
       f"got {posts(LOG, n)}")

    # automatic reasons send nothing (the source's automatic values).
    n = len(posts(LOG))
    hook(session_id="sess-auto", old_session_id="sess-auto-old", reason="auto")
    hook(session_id="sess-auto", old_session_id="sess-auto-old", reason="turn_start_threshold")
    hook(session_id="sess-auto", old_session_id="sess-auto-old")  # missing reason
    time.sleep(0.3)
    ck("automatic / missing reason sends no boundary", len(posts(LOG)) == n,
       f"got {posts(LOG, n)}")

    # both ids empty -> nothing.
    n = len(posts(LOG))
    hook(session_id="", old_session_id="", reason="manual")
    time.sleep(0.3)
    ck("post_compaction with no session id sends nothing", len(posts(LOG)) == n,
       f"got {posts(LOG, n)}")

    # on_session_switch: reset=True closes the parent; reset=False sends nothing.
    n = len(posts(LOG))
    reg.on_session_switch("sess-next", parent_session_id="sess-prev", reset=True)
    ck("on_session_switch(reset=True) posts boundary for parent_session_id",
       wait_posts(LOG, n + 1) and posts(LOG, n)[0][0] == "/session/sess-prev/boundary",
       f"got {posts(LOG, n)}")
    n = len(posts(LOG))
    reg.on_session_switch("sess-next", parent_session_id="sess-prev", reset=False)  # /resume,/branch,compression
    reg.on_session_switch("sess-next", parent_session_id="", reset=True)            # no parent
    time.sleep(0.3)
    ck("on_session_switch(reset=False or no parent) sends nothing",
       len(posts(LOG)) == n, f"got {posts(LOG, n)}")

    # fire-and-forget: a 3 s slow daemon must not block the hook (< 0.5 s).
    fake.stop()
    fake = Fake(LOG, delay=3.0)
    reg._base_url = f"http://127.0.0.1:{fake.port}"
    n = len(posts(LOG))
    t0 = time.time()
    hook(session_id="sess-slow", old_session_id="sess-slow-old", reason="manual")
    elapsed = time.time() - t0
    ck("post_compaction returns immediately while the daemon delays 3 s",
       elapsed < 0.5, f"hook call took {elapsed:.2f}s")
    ck("the boundary POST still lands after the delay",
       wait_posts(LOG, n + 1, timeout=6.0), f"got {posts(LOG, n)}")
    fake.stop()
    fake = Fake(LOG)
    reg._base_url = f"http://127.0.0.1:{fake.port}"


    # --- 7. fake --fail: no exception, 2 payloads spool -------------------
    fake.stop()
    fake = Fake(LOG, fail=True)
    pF = make_provider(fake, "S-F")
    try:
        # sync_turn is a noop in 0.17.1 — drive the commit path directly to
        # exercise spool-on-failure behavior. The provider's _post_messages
        # is what _h_post_llm_call calls into for the hook path.
        pF._post_messages("spool-me", "reply-me", session_id="S-F")
    except Exception as exc:
        raise AssertionError(f"--fail must never raise into the host: {exc!r}")
    spool = plugin._SPOOL_PATH
    lines = spool.read_text(encoding="utf-8").splitlines()
    check(len(lines) == 2, f"2 payloads must land in the spool, got {len(lines)}")
    tagged = [json.loads(x) for x in lines]
    check(all(t.get("path") == "/message" for t in tagged),
          f"spooled payloads carry their path tag, got {tagged}")
    check([t["text"] for t in tagged] == ["spool-me", "reply-me"],
          "spool keeps user-then-assistant order")

    # --- 8. fake recovers: replay posts the spool in order ----------------
    fake.stop()
    fake = Fake(LOG)
    pF._base_url = f"http://127.0.0.1:{fake.port}"
    n = len(posts(LOG))
    pF._replay_spool()
    new = posts(LOG, n)
    check(len(new) == 2 and [b["text"] for _, b in new] == ["spool-me", "reply-me"]
          and all(path == "/message" for path, _ in new),
          f"replay posts each payload to its path, in order, got {new}")
    check(not spool.exists(), "an emptied spool file is removed")

    # --- 9. legacy spool line (no path tag) still replays to /turn --------
    legacy = {"user": "old-u", "assistant": "old-a", "session_id": "S-L", "ended_at": 123}
    spool.parent.mkdir(parents=True, exist_ok=True)
    spool.write_text(json.dumps(legacy) + "\n", encoding="utf-8")
    n = len(posts(LOG))
    pF._replay_spool()
    new = posts(LOG, n)
    check(len(new) == 1 and new[0][0] == "/turn" and new[0][1]["user"] == "old-u",
          f"an untagged legacy line replays to /turn, got {new}")

    # === 10. Recipe dispatch (0.17.1 step 6a) ===========================

    # Set up a fresh ctx pointed at the live fake for HTTP tests.
    _recipe_ctx = make_ctx(fake)
    _pre_hook = _recipe_ctx.hooks["pre_llm_call"][0]

    # 10a. empty recipe (default) → hook returns None or ''
    plugin._plugin_config["inject_recipe"] = "empty"
    ret = _pre_hook(user_message="q", turn_id="t-r-001", session_id="S-X",
                    model="m", platform="test", is_first_turn=True)
    check(ret is None or ret == "",
          f"10a empty recipe: hook must return None or '' (got {ret!r})")

    # 10b. unknown recipe name → warning logged, falls back to None/''
    plugin._plugin_config["inject_recipe"] = "nonexistent_recipe_xyz"
    ret = _pre_hook(user_message="q", turn_id="t-r-002", session_id="S-X",
                    model="m", platform="test", is_first_turn=True)
    check(ret is None or ret == "",
          f"10b unknown recipe: must return None or '' (got {ret!r})")

    # 10c. _INJECT_RECIPES dispatch dict is present and contains the two baselines
    check("empty" in plugin._INJECT_RECIPES,
          "10c _INJECT_RECIPES must contain 'empty'")
    check("last_session_titles" in plugin._INJECT_RECIPES,
          "10c _INJECT_RECIPES must contain 'last_session_titles'")

    # 10d. _recipe_empty: always returns ''
    check(plugin._recipe_empty({}, None) == "",
          "10d _recipe_empty must return ''")
    check(plugin._recipe_empty({"is_first_turn": True}, None) == "",
          "10d _recipe_empty must return '' even on first turn")

    # 10e. last_session_titles: not first turn → ''
    check(plugin._recipe_last_session_titles({"is_first_turn": False}, None) == "",
          "10e last_session_titles: not first turn → ''")

    # 10f. last_session_titles: first turn, daemon has titled sessions → block
    class _MockProviderWithSessions:
        """Fake provider whose _post returns timeline session items."""
        _socket_enable = False
        _auth_token = ""

        def _post(self, path, payload, timeout=5.0):
            check(path == "/memory/timeline",
                  f"10f expected /memory/timeline, got {path!r}")
            check(payload.get("granularity") == "session",
                  f"10f expected granularity=session, got {payload!r}")
            return {
                "items": [
                    {"guid": "g1", "name": "Alpha session",
                     "started_on": "2026-12-01", "episodes": 2, "snippet": ""},
                    {"guid": "g2", "name": "Beta session",
                     "started_on": "2026-12-02", "episodes": 0, "snippet": ""},
                    {"guid": "g3", "name": None,  # untitled — must be skipped
                     "started_on": "2026-12-03", "episodes": 0, "snippet": ""},
                ],
            }

    ret = plugin._recipe_last_session_titles(
        {"is_first_turn": True}, _MockProviderWithSessions()
    )
    check(isinstance(ret, str) and "Alpha session" in ret,
          f"10f Alpha session must appear in block (got {ret!r})")
    check("Beta session" in ret,
          f"10f Beta session must appear in block (got {ret!r})")
    check("None" not in ret and ret.count("- ") == 2,
          f"10f null-name session must be skipped, got {ret!r}")
    check(ret.startswith("Recent sessions:"),
          f"10f block must start with 'Recent sessions:', got {ret!r}")

    # 10g. last_session_titles: daemon down (_post returns None) → ''
    class _DeadProvider:
        def _post(self, path, payload, timeout=5.0):
            return None

    check(plugin._recipe_last_session_titles(
              {"is_first_turn": True}, _DeadProvider()) == "",
          "10g daemon down → ''")

    # 10h. last_session_titles: _post raises → '' (exception must not escape)
    class _BrokenProvider:
        def _post(self, path, payload, timeout=5.0):
            raise ConnectionError("refused")

    check(plugin._recipe_last_session_titles(
              {"is_first_turn": True}, _BrokenProvider()) == "",
          "10h _post exception must not escape (returns '')")

    # 10i. last_session_titles: items list is empty → ''
    class _EmptyProvider:
        def _post(self, path, payload, timeout=5.0):
            return {"items": []}

    check(plugin._recipe_last_session_titles(
              {"is_first_turn": True}, _EmptyProvider()) == "",
          "10i empty items → ''")

    # 10j. recipe exception inside a registered hook is caught → None/''
    _original_recipe = plugin._INJECT_RECIPES.get("empty")
    plugin._INJECT_RECIPES["empty"] = lambda kw, prov: 1 / 0  # always raises
    plugin._plugin_config["inject_recipe"] = "empty"
    ret = _pre_hook(user_message="q", turn_id="t-r-003", session_id="S-X",
                    model="m", platform="test", is_first_turn=True)
    check(ret is None or ret == "",
          f"10j recipe exception must return None/'' (got {ret!r})")
    plugin._INJECT_RECIPES["empty"] = _original_recipe  # restore

    # 10k. last_session_titles recipe fired through the hook on first turn.
    #      The fake daemon returns {message_id:1} (no "items" key) so the
    #      recipe gracefully returns '' — existing tests stay unaffected.
    plugin._plugin_config["inject_recipe"] = "last_session_titles"
    ret = _pre_hook(user_message="q", turn_id="t-r-004", session_id="S-X",
                    model="m", platform="test", is_first_turn=True)
    check(ret is None or ret == "",
          f"10k last_session_titles via hook + fake daemon (no items): "
          f"must return None/'' (got {ret!r})")

    # Restore default so the teardown / other tests are unaffected.
    plugin._plugin_config["inject_recipe"] = "empty"

    # === 11. _self_triggered guard for _boundary_on_compaction (0.17.1 step 7) ===

    # 11a. _self_triggered is a module attribute and is a threading.local.
    import threading as _threading
    check(hasattr(plugin, "_self_triggered"),
          "11a _self_triggered must be a module-level attribute of the plugin")
    check(isinstance(plugin._self_triggered, _threading.local),
          f"11a _self_triggered must be a threading.local, got {type(plugin._self_triggered)!r}")

    # Grab the compaction hook from a fresh ctx so the guard test is isolated.
    _guard_ctx = make_ctx(fake)
    _guard_hook = _guard_ctx.hooks.get("post_compaction", [])[0]

    # 11b. _self_triggered.flag = True → hook fires, returns immediately, NO POST.
    plugin._self_triggered.flag = True
    n = len(posts(LOG))
    _guard_hook(session_id="sess-guard", old_session_id="sess-guard-old", reason="manual")
    time.sleep(0.3)
    ck("11b _self_triggered=True suppresses all HTTP calls",
       len(posts(LOG)) == n,
       f"got {posts(LOG, n)}")

    # 11c. _self_triggered.flag = False → normal boundary POST fires as usual.
    plugin._self_triggered.flag = False
    n = len(posts(LOG))
    _guard_hook(session_id="sess-guard2", old_session_id="sess-guard2-old", reason="manual")
    ck("11c _self_triggered=False allows normal boundary POST",
       wait_posts(LOG, n + 1),
       f"got {posts(LOG, n)}")
    _new = posts(LOG, n)
    ck("11c boundary path is /session/sess-guard2-old/boundary",
       len(_new) == 1 and _new[0][0] == "/session/sess-guard2-old/boundary",
       f"got {_new}")

    # 11d. Flag unset (default getattr fallback) → also allows normal boundary.
    if hasattr(plugin._self_triggered, "flag"):
        del plugin._self_triggered.flag
    n = len(posts(LOG))
    _guard_hook(session_id="sess-guard3", old_session_id="sess-guard3-old", reason="manual")
    ck("11d unset flag (getattr default=False) → boundary POST fires",
       wait_posts(LOG, n + 1),
       f"got {posts(LOG, n)}")
    _new = posts(LOG, n)
    ck("11d boundary path is /session/sess-guard3-old/boundary",
       len(_new) == 1 and _new[0][0] == "/session/sess-guard3-old/boundary",
       f"got {_new}")

    # === 12. trigger_compaction() via gateway session.mutate (0.17.1 step 8) ===
    #
    # trigger_compaction() must:
    #   a. be callable at module level on the plugin.
    #   b. set _self_triggered.flag = True before calling session.mutate.
    #   c. call session.resume first (to get the CAS snapshot), then
    #      session.mutate with operation="compress" and the right payload.
    #   d. clear _self_triggered.flag after (finally), even on exception.
    #
    # The gateway seam is monkey-patched: plugin._get_gateway_connection is
    # replaced with a factory that returns a stub with a recording .call().

    # 12a. trigger_compaction and _get_gateway_connection are callable.
    ck("12a trigger_compaction is callable",
       callable(getattr(plugin, "trigger_compaction", None)),
       "plugin.trigger_compaction must exist and be callable")
    ck("12a _get_gateway_connection is callable",
       callable(getattr(plugin, "_get_gateway_connection", None)),
       "plugin._get_gateway_connection must exist and be callable")

    # 12b-d: stub gateway and check call order + flag lifecycle.
    _gw_calls = []              # [(method, kwargs)] in call order
    _flag_at_mutate = []        # [bool] value of flag when session.mutate is called

    class _StubGateway:
        def call(self, method, **kwargs):
            if method == "session.mutate":
                _flag_at_mutate.append(getattr(plugin._self_triggered, "flag", False))
            _gw_calls.append((method, kwargs))
            if method == "session.resume":
                return {"revision": 7, "execution_generation": 3}
            return {}

    _orig_get_gw = plugin._get_gateway_connection

    def _stub_get_gw():
        return _StubGateway()

    plugin._get_gateway_connection = _stub_get_gw
    try:
        plugin.trigger_compaction(session_id="S-9", focus="test")
    finally:
        plugin._get_gateway_connection = _orig_get_gw

    # 12b. session.resume was called first, then session.mutate.
    ck("12b two gateway calls made",
       len(_gw_calls) == 2,
       f"expected 2 calls, got {_gw_calls}")
    ck("12b first call is session.resume",
       _gw_calls[0][0] == "session.resume",
       f"first call was {_gw_calls[0][0]!r}")
    ck("12b session.resume carries session_id",
       _gw_calls[0][1].get("session_id") == "S-9",
       f"got {_gw_calls[0][1]}")
    ck("12b second call is session.mutate",
       _gw_calls[1][0] == "session.mutate",
       f"second call was {_gw_calls[1][0]!r}")

    # 12c. session.mutate carries correct operation, payload, and CAS fields.
    _mut_kw = _gw_calls[1][1]
    ck("12c session.mutate operation=compress",
       _mut_kw.get("operation") == "compress",
       f"operation={_mut_kw.get('operation')!r}")
    ck("12c session.mutate payload contains focus",
       _mut_kw.get("payload") == {"focus": "test"},
       f"payload={_mut_kw.get('payload')!r}")
    ck("12c session.mutate expected_revision from snapshot",
       _mut_kw.get("expected_revision") == 7,
       f"expected_revision={_mut_kw.get('expected_revision')!r}")
    ck("12c session.mutate expected_generation from snapshot",
       _mut_kw.get("expected_generation") == 3,
       f"expected_generation={_mut_kw.get('expected_generation')!r}")
    ck("12c session.mutate session_id propagated",
       _mut_kw.get("session_id") == "S-9",
       f"session_id={_mut_kw.get('session_id')!r}")
    ck("12c session.mutate request_id is a non-empty hex string",
       isinstance(_mut_kw.get("request_id"), str) and len(_mut_kw.get("request_id", "")) == 32,
       f"request_id={_mut_kw.get('request_id')!r}")

    # 12d. _self_triggered.flag was True during session.mutate, False after.
    ck("12d _self_triggered.flag was True during session.mutate",
       len(_flag_at_mutate) == 1 and _flag_at_mutate[0] is True,
       f"flag_at_mutate={_flag_at_mutate}")
    ck("12d _self_triggered.flag is False after trigger_compaction",
       getattr(plugin._self_triggered, "flag", False) is False,
       f"flag={getattr(plugin._self_triggered, 'flag', False)!r}")

    # 12e. Flag is cleared even when session.mutate raises (try/finally).
    _gw_calls_e = []
    _flag_raised = []

    class _RaisingGateway:
        def call(self, method, **kwargs):
            _gw_calls_e.append(method)
            if method == "session.resume":
                return {"revision": 1, "execution_generation": 0}
            if method == "session.mutate":
                _flag_raised.append(getattr(plugin._self_triggered, "flag", False))
                raise RuntimeError("simulated mutate failure")
            return {}

    plugin._get_gateway_connection = lambda: _RaisingGateway()
    try:
        _raised = False
        try:
            plugin.trigger_compaction(session_id="S-9-err", focus=None)
        except RuntimeError:
            _raised = True
    finally:
        plugin._get_gateway_connection = _orig_get_gw

    ck("12e exception propagated from session.mutate",
       _raised,
       "RuntimeError should propagate out of trigger_compaction")
    ck("12e flag was True during the failing mutate call",
       len(_flag_raised) == 1 and _flag_raised[0] is True,
       f"flag_raised={_flag_raised}")
    ck("12e _self_triggered.flag is False after exception",
       getattr(plugin._self_triggered, "flag", False) is False,
       f"flag={getattr(plugin._self_triggered, 'flag', False)!r}")

    # 12f. No-focus call → empty payload dict passed to session.mutate.
    _gw_calls_f = []

    class _NoFocusGateway:
        def call(self, method, **kwargs):
            _gw_calls_f.append((method, kwargs))
            if method == "session.resume":
                return {"revision": 2, "execution_generation": 1}
            return {}

    plugin._get_gateway_connection = lambda: _NoFocusGateway()
    try:
        plugin.trigger_compaction(session_id="S-9-nf")
    finally:
        plugin._get_gateway_connection = _orig_get_gw

    _mut_f = next((kw for m, kw in _gw_calls_f if m == "session.mutate"), None)
    ck("12f no-focus call: payload is empty dict",
       _mut_f is not None and _mut_f.get("payload") == {},
       f"payload={_mut_f.get('payload') if _mut_f else '(no mutate call)'!r}")

finally:
    fake.stop()

print("OK")
