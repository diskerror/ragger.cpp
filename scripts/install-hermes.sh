#!/bin/bash
# install-hermes.sh — Wire Ragger as a memory provider plugin for Hermes Agent.
#
# Usage:
#   ./scripts/install-hermes.sh              # install / update
#   ./scripts/install-hermes.sh --uninstall  # remove plugin and revert config
#
# Run this AFTER install-bin.sh if you have Hermes Agent installed.
# Requires: ragger already installed (~/.local/bin/ragger)
#
# What install does:
#   - Copies hermes-plugin/ files into ~/.hermes/plugins/ragger-memory/
#   - Sets memory.provider: ragger in ~/.hermes/config.yaml
#     (conservative merge — only sets the key if it is currently empty)
#
# What uninstall does:
#   - Removes ~/.hermes/plugins/ragger-memory/
#   - Clears memory.provider back to '' if it is currently 'ragger'
#
# Idempotent — safe to re-run.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

info() { echo -e "${GREEN}[+]${NC} $*"; }
warn() { echo -e "${YELLOW}[!]${NC} $*"; }
fail() { echo -e "${RED}[!]${NC} $*" >&2; exit 1; }

HERMES_HOME="$HOME/.hermes"
PLUGIN_DST="$HERMES_HOME/plugins/ragger"
HERMES_CFG="$HERMES_HOME/config.yaml"

# ============================================================
# Uninstall
# ============================================================

if [ "${1:-}" = "--uninstall" ]; then
    echo ""
    info "Uninstalling Ragger memory plugin from Hermes"

    # Remove plugin directory
    if [ -d "$PLUGIN_DST" ]; then
        rm -rf "$PLUGIN_DST"
        info "  removed $PLUGIN_DST"
    else
        info "  $PLUGIN_DST not found — already removed"
    fi

    # Revert memory.provider in config.yaml
    if [ -f "$HERMES_CFG" ] && command -v python3 >/dev/null 2>&1; then
        python3 - "$HERMES_CFG" << 'PYEOF'
import sys, pathlib, shutil, datetime, re

cfg_path = pathlib.Path(sys.argv[1])
lines = cfg_path.read_text(encoding="utf-8").splitlines(keepends=True)

in_memory = False
changed = False

for i, line in enumerate(lines):
    stripped = line.lstrip()
    indent = line[: len(line) - len(stripped)]

    if re.match(r'^memory:\s*(?:#.*)?$', line.rstrip()):
        in_memory = True
        continue

    if in_memory:
        if stripped and not stripped.startswith("#") and not line[0].isspace():
            break  # left the memory block

        m = re.match(r'^(\s+provider:\s*)(.*)$', line.rstrip())
        if m:
            current_val = m.group(2).strip().strip("'\"")
            if current_val == "ragger":
                lines[i] = f"{m.group(1)}''\n"
                changed = True
                print("[+]   memory.provider cleared (was 'ragger')")
            elif current_val:
                print(f"[+]   memory.provider is '{current_val}', not 'ragger' — leaving alone")
            else:
                print("[+]   memory.provider already empty — no change needed")
            break

if changed:
    bak = cfg_path.with_suffix(f".yaml.bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(cfg_path, bak)
        print(f"[+]   backed up → {bak.name}")
    cfg_path.write_text("".join(lines), encoding="utf-8")
    print(f"[+]   updated {cfg_path}")
PYEOF
    elif [ -f "$HERMES_CFG" ]; then
        warn "python3 not found — clear memory.provider manually in $HERMES_CFG"
    fi

    echo ""
    info "Uninstall complete. Restart the Hermes gateway (hermes gateway restart) to pick up the change."
    exit 0
fi

# ============================================================
# Install
# ============================================================

if [ "$(id -u)" -eq 0 ]; then
    fail "Do NOT run install-hermes.sh as root."
fi

cd "$(dirname "$0")/.."
SRC="$(pwd)"

PLUGIN_SRC="$SRC/hermes-plugin"

# --- Preflight ---

if [ ! -d "$HERMES_HOME" ]; then
    fail "Hermes not found at $HERMES_HOME — install Hermes Agent first."
fi

if [ ! -d "$PLUGIN_SRC" ]; then
    fail "Plugin source not found at $PLUGIN_SRC — run from the Ragger repo root."
fi

if [ ! -f "$HOME/.local/bin/ragger" ] && ! command -v ragger >/dev/null 2>&1; then
    warn "ragger binary not found on PATH — install Ragger first (./scripts/install-bin.sh)."
    warn "Continuing anyway; plugin will be inactive until ragger is installed."
fi

echo ""
info "Installing Ragger memory plugin into Hermes at $HERMES_HOME"

# --- Copy plugin files ---

mkdir -p "$PLUGIN_DST"

for f in plugin.yaml __init__.py; do
    if [ -f "$PLUGIN_SRC/$f" ]; then
        cp "$PLUGIN_SRC/$f" "$PLUGIN_DST/$f"
        info "  wrote $PLUGIN_DST/$f"
    else
        fail "Missing $PLUGIN_SRC/$f — repo may be incomplete."
    fi
done

# --- Agent usage instructions (idempotent; preserves the user's edits) ---
# The plugin / MCP server load ~/.ragger/agent-memory-instructions.md at run
# time. Install it if missing. If an edited copy differs from the shipped one,
# keep it and write the shipped version beside it as .new so the user can diff.
INSTR_SRC="$SRC/docs/agent-memory-instructions.md"
INSTR_DST="$HOME/.ragger/agent-memory-instructions.md"
mkdir -p "$HOME/.ragger"
if [ ! -f "$INSTR_SRC" ]; then
    warn "Instructions source missing at $INSTR_SRC — skipping."
elif [ ! -f "$INSTR_DST" ]; then
    cp "$INSTR_SRC" "$INSTR_DST"
    info "  installed $INSTR_DST"
elif cmp -s "$INSTR_SRC" "$INSTR_DST"; then
    info "  $INSTR_DST is up to date"
else
    cp "$INSTR_SRC" "$INSTR_DST.new"
    warn "  kept your $INSTR_DST (it differs from the shipped version)."
    warn "  Shipped copy written to $INSTR_DST.new — diff it, merge, or"
    warn "  adopt it with: mv \"$INSTR_DST.new\" \"$INSTR_DST\""
fi

# --- Wire memory.provider in config.yaml ---

if [ ! -f "$HERMES_CFG" ]; then
    warn "$HERMES_CFG not found — run Hermes once to create it, then re-run this script."
    echo ""
    warn "When config.yaml exists, add manually:"
    warn "    memory:"
    warn "      provider: ragger"
    exit 0
fi

if ! command -v python3 >/dev/null 2>&1; then
    warn "python3 not found — cannot update $HERMES_CFG automatically."
    warn "Add the following manually:"
    warn "    memory:"
    warn "      provider: ragger"
    exit 0
fi

python3 - "$HERMES_CFG" << 'PYEOF'
import sys, pathlib, shutil, datetime, re

cfg_path = pathlib.Path(sys.argv[1])
lines = cfg_path.read_text(encoding="utf-8").splitlines(keepends=True)

in_memory = False
found = False
changed = False
memory_header_idx = None   # index of the "memory:" line
memory_indent = "  "        # indent used for keys inside memory: (default 2 spaces)
insert_idx = None           # where to insert a new provider: line if missing

for i, line in enumerate(lines):
    stripped = line.lstrip()
    indent = line[: len(line) - len(stripped)]

    # Detect the memory: section header (top-level key)
    if re.match(r'^memory:\s*(?:#.*)?$', line.rstrip()):
        in_memory = True
        memory_header_idx = i
        insert_idx = i + 1
        continue

    if in_memory:
        # A new top-level key ends the memory block
        if stripped and not stripped.startswith("#") and not line[0].isspace():
            in_memory = False
            break

        # Track the indent + the last line still inside the memory block,
        # so we know where/how to insert a provider: key if it's missing.
        if stripped and line[0].isspace():
            memory_indent = indent
            insert_idx = i + 1

        # Look for "  provider: <value>"
        m = re.match(r'^(\s+provider:\s*)(.*)$', line.rstrip())
        if m:
            found = True
            current_val = m.group(2).strip().strip("'\"")
            if current_val in ("", "null"):
                lines[i] = f"{m.group(1)}ragger\n"
                changed = True
                print("[+]   memory.provider = ragger")
            elif current_val == "ragger":
                print("[+]   memory.provider already set to ragger — no change needed")
            else:
                print(f"[!]   memory.provider already set to '{current_val}' — leaving alone")
                print( "      To switch to Ragger, set it manually: memory.provider: ragger")
            break

if not found:
    if memory_header_idx is not None:
        # memory: block exists but has no provider key — insert one.
        lines.insert(insert_idx, f"{memory_indent}provider: ragger\n")
        changed = True
        print("[+]   memory.provider key missing — inserted: ragger")
    else:
        # No memory: block at all — append a fresh one.
        if lines and not lines[-1].endswith("\n"):
            lines[-1] += "\n"
        lines.append("memory:\n")
        lines.append("  provider: ragger\n")
        changed = True
        print("[+]   memory: block missing — appended with provider: ragger")

if changed:
    bak = cfg_path.with_suffix(f".yaml.bak-{datetime.date.today().isoformat()}")
    if not bak.exists():
        shutil.copy2(cfg_path, bak)
        print(f"[+]   backed up → {bak.name}")
    cfg_path.write_text("".join(lines), encoding="utf-8")
    print(f"[+]   updated {cfg_path}")
PYEOF

# --- Heal any Hermes core edits our previous installer applied ---
#
# Earlier versions of this installer patched hermes-agent/agent/turn_context.py
# (to pass model= to on_turn_start) and hermes-agent/agent/turn_finalizer.py
# (to fire a post_turn_finalized hook). Both are now unneeded: model= went
# upstream on 2026-09-03, and the Ragger plugin captures via pre_llm_call +
# post_llm_call + on_session_end (0.17.1 migration). Ensure a clean
# upstream tree so Hermes updates don't trip over stale edits.

if command -v git >/dev/null 2>&1; then
    hermes_core="$HOME/.hermes/hermes-agent"
    if [ -d "$hermes_core/.git" ]; then
        files_to_heal="agent/turn_context.py agent/turn_finalizer.py"
        healed_any=0
        for f in $files_to_heal; do
            if [ -f "$hermes_core/$f" ] && \
               git -C "$hermes_core" diff --quiet -- "$f" 2>/dev/null; then
                : # clean, nothing to do
            elif [ -f "$hermes_core/$f" ]; then
                if git -C "$hermes_core" checkout -- "$f" 2>/dev/null; then
                    echo "[+]   restored $f to upstream (stale Ragger patch cleared)"
                    healed_any=1
                else
                    warn "could not restore $hermes_core/$f — check by hand"
                fi
            fi
        done
        if [ "$healed_any" = "0" ]; then
            echo "[+]   Hermes core is clean (no stale Ragger patches to heal)"
        fi
    else
        warn "$hermes_core is not a git checkout — cannot verify Hermes core cleanliness"
    fi
else
    warn "git not found — cannot heal any previous Hermes core patches"
fi

# --- Done ---

echo ""
info "Hermes plugin installed."
echo ""
echo "  Start the Ragger daemon:  ragger start"
echo "  Restart Hermes gateway:   hermes gateway restart  (or restart the Telegram bot)"
echo ""
echo "  To verify: send '/memory' or start a conversation — Hermes will show"
echo "  'Ragger Memory' in the system prompt context block."
echo ""
echo "  To remove:  ./scripts/install-hermes.sh --uninstall"
echo ""
if ! ragger status >/dev/null 2>&1; then
    warn "Ragger daemon is not currently running. Start it with: ragger start"
fi
