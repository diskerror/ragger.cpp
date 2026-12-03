#!/bin/bash
# install-codex.sh — Wire Ragger into the Codex CLI.
#
# Usage:
#   ./scripts/install-codex.sh              # install / update
#   ./scripts/install-codex.sh --uninstall  # remove the integration
#
# Run AFTER install-bin.sh. Requires: ragger binary at ~/.local/bin/ragger.
#
# What install does:
#   1. Installs docs/agent-memory-instructions.md → ~/.ragger/ (only if
#      absent — `ragger mcp` serves it via the MCP initialize block).
#   2. Registers `ragger mcp` as an MCP server in $CODEX_HOME/config.toml as
#      [mcp_servers.ragger] (config_toml.rs:310 `mcp_servers`; stdio transport
#      keys command/args/env — mcp_types.rs:692-696), ONLY if that key is
#      absent. The edit is a minimal line-append; the file is never rewritten.
#   3. Installs ~/.ragger/hooks/codex-capture-message.sh and wires it three
#      times in $CODEX_HOME/hooks.json (X63):
#        UserPromptSubmit        → role user      (POST /message, .prompt)
#        Stop                    → role assistant (POST /message, .last_assistant_message)
#        PreCompact(matcher manual) → boundary    (POST /session/<id>/boundary)
#      hooks.json shape (config/src/hook_config.rs:15 HooksFile, protocol/src/
#      hooks.rs:9 HookEventsToml, :141 MatcherGroup, :150 HookHandlerConfig):
#        {"hooks": {"<Event>": [{"matcher"?: str,
#                                "hooks": [{"type":"command","command":str,
#                                           "timeout"?: secs}]}]}}
#      The PreCompact matcher "manual" filters automatic compaction: the
#      matcher input is the trigger string (events/compact.rs:66,80) and the
#      trigger enum is ["manual","auto"] (hooks/src/schema.rs:863-865).
#      Handlers go in hooks.json ONLY — never also in [hooks] in config.toml,
#      so each hook is declared once (discovery.rs loads both and warns,
#      engine/discovery.rs:181 load_hooks_json, :441 load_toml_hooks_from_layer).
#
# CODEX_HOME: the env var overrides; default ~/.codex
# (codex-rs/utils/home-dir/src/lib.rs:6-7,59).
#
# HOOK TRUST: Codex requires the user to trust each new/modified hook
# (trust state lives under [hooks.state] in config.toml —
# hooks/src/config_rules.rs:15-34 hook_states_from_stack). This installer
# NEVER writes [hooks.state]. After installing, open Codex, run /hooks, and
# trust the Ragger hooks once.
#
# The config edits are conservative: a dated backup is written before any
# change, existing entries for other servers/hooks are preserved.
#
# Idempotent. Re-running refreshes the hook script and the Ragger entries
# without touching anything else.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

info() { echo -e "${GREEN}[+]${NC} $*"; }
warn() { echo -e "${YELLOW}[!]${NC} $*"; }
fail() { echo -e "${RED}[!]${NC} $*" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
    fail "Do NOT run install-codex.sh as root."
fi

cd "$(dirname "$0")/.."
SRC="$(pwd)"

UNINSTALL=0
[ "${1:-}" = "--uninstall" ] && UNINSTALL=1

command -v python3 >/dev/null 2>&1 || fail "python3 is required to edit Codex config."

# --- Paths ---
# CODEX_HOME defaults to ~/.codex (utils/home-dir/src/lib.rs:6-7,59).
CODEX_HOME="${CODEX_HOME:-$HOME/.codex}"
HOOKS_JSON="$CODEX_HOME/hooks.json"
CONFIG_TOML="$CODEX_HOME/config.toml"
HOOK_DIR="$HOME/.ragger/hooks"
HOOK_SCRIPT="$HOOK_DIR/codex-capture-message.sh"
INSTR_SRC="$SRC/docs/agent-memory-instructions.md"
INSTR_DST="$HOME/.ragger/agent-memory-instructions.md"

# ============================================================
# Uninstall
# ============================================================
if [ "$UNINSTALL" -eq 1 ]; then
    if [ -f "$HOOKS_JSON" ]; then
        HOOK_SCRIPT="$HOOK_SCRIPT" python3 - "$HOOKS_JSON" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e})", file=sys.stderr); sys.exit(0)

changed = False

# Remove the three Ragger hook entries (matched by the script path).
target = os.environ["HOOK_SCRIPT"]
hooks = data.get("hooks", {})
hooks_removed = False
for event in ("UserPromptSubmit", "Stop", "PreCompact"):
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
    print("[+]   removed Ragger hook entries from hooks.json")
else:
    print("[+]   no ragger hook entries present — nothing to remove")

if changed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(p, bak)
    p.write_text(json.dumps(data, indent=2) + "\n")
PYEOF
    fi

    if [ -f "$CONFIG_TOML" ]; then
        python3 - "$CONFIG_TOML" <<'PYEOF'
import pathlib, re, sys, shutil, datetime
p = pathlib.Path(sys.argv[1])
lines = p.read_text().splitlines(keepends=True)
header = re.compile(r"^\s*\[\s*mcp_servers\.ragger\s*\]\s*(?:#.*)?$")
next_table = re.compile(r"^\s*\[")
out, i, removed = [], 0, False
while i < len(lines):
    if header.match(lines[i]):
        removed = True
        i += 1
        while i < len(lines) and not next_table.match(lines[i]):
            i += 1
        continue
    out.append(lines[i]); i += 1
if removed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(p, bak)
    p.write_text("".join(out))
    print("[+]   removed [mcp_servers.ragger] from config.toml")
else:
    print("[+]   no [mcp_servers.ragger] in config.toml — nothing to remove")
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
info "Wiring Ragger into Codex CLI"
info "  CODEX_HOME: $CODEX_HOME"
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

# 3. Install / refresh the per-message capture hook (X63). Always rewrite
# so improvements ship with each install (the script reads from your config
# at run time, nothing to migrate).
mkdir -p "$HOOK_DIR"
cat > "$HOOK_SCRIPT" <<'HOOKEOF'
#!/bin/bash
# codex-capture-message.sh <user|assistant|boundary> — Codex CLI
# hook → Ragger (X63 per-message capture).
#
# Stdin is the hook payload from Codex (JSON). Modes:
#   user       UserPromptSubmit        → POST /message role=user      (.prompt, source_id=.turn_id)
#   assistant  Stop                    → POST /message role=assistant (.last_assistant_message)
#   boundary   PreCompact(manual)      → POST /session/<id>/boundary (empty body)
#
# Field names come from codex-rs/hooks/src/schema.rs:
#   UserPromptSubmitCommandInput: session_id, turn_id, model, prompt
#   StopCommandInput:             session_id, model, stop_hook_active,
#                                 last_assistant_message (nullable)
#   PreCompactCommandInput:       session_id, trigger ("manual"|"auto")
# The PreCompact matcher ("manual") already filters automatic compaction, so
# this script does not re-check the trigger.
#
# Stdout: prints NOTHING. Empty stdout is the accepted no-op for every event
# (events/stop.rs:267-268, events/user_prompt_submit.rs:159-160,
# events/compact.rs — `if trimmed_stdout.is_empty() {}`). Non-empty stdout on
# UserPromptSubmit is injected into the model as additional context
# (user_prompt_submit.rs:218-225), and non-JSON stdout on Stop fails the hook
# (stop.rs:313-327), so silence is the only safe output. The script always
# exits 0 so it can never block or veto the turn.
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

model = inp.get("model")
model = model if isinstance(model, str) and model else None

if mode == "user":
    text = inp.get("prompt")
    text = text.strip() if isinstance(text, str) else ""
    if not text:
        sys.exit(0)
    out = {"role": "user", "text": text, "session_guid": sid,
           "agent": "codex", "created_ms": int(time.time() * 1000)}
    turn_id = inp.get("turn_id")
    if isinstance(turn_id, str) and turn_id:
        out["source_id"] = turn_id
elif mode == "assistant":
    if inp.get("stop_hook_active"):
        sys.exit(0)
    text = inp.get("last_assistant_message")
    text = text.strip() if isinstance(text, str) else ""
    if not text:
        sys.exit(0)
    out = {"role": "assistant", "text": text, "session_guid": sid,
           "agent": "codex", "created_ms": int(time.time() * 1000)}
else:
    sys.exit(0)

if model:
    out["model"] = model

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

# Fire-and-forget POST (never blocks the turn — Stop is awaited on the turn's
# critical path). Transport: RAGGER_URL override (tests / non-default daemon),
# else the Unix socket, else HTTP.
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

# 4. Wire the capture hooks into $CODEX_HOME/hooks.json (created if absent).
# Conservative merge: foreign hooks are preserved; a dated backup is taken
# before the first change. Handlers are declared ONLY here — never also in
# [hooks] in config.toml — so each hook exists exactly once.
mkdir -p "$CODEX_HOME"
[ -f "$HOOKS_JSON" ] || printf '{}\n' > "$HOOKS_JSON"
HOOK_SCRIPT="$HOOK_SCRIPT" python3 - "$HOOKS_JSON" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e}) — aborting config edit", file=sys.stderr); sys.exit(1)

changed = False

# --- Hook wiring: UserPromptSubmit→user, Stop→assistant,
#     PreCompact(manual)→boundary. Foreign hooks are left alone. ---
target = os.environ["HOOK_SCRIPT"]
hooks = data.setdefault("hooks", {})
wiring = [
    ("UserPromptSubmit", "",     f'"{target}" user'),
    ("Stop",             "",     f'"{target}" assistant'),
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

# 5. Register `ragger mcp` in $CODEX_HOME/config.toml as [mcp_servers.ragger]
# ONLY if that key is absent. Minimal line-append; the file is never rewritten
# and [hooks.state] is never touched (trust stays Reid's call in /hooks).
if [ -f "$CONFIG_TOML" ]; then
    ALREADY="$(python3 - "$CONFIG_TOML" <<'PYEOF'
import re, sys
text = open(sys.argv[1], encoding="utf-8").read()
# [mcp_servers.ragger] table header, or an inline `ragger = {...}` under
# a [mcp_servers] section.
if re.search(r"^\s*\[\s*mcp_servers\.ragger\s*\]", text, re.M):
    print("yes"); raise SystemExit
in_section = False
for line in text.splitlines():
    s = line.strip()
    if s.startswith("["):
        in_section = s in ("[mcp_servers]", "[mcp_servers.ragger]")
    elif in_section and re.match(r"^ragger\s*=", s):
        print("yes"); raise SystemExit
print("no")
PYEOF
)"
else
    ALREADY="no"
    mkdir -p "$CODEX_HOME"
    : > "$CONFIG_TOML"
fi

if [ "$ALREADY" = "yes" ]; then
    info "  [mcp_servers.ragger] already present in config.toml — left untouched"
else
    python3 - "$CONFIG_TOML" "$RAGGER_BIN" <<'PYEOF'
import pathlib, sys, shutil, datetime
p, ragger_bin = pathlib.Path(sys.argv[1]), sys.argv[2]
text = p.read_text() if p.exists() else ""
bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
if not bak.exists():
    shutil.copy2(p, bak)
    print(f"[+]   backed up → {bak.name}")
block = '\n[mcp_servers.ragger]\ncommand = "%s"\nargs = ["mcp"]\n' % ragger_bin
if text and not text.endswith("\n"):
    text += "\n"
p.write_text(text + block)
print("[+]   appended [mcp_servers.ragger] to config.toml")
PYEOF
fi

echo ""
info "Done."
info "Open Codex, run /hooks, and trust the two Ragger hooks."
info "(Codex keeps hook trust state under [hooks.state] in config.toml; this"
info "installer never writes it — you approve the hooks once in Codex.)"
info "Restart your Codex session so it picks up the MCP registration and the"
info "UserPromptSubmit / Stop / PreCompact hooks."
info "The ragger daemon must be running for message capture: 'ragger start'."
