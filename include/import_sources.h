/**
 * import_sources.h — X72 multi-source conversation import.
 *
 * One parser per new source format (OpenClaw session JSONL, Hermes
 * state.db, Gemini CLI chat JSON), plus the shared filter chain every
 * one of them runs its pairs through, the single dispatcher main.cpp's
 * `import-conversations` calls, and the per-format default paths.
 *
 * All parsers return every session's turns in source order; each
 * ImportTurn carries its session guid (and, for these sources, the
 * host's per-message ids / agent label / model — see ImportTurn).
 * A broken file logs a warning and the run continues with the next
 * file (rule 11); nothing is ever written to the source.
 */
#pragma once

#include "import.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ragger {

/// The shared filter chain (design §1 step 5), lifted out of
/// `parse_telegram_chat`'s inline loop. Applied in order to already
/// paired turns:
///   1. a user turn whose text is a bare command (`is_bare_command`) is
///      dropped, and the NEXT turn's assistant reply is dropped with it
///      (the old `drop_bot_reply` flag);
///   2. an assistant text goes through `strip_tool_preamble` — empty
///      after the strip leaves the turn with no assistant text;
///   3. a turn with empty user text is dropped.
/// Called from `parse_telegram`, `parse_openclaw`, `parse_hermes` and
/// `parse_gemini_cli`. `parse_claude_code` / `parse_claude_web` keep
/// their own filters (they never used the Telegram preamble stripper).
void apply_import_filters(std::vector<ImportTurn>& inout);

/// Parse OpenClaw session JSONL (one session per file). `path` may be a
/// single file or a folder listed non-recursively. A folder accepts
/// `*.jsonl` always and `*.jsonl.deleted.*` only when `include_deleted`
/// is set; `sessions.json`, `*.trajectory.jsonl`,
/// `*.trajectory-path.json`, `*.bak` and `*.jsonl.reset.*` are never
/// transcripts and are always skipped, as is any file whose first
/// non-blank line fails to parse as JSON (logged once, run continues).
std::vector<ImportTurn> parse_openclaw(const std::string& path,
                                       bool include_deleted = false);

/// Parse a Hermes state.db (SQLite `sessions` + `messages`). Opened
/// strictly read-only (`file:<path>?mode=ro&immutable=1`); never writes,
/// never creates a sidecar WAL. Sessions in `started_at` order, messages
/// per session in `(timestamp, id)` order.
std::vector<ImportTurn> parse_hermes(const std::string& path);

/// Parse Gemini CLI chat JSON (one session per file). `path` may be a
/// single `session-*.json` or a root scanned for `session-*.json`
/// directly inside it and under `<child>/chats/session-*.json` (the
/// `~/.gemini/tmp/<project-hash>/chats/` layout).
std::vector<ImportTurn> parse_gemini_cli(const std::string& path);

/// Single dispatch point for the conversation-import formats: runs the
/// parser matching `fmt` on `path`. `include_deleted` only affects
/// OpenClaw. Returns an empty vector for formats handled elsewhere
/// (claude code/web/telegram are dispatched directly in main.cpp).
std::vector<ImportTurn> parse_import_source(ConversationFormat fmt,
                                            const std::string& path,
                                            bool include_deleted = false);

/// The default source path for a multi-source format name
/// ("openclaw" | "hermes" | "gemini_cli"), expanded from `~`. Returns
/// "" for any other name — callers treat "" as "this format needs an
/// explicit path".
std::string default_import_path(const std::string& format);

/// ISO-8601 UTC ("YYYY-MM-DDTHH:MM:SS[.mmm][Z]") -> epoch milliseconds.
/// Returns -1 when the string doesn't parse. Shared by the readers whose
/// sources carry ISO timestamps (`parse_claude_code` itself never
/// parsed timestamps — it passed the source string through — so there
/// was no existing helper to reuse).
int64_t iso8601_to_epoch_ms(const std::string& iso);

/// Epoch milliseconds -> ISO-8601 UTC with millisecond precision
/// ("YYYY-MM-DDTHH:MM:SS.mmmZ"). The canonical timestamp every new
/// reader puts on ImportTurn.timestamp, so `filter_turns` and main.cpp's
/// `to_db_ts` keep working unchanged.
std::string epoch_ms_to_iso8601(int64_t ms);

} // namespace ragger
