#!/bin/bash
# install-claude-code.sh — Wire Ragger into the Claude Code CLI (TUI).
#
# Usage:
#   ./scripts/install-claude-code.sh              # install / update
#   ./scripts/install-claude-code.sh --uninstall  # remove the integration
#
# Run AFTER install-bin.sh. Requires: ragger binary at ~/.local/bin/ragger.
#
# What install does:
#   1. Installs docs/agent-memory-instructions.md → ~/.ragger/ (only if
#      absent — `ragger mcp` serves it via the MCP initialize block).
#   2. Registers `ragger mcp` as an MCP server in ~/.claude.json so the
#      search / store / capture_turn / build_context tools appear in
#      every Claude Code session.
#   3. Installs ~/.ragger/hooks/claude-code-capture-message.sh and wires it
#      three times in ~/.claude/settings.json (X59):
#        UserPromptSubmit → role user     (POST /message, .prompt)
#        Stop             → role assistant(POST /message, .last_assistant_message)
#        PreCompact(manual) → boundary    (POST /session/<id>/boundary)
#      An old claude-code-capture-turn.sh Stop entry is removed and the
#      old script deleted (migration from the /turn capture).
#
# Both config edits are conservative: a dated backup is written before
# any change, existing entries for other servers/hooks are preserved.
#
# Idempotent. Re-running upgrades the binary path and refreshes the
# hook script without touching anything else.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

info() { echo -e "${GREEN}[+]${NC} $*"; }
warn() { echo -e "${YELLOW}[!]${NC} $*"; }
fail() { echo -e "${RED}[!]${NC} $*" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
    fail "Do NOT run install-claude-code.sh as root."
fi

cd "$(dirname "$0")/.."
SRC="$(pwd)"

UNINSTALL=0
[ "${1:-}" = "--uninstall" ] && UNINSTALL=1

command -v python3 >/dev/null 2>&1 || fail "python3 is required to edit Claude Code config."

# --- Paths ---
MCP_CFG="$HOME/.claude.json"                    # MCP server registry
HOOK_CFG="$HOME/.claude/settings.json"          # user settings (incl. hooks)
HOOK_DIR="$HOME/.ragger/hooks"
HOOK_SCRIPT="$HOOK_DIR/claude-code-capture-message.sh"
OLD_HOOK_SCRIPT="$HOOK_DIR/claude-code-capture-turn.sh"   # pre-X59; migrated away
INSTR_SRC="$SRC/docs/agent-memory-instructions.md"
INSTR_DST="$HOME/.ragger/agent-memory-instructions.md"

# ============================================================
# Uninstall
# ============================================================
if [ "$UNINSTALL" -eq 1 ]; then
    if [ -f "$MCP_CFG" ]; then
        python3 - "$MCP_CFG" <<'PYEOF'
import json, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e})", file=sys.stderr); sys.exit(0)
servers = data.get("mcpServers", {})
if "ragger" in servers:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists(): shutil.copy2(p, bak)
    del servers["ragger"]
    if not servers: data.pop("mcpServers", None)
    p.write_text(json.dumps(data, indent=2) + "\n")
    print("[+]   removed mcpServers.ragger from .claude.json")
else:
    print("[+]   no ragger MCP entry — nothing to remove")
PYEOF
    fi

    if [ -f "$HOOK_CFG" ]; then
        HOOK_SCRIPT="$HOOK_SCRIPT" python3 - "$HOOK_CFG" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e})", file=sys.stderr); sys.exit(0)
target = os.environ["HOOK_SCRIPT"]
hooks = data.get("hooks", {})
removed = False
for event in ("UserPromptSubmit", "Stop", "PreCompact"):
    entries = hooks.get(event, [])
    new_entries = []
    for entry in entries:
        inner = [h for h in entry.get("hooks", [])
                 if target not in h.get("command", "")]
        if len(inner) != len(entry.get("hooks", [])):
            removed = True
        if inner:
            entry["hooks"] = inner
            new_entries.append(entry)
    if new_entries:
        hooks[event] = new_entries
    else:
        hooks.pop(event, None)
if removed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists(): shutil.copy2(p, bak)
    if not hooks: data.pop("hooks", None)
    p.write_text(json.dumps(data, indent=2) + "\n")
    print("[+]   removed Ragger hook entries from settings.json")
else:
    print("[+]   no ragger hook entries present — nothing to remove")
PYEOF
    fi

    if [ -f "$HOOK_SCRIPT" ]; then
        rm -f "$HOOK_SCRIPT"
        info "  removed $HOOK_SCRIPT"
    fi

    info "Done. The instructions file at $INSTR_DST was left in place;"
    info "remove it by hand if you want a fully clean uninstall."
    exit 0
fi

# ============================================================
# Install
# ============================================================

# 1. Locate the ragger binary (absolute path — hooks/MCP launchers get a
# minimal PATH and won't resolve ~).
RAGGER_BIN="$HOME/.local/bin/ragger"
if [ ! -x "$RAGGER_BIN" ]; then
    RAGGER_BIN="$(command -v ragger || true)"
fi
[ -n "$RAGGER_BIN" ] && [ -x "$RAGGER_BIN" ] || \
    fail "ragger binary not found — run ./scripts/install-bin.sh first."
RAGGER_BIN="$(cd "$(dirname "$RAGGER_BIN")" && pwd)/$(basename "$RAGGER_BIN")"

echo ""
info "Wiring Ragger into Claude Code"
info "  binary: $RAGGER_BIN"

# 2. Agent usage instructions (idempotent — preserves edits)
mkdir -p "$HOME/.ragger"
if [ ! -f "$INSTR_SRC" ]; then
    warn "Instructions source missing at $INSTR_SRC — skipping."
elif [ -f "$INSTR_DST" ]; then
    if cmp -s "$INSTR_SRC" "$INSTR_DST"; then
        info "  $INSTR_DST is up to date"
    else
        cp "$INSTR_SRC" "$INSTR_DST.new"
        warn "  kept your $INSTR_DST (differs from the shipped version); shipped copy at $INSTR_DST.new"
    fi
else
    cp "$INSTR_SRC" "$INSTR_DST"
    info "  installed $INSTR_DST"
fi

# 3. Install / refresh the per-message capture hook (X59). Always rewrite
# so improvements ship with each install (the script reads from your config
# at run time, nothing to migrate).
mkdir -p "$HOOK_DIR"
cat > "$HOOK_SCRIPT" <<'HOOKEOF'
#!/bin/bash
# claude-code-capture-message.sh <user|assistant|boundary> — Claude Code
# hook → Ragger (X59 per-message capture).
#
# Stdin is the hook payload from Claude Code (JSON). Modes:
#   user      UserPromptSubmit → POST /message role=user   (.prompt)
#   assistant Stop             → POST /message role=assistant (.last_assistant_message)
#   boundary  PreCompact(manual) → POST /session/<id>/boundary (empty body)
# We never read transcript_path — it is written asynchronously and may lag
# the current turn. Anything that fails here is silently swallowed: stdout
# stays empty (UserPromptSubmit stdout becomes model context; PreCompact
# stdout becomes the summary instructions) and the script always exits 0.
set -u
MODE="${1:-}"
case "$MODE" in user|assistant|boundary) ;; *) exit 0 ;; esac

SOCKET="$HOME/.ragger/ragger.sock"
TOKEN_FILE="$HOME/.ragger/token"
TOKEN=""
[ -r "$TOKEN_FILE" ] && TOKEN="$(cat "$TOKEN_FILE")"

# Snapshot the hook JSON before invoking python — python3's heredoc
# below would otherwise consume stdin and leave nothing for the parser.
HOOK_JSON="$(cat)"

PAYLOAD="$(MODE="$MODE" HOOK_JSON="$HOOK_JSON" python3 <<'PYEOF' 2>/dev/null
import json, os, sys, time

try:
    inp = json.loads(os.environ.get("HOOK_JSON", "") or "{}")
except Exception:
    sys.exit(0)

mode = os.environ.get("MODE", "")
sid = inp.get("session_id") or ""

if mode == "boundary":
    if sid:
        print("/session/%s/boundary" % sid)   # empty body (X55)
    sys.exit(0)

if mode == "user":
    text = inp.get("prompt")
    text = text.strip() if isinstance(text, str) else ""
    if not text:
        sys.exit(0)
    out = {"role": "user", "text": text, "session_guid": sid,
           "agent": "claude-code", "created_ms": int(time.time() * 1000)}
    if inp.get("prompt_id"):
        out["source_id"] = inp["prompt_id"]
elif mode == "assistant":
    if inp.get("stop_hook_active"):
        sys.exit(0)
    text = inp.get("last_assistant_message")
    text = text.strip() if isinstance(text, str) else ""
    if not text:
        sys.exit(0)
    out = {"role": "assistant", "text": text, "session_guid": sid,
           "agent": "claude-code", "created_ms": int(time.time() * 1000)}
else:
    sys.exit(0)

print("/message")
print(json.dumps(out))
PYEOF
)"
[ -n "$PAYLOAD" ] || exit 0

# Line 1 = request path, line 2 (if any) = JSON body.
case "$PAYLOAD" in
    *$'\n'*) REQ_PATH="${PAYLOAD%%$'\n'*}"; BODY="${PAYLOAD#*$'\n'}" ;;
    *)       REQ_PATH="$PAYLOAD"; BODY="" ;;
esac

# Fire-and-forget POST (never blocks the turn). Transport: RAGGER_URL
# override (tests / non-default daemon), else the Unix socket, else HTTP.
if [ -n "${RAGGER_URL:-}" ]; then
    curl -sS --max-time 4 \
         ${TOKEN:+-H "Authorization: Bearer $TOKEN"} \
         -H "Content-Type: application/json" \
         -X POST "$RAGGER_URL$REQ_PATH" \
         -d "$BODY" >/dev/null 2>&1 &
elif [ -S "$SOCKET" ]; then
    curl -sS --max-time 4 \
         --unix-socket "$SOCKET" \
         ${TOKEN:+-H "Authorization: Bearer $TOKEN"} \
         -H "Content-Type: application/json" \
         -X POST "http://localhost$REQ_PATH" \
         -d "$BODY" >/dev/null 2>&1 &
else
    curl -sS --max-time 4 \
         ${TOKEN:+-H "Authorization: Bearer $TOKEN"} \
         -H "Content-Type: application/json" \
         -X POST "http://localhost:8432$REQ_PATH" \
         -d "$BODY" >/dev/null 2>&1 &
fi
disown
exit 0
HOOKEOF
chmod 0755 "$HOOK_SCRIPT"
info "  installed $HOOK_SCRIPT"

# 3b. Migration: drop the pre-X59 /turn hook script. Its settings.json
# entry is removed by the hook-wiring step below.
if [ -f "$OLD_HOOK_SCRIPT" ]; then
    rm -f "$OLD_HOOK_SCRIPT"
    info "  removed old hook script $OLD_HOOK_SCRIPT"
fi

# 4. Register the MCP server in ~/.claude.json
[ -f "$MCP_CFG" ] || printf '{}\n' > "$MCP_CFG"
RAGGER_BIN="$RAGGER_BIN" python3 - "$MCP_CFG" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e}) — aborting MCP edit", file=sys.stderr); sys.exit(1)
servers = data.setdefault("mcpServers", {})
desired = {"command": os.environ["RAGGER_BIN"], "args": ["mcp"]}
if servers.get("ragger") == desired:
    print("[+]   mcpServers.ragger already up to date in .claude.json")
    sys.exit(0)
bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
if not bak.exists():
    shutil.copy2(p, bak)
    print(f"[+]   backed up → {bak.name}")
if "ragger" in servers:
    servers["ragger"].update(desired)
    print("[+]   refreshed mcpServers.ragger in .claude.json")
else:
    servers["ragger"] = desired
    print("[+]   added mcpServers.ragger to .claude.json")
p.write_text(json.dumps(data, indent=2) + "\n")
PYEOF

# 5. Wire the capture hooks into ~/.claude/settings.json (X59):
#    UserPromptSubmit → user, Stop → assistant, PreCompact(manual) →
#    boundary. First drop the pre-X59 Stop entry pointing at the old
#    /turn script; every foreign hook is left alone.
mkdir -p "$(dirname "$HOOK_CFG")"
[ -f "$HOOK_CFG" ] || printf '{}\n' > "$HOOK_CFG"
HOOK_SCRIPT="$HOOK_SCRIPT" OLD_HOOK_SCRIPT="$OLD_HOOK_SCRIPT" python3 - "$HOOK_CFG" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e}) — aborting hook edit", file=sys.stderr); sys.exit(1)

target = os.environ["HOOK_SCRIPT"]
old_target = os.environ["OLD_HOOK_SCRIPT"]
changed = False

hooks = data.setdefault("hooks", {})

# Migration: remove the old Stop entry whose command is the old script.
for entry in hooks.get("Stop", []):
    inner = [h for h in entry.get("hooks", [])
             if old_target not in h.get("command", "")]
    if len(inner) != len(entry.get("hooks", [])):
        entry["hooks"] = inner
        changed = True
hooks["Stop"] = [e for e in hooks.get("Stop", []) if e.get("hooks")]

# Wire (or refresh in place) the three Ragger handlers.
wiring = [
    ("UserPromptSubmit", "", f'"{target}" user'),
    ("Stop",             "", f'"{target}" assistant'),
    ("PreCompact",       "manual", f'"{target}" boundary'),
]
for event, matcher, command in wiring:
    entries = hooks.setdefault(event, [])
    present = False
    for entry in entries:
        for h in entry.get("hooks", []):
            if h.get("command") == command:
                present = True
                h.update({"type": "command", "command": command})
                break
        if present:
            break
    if not present:
        entries.append({"matcher": matcher,
                        "hooks": [{"type": "command", "command": command}]})
        changed = True
        print(f"[+]   added {event} hook → {command}")
    else:
        print(f"[+]   {event} hook already wired — refreshed in place")

if changed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(p, bak)
        print(f"[+]   backed up → {bak.name}")
p.write_text(json.dumps(data, indent=2) + "\n")
PYEOF

echo ""
info "Done."
info "Restart your Claude Code session (exit + reopen) so it picks up the"
info "MCP registration and the UserPromptSubmit / Stop / PreCompact hooks."
info "The ragger daemon must be running for message capture: 'ragger start'."
