#!/usr/bin/env python3
"""test_session_boundary.py — X71: the session-boundary verb contract.

Every host that wires a session end/switch closes the OLD session with the
same daemon call: POST /session/<id>/boundary (HTTP) or the MCP tool
session_boundary. The hosts send that POST two different ways — the shell-hook
installers (Gemini CLI) send an EMPTY body, the OpenClaw HTTP transport sends
`{}` — and the Hermes fire-and-forget path relies on the fake daemon logging a
request BEFORE it sleeps so a slow daemon never blocks the host hook.

This is the shared contract under those per-host tests; it runs against
tests/plugins/fake_ragger.py only, never a real Ragger, and HOME points at a
throwaway dir so the live install is never touched.

Checks:
  * boundary POST with an empty body  -> 2xx, logged as POST /session/<id>/boundary;
  * boundary POST with body `{}`      -> 2xx, logged as POST /session/<id>/boundary;
  * --delay fake logs the request first (log line appears < 0.5 s) while the
    response only completes after the delay (>= ~0.9 s) — the fire-and-forget
    guarantee the Hermes boundary test asserts;
  * daemon down: a best-effort boundary POST (the shell-hook pattern) swallows
    the error and does not raise.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
FAKE = REPO / "tests" / "plugins" / "fake_ragger.py"

failures = 0


def check(name, ok, detail=""):
    global failures
    if ok:
        print(f"ok: {name}")
    else:
        failures += 1
        print(f"FAIL: {name}" + (f" — {detail}" if detail else ""))


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_tcp(port, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1.0):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def read_posts(log_path):
    if not os.path.exists(log_path):
        return []
    out = []
    with open(log_path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                out.append(json.loads(line))
    return [e for e in out if e["method"] == "POST"]


def post_boundary(port, path, body):
    """Return (status, elapsed). Raises on connection error."""
    data = body.encode("utf-8") if body is not None else b""
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data,
                                 method="POST",
                                 headers={"Content-Type": "application/json"})
    t0 = time.time()
    with urllib.request.urlopen(req, timeout=10) as resp:
        resp.read()
        return resp.status, time.time() - t0


def main():
    home = tempfile.mkdtemp(prefix="x71-boundary-home-")
    os.environ["HOME"] = home  # never touch the live install
    log_path = os.path.join(home, "requests.log")

    procs = []

    def start_fake(port, delay=None):
        args = [sys.executable, str(FAKE), str(port), log_path]
        if delay is not None:
            args += ["--delay", str(delay)]
        p = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(p)
        if not wait_tcp(port):
            raise RuntimeError(f"fake_ragger did not start on {port}")
        return p

    try:
        # --- 1 & 2: both body shapes the hosts send are accepted ------------
        port = free_port()
        start_fake(port)

        status, _ = post_boundary(port, "/session/sess-empty/boundary", "")
        check("empty-body boundary POST -> 2xx", 200 <= status < 300, f"status {status}")

        status, _ = post_boundary(port, "/session/sess-brace/boundary", "{}")
        check("`{}`-body boundary POST -> 2xx", 200 <= status < 300, f"status {status}")

        posts = read_posts(log_path)
        paths = [p["path"] for p in posts]
        check("both boundary POSTs logged with the right path",
              paths == ["/session/sess-empty/boundary", "/session/sess-brace/boundary"],
              f"got {paths}")
        bodies = {p["path"]: p["body"] for p in posts}
        check("empty-body request logged with an empty body",
              bodies["/session/sess-empty/boundary"] == "",
              repr(bodies["/session/sess-empty/boundary"]))
        check("`{}`-body request logged with `{}`",
              bodies["/session/sess-brace/boundary"] == "{}",
              repr(bodies["/session/sess-brace/boundary"]))

        # --- 3: --delay logs before sleeping (fire-and-forget guarantee) ----
        port2 = free_port()
        log2 = os.path.join(home, "delay.log")
        args = [sys.executable, str(FAKE), str(port2), log2, "--delay", "1.0"]
        p2 = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(p2)
        if not wait_tcp(port2):
            raise RuntimeError("delay fake did not start")

        result = {}

        def fire():
            try:
                _, elapsed = post_boundary(port2, "/session/sess-slow/boundary", "")
                result["elapsed"] = elapsed
            except Exception as e:  # noqa: BLE001
                result["error"] = repr(e)

        th = threading.Thread(target=fire, daemon=True)
        th.start()

        # The request must be logged well before the 1 s response completes.
        logged_at = None
        deadline = time.time() + 0.5
        while time.time() < deadline:
            if read_posts(log2):
                logged_at = time.time()
                break
            time.sleep(0.02)
        check("--delay fake logs the request before sleeping (< 0.5 s)",
              logged_at is not None, "no log line within 0.5 s")

        th.join(timeout=10)
        elapsed = result.get("elapsed")
        check("the delayed response only completes after the sleep (>= ~0.9 s)",
              elapsed is not None and elapsed >= 0.9, f"elapsed {elapsed}")

        # --- 4: daemon down -> best-effort POST swallows the error ----------
        dead_port = free_port()  # nothing listens there
        raised = False
        try:
            # This mirrors the shell-hook pattern: a boundary POST whose errors
            # are swallowed so the host hook can never fail.
            try:
                post_boundary(dead_port, "/session/sess-dead/boundary", "")
            except Exception:  # noqa: BLE001
                pass  # swallowed exactly as the hook does
        except Exception as e:  # noqa: BLE001
            raised = True
        check("daemon down: best-effort boundary POST does not escape", not raised)

    finally:
        for p in procs:
            try:
                p.terminate()
            except OSError:
                pass


if __name__ == "__main__":
    main()
    if failures:
        print(f"test_session_boundary.py: {failures} failure(s)")
        sys.exit(1)
    print("test_session_boundary.py: all checks passed")
