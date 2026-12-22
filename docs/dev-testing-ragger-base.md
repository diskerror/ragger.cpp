# Developer Testing Against a DB Copy — `--ragger-base`

## What This Is

`--ragger-base <dir>` is an undocumented, testing-only CLI flag that relocates
Ragger's *entire* on-disk footprint (DB, logs, models, recipes, formats,
socket, token, stats.db, agent-memory-instructions.md) to `<dir>` instead of
`~/.ragger`. It's the standard way to exercise migrations, reindexing, or any
destructive change against a real copy of your data without touching the live
DB. See `src/config.cpp` (path helpers) and `src/util/fs.cpp`
(`ragger_base_dir()` / `set_ragger_base_override()`) for the implementation.

**Never touch `~/.ragger/memories.db` directly for testing.** Always copy it
first.

The flag is registered through `add_hidden_options()` and is deliberately
absent from `--help`. That is intentional: it exists for development and
migration rehearsal, not for end users, and documenting it on the help screen
would invite exactly the production use it is meant to avoid. Keep it
documented here and leave the help output alone.

**Any change that rewrites user data — a migration, a settings cleanup, a
reindex, a backfill — is rehearsed against a copy before it is run live.**
Passing tests are not sufficient evidence for a data change, because the
tests build their own throwaway databases and never see the shape of real
data.

## Standard Setup

Scratch copies go on `/Volumes/Intel2`, not `/tmp`: a real `memories.db` runs
to hundreds of megabytes, a WAL can grow to many times that during a bulk
verb, and `/tmp` is both small and cleared out from under you.

```bash
SCRATCH=/Volumes/Intel2/ragger-scratch
mkdir -p "$SCRATCH"

# .backup, not cp: consistent even while the live daemon is running
semqlite ~/.ragger/memories.db ".backup $SCRATCH/memories.db"

# REQUIRED: bump the port so this copy can never cross-talk with a live daemon
semqlite "$SCRATCH/memories.db" \
  "INSERT OR REPLACE INTO settings(key,value) VALUES('port','18432');"

ragger --ragger-base "$SCRATCH" <command>
```

Use Reid's `semqlite` (not plain `sqlite3`) when hand-inspecting a copy.

## Why the Port Bump Is Mandatory

`--ragger-base` correctly relocates the config/DB footprint: `init_config()`
overlays the `settings` table from the COPY's DB (via `resolved_db_path()`),
so `cfg.port` reflects whatever the copy's `settings` table says.

The catch: many CLI commands (`count`, etc.) first call
`client.is_available()` against `cfg.bind_address:cfg.port` to see if a daemon
is already serving that DB, and route through it if so. A straight file copy
of `~/.ragger/memories.db` still has the LIVE daemon's port in its `settings`
row. Result: `is_available()` succeeds (it finds the real live daemon, which
is in fact running and healthy) and the command silently talks to your LIVE
daemon/DB instead of the throwaway copy — no error, no warning, just silently
wrong results, because from the client's point of view a real daemon
answered.

Bumping the copy's `port` setting to an unused value guarantees
`is_available()` fails for the copy, so every command falls through to
opening the copy's DB directly (`RaggerMemory memory(db_path)`) — the actual
isolated behavior a test needs.

This is **usage discipline, not a code bug** — `--ragger-base` itself works
correctly; forgetting the port bump is what causes cross-talk.

## Quick Sanity Check

Confirm you're actually isolated before trusting any other test output:

```bash
# Pick a value obviously not your real row count
ragger --ragger-base "$SCRATCH" count
```

If this returns your live count instead of the copy's, the port bump didn't
take — check `settings.port` in the copy again.

## Commands That Always Bypass the Daemon

Some subcommands (e.g. `ragger decision list`) construct `RaggerMemory`
directly and never consult `client.is_available()` at all — they're safe to
use for verification even without the port bump, but bumping the port is
still the standard/required setup so any command works consistently.

## Idempotency

Re-run the same command/migration against the same copy a second time and
confirm no error and no double-application (row counts don't change,
duplicate columns aren't added, etc.) before considering a step verified.

## Verifying a Data Change

Capture the before state, run the change, diff it. For a `settings` cleanup:

```bash
semqlite -readonly "$SCRATCH/memories.db" \
  "SELECT key, length(value) FROM settings ORDER BY key;" > /Volumes/Intel2/ragger-scratch/before.txt
```

Run the new binary against the copy, dump the same query to `after.txt`, and
`diff` them. Exactly the intended keys must disappear and nothing else may
change. Confirm the binary under test is a build of the branch you think it
is before trusting any of it.

Delete the scratch copy when done and check free space; a bulk verb can leave
a `-wal` far larger than the database.
