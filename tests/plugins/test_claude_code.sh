#!/bin/bash
# test_claude_code.sh — X59: Claude Code two-hook per-message capture.
#
# Runs entirely under HOME=$(mktemp -d): a seeded ~/.claude/settings.json
# holding a FOREIGN Stop hook plus the OLD Ragger Stop entry, a stub ragger
# binary, and tests/plugins/fake_ragger.py as the daemon. The live HOME and
# the live daemon are never touched.
#
# Checks:
#  * installer twice → exactly one Ragger UserPromptSubmit and one Ragger
#    Stop entry (plus a PreCompact/manual boundary entry), foreign hook
#    intact, old Stop entry gone, old script deleted, dated backup exists;
#  * piping sample payloads into the installed script (fake running) →
#    correct /message POSTs (roles, text, source_id, session_guid, agent),
#    empty stdout, exit 0;
#  * Stop with stop_hook_active=true or empty last_assistant_message → no POST;
#  * boundary mode → POST /session/<id>/boundary;
#  * fake down → exit 0, empty stdout;
#  * --uninstall → only the foreign hook remains, script removed.
set -u

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
INSTALLER="$REPO/scripts/install-claude-code.sh"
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

NEW_SCRIPT="$HOME/.ragger/hooks/claude-code-capture-message.sh"
OLD_SCRIPT="$HOME/.ragger/hooks/claude-code-capture-turn.sh"
SETTINGS="$HOME/.claude/settings.json"
LOG="$FAKE_HOME/requests.jsonl"

# --- seed: stub ragger binary, old hook script, settings.json -------------
mkdir -p "$HOME/.local/bin" "$HOME/.claude" "$HOME/.ragger/hooks"
printf '#!/bin/sh\nexit 0\n' > "$HOME/.local/bin/ragger"
chmod 0755 "$HOME/.local/bin/ragger"
printf '#!/bin/bash\n# old ragger stop hook\necho obsolete\n' > "$OLD_SCRIPT"
chmod 0755 "$OLD_SCRIPT"

python3 - "$SETTINGS" "$OLD_SCRIPT" <<'PYEOF'
import json, sys
settings, old = sys.argv[1], sys.argv[2]
data = {"hooks": {"Stop": [
    {"matcher": "", "hooks": [{"type": "command", "command": "echo foreign-hook"}]},
    {"matcher": "", "hooks": [{"type": "command", "command": old}]},
]}}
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

# --- 1. installer twice: idempotent wiring, migration of the old entry ----
bash "$INSTALLER" >/dev/null || fail "installer run 1 failed"
bash "$INSTALLER" >/dev/null || fail "installer run 2 failed"

python3 - "$SETTINGS" "$NEW_SCRIPT" "$OLD_SCRIPT" <<'PYEOF'
import glob, json, os, sys
settings, new, old = sys.argv[1], sys.argv[2], sys.argv[3]
data = json.load(open(settings))
hooks = data.get("hooks", {})

def ragger_cmds(event):
    return [h.get("command", "")
            for e in hooks.get(event, []) for h in e.get("hooks", [])
            if new in h.get("command", "")]

assert len(ragger_cmds("UserPromptSubmit")) == 1, \
    f"exactly one Ragger UserPromptSubmit entry, got {ragger_cmds('UserPromptSubmit')}"
assert len(ragger_cmds("Stop")) == 1, \
    f"exactly one Ragger Stop entry, got {ragger_cmds('Stop')}"
pc = ragger_cmds("PreCompact")
assert len(pc) == 1, f"exactly one Ragger PreCompact entry, got {pc}"
assert any(e.get("matcher") == "manual" for e in hooks.get("PreCompact", [])
           for h in e.get("hooks", []) if new in h.get("command", "")), \
    "the Ragger PreCompact entry must use matcher 'manual'"
foreign = [h.get("command", "")
           for e in hooks.get("Stop", []) for h in e.get("hooks", [])
           if h.get("command", "") == "echo foreign-hook"]
assert len(foreign) == 1, f"foreign Stop hook must survive, got {foreign}"
stale = [h.get("command", "") for ev in hooks.values() for e in ev
         for h in e.get("hooks", []) if old in h.get("command", "")]
assert not stale, f"old Stop entry must be gone, got {stale}"
assert not os.path.exists(old), "old hook script must be deleted"
assert os.path.isfile(new) and os.access(new, os.X_OK), "new hook script must exist, executable"
baks = glob.glob(settings + ".bak-*")
assert baks, "a dated settings.json backup must exist"
PYEOF
[ $? -eq 0 ] || fail "installer wiring checks failed"

# --- 2. capture: user + assistant payloads → 2 POSTs, right fields --------
PORT="$(free_port)"
start_fake "$PORT"
export RAGGER_URL="http://127.0.0.1:$PORT"

out="$(printf '%s' '{"session_id":"sess-cc","prompt":"hello ragger","prompt_id":"p-42"}' | "$NEW_SCRIPT" user)"
rc=$?
[ "$rc" -eq 0 ] || fail "user hook must exit 0, got $rc"
[ -z "$out" ] || fail "user hook must print nothing, got: $out"

out="$(printf '%s' '{"session_id":"sess-cc","last_assistant_message":"hi back","stop_hook_active":false}' | "$NEW_SCRIPT" assistant)"
rc=$?
[ "$rc" -eq 0 ] || fail "assistant hook must exit 0, got $rc"
[ -z "$out" ] || fail "assistant hook must print nothing, got: $out"

wait_posts 2
python3 - "$LOG" <<'PYEOF'
import json, sys
posts = [json.loads(l) for l in open(sys.argv[1]) if json.loads(l)["method"] == "POST"]
assert len(posts) == 2, f"expected exactly 2 POSTs, got {len(posts)}"
u, a = (json.loads(p["body"]) for p in posts)
assert posts[0]["path"] == "/message" and posts[1]["path"] == "/message", \
    f"both POSTs to /message, got {posts[0]['path']}, {posts[1]['path']}"
assert u["role"] == "user" and u["text"] == "hello ragger", f"user msg: {u}"
assert a["role"] == "assistant" and a["text"] == "hi back", f"asst msg: {a}"
assert u["session_guid"] == a["session_guid"] == "sess-cc", "session_guid from .session_id"
assert u["agent"] == "claude-code" and a["agent"] == "claude-code", "agent=claude-code"
assert u.get("source_id") == "p-42", f"source_id from .prompt_id, got {u.get('source_id')!r}"
assert "source_id" not in a, f"assistant message must not carry source_id: {a}"
assert isinstance(u["created_ms"], int) and isinstance(a["created_ms"], int), "created_ms int"
PYEOF
[ $? -eq 0 ] || fail "capture payload checks failed"

# --- 3. skip paths: stop_hook_active, empty assistant text ----------------
n="$(post_count)"
printf '%s' '{"session_id":"sess-cc","last_assistant_message":"dup","stop_hook_active":true}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-cc","last_assistant_message":"","stop_hook_active":false}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-cc","prompt":""}' | "$NEW_SCRIPT" user
sleep 0.5
[ "$(post_count)" -eq "$n" ] || fail "skipped hooks must POST nothing"

# --- 4. boundary mode: PreCompact(manual) → POST /session/<id>/boundary ---
printf '%s' '{"session_id":"sess-cc","trigger":"manual"}' | "$NEW_SCRIPT" boundary
rc=$?
[ "$rc" -eq 0 ] || fail "boundary hook must exit 0, got $rc"
wait_posts $((n + 1))
python3 - "$LOG" <<'PYEOF'
import json, sys
posts = [json.loads(l) for l in open(sys.argv[1]) if json.loads(l)["method"] == "POST"]
b = [p for p in posts if p["path"] == "/session/sess-cc/boundary"]
assert len(b) == 1, f"exactly one boundary POST expected, got {b}"
PYEOF
[ $? -eq 0 ] || fail "boundary POST check failed"

# --- 5. fake down: exit 0, empty stdout ------------------------------------
kill "$FAKE_PID" 2>/dev/null; wait "$FAKE_PID" 2>/dev/null; FAKE_PID=""
export RAGGER_URL="http://127.0.0.1:$(free_port)"   # nothing listens there
out="$(printf '%s' '{"session_id":"sess-cc","prompt":"daemon down","prompt_id":"p-9"}' | "$NEW_SCRIPT" user)"
rc=$?
[ "$rc" -eq 0 ] || fail "hook must exit 0 with the daemon down, got $rc"
[ -z "$out" ] || fail "hook must print nothing with the daemon down, got: $out"

# --- 6. uninstall: only the foreign hook remains ---------------------------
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
           for e in hooks.get("Stop", []) for h in e.get("hooks", [])
           if h.get("command", "") == "echo foreign-hook"]
assert len(foreign) == 1, f"foreign Stop hook must remain, got {foreign}"
assert not os.path.exists(new), "uninstall must delete the hook script"
PYEOF
[ $? -eq 0 ] || fail "uninstall checks failed"

echo "OK"
