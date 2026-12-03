#!/bin/bash
# install-opencode.sh — Wire Ragger into OpenCode.
#
# Usage:
#   ./scripts/install-opencode.sh              # install / update
#   ./scripts/install-opencode.sh --uninstall  # remove the integration
#
# Run AFTER install-bin.sh. Requires: ragger binary at ~/.local/bin/ragger.
#
# What install does:
#   1. Installs docs/agent-memory-instructions.md → ~/.ragger/ (only if
#      absent — `ragger mcp` serves it via the MCP initialize block).
#   2. Copies the V2 plugin (opencode-plugin/) into the user plugin directory
#      the loader auto-discovers: <config>/plugin/ragger/. The loader scans a
#      `plugin` (or `plugins`) subdirectory of every config root for plugin
#      directories/files (source-directory.ts:7,13-16) and resolves a local
#      directory's server entry to its conventional `index` file (host.ts:57).
#      <config> is the global config dir = $XDG_CONFIG_HOME/opencode, default
#      ~/.config/opencode (global-roots.ts:7,15).
#   3. Registers `ragger mcp` as a local MCP server in <config>/opencode.json
#      under mcp.servers.ragger = { type: "local", command: [<bin>, "mcp"] }
#      (schema: packages/schema/src/mcp.ts LocalConfig; config key `mcp` at
#      packages/schema/src/config.ts:89). The config file name is one of
#      opencode.json / opencode.jsonc (config/discovery.ts:13); this installer
#      uses opencode.json.
#
# The plugin captures per message (X61): the `prompt` hook posts the user
# message, `experimental.idle` posts assistant text (deduped by a per-session
# cursor), and a manual `session.compaction.started` event closes the open turn
# (the X55 boundary). No host hook wiring is needed beyond the plugin itself.
#
# The config edit is conservative: a dated backup is written before any change,
# existing MCP servers and other config keys are preserved. Idempotent.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

info() { echo -e "${GREEN}[+]${NC} $*"; }
warn() { echo -e "${YELLOW}[!]${NC} $*"; }
fail() { echo -e "${RED}[!]${NC} $*" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
    fail "Do NOT run install-opencode.sh as root."
fi

cd "$(dirname "$0")/.."
SRC="$(pwd)"

UNINSTALL=0
[ "${1:-}" = "--uninstall" ] && UNINSTALL=1

command -v python3 >/dev/null 2>&1 || fail "python3 is required to edit OpenCode config."

# --- Paths ---
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/opencode"
PLUGIN_DST="$CONFIG_DIR/plugin/ragger"
PLUGIN_SRC="$SRC/opencode-plugin"
OPENCODE_CFG="$CONFIG_DIR/opencode.json"
INSTR_SRC="$SRC/docs/agent-memory-instructions.md"
INSTR_DST="$HOME/.ragger/agent-memory-instructions.md"

# ============================================================
# Uninstall
# ============================================================
if [ "$UNINSTALL" -eq 1 ]; then
    if [ -d "$PLUGIN_DST" ]; then
        rm -rf "$PLUGIN_DST"
        info "removed plugin $PLUGIN_DST"
    else
        info "no plugin at $PLUGIN_DST — nothing to remove"
    fi

    if [ -f "$OPENCODE_CFG" ]; then
        python3 - "$OPENCODE_CFG" <<'PYEOF'
import json, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e})", file=sys.stderr); sys.exit(0)

changed = False
mcp = data.get("mcp")
if isinstance(mcp, dict):
    servers = mcp.get("servers")
    if isinstance(servers, dict) and "ragger" in servers:
        del servers["ragger"]
        if not servers:
            mcp.pop("servers", None)
        if not mcp:
            data.pop("mcp", None)
        changed = True
        print("[+]   removed mcp.servers.ragger from opencode.json")
if not changed:
    print("[+]   no ragger MCP entry — nothing to remove")

if changed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(p, bak)
    p.write_text(json.dumps(data, indent=2) + "\n")
PYEOF
    fi

    info "Done. The instructions file at $INSTR_DST was left in place;"
    info "remove it by hand if you want a fully clean uninstall."
    exit 0
fi

# ============================================================
# Install
# ============================================================

# 1. Locate the ragger binary (absolute path — MCP launchers get a minimal
# PATH and won't resolve ~).
RAGGER_BIN="$HOME/.local/bin/ragger"
if [ ! -x "$RAGGER_BIN" ]; then
    RAGGER_BIN="$(command -v ragger || true)"
fi
[ -n "$RAGGER_BIN" ] && [ -x "$RAGGER_BIN" ] || \
    fail "ragger binary not found — run ./scripts/install-bin.sh first."
RAGGER_BIN="$(cd "$(dirname "$RAGGER_BIN")" && pwd)/$(basename "$RAGGER_BIN")"

echo ""
info "Wiring Ragger into OpenCode"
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

# 3. Install / refresh the plugin into the auto-discovered plugin directory.
# Always rewrite so improvements ship with each install.
[ -d "$PLUGIN_SRC" ] || fail "plugin source missing at $PLUGIN_SRC"
mkdir -p "$PLUGIN_DST"
cp "$PLUGIN_SRC/index.ts" "$PLUGIN_DST/index.ts"
cp "$PLUGIN_SRC/package.json" "$PLUGIN_DST/package.json"
info "  installed plugin → $PLUGIN_DST"

# 4. Register the MCP server in opencode.json (conservative merge; foreign
# servers and other keys preserved; dated backup before the first change).
mkdir -p "$CONFIG_DIR"
[ -f "$OPENCODE_CFG" ] || printf '{}\n' > "$OPENCODE_CFG"
RAGGER_BIN="$RAGGER_BIN" python3 - "$OPENCODE_CFG" <<'PYEOF'
import json, os, sys, pathlib, shutil, datetime
p = pathlib.Path(sys.argv[1])
try:
    data = json.loads(p.read_text() or "{}")
except Exception as e:
    print(f"[!] Could not parse {p} ({e}) — aborting config edit", file=sys.stderr); sys.exit(1)

changed = False
mcp = data.setdefault("mcp", {})
servers = mcp.setdefault("servers", {})
desired = {"type": "local", "command": [os.environ["RAGGER_BIN"], "mcp"]}
if servers.get("ragger") == desired:
    print("[+]   mcp.servers.ragger already up to date in opencode.json")
else:
    if "ragger" in servers:
        servers["ragger"] = desired
        print("[+]   refreshed mcp.servers.ragger in opencode.json")
    else:
        servers["ragger"] = desired
        print("[+]   added mcp.servers.ragger to opencode.json")
    changed = True

if changed:
    bak = p.with_name(p.name + f".bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(p, bak)
        print(f"[+]   backed up → {bak.name}")
    p.write_text(json.dumps(data, indent=2) + "\n")
PYEOF

echo ""
info "Done."
info "Restart OpenCode so it loads the plugin from $PLUGIN_DST and the"
info "mcp.servers.ragger registration."
info "The ragger daemon must be running for message capture: 'ragger start'."
