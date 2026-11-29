/**
 * message_archive.h — append-only JSONL message archive (design doc §5).
 *
 * One JSON object per line, appended to a monthly file
 * `<dir>/YYYY-MM.jsonl`, written the moment a message arrives. The month is
 * chosen from the message's own `d` (epoch milliseconds) in LOCAL time.
 *
 * This class is pure file I/O: it knows nothing about SQLite, the backend,
 * or turns. That is what makes it cheap to test. Rotation/compression of
 * finished months is NOT here (X50); append never rewrites a `.gz` — a late
 * message for an already-compressed month simply reopens the plain
 * `YYYY-MM.jsonl` beside it.
 *
 * Failure policy (rule 11): append() never throws. On any failure it logs
 * at warning level and returns false; capture must never be lost because
 * the archive could not be written.
 */
#pragma once

#include <cstdint>
#include <filesystem>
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

class MessageArchive {
public:
    /// `dir` is <base>/messages; it is created on first append if missing,
    /// including parents.
    explicit MessageArchive(std::filesystem::path dir);

    /// Append one record as a single compact JSONL line, flushed. Returns
    /// false (and logs a warning) on any failure. Never throws.
    bool append(const ArchiveMessage& m) noexcept;

private:
    std::filesystem::path dir_;
};

} // namespace ragger
