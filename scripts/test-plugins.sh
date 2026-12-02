#!/bin/bash
# test-plugins.sh — run every plugin test in tests/plugins/ (X54).
#
# A plugin test is any tests/plugins/test_*.{py,sh,mjs}: .py runs under
# python3, .sh under bash, .mjs under node (skipped, and not counted, when
# node is absent). Tests are self-contained scripts: exit 0 = pass. The
# stand-in daemon for installer/capture tests is tests/plugins/fake_ragger.py
# (never a real Ragger, never the live HOME).
#
# Prints `plugin tests: <passed>/<total>` and exits non-zero on any failure.
set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DIR="$SCRIPT_DIR/../tests/plugins"

passed=0
total=0
failed=0

for f in "$DIR"/test_*.py "$DIR"/test_*.sh "$DIR"/test_*.mjs; do
    [ -e "$f" ] || continue
    case "$f" in
        *.py)  runner=(python3 "$f") ;;
        *.sh)  runner=(bash "$f") ;;
        *.mjs)
            if ! command -v node >/dev/null 2>&1; then
                echo "SKIP $(basename "$f") (node not found)"
                continue
            fi
            runner=(node "$f")
            ;;
    esac
    total=$((total + 1))
    name="$(basename "$f")"
    echo "--- plugin test: $name"
    if "${runner[@]}"; then
        passed=$((passed + 1))
    else
        failed=$((failed + 1))
        echo "FAIL: $name"
    fi
done

echo "plugin tests: $passed/$total"
[ "$failed" -eq 0 ]
