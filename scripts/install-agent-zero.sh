#!/bin/bash
# install-agent-zero.sh — Wire Ragger into Agent Zero (X62).
#
# Usage:
#   ./scripts/install-agent-zero.sh /path/to/agent-zero
#   AGENT_ZERO_HOME=/path/to/agent-zero ./scripts/install-agent-zero.sh
#   ./scripts/install-agent-zero.sh /path/to/agent-zero --uninstall
#
# Unlike the other host installers this one takes the Agent Zero ROOT (the
# checkout or deployment dir) as $1 or $AGENT_ZERO_HOME, and refuses to run
# when the root has no `usr/` directory — that is where Agent Zero loads
# user extensions from (helpers/extension.py: USER_EXTENSIONS_FOLDER =
# "usr/extensions"; the loader scans usr/extensions/python/<point>/).
#
# What install does — two drop-in Python user extensions:
#   usr/extensions/python/monologue_start/_80_ragger_user.py
#       monologue_start → POST /message role=user
#       (loop_data.user_message text)
#   usr/extensions/python/monologue_end/_80_ragger_assistant.py
#       monologue_end   → POST /message role=assistant
#       (loop_data.last_response — the final AI response, maintained by
#        agent.py hist_add_ai_response)
# The _80_ prefix orders them after the built-in memory extensions (_50/_51);
# extensions are awaited in filename order. Only agent.number == 0 is
# captured; subagent monologues are skipped.
#
# No host config file is edited, so no ragger binary or MCP registration is
# needed here — the extensions talk to the daemon over HTTP directly.
#
# DOCKER: Agent Zero usually runs in a container, where the Ragger Unix
# socket cannot cross the boundary. The extensions read:
#   RAGGER_URL          default http://host.docker.internal:8432
#   RAGGER_TOKEN        the token, or:
#   RAGGER_TOKEN_FILE   path to a mounted token file
#                       (fallback: ~/.ragger/token if you mount it there)
# The installer prints the exact settings at the end.
#
# Idempotent: re-running refreshes the two files (a dated .bak-<date> copy is
# written first whenever an existing file differs). --uninstall removes
# exactly the two files this installer adds and nothing else.

set -euo pipefail

RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
NC='\033[0m'

info() { echo -e "${GREEN}[+]${NC} $*"; }
warn() { echo -e "${YELLOW}[!]${NC} $*"; }
fail() { echo -e "${RED}[!]${NC} $*" >&2; exit 1; }

if [ "$(id -u)" -eq 0 ]; then
    fail "Do NOT run install-agent-zero.sh as root."
fi

cd "$(dirname "$0")/.."
SRC="$(pwd)"

UNINSTALL=0
ROOT_ARG=""
for arg in "$@"; do
    case "$arg" in
        --uninstall) UNINSTALL=1 ;;
        -*)          fail "Unknown option: $arg" ;;
        *)           [ -z "$ROOT_ARG" ] && ROOT_ARG="$arg" ;;
    esac
done

ROOT="${ROOT_ARG:-${AGENT_ZERO_HOME:-}}"
[ -n "$ROOT" ] || fail "Agent Zero root not given — pass it as \$1 or set AGENT_ZERO_HOME. Example: ./scripts/install-agent-zero.sh ~/PyCharmProjects/agent-zero"
[ -d "$ROOT" ] || fail "Agent Zero root '$ROOT' is not a directory."
ROOT="$(cd "$ROOT" && pwd)"
[ -d "$ROOT/usr" ] || fail "'$ROOT' has no usr/ directory — not an Agent Zero root (user extensions live under usr/extensions/)."

EXT_SRC="$SRC/agent-zero-extension"
[ -d "$EXT_SRC" ] || fail "Extension sources missing at $EXT_SRC — run from a Ragger checkout."

DST_START="$ROOT/usr/extensions/python/monologue_start"
DST_END="$ROOT/usr/extensions/python/monologue_end"
FILE_START="$DST_START/_80_ragger_user.py"
FILE_END="$DST_END/_80_ragger_assistant.py"

# ============================================================
# Uninstall
# ============================================================
if [ "$UNINSTALL" -eq 1 ]; then
    removed=0
    for f in "$FILE_START" "$FILE_END"; do
        if [ -f "$f" ]; then
            rm -f "$f"
            info "removed $f"
            removed=1
        else
            info "no $f — nothing to remove"
        fi
    done
    [ "$removed" -eq 1 ] && info "Done." || info "Done. Nothing was installed here."
    exit 0
fi

# ============================================================
# Install
# ============================================================
install_one() {
    local src="$1" dst="$2"
    [ -f "$src" ] || fail "missing extension source $src"
    if [ -f "$dst" ] && cmp -s "$src" "$dst"; then
        info "  $dst is up to date"
        return
    fi
    if [ -f "$dst" ]; then
        local bak="$dst.bak-$(date +%F)"
        if [ ! -e "$bak" ]; then
            cp -p "$dst" "$bak"
            info "  backed up existing file → $(basename "$bak")"
        fi
    fi
    mkdir -p "$(dirname "$dst")"
    cp "$src" "$dst"
    info "  installed $dst"
}

echo ""
info "Installing Ragger capture extensions into Agent Zero at $ROOT"
install_one "$EXT_SRC/monologue_start/_80_ragger_user.py"      "$FILE_START"
install_one "$EXT_SRC/monologue_end/_80_ragger_assistant.py"   "$FILE_END"

echo ""
info "Done. Restart the Agent Zero server so it loads the extensions."
warn "Agent Zero usually runs inside Docker — the extensions need to reach"
warn "the Ragger daemon over the network (no Unix socket across containers):"
warn "  RAGGER_URL=http://host.docker.internal:8432   (this is the default)"
warn "  RAGGER_TOKEN=<paste the token from ~/.ragger/token on the host>, or"
warn "  RAGGER_TOKEN_FILE=/mnt/ragger/token with the host file mounted, e.g."
warn "    docker run -v \"\$HOME/.ragger/token:/mnt/ragger/token:ro\" \\"
warn "               -e RAGGER_TOKEN_FILE=/mnt/ragger/token \\"
warn "               --add-host=host.docker.internal:host-gateway  (Linux)"
warn "If Agent Zero runs directly on this machine, no env vars are needed:"
warn "the extensions fall back to http://host.docker.internal:8432 only when"
warn "RAGGER_URL is unset — set RAGGER_URL=http://localhost:8432 for a local"
warn "run, and the token is read from ~/.ragger/token automatically."
