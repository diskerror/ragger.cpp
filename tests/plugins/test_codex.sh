#!/bin/bash
# test_codex.sh — X63: Codex CLI hook script + installer.
#
# Runs entirely under HOME=$(mktemp -d) with CODEX_HOME inside it: a seeded
# $CODEX_HOME/hooks.json holding a FOREIGN UserPromptSubmit hook, a seeded
# config.toml holding a foreign [mcp_servers.foreign] table and a top-level
# key, a stub ragger binary, and tests/plugins/fake_ragger.py as the daemon.
# The live HOME, the live CODEX_HOME and the live daemon are never touched.
#
# Checks (same shape as X59/X60):
#  * installer twice → exactly one Ragger UserPromptSubmit, Stop and
#    PreCompact(matcher 'manual') entry in hooks.json, foreign hook intact,
#    config.toml has exactly one [mcp_servers.ragger] block, foreign MCP and
#    foreign top-level keys intact, config.toml unchanged by run 2,
#    NO [hooks.state] anywhere, dated backups exist, script executable;
#  * piping sample payloads into the installed script (fake running) →
#    correct /message POSTs (roles, text, session_guid, agent=codex, model,
#    user source_id = .turn_id), stdout empty (the accepted no-op per
#    events/stop.rs:267 / events/user_prompt_submit.rs:159), exit 0;
#  * Stop with stop_hook_active=true, null/empty last_assistant_message, and
#    an empty UserPromptSubmit prompt → no POST;
#  * boundary mode → POST /session/<id>/boundary;
#  * fake down → exit 0, empty stdout;
#  * --uninstall → only the foreign hook remains in hooks.json, the
#    [mcp_servers.ragger] block is gone, foreign MCP + top-level keys remain,
#    still no [hooks.state], script removed.
set -u

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
INSTALLER="$REPO/scripts/install-codex.sh"
FAKE="$REPO/tests/plugins/fake_ragger.py"

FAKE_HOME="$(mktemp -d)"
export HOME="$FAKE_HOME"
export CODEX_HOME="$FAKE_HOME/.codex"
FAKE_PID=""

cleanup() {
    [ -n "$FAKE_PID" ] && kill "$FAKE_PID" 2>/dev/null
    rm -rf "$FAKE_HOME"
}
trap cleanup EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

NEW_SCRIPT="$HOME/.ragger/hooks/codex-capture-message.sh"
HOOKS_JSON="$CODEX_HOME/hooks.json"
CONFIG_TOML="$CODEX_HOME/config.toml"
LOG="$FAKE_HOME/requests.jsonl"

# --- seed: stub ragger binary, hooks.json with a foreign hook, config.toml ---
mkdir -p "$HOME/.local/bin" "$CODEX_HOME" "$HOME/.ragger/hooks"
printf '#!/bin/sh\nexit 0\n' > "$HOME/.local/bin/ragger"
chmod 0755 "$HOME/.local/bin/ragger"

python3 - "$HOOKS_JSON" "$CONFIG_TOML" <<'PYEOF'
import json, sys
hooks_json, config_toml = sys.argv[1], sys.argv[2]
data = {
    "hooks": {"UserPromptSubmit": [
        {"hooks": [{"type": "command", "command": "echo foreign-hook"}]},
    ]},
}
with open(hooks_json, "w") as f:
    json.dump(data, f, indent=2)
with open(config_toml, "w") as f:
    f.write('model = "gpt-5-codex"\n\n[mcp_servers.foreign]\ncommand = "echo"\nargs = ["foreign-mcp"]\n')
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
TOML_AFTER_1="$(cat "$CONFIG_TOML")"
bash "$INSTALLER" >/dev/null || fail "installer run 2 failed"

python3 - "$HOOKS_JSON" "$CONFIG_TOML" "$NEW_SCRIPT" <<'PYEOF'
import glob, json, os, re, sys
hooks_json, config_toml, new = sys.argv[1], sys.argv[2], sys.argv[3]
data = json.load(open(hooks_json))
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

# foreign UserPromptSubmit hook survives
foreign = [h.get("command", "")
           for e in hooks.get("UserPromptSubmit", []) for h in e.get("hooks", [])
           if h.get("command", "") == "echo foreign-hook"]
assert len(foreign) == 1, f"foreign UserPromptSubmit hook must survive, got {foreign}"

# hooks.json must never carry trust state
assert "state" not in hooks, f"installer must not write hooks.state: {list(hooks)}"

toml = open(config_toml).read()
# exactly one [mcp_servers.ragger] block, added once across two installs
assert len(re.findall(r"(?m)^\s*\[\s*mcp_servers\.ragger\s*\]", toml)) == 1, \
    "exactly one [mcp_servers.ragger] block expected"
m = re.search(r'(?m)^command = "(.+)"$', toml.split("[mcp_servers.ragger]")[1].split("[mcp_servers.foreign]")[0])
assert m and m.group(1).endswith("/.local/bin/ragger") and os.path.isabs(m.group(1)), \
    f"ragger MCP block must point at the absolute ragger binary, got {toml}"
assert 'args = ["mcp"]' in toml, "ragger MCP block must run `mcp`"
# foreign MCP + foreign top-level keys intact
assert 'model = "gpt-5-codex"' in toml, "foreign top-level key must survive"
assert "[mcp_servers.foreign]" in toml, "foreign MCP server table must survive"
# the installer must NOT declare hooks in config.toml, and must never write
# trust state
assert not re.search(r"(?m)^\s*\[\s*hooks", toml), \
    "installer must not add a [hooks] table to config.toml"
assert "[hooks.state]" not in toml and not re.search(r"(?m)^\s*state\s*=", toml), \
    "installer must never write [hooks.state]"

assert os.path.isfile(new) and os.access(new, os.X_OK), "new hook script must exist, executable"
assert glob.glob(hooks_json + ".bak-*"), "a dated hooks.json backup must exist"
assert glob.glob(config_toml + ".bak-*"), "a dated config.toml backup must exist"
PYEOF
[ $? -eq 0 ] || fail "installer wiring checks failed"

# config.toml must be untouched by the second install (append-once)
[ "$(cat "$CONFIG_TOML")" = "$TOML_AFTER_1" ] || fail "second install must not touch config.toml again"

# --- 2. capture: user + assistant payloads → 2 POSTs, right fields ----------
PORT="$(free_port)"
start_fake "$PORT"
export RAGGER_URL="http://127.0.0.1:$PORT"

out="$(printf '%s' '{"session_id":"sess-codex","turn_id":"turn-1","model":"gpt-5-codex","prompt":"hello ragger"}' | "$NEW_SCRIPT" user)"
rc=$?
[ "$rc" -eq 0 ] || fail "user hook must exit 0, got $rc"
[ -z "$out" ] || fail "user hook must print nothing (empty stdout is the accepted no-op), got: $out"

out="$(printf '%s' '{"session_id":"sess-codex","turn_id":"turn-1","model":"gpt-5-codex","stop_hook_active":false,"last_assistant_message":"hi back"}' | "$NEW_SCRIPT" assistant)"
rc=$?
[ "$rc" -eq 0 ] || fail "assistant hook must exit 0, got $rc"
[ -z "$out" ] || fail "assistant hook must print nothing, got: $out"

wait_posts 2
python3 - "$LOG" <<'PYEOF'
import json, sys, time
posts = [json.loads(l) for l in open(sys.argv[1]) if json.loads(l)["method"] == "POST"]
assert len(posts) == 2, f"expected exactly 2 POSTs, got {len(posts)}"
u, a = (json.loads(p["body"]) for p in posts)
assert posts[0]["path"] == "/message" and posts[1]["path"] == "/message", \
    f"both POSTs to /message, got {posts[0]['path']}, {posts[1]['path']}"
assert u["role"] == "user" and u["text"] == "hello ragger", f"user msg: {u}"
assert a["role"] == "assistant" and a["text"] == "hi back", f"asst msg: {a}"
assert u["session_guid"] == a["session_guid"] == "sess-codex", "session_guid from .session_id"
assert u["agent"] == "codex" and a["agent"] == "codex", "agent=codex"
assert u["model"] == "gpt-5-codex" and a["model"] == "gpt-5-codex", "model from .model"
assert u.get("source_id") == "turn-1", f"user source_id from .turn_id: {u}"
assert "source_id" not in a, f"assistant message must not carry source_id: {a}"
now_ms = int(time.time() * 1000)
for m in (u, a):
    assert isinstance(m["created_ms"], int) and abs(now_ms - m["created_ms"]) < 60_000, \
        f"created_ms is wall clock at receipt: {m['created_ms']}"
PYEOF
[ $? -eq 0 ] || fail "capture payload checks failed"

# --- 3. skip paths: stop_hook_active, null/empty assistant, empty prompt ----
n="$(post_count)"
printf '%s' '{"session_id":"sess-codex","stop_hook_active":true,"last_assistant_message":"dup"}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-codex","stop_hook_active":false,"last_assistant_message":null}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-codex","stop_hook_active":false,"last_assistant_message":""}' | "$NEW_SCRIPT" assistant
printf '%s' '{"session_id":"sess-codex","prompt":""}' | "$NEW_SCRIPT" user
sleep 0.5
[ "$(post_count)" -eq "$n" ] || fail "skipped hooks must POST nothing"

# --- 4. boundary mode: PreCompact(manual) → POST /session/<id>/boundary ------
printf '%s' '{"session_id":"sess-codex","trigger":"manual"}' | "$NEW_SCRIPT" boundary
rc=$?
[ "$rc" -eq 0 ] || fail "boundary hook must exit 0, got $rc"
wait_posts $((n + 1))
python3 - "$LOG" <<'PYEOF'
import json, sys
posts = [json.loads(l) for l in open(sys.argv[1]) if json.loads(l)["method"] == "POST"]
b = [p for p in posts if p["path"] == "/session/sess-codex/boundary"]
assert len(b) == 1, f"exactly one boundary POST expected, got {b}"
PYEOF
[ $? -eq 0 ] || fail "boundary POST check failed"

# --- 5. fake down: exit 0, empty stdout --------------------------------------
kill "$FAKE_PID" 2>/dev/null; wait "$FAKE_PID" 2>/dev/null; FAKE_PID=""
export RAGGER_URL="http://127.0.0.1:$(free_port)"   # nothing listens there
out="$(printf '%s' '{"session_id":"sess-codex","prompt":"daemon down"}' | "$NEW_SCRIPT" user)"
rc=$?
[ "$rc" -eq 0 ] || fail "hook must exit 0 with the daemon down, got $rc"
[ -z "$out" ] || fail "hook must print nothing with the daemon down, got: $out"

# --- 6. uninstall: only foreign hook remains; MCP block gone -----------------
bash "$INSTALLER" --uninstall >/dev/null || fail "uninstall failed"
python3 - "$HOOKS_JSON" "$CONFIG_TOML" "$NEW_SCRIPT" <<'PYEOF'
import json, os, re, sys
hooks_json, config_toml, new = sys.argv[1], sys.argv[2], sys.argv[3]
data = json.load(open(hooks_json))
hooks = data.get("hooks", {})
ragger = [h.get("command", "") for ev in hooks.values() for e in ev
          for h in e.get("hooks", []) if new in h.get("command", "")]
assert not ragger, f"uninstall must remove all Ragger entries, got {ragger}"
foreign = [h.get("command", "")
           for e in hooks.get("UserPromptSubmit", []) for h in e.get("hooks", [])
           if h.get("command", "") == "echo foreign-hook"]
assert len(foreign) == 1, f"foreign UserPromptSubmit hook must remain, got {foreign}"

toml = open(config_toml).read()
assert "[mcp_servers.ragger]" not in toml, "uninstall must remove the ragger MCP block"
assert "[mcp_servers.foreign]" in toml, "foreign MCP server table must remain"
assert 'model = "gpt-5-codex"' in toml, "foreign top-level key must remain"
assert "[hooks.state]" not in toml, "no [hooks.state] may ever be written"
assert not os.path.exists(new), "uninstall must delete the hook script"
PYEOF
[ $? -eq 0 ] || fail "uninstall checks failed"

echo "OK"
