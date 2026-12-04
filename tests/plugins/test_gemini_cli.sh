#!/bin/bash
# test_gemini_cli.sh — X60: Gemini CLI hook script + installer.
#
# Runs entirely under HOME=$(mktemp -d): a seeded ~/.gemini/settings.json
# holding a FOREIGN BeforeAgent hook and a FOREIGN mcpServers entry, a stub
# ragger binary, and tests/plugins/fake_ragger.py as the daemon. The live HOME
# and the live daemon are never touched.
#
# Checks (same shape as X59):
#  * installer twice → exactly one Ragger BeforeAgent, AfterAgent,
#    PreCompress(matcher 'manual') and SessionEnd(matcher 'clear') entry,
#    foreign BeforeAgent hook intact, foreign MCP server intact, dated backup
#    exists, script executable;
#  * piping sample payloads into the installed script (fake running) →
#    correct /message POSTs (roles, text, session_guid, agent=gemini-cli,
#    created_ms derived from the payload timestamp), no source_id, empty
#    stdout, exit 0;
#  * AfterAgent with stop_hook_active=true or empty prompt_response, and an
#    empty BeforeAgent prompt → no POST;
#  * boundary mode → POST /session/<id>/boundary;
#  * fake down → exit 0, empty stdout;
#  * --uninstall → only the foreign hook + foreign MCP server remain, script
#    removed.
set -u

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
INSTALLER="$REPO/scripts/install-gemini-cli.sh"
FAKE="$REPO/tests/plugins/fake_ragger.py"

FAKE_HOME="$(mktemp -d)"
export HOME="$FAKE_HOME"
FAKE_PID=""

cleanup() {
    [ -n "$FAKE_PID" ] && kill "$FAKE_PID" 2>/dev/null
    rm -rf "$FAKE_HOME"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

NEW_SCRIPT="$HOME/.ragger/hooks/gemini-capture-message.sh"
SETTINGS="$HOME/.gemini/settings.json"
LOG="$FAKE_HOME/requests.jsonl"

# --- seed: stub ragger binary, settings.json with foreign hook + MCP --------
mkdir -p "$HOME/.local/bin" "$HOME/.gemini" "$HOME/.ragger/hooks"
printf '#!/bin/sh\nexit 0\n' > "$HOME/.local/bin/ragger"
chmod 0755 "$HOME/.local/bin/ragger"

python3 - "$SETTINGS" <<'PYEOF'
import json, sys
settings = sys.argv[1]
data = {
    "mcpServers": {"foreign": {"command": "echo", "args": ["foreign-mcp"]}},
    "hooks": {"BeforeAgent": [
        {"matcher": "", "hooks": [{"type": "command", "command": "echo foreign-hook"}]},
    ]},
}
with open(settings, "w") as f:
    json.dump(data, f, indent=2)
PYEOF

free_port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'; }

start_fake() {  # start_fake <port> [extra args...]
    local port="$1"; shift
    python3 "$FAKE" "$port" "$LOG" "$@" &
    FAKE_PID=$!
    for _ in $(seq 1 100); do
        curl -s --max-time 1 "http://127.0.0.1:$port/health" >/dev/null 2>&1 && return 0
        sleep 0.05
    done
    fail "fake_ragger.py did not start"
}

post_count() { python3 -c 'import json,sys; print(sum(1 for l in open(sys.argv[1]) if json.loads(l)["method"]=="POST"))' "$LOG" 2>/dev/null || echo 0; }

wait_posts() {  # wait_posts <expected-min-count>
    local want="$1" n=0
    for _ in $(seq 1 100); do
        n="$(post_count)"
        [ "$n" -ge "$want" ] && return 0
        sleep 0.05
    done
    fail "expected >= $want POSTs, got $n"
}

# --- 1. installer twice: idempotent wiring, foreign entries kept ------------
bash "$INSTALLER" >/dev/null || fail "installer run 1 failed"
bash "$INSTALLER" >/dev/null || fail "installer run 2 failed"

python3 - "$SETTINGS" "$NEW_SCRIPT" <<'PYEOF'
import glob, json, os, sys
settings, new = sys.argv[1], sys.argv[2]
data = json.load(open(settings))
hooks = data.get("hooks", {})

def ragger_cmds(event):
    return [h.get("command", "")
            for e in hooks.get(event, []) for h in e.get("hooks", [])
            if new in h.get("command", "")]

assert len(ragger_cmds("BeforeAgent")) == 1, \
    f"exactly one Ragger BeforeAgent entry, got {ragger_cmds('BeforeAgent')}"
assert len(ragger_cmds("AfterAgent")) == 1, \
    f"exactly one Ragger AfterAgent entry, got {ragger_cmds('AfterAgent')}"
pc = ragger_cmds("PreCompress")
assert len(pc) == 1, f"exactly one Ragger PreCompress entry, got {pc}"
assert any(e.get("matcher") == "manual" for e in hooks.get("PreCompress", [])
           for h in e.get("hooks", []) if new in h.get("command", "")), \
    "the Ragger PreCompress entry must use matcher 'manual'"

# X71: SessionEnd wired to boundary with matcher 'clear' (excludes exit/logout).
se = ragger_cmds("SessionEnd")
assert len(se) == 1, f"exactly one Ragger SessionEnd entry, got {se}"
assert any(e.get("matcher") == "clear" for e in hooks.get("SessionEnd", [])
           for h in e.get("hooks", []) if new in h.get("command", "")), \
    "the Ragger SessionEnd entry must use matcher 'clear'"

# foreign BeforeAgent hook survives
foreign = [h.get("command", "")
           for e in hooks.get("BeforeAgent", []) for h in e.get("hooks", [])
           if h.get("command", "") == "echo foreign-hook"]
assert len(foreign) == 1, f"foreign BeforeAgent hook must survive, got {foreign}"

# foreign MCP server survives, ragger MCP registered
servers = data.get("mcpServers", {})
assert "foreign" in servers, f"foreign mcpServers entry must survive, got {list(servers)}"
assert "ragger" in servers, f"ragger MCP server must be registered, got {list(servers)}"
assert servers["ragger"].get("args") == ["mcp"], f"ragger MCP args, got {servers['ragger']}"

assert os.path.isfile(new) and os.access(new, os.X_OK), "new hook script must exist, executable"
baks = glob.glob(settings + ".bak-*")
assert baks, "a dated settings.json backup must exist"
PYEOF
[ $? -eq 0 ] || fail "installer wiring checks failed"

# --- 2. capture: user + assistant payloads → 2 POSTs, right fields ----------
PORT="$(free_port)"
start_fake "$PORT"
export RAGGER_URL="http://127.0.0.1:$PORT"

# A fixed ISO timestamp so created_ms is deterministic.
TS="2026-01-15T10:30:00.000Z"

out="$(printf '%s' "{\"session_id\":\"sess-gem\",\"prompt\":\"hello ragger\",\"timestamp\":\"$TS\"}" | "$NEW_SCRIPT" user)"
rc=$?
[ "$rc" -eq 0 ] || fail "user hook must exit 0, got $rc"
[ -z "$out" ] || fail "user hook must print nothing, got: $out"

out="$(printf '%s' "{\"session_id\":\"sess-gem\",\"prompt\":\"hello ragger\",\"prompt_response\":\"hi back\",\"stop_hook_active\":false,\"timestamp\":\"$TS\"}" | "$NEW_SCRIPT" assistant)"
rc=$?
[ "$rc" -eq 0 ] || fail "assistant hook must exit 0, got $rc"
[ -z "$out" ] || fail "assistant hook must print nothing, got: $out"

wait_posts 2
python3 - "$LOG" "$TS" <<'PYEOF'
import datetime, json, sys
log, ts = sys.argv[1], sys.argv[2]
posts = [json.loads(l) for l in open(log) if json.loads(l)["method"] == "POST"]
assert len(posts) == 2, f"expected exactly 2 POSTs, got {len(posts)}"
u, a = (json.loads(p["body"]) for p in posts)
assert posts[0]["path"] == "/message" and posts[1]["path"] == "/message", \
    f"both POSTs to /message, got {posts[0]['path']}, {posts[1]['path']}"
assert u["role"] == "user" and u["text"] == "hello ragger", f"user msg: {u}"
assert a["role"] == "assistant" and a["text"] == "hi back", f"asst msg: {a}"
assert u["session_guid"] == a["session_guid"] == "sess-gem", "session_guid from .session_id"
assert u["agent"] == "gemini-cli" and a["agent"] == "gemini-cli", "agent=gemini-cli"
assert "source_id" not in u, f"user message must not carry source_id: {u}"
assert "source_id" not in a, f"assistant message must not carry source_id: {a}"
# created_ms derived from the payload ISO timestamp (not wall clock).
s = ts[:-1] + "+00:00" if ts.endswith("Z") else ts
expected = int(datetime.datetime.fromisoformat(s).timestamp() * 1000)
assert u["created_ms"] == expected, f"user created_ms from timestamp: {u['created_ms']} != {expected}"
assert a["created_ms"] == expected, f"asst created_ms from timestamp: {a['created_ms']} != {expected}"
PYEOF
[ $? -eq 0 ] || fail "capture payload checks failed"

# --- 3. skip paths: stop_hook_active, empty assistant text, empty prompt ----
n="$(post_count)"
printf '%s' '{"session_id":"sess-gem","prompt_response":"dup","stop_hook_active":true}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-gem","prompt_response":"","stop_hook_active":false}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-gem","prompt":""}' | "$NEW_SCRIPT" user
sleep 0.5
[ "$(post_count)" -eq "$n" ] || fail "skipped hooks must POST nothing"

# --- 4. boundary mode: PreCompress(manual) → POST /session/<id>/boundary ----
printf '%s' '{"session_id":"sess-gem","trigger":"manual"}' | "$NEW_SCRIPT" boundary
rc=$?
[ "$rc" -eq 0 ] || fail "boundary hook must exit 0, got $rc"
wait_posts $((n + 1))
python3 - "$LOG" <<'PYEOF'
import json, sys
posts = [json.loads(l) for l in open(sys.argv[1]) if json.loads(l)["method"] == "POST"]
b = [p for p in posts if p["path"] == "/session/sess-gem/boundary"]
assert len(b) == 1, f"exactly one boundary POST expected, got {b}"
PYEOF
[ $? -eq 0 ] || fail "boundary POST check failed"

# --- 5. fake down: exit 0, empty stdout --------------------------------------
kill "$FAKE_PID" 2>/dev/null; wait "$FAKE_PID" 2>/dev/null; FAKE_PID=""
export RAGGER_URL="http://127.0.0.1:$(free_port)"   # nothing listens there
out="$(printf '%s' '{"session_id":"sess-gem","prompt":"daemon down"}' | "$NEW_SCRIPT" user)"
rc=$?
[ "$rc" -eq 0 ] || fail "hook must exit 0 with the daemon down, got $rc"
[ -z "$out" ] || fail "hook must print nothing with the daemon down, got: $out"

# --- 6. uninstall: only foreign hook + foreign MCP remain --------------------
bash "$INSTALLER" --uninstall >/dev/null || fail "uninstall failed"
python3 - "$SETTINGS" "$NEW_SCRIPT" <<'PYEOF'
import json, os, sys
settings, new = sys.argv[1], sys.argv[2]
data = json.load(open(settings))
hooks = data.get("hooks", {})
ragger = [h.get("command", "") for ev in hooks.values() for e in ev
          for h in e.get("hooks", []) if new in h.get("command", "")]
assert not ragger, f"uninstall must remove all Ragger entries, got {ragger}"
foreign = [h.get("command", "")
           for e in hooks.get("BeforeAgent", []) for h in e.get("hooks", [])
           if h.get("command", "") == "echo foreign-hook"]
assert len(foreign) == 1, f"foreign BeforeAgent hook must remain, got {foreign}"
servers = data.get("mcpServers", {})
assert "foreign" in servers, f"foreign MCP server must remain, got {list(servers)}"
assert "ragger" not in servers, f"uninstall must remove ragger MCP, got {list(servers)}"
assert not os.path.exists(new), "uninstall must delete the hook script"
PYEOF
[ $? -eq 0 ] || fail "uninstall checks failed"

echo "OK"
