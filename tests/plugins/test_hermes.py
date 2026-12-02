#!/usr/bin/env python3
"""X57: Hermes plugin per-message capture.

Runs under ~/.hermes/hermes-agent/venv/bin/python when present (re-execs
itself there); otherwise prints a skip message and exits 0 — the plugin's
host package must never be pip-installed by a test.

The plugin is imported with HOME pointed at a temp dir holding a fake
~/.ragger/token, and pointed at tests/plugins/fake_ragger.py (a stand-in
daemon). The live HOME and the live daemon are never touched.

Checks (X57):
  * on_turn_start posts nothing;
  * sync_turn posts exactly two /message POSTs — user then assistant, same
    session_guid, created_ms non-decreasing — and never /turn;
  * empty user text -> no user POST;
  * two provider instances interleaving sync_turn -> each POST carries its
    own instance's session id;
  * empty session_id -> two POSTs with session_guid "";
  * fake --fail: no exception escapes, 2 payloads land in the spool tagged
    with their path; after the fake recovers, replay posts them in order;
  * a legacy spool line (no path tag) still replays to /turn;
  * the pre_command boundary hook: /compress -> one
    POST /session/<id>/boundary; any other command -> nothing.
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
    def __init__(self, log_path, fail=False):
        self.port = free_port()
        self.log_path = log_path
        cmd = [sys.executable, str(FAKE), str(self.port), log_path]
        if fail:
            cmd.append("--fail")
        self.proc = subprocess.Popen(cmd)
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                with urllib.request.urlopen(
                        f"http://127.0.0.1:{self.port}/health", timeout=1.0):
                    return
            except urllib.error.HTTPError:
                return          # answered (even 500 in --fail mode) = up
            except Exception:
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
try:
    # --- 1. initialize + on_turn_start: zero POSTs ------------------------
    p = make_provider(fake, "sess-A")
    check(len(posts(LOG)) == 0, "initialize must not POST capture")
    p.on_turn_start(1, "hello", model="test-model")
    check(len(posts(LOG)) == 0, "on_turn_start must post nothing (X57 item 1)")

    # --- 2. sync_turn: exactly two /message POSTs, user then assistant ----
    p.sync_turn("hello", "hi there", session_id="sess-A")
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
    check(user.get("model") == "test-model", "model from on_turn_start flows through")
    check(isinstance(user["created_ms"], int) and isinstance(asst["created_ms"], int)
          and user["created_ms"] <= asst["created_ms"],
          f"created_ms must be non-decreasing ints: {user['created_ms']}, {asst['created_ms']}")
    check(user["created_ms"] == p._turn_started * 1000,
          "user created_ms is the on_turn_start arrival time (ms)")
    check(all(path != "/turn" for path, _ in got), "no /turn on the live path")

    # --- 3. empty user text: no user POST ---------------------------------
    n = len(posts(LOG))
    p.sync_turn("", "only reply", session_id="sess-A")
    new = posts(LOG, n)
    check(len(new) == 1 and new[0][1]["role"] == "assistant",
          f"empty user text must skip only the user POST, got {new}")

    # --- 4. two instances interleaving keep their own session ids ---------
    pA = make_provider(fake, "S-A")
    pB = make_provider(fake, "S-B")
    n = len(posts(LOG))
    pA.sync_turn("ua", "aa", session_id="S-A")
    pB.sync_turn("ub", "ab", session_id="S-B")
    pA.sync_turn("ua2", "aa2", session_id="S-A")
    pB.sync_turn("ub2", "ab2", session_id="S-B")
    new = posts(LOG, n)
    check(len(new) == 8, f"4 turns x 2 messages = 8 POSTs, got {len(new)}")
    for path, body in new:
        expect = {"ua": "S-A", "aa": "S-A", "ua2": "S-A", "aa2": "S-A",
                  "ub": "S-B", "ab": "S-B", "ub2": "S-B", "ab2": "S-B"}[body["text"]]
        check(body["session_guid"] == expect,
              f"text {body['text']!r} must carry {expect!r}, got {body['session_guid']!r}")

    # --- 5. empty session_id: still posts, session_guid "" ----------------
    n = len(posts(LOG))
    p.sync_turn("u9", "a9", session_id="")
    new = posts(LOG, n)
    check(len(new) == 2 and all(b["session_guid"] == "" for _, b in new),
          f"empty session_id -> 2 POSTs with session_guid '', got {new}")

    # --- 6. boundary hook: pre_command /compress -> one boundary POST -----
    class FakeCtx:
        def __init__(self):
            self.hooks = {}
            self.provider = None

        def register_memory_provider(self, provider):
            self.provider = provider

        def register_hook(self, name, cb):
            self.hooks.setdefault(name, []).append(cb)

    ctx = FakeCtx()
    plugin.register(ctx)
    # register() builds its own provider; point it at the fake like the others.
    reg = ctx.provider
    reg._flags_warned = True
    reg._socket_enable = False
    reg._base_url = f"http://127.0.0.1:{fake.port}"
    pre = ctx.hooks.get("pre_command", [])
    check(len(pre) == 1, f"register() must register one pre_command hook, got {len(pre)}")
    n = len(posts(LOG))
    pre[0](command="help", session_key="sess-A")
    check(len(posts(LOG)) == n, "a non-compress command must send nothing")
    pre[0](command="compress", session_key="sess-A")
    new = posts(LOG, n)
    check(len(new) == 1 and new[0][0] == "/session/sess-A/boundary",
          f"/compress must POST exactly one boundary, got {new}")

    # --- 7. fake --fail: no exception, 2 payloads spool -------------------
    fake.stop()
    fake = Fake(LOG, fail=True)
    pF = make_provider(fake, "S-F")
    try:
        pF.sync_turn("spool-me", "reply-me", session_id="S-F")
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
finally:
    fake.stop()

print("OK")
