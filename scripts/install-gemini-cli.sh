#!/bin/bash
# install-gemini-cli.sh — Wire Ragger into the Gemini CLI.
#
# Usage:
#   ./scripts/install-gemini-cli.sh              # install / update
#   ./scripts/install-gemini-cli.sh --uninstall  # remove the integration
#
# Run AFTER install-bin.sh. Requires: ragger binary at ~/.local/bin/ragger.
#
# What install does:
#   1. Installs docs/agent-memory-instructions.md → ~/.ragger/ (only if
#      absent — `ragger mcp` serves it via the MCP initialize block).
#   2. Registers `ragger mcp` as an MCP server in ~/.gemini/settings.json
#      (the settings schema has an `mcpServers` map — settingsSchema.ts:165)
#      so the search / store / capture tools appear in every Gemini session.
#   3. Installs ~/.ragger/hooks/gemini-capture-message.sh and wires it
#      four times in ~/.gemini/settings.json (X60, X71):
#        BeforeAgent            → role user     (POST /message, .prompt)
#        AfterAgent             → role assistant(POST /message, .prompt_response)
#        PreCompress(manual)    → boundary      (POST /session/<id>/boundary)
#        SessionEnd(clear)      → boundary      (POST /session/<id>/boundary)
#      Hooks live under the `hooks` key of the same settings.json
#      (settingsSchema.ts:2613; each event is an array of
#      {matcher?, hooks:[{type:"command", command, timeout?(ms)}]}).
#      `hooksConfig.enabled` defaults to true (settingsSchema.ts:2581), so no
#      extra enable step is needed.
#      The SessionEnd matcher is "clear" only: the host fires SessionEnd on
#      process exit too (AppContainer.tsx:657, gemini.tsx:814, reason "exit"),
#      and a matcher is compared against the reason (hookEventHandler.ts:198,
#      hookPlanner.ts:94-95), so "clear" excludes exit/logout/other — a plain
#      restart that resumes the same session never sends a boundary.
#
# The config edit is conservative: a dated backup is written before any
# change, existing entries for other servers/hooks are preserved.
#
# Idempotent. Re-running upgrades the binary path and refreshes the hook
# script without touching anything else.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

info() { echo -e "${GREEN}[+]${NC} $*"; }
warn() { echo -e "${YELLOW}[!]${NC} $*"; }
fail() { echo -e "${RED}[!]${NC} $*" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
    fail "Do NOT run install-gemini-cli.sh as root."
fi

cd "$(dirname "$0")/.."
SRC="$(pwd)"

UNINSTALL=0
[ "${1:-}" = "--uninstall" ] && UNINSTALL=1

command -v python3 >/dev/null 2>&1 || fail "python3 is required to edit Gemini CLI config."

# --- Paths ---
# Gemini keeps BOTH the MCP server registry and the hooks in one file:
# ~/.gemini/settings.json (GEMINI_DIR='.gemini', USER_SETTINGS_PATH =
# Storage.getGlobalSettingsPath() = ~/.gemini/settings.json).
GEMINI_CFG="$HOME/.gemini/settings.json"
HOOK_DIR="$HOME/.ragger/hooks"
HOOK_SCRIPT="$HOOK_DIR/gemini-capture-message.sh"
INSTR_SRC="$SRC/docs/agent-memory-instructions.md"
INSTR_DST="$HOME/.ragger/agent-memory-instructions.md"

# ============================================================
# Uninstall
# ============================================================
if [ "$UNINSTALL" -eq 1 ]; then
    if [ -f "$GEMINI_CFG" ]; then
        HOOK_SCRIPT="$HOOK_SCRIPT" python3 - "$GEMINI_CFG" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e})", file=sys.stderr); sys.exit(0)

changed = False

# 1. Remove the ragger MCP server.
servers = data.get("mcpServers", {})
if "ragger" in servers:
    del servers["ragger"]
    if not servers:
        data.pop("mcpServers", None)
    changed = True
    print("[+]   removed mcpServers.ragger from settings.json")
else:
    print("[+]   no ragger MCP entry — nothing to remove")

# 2. Remove the three Ragger hook entries (matched by the script path).
target = os.environ["HOOK_SCRIPT"]
hooks = data.get("hooks", {})
hooks_removed = False
for event in ("BeforeAgent", "AfterAgent", "PreCompress", "SessionEnd"):
    entries = hooks.get(event, [])
    new_entries = []
    for entry in entries:
        inner = [h for h in entry.get("hooks", [])
                 if target not in h.get("command", "")]
        if len(inner) != len(entry.get("hooks", [])):
            hooks_removed = True
        if inner:
            entry["hooks"] = inner
            new_entries.append(entry)
    if new_entries:
        hooks[event] = new_entries
    else:
        hooks.pop(event, None)
if hooks_removed:
    changed = True
    print("[+]   removed Ragger hook entries from settings.json")
else:
    print("[+]   no ragger hook entries present — nothing to remove")

if changed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(p, bak)
    p.write_text(json.dumps(data, indent=2) + "\n")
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
info "Wiring Ragger into Gemini CLI"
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

# 3. Install / refresh the per-message capture hook (X60). Always rewrite
# so improvements ship with each install (the script reads from your config
# at run time, nothing to migrate).
mkdir -p "$HOOK_DIR"
cat > "$HOOK_SCRIPT" <<'HOOKEOF'
#!/bin/bash
# gemini-capture-message.sh <user|assistant|boundary> — Gemini CLI
# hook → Ragger (X60 per-message capture).
#
# Stdin is the hook payload from Gemini CLI (JSON). Modes:
#   user       BeforeAgent        → POST /message role=user      (.prompt)
#   assistant  AfterAgent         → POST /message role=assistant (.prompt_response)
#   boundary   PreCompress(manual)→ POST /session/<id>/boundary (empty body)
#   boundary   SessionEnd(clear)  → POST /session/<id>/boundary (empty body)
#
# Field names come from packages/core/src/hooks/types.ts:
#   HookInput.session_id / .timestamp (ISO 8601)
#   BeforeAgentInput.prompt, AfterAgentInput.prompt_response / .stop_hook_active
# The matchers ("manual" for PreCompress, "clear" for SessionEnd) already
# filter out automatic compaction and process-exit ends, so this script does
# not re-check the trigger/reason.
#
# Anything that fails here is silently swallowed: stdout stays empty (a
# non-empty stdout is parsed by the runner as a hook decision — plain text on
# exit 0 becomes an "allow" systemMessage, and exit >= 2 is a "deny"), and the
# script always exits 0 so it can never block or veto the turn.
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
import json, os, sys, time, datetime

try:
    inp = json.loads(os.environ.get("HOOK_JSON", "") or "{}")
except Exception:
    sys.exit(0)

mode = os.environ.get("MODE", "")
sid = inp.get("session_id") or ""

def created_ms():
    ts = inp.get("timestamp")
    if isinstance(ts, str) and ts:
        try:
            s = ts.strip()
            if s.endswith("Z"):
                s = s[:-1] + "+00:00"
            return int(datetime.datetime.fromisoformat(s).timestamp() * 1000)
        except Exception:
            pass
    return int(time.time() * 1000)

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
           "agent": "gemini-cli", "created_ms": created_ms()}
elif mode == "assistant":
    if inp.get("stop_hook_active"):
        sys.exit(0)
    text = inp.get("prompt_response")
    text = text.strip() if isinstance(text, str) else ""
    if not text:
        sys.exit(0)
    out = {"role": "assistant", "text": text, "session_guid": sid,
           "agent": "gemini-cli", "created_ms": created_ms()}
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

# Fire-and-forget POST (never blocks the turn — AfterAgent is awaited on the
# turn's critical path). Transport: RAGGER_URL override (tests / non-default
# daemon), else the Unix socket, else HTTP.
if [ -n "${RAGGER_URL:-}" ]; then
    curl -sS --max-time 4 \
         ${TOKEN:+-H "Authorization: Bearer ***"} \
         -H "Content-Type: application/json" \
         -X POST "$RAGGER_URL$REQ_PATH" \
         -d "$BODY" >/dev/null 2>&1 &
elif [ -S "$SOCKET" ]; then
    curl -sS --max-time 4 \
         --unix-socket "$SOCKET" \
         ${TOKEN:+-H "Authorization: Bearer ***"} \
         -H "Content-Type: application/json" \
         -X POST "http://localhost$REQ_PATH" \
         -d "$BODY" >/dev/null 2>&1 &
else
    curl -sS --max-time 4 \
         ${TOKEN:+-H "Authorization: Bearer ***"} \
         -H "Content-Type: application/json" \
         -X POST "http://localhost:8432$REQ_PATH" \
         -d "$BODY" >/dev/null 2>&1 &
fi
disown
exit 0
HOOKEOF
chmod 0755 "$HOOK_SCRIPT"
info "  installed $HOOK_SCRIPT"

# 4. Register the MCP server + wire the capture hooks in
# ~/.gemini/settings.json. Both live in the same file, so one read-modify-
# write keeps them consistent. Conservative merge: foreign MCP servers and
# foreign hooks are preserved; a dated backup is taken before the first change.
mkdir -p "$(dirname "$GEMINI_CFG")"
[ -f "$GEMINI_CFG" ] || printf '{}\n' > "$GEMINI_CFG"
RAGGER_BIN="$RAGGER_BIN" HOOK_SCRIPT="$HOOK_SCRIPT" python3 - "$GEMINI_CFG" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e}) — aborting config edit", file=sys.stderr); sys.exit(1)

changed = False

# --- MCP server registration (schema has mcpServers; SHALLOW_MERGE) ---
servers = data.setdefault("mcpServers", {})
desired = {"command": os.environ["RAGGER_BIN"], "args": ["mcp"]}
if servers.get("ragger") == desired:
    print("[+]   mcpServers.ragger already up to date in settings.json")
else:
    if "ragger" in servers:
        servers["ragger"].update(desired)
        print("[+]   refreshed mcpServers.ragger in settings.json")
    else:
        servers["ragger"] = desired
        print("[+]   added mcpServers.ragger to settings.json")
    changed = True

# --- Hook wiring: BeforeAgent→user, AfterAgent→assistant,
#     PreCompress(manual)→boundary. Foreign hooks are left alone. ---
target = os.environ["HOOK_SCRIPT"]
hooks = data.setdefault("hooks", {})
wiring = [
    ("BeforeAgent", "", f'"{target}" user'),
    ("AfterAgent",  "", f'"{target}" assistant'),
    ("PreCompress", "manual", f'"{target}" boundary'),
    ("SessionEnd",  "clear", f'"{target}" boundary'),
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
info "Restart your Gemini CLI session so it picks up the MCP registration and"
info "the BeforeAgent / AfterAgent / PreCompress / SessionEnd hooks."
info "The ragger daemon must be running for message capture: 'ragger start'."
