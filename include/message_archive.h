/**
 * message_archive.h — append-only JSONL message archive (design doc §5).
 *
 * One JSON object per line, appended to a monthly file
 * `<dir>/messages-YYYY-MM.jsonl`, written the moment a message arrives. The month is
 * chosen from the message's own `d` (epoch milliseconds) in LOCAL time.
 *
 * This class is pure file I/O: it knows nothing about SQLite, the backend,
 * or turns. That is what makes it cheap to test. Rotation/compression of
 * finished months lives here too (X50, rotate()); append never rewrites a
 * a late message for an already-compressed month simply reopens the
 * plain `messages-YYYY-MM.jsonl` beside it, and the next rotate() merges them.
 *
 * Failure policy (rule 11): append() never throws. On any failure it logs
 * at warning level and returns false; capture must never be lost because
 * the archive could not be written.
 */
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace ragger {

/// One archive record. The JSON keys written for these fields are
/// p, t, m, s, d, a, r, i — in exactly that order, omitting nothing even
/// when empty (design §5 "Record fields").
struct ArchiveMessage {
    std::string party;         ///< "user" | "agent" (archive vocabulary); never empty
    std::string text;          ///< message text; "" allowed
    std::string model;         ///< model name; "" when unknown
    std::string session_guid;  ///< session GUID; "" allowed
    int64_t d_ms = 0;          ///< epoch MILLISECONDS (not seconds); never 0
    std::string agent;         ///< agent label, e.g. "Hermes Telegram"; "" allowed
    int r = 0;                 ///< 0 = new, 1 = update/replacement
    std::string source_id;     ///< host/platform message id; "" when absent
};

/// DB role -> archive party: "assistant" -> "agent", "user" -> "user".
/// The role/party mapping lives here and nowhere else, both directions, so
/// intake (X46) and turn-archive (X51) cannot disagree.
std::string party_for_role(const std::string& role);

/// Archive party -> DB role: "agent" -> "assistant", "user" -> "user".
std::string role_for_party(const std::string& party);

/// Epoch seconds (the DB unit) -> epoch milliseconds (the archive unit).
/// Safe past 32-bit: the arithmetic is 64-bit end to end.
int64_t epoch_ms_from_seconds(int64_t seconds);

/// Epoch milliseconds -> epoch seconds, truncating toward zero
/// (1764300123999 -> 1764300123).
int64_t epoch_seconds_from_ms(int64_t ms);

/// X53: the archive directory's name under the ragger base — `<base>/history`
/// (the `history/` directory leaves room for other record types later; each
/// file's `messages-` prefix names its type). ONE constant so the three
/// construction sites (src/sqlite/write.cpp, src/server.cpp) and the tests
/// cannot disagree.
inline constexpr const char* kArchiveDirName = "history";

/// Full archive directory for the current base: <base>/history. The three
/// production construction sites all build it here, so they cannot drift.
std::filesystem::path message_archive_dir();

class MessageArchive {
public:
    /// `dir` is <base>/history (see kArchiveDirName / message_archive_dir());
    /// it is created on first append if missing, including parents.
    explicit MessageArchive(std::filesystem::path dir);

    /// Append one record as a single compact JSONL line, flushed. Returns
    /// false (and logs a warning) on any failure. Never throws.
    bool append(const ArchiveMessage& m) noexcept;

    /// X50: rotate finished months. For every `messages-YYYY-MM.jsonl` in
    /// the directory whose month is strictly earlier than the month of
    /// `now_ms` (local time — the same zone append() uses), write
    /// `messages-YYYY-MM.jsonl.gz` at gzip level 9, then VERIFY before
    /// deleting:
    /// decompress the `.gz` and compare byte count and a content hash
    /// against the original. Only on an exact match is the plain file
    /// deleted. On any mismatch or error both files are kept, nothing is
    /// deleted, the failure is logged at error level, and the month is not
    /// counted — a later tick retries. If the `.gz` already exists (a late
    /// message reopened a compressed month) it is never overwritten: the
    /// two sets of lines are merged (old first), recompressed to a temp
    /// name, verified, then swapped in. Returns the number of files
    /// compressed. Never throws.
    int rotate(int64_t now_ms) noexcept;

    /// Test seam (X50): `hook` is invoked with the path of each freshly
    /// written `.gz` immediately before verification, so a test can corrupt
    /// it and prove verify-before-delete. Production never sets this.
    static void set_rotate_test_hook(
        std::function<void(const std::filesystem::path&)> hook);

private:
    std::filesystem::path dir_;
};

} // namespace ragger
