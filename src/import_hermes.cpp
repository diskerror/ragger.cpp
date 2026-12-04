/**
 * X72: Hermes state.db reader (SQLite `sessions` + `messages`).
 *
 * The database is opened STRICTLY read-only —
 *   sqlite3_open_v2("file:<path>?mode=ro&immutable=1",
 *                   SQLITE_OPEN_READONLY | SQLITE_OPEN_URI)
 * — never written, and `immutable=1` means SQLite never creates a sidecar
 * WAL/journal next to someone else's live database.
 *
 * Row filter (messages): role IN ('user','assistant'); content present
 * and not blank; _compressed_summary = 0 (those rows are synthetic
 * replacements — we keep the originals, which may carry compacted = 1, so
 * `compacted` is deliberately NOT filtered). `active`, `hidden` and
 * `archived` are NOT filtered either: hidden is a UI flag and archived
 * just means the user set a session aside — Hermes messages import as
 * liberally as possible.
 *
 * Per-message source id (`i`): COALESCE(NULLIF(message_uid,''),
 * CAST(id AS TEXT)). platform_message_id is the inbound id (Telegram etc.)
 * and can collide across Hermes sessions, so it is never the dedup key.
 *
 * Agent label (`a`): "hermes" plus a hyphenated sessions.source when
 * non-empty ("hermes-cli", "hermes-telegram") — matching how the live
 * Hermes plugin labels capture. Model (`m`): sessions.model joined in,
 * "" when NULL.
 */
#include "import_sources.h"
#include "Logger.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <format>
#include <optional>
#include <string>
#include <vector>

namespace ragger {

namespace {

/// "telegram" -> "hermes-telegram"; empty source -> "hermes". Spaces and
/// underscores hyphenate; the label stays lowercase like the plugin's.
std::string hermes_agent_label(const std::string& source) {
    std::string s;
    for (char c : source) {
        if (c == ' ' || c == '_') c = '-';
        s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    // Trim stray hyphens at either end of the (hyphenated) source.
    while (!s.empty() && s.front() == '-') s.erase(s.begin());
    while (!s.empty() && s.back() == '-') s.pop_back();
    return s.empty() ? std::string("hermes") : "hermes-" + s;
}

struct HermesMsg {
    std::string role;
    std::string text;
    std::string source_id;
    int64_t ms = 0;
};

} // anonymous

std::vector<ImportTurn> parse_hermes(const std::string& path) {
    std::vector<ImportTurn> out;

    sqlite3* db = nullptr;
    const std::string uri = "file:" + path + "?mode=ro&immutable=1";
    if (sqlite3_open_v2(uri.c_str(), &db,
                        SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                        nullptr) != SQLITE_OK) {
        const std::string err = db ? sqlite3_errmsg(db) : "open failed";
        if (db) sqlite3_close_v2(db);
        Diskerror::Logger::warn(std::format(
            "import hermes: cannot open {} read-only: {}", path, err));
        return out;
    }

    // Sessions in chronological order; the Ragger guid is the Hermes
    // sessions.id verbatim.
    std::vector<std::pair<std::string, std::string>> sessions;  // (id, model)
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT id, COALESCE(model, '') FROM sessions ORDER BY started_at",
                -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const auto* id = sqlite3_column_text(st, 0);
                const auto* model = sqlite3_column_text(st, 1);
                if (id) sessions.emplace_back(
                    reinterpret_cast<const char*>(id),
                    model ? reinterpret_cast<const char*>(model) : "");
            }
        } else {
            Diskerror::Logger::warn(std::format(
                "import hermes: {} has no readable sessions table: {}",
                path, sqlite3_errmsg(db)));
        }
        if (st) sqlite3_finalize(st);
    }

    for (const auto& [sid, model] : sessions) {
        sqlite3_stmt* st = nullptr;
        const char* sql =
            "SELECT COALESCE(NULLIF(message_uid,''), CAST(id AS TEXT)), "
            "       role, content, timestamp "
            "FROM messages "
            "WHERE session_id = ? "
            "  AND role IN ('user','assistant') "
            "  AND content IS NOT NULL AND length(trim(content)) > 0 "
            "  AND _compressed_summary = 0 "
            "ORDER BY timestamp, id";
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) {
            Diskerror::Logger::warn(std::format(
                "import hermes: session {} message query failed: {}",
                sid, sqlite3_errmsg(db)));
            if (st) sqlite3_finalize(st);
            continue;   // rule 11: one bad session never stops the run
        }
        sqlite3_bind_text(st, 1, sid.c_str(), -1, SQLITE_TRANSIENT);

        std::vector<HermesMsg> msgs;
        while (sqlite3_step(st) == SQLITE_ROW) {
            HermesMsg m;
            const auto* i = sqlite3_column_text(st, 0);
            const auto* role = sqlite3_column_text(st, 1);
            const auto* content = sqlite3_column_text(st, 2);
            m.source_id = i ? reinterpret_cast<const char*>(i) : "";
            m.role = role ? reinterpret_cast<const char*>(role) : "";
            m.text = content ? reinterpret_cast<const char*>(content) : "";
            // timestamp is REAL seconds (Hermes stores time.time());
            // the archive's d is milliseconds.
            m.ms = static_cast<int64_t>(sqlite3_column_double(st, 3) * 1000.0);
            msgs.push_back(std::move(m));
        }
        sqlite3_finalize(st);

        const std::string agent = hermes_agent_label(
            // sessions.source: re-read cheaply per session (small table).
            [db, &sid]() -> std::string {
                sqlite3_stmt* q = nullptr;
                std::string src;
                if (sqlite3_prepare_v2(db, "SELECT COALESCE(source,'') FROM sessions WHERE id = ?",
                                       -1, &q, nullptr) == SQLITE_OK) {
                    sqlite3_bind_text(q, 1, sid.c_str(), -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(q) == SQLITE_ROW) {
                        const auto* s = sqlite3_column_text(q, 0);
                        if (s) src = reinterpret_cast<const char*>(s);
                    }
                }
                if (q) sqlite3_finalize(q);
                return src;
            }());

        struct Pending { std::string ts, text, id; };
        std::optional<Pending> pending;
        for (const auto& m : msgs) {
            const std::string ts = m.ms > 0 ? epoch_ms_to_iso8601(m.ms) : std::string();
            if (m.role == "user") {
                if (pending)
                    out.push_back({pending->ts, pending->text, "", sid, "hermes",
                                   pending->id, "", agent, model});
                pending = Pending{ts, m.text, m.source_id};
            } else {   // assistant
                if (pending) {
                    out.push_back({pending->ts, pending->text, m.text, sid, "hermes",
                                   pending->id, m.source_id, agent, model});
                    pending.reset();
                }
                // A leading assistant with no user prompt is dropped.
            }
        }
        if (pending)
            out.push_back({pending->ts, pending->text, "", sid, "hermes",
                           pending->id, "", agent, model});
    }

    sqlite3_close_v2(db);

    apply_import_filters(out);
    return out;
}

} // namespace ragger
