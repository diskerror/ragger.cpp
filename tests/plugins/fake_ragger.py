#!/usr/bin/env python3
"""fake_ragger.py — a minimal stand-in for the Ragger daemon (X54).

Used by the plugin tests in tests/plugins/ (run via scripts/test-plugins.sh)
so no test ever needs — or may touch — a real Ragger install.

Usage:
    fake_ragger.py <port> <log-file> [--fail] [--delay <seconds>]

Accepts any request on 127.0.0.1:<port>. For every request it appends ONE
JSON line {"method", "path", "body"} to <log-file>, then answers
{"message_id": 1} with status 200. With --fail every request instead answers
500 (the plugin-robustness failure path). With --delay <seconds> it logs the
request first, then sleeps that many seconds before answering — used to prove
a fire-and-forget caller does not block on a slow daemon (X71).
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def main() -> None:
    if len(sys.argv) < 3:
        print(__doc__, file=sys.stderr)
        sys.exit(2)
    port = int(sys.argv[1])
    log_path = sys.argv[2]
    fail = "--fail" in sys.argv[3:]
    delay = 0.0
    argv = sys.argv[3:]
    if "--delay" in argv:
        delay = float(argv[argv.index("--delay") + 1])
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        def _handle(self) -> None:
            length = int(self.headers.get("Content-Length", 0) or 0)
            body = self.rfile.read(length).decode("utf-8", "replace") if length else ""
            with lock:
                with open(log_path, "a", encoding="utf-8") as f:
                    f.write(json.dumps({"method": self.command,
                                        "path": self.path,
                                        "body": body}) + "\n")
            if delay:
                time.sleep(delay)
            status = 500 if fail else 200
            payload = b'{"error": "fake ragger failure"}' if fail else b'{"message_id": 1}'
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def do_GET(self) -> None:   # noqa: N802
            self._handle()

        def do_POST(self) -> None:  # noqa: N802
            self._handle()

        def log_message(self, format, *args) -> None:  # noqa: A002 — keep test output clean
            pass

    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()


if __name__ == "__main__":
    main()
