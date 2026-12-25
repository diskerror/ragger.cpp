/**
 * sqlite/ddl.h — canonical CREATE TABLE statements shared by create_schema()
 * and the 0.16 -> 0.17 migration leg (PHASE4 Step 4). One definition per
 * table, no retyped copies: the leg passes the *_rebuild name, the fresh
 * schema passes the real name. Text follows
 * ownCloud/Ragger/v0.17-rework/schema-0.17.ddl.sql (the target DDL for every
 * table new or rebuilt in 0.17); the migration SQL sections are transcribed
 * in src/sqlite/schema.cpp with a comment until Phase 9 reconciles them.
 */
#pragma once

#include <format>
#include <string>

namespace ragger::sqlite::ddl {

// Turn "CREATE TABLE x" / "CREATE INDEX x" / "CREATE UNIQUE INDEX x" into
// the IF NOT EXISTS form (create_schema() side; the leg uses the plain
// canonical text because it creates rebuilt tables exactly once).
inline std::string if_not_exists(std::string ddl) {
    auto replace_all = [&](const std::string& from, const std::string& to) {
        for (size_t pos = 0; (pos = ddl.find(from, pos)) != std::string::npos; pos += to.size())
            ddl.replace(pos, from.size(), to);
    };
    replace_all("CREATE TABLE ", "CREATE TABLE IF NOT EXISTS ");
    replace_all("CREATE UNIQUE INDEX ", "CREATE UNIQUE INDEX IF NOT EXISTS ");
    replace_all("CREATE INDEX ", "CREATE INDEX IF NOT EXISTS ");
    replace_all("CREATE TRIGGER ", "CREATE TRIGGER IF NOT EXISTS ");
    return ddl;
}

// sessions — grouping key only (guid + title).
// started_on/ended_on are INTEGER epochs kept for historical rows only:
// X70 (decision 2337) stopped maintaining them — new writes leave them
// NULL, existing values stay unread, and every reader derives the span
// from the session's turns. Dropped: project_id.
// LR S81 (D5): unigram_count/bigram_count are the text-index TF denominators
// for the FTS-only title corpus (sessions.name); no embedding column.
inline std::string sessions(const std::string& name) {
    return std::format(R"(CREATE TABLE {} (
                session_id  INTEGER PRIMARY KEY AUTOINCREMENT,
                guid        TEXT NOT NULL UNIQUE,
                name        TEXT,
                name_source TEXT,
                started_on  INTEGER,
                ended_on    INTEGER,
                created_at  INTEGER NOT NULL DEFAULT (unixepoch()),
                unigram_count INTEGER NOT NULL DEFAULT 0,
                bigram_count  INTEGER NOT NULL DEFAULT 0
            ))", name);
}

// messages (X44) — staging area for the message workspace / eager-but-settled
// turn assembly (messages-and-turn-archive-2026-11-28). One row per arriving
// message; rows are deleted at close. created_at/received_at are epoch
// MILLISECONDS — a contract, not a type (INTEGER either way). Deliberately
// NO index (near-empty staging area), no embedding column, no terms junction,
// no view (transient, never inspected as history). Additive like knowledge:
// created by the launch gate on every open, no migration leg, no version
// stamp — kExpectedDbVersion stays "0.17".
inline std::string messages() {
    return R"(CREATE TABLE messages (
                message_id      INTEGER PRIMARY KEY AUTOINCREMENT,
                session_id      INTEGER NOT NULL REFERENCES sessions(session_id),
                role            TEXT    NOT NULL,
                text            TEXT    NOT NULL,
                created_at      INTEGER NOT NULL,
                model_id        INTEGER REFERENCES models(model_id),
                agent           TEXT,
                source_id       TEXT,
                received_at     INTEGER NOT NULL
            ))";
}

// knowledge (PHASE7) — ONE table for decision | insight | note, replacing
// decisions + insights. kind has no CHECK (the vocabulary may grow).
// supersedes is self-referential and MAY cross kinds (insight -> decision
// promotion). Column order is the canonical §4 order (migration test pins
// it). Text matches schema-0.17.ddl.sql / migrate-0.16-to-0.17.sql §4.
inline std::string knowledge(const std::string& name = "knowledge") {
    return std::format(R"(CREATE TABLE {} (
                knowledge_id INTEGER PRIMARY KEY AUTOINCREMENT,
                kind        TEXT NOT NULL,            -- decision | insight | note (no CHECK)
                text        TEXT NOT NULL,
                status      TEXT NOT NULL DEFAULT 'current',
                tags        TEXT NOT NULL DEFAULT '',
                trigger     TEXT,
                rationale   TEXT,
                scope       TEXT,
                supersedes  INTEGER REFERENCES knowledge(knowledge_id),
                session_id  INTEGER REFERENCES sessions(session_id) ON DELETE SET NULL,
                model_id    INTEGER REFERENCES models(model_id),
                created_at  INTEGER NOT NULL DEFAULT (unixepoch()),
                unigram_count INTEGER NOT NULL DEFAULT 0,
                bigram_count  INTEGER NOT NULL DEFAULT 0,
                embedding_version INTEGER,
                embedding   BLOB
            ))", name);
}

inline std::string knowledge_indexes(const std::string& name = "knowledge") {
    return std::format(R"(
        CREATE INDEX idx_{}_kind       ON {}(kind);
        CREATE INDEX idx_{}_status     ON {}(status);
        CREATE INDEX idx_{}_supersedes ON {}(supersedes);
        CREATE INDEX idx_{}_session    ON {}(session_id);
        CREATE INDEX idx_{}_created_at ON {}(created_at);
        CREATE INDEX idx_{}_embedding_version ON {}(embedding_version);
    )", name, name, name, name, name, name, name, name, name, name, name, name);
}

// Evidence points at EPISODES (D2, LR S80): CASCADE on the knowledge side,
// RESTRICT on the episode side (an episode with evidence cannot vanish from
// under a claim). Replaces knowledge_turn_evidence.
inline std::string knowledge_episode_evidence() {
    return R"(CREATE TABLE knowledge_episode_evidence (
                knowledge_id INTEGER NOT NULL REFERENCES knowledge(knowledge_id) ON DELETE CASCADE,
                episode_id   INTEGER NOT NULL REFERENCES episodes(episode_id) ON DELETE RESTRICT,
                PRIMARY KEY (knowledge_id, episode_id)
            ))";
}

// Evidence at document-chunk level (written from Phase 11; exists now so the
// FK target and the SET NULL semantics are testable). document_id SET NULL
// keeps the breadcrumb (document_source_path) alive after delete-doc.
inline std::string knowledge_document_evidence() {
    return R"(CREATE TABLE knowledge_document_evidence (
                evidence_id          INTEGER PRIMARY KEY,
                knowledge_id         INTEGER NOT NULL REFERENCES knowledge(knowledge_id) ON DELETE CASCADE,
                document_id          INTEGER REFERENCES documents(document_id) ON DELETE SET NULL,
                document_source_path TEXT NOT NULL,   -- breadcrumb: survives delete-doc
                chunk_index          INTEGER,         -- breadcrumb hint for relink
                UNIQUE (knowledge_id, document_id)
            ))";
}

inline std::string knowledge_episode_evidence_indexes() {
    // Reverse lookup (which knowledge cites an episode) and the
    // ON DELETE RESTRICT FK probe both key on episode_id; the PK
    // (knowledge_id, episode_id) cannot serve them. Part of the
    // schema-0.17.ddl.sql contract.
    return R"(CREATE INDEX idx_knowledge_episode_evidence_ep ON knowledge_episode_evidence(episode_id))";
}

inline std::string knowledge_document_evidence_indexes() {
    return R"(CREATE INDEX idx_knowledge_document_evidence_doc ON knowledge_document_evidence(document_id))";
}

// episodes (PHASE5) — narrative segments over consecutive turn summaries.
// Episodes are derived text and are replaced in place (no supersede chain).
// modified_on is the time the text was last written (stamped on insert and
// on every in-place replace) -- and ONLY then. A member turn summary changing
// underneath does not move it; turn_summaries.stale carries that. The only
// meaningful content of an episode is its text, so re-summarizing under a new
// model updates text, model_id and modified_on together. New at 0.17 (never rebuilt), so no name
// parameter. span_start/span_end are epoch seconds of first/last member. The
// unique index allows only ONE episode per (session, span_start).
// locked = 1 means the episode can no longer be rebuilt from its source (its
// turn summaries were culled): it is never re-summarized and never receives
// late rows. Nothing sets it yet (the cull feature comes later); the
// summarizer/selection paths only enforce it.
// X74: span_end is NULL = open episode (X74); the first user message of a
// session creates a row with span_end NULL, and close UPDATEs it in place.
// Existing 0.17 DBs (NOT NULL) are relaxed in place at open by
// relax_episodes_span_end_in_place() — db_version stays "0.17".
inline std::string episodes() {
    return R"(CREATE TABLE episodes (
                episode_id  INTEGER PRIMARY KEY AUTOINCREMENT,
                text        TEXT NOT NULL,
                tags        TEXT NOT NULL DEFAULT '',
                session_id  INTEGER REFERENCES sessions(session_id) ON DELETE SET NULL,
                model_id    INTEGER REFERENCES models(model_id),
                span_start  INTEGER NOT NULL,
                span_end    INTEGER,
                modified_on INTEGER NOT NULL DEFAULT (unixepoch()),
                locked      INTEGER NOT NULL DEFAULT 0,
                unigram_count INTEGER NOT NULL DEFAULT 0,
                bigram_count  INTEGER NOT NULL DEFAULT 0,
                embedding_version INTEGER,
                embedding   BLOB
            ))";
}

inline std::string episodes_indexes() {
    return R"(
        CREATE INDEX idx_episodes_session    ON episodes(session_id);
        CREATE INDEX idx_episodes_span_start ON episodes(span_start);
        CREATE INDEX idx_episodes_embedding_version ON episodes(embedding_version);
        CREATE UNIQUE INDEX idx_episodes_session_span_uniq
            ON episodes(session_id, span_start);
    )";
}

// X74: episode invariants as SQLite triggers — the belt-and-braces to the
// store_episode_close code check: a stray UPDATE from a future call site
// can't silently break them. Installed from create_schema() after the
// episodes table exists (and after relax_episodes_span_end_in_place(), which
// drops them with the old table); CREATE TRIGGER IF NOT EXISTS is idempotent.
// NOTE: in a BEFORE INSERT trigger SQLite reports NEW.episode_id as -1 for
// inserts that do not name the column (verified on 3.54.1), so the guard
// fires for EVERY overlapping insert — autoincrement included. The
// self-exclusion clause only matters for explicit-id inserts. The "already
// closed" duplicate-span contract is preserved by the pre-check in
// store_episode_close (the trigger aborts before the unique index would).
inline std::string episodes_guard_triggers() {
    return R"(
CREATE TRIGGER IF NOT EXISTS episodes_guard_insert
BEFORE INSERT ON episodes
BEGIN
  SELECT CASE
    WHEN NEW.span_end IS NOT NULL
     AND EXISTS (SELECT 1 FROM episodes
                  WHERE session_id = NEW.session_id
                    AND episode_id != NEW.episode_id
                    AND span_start <= NEW.span_end
                    AND (span_end IS NULL OR span_end >= NEW.span_start))
    THEN RAISE(ABORT, 'episodes: insert would overlap another episode in this session')
  END;
END;

CREATE TRIGGER IF NOT EXISTS episodes_guard_update
BEFORE UPDATE OF span_start, span_end ON episodes
BEGIN
  SELECT CASE
    WHEN NEW.span_start != OLD.span_start
    THEN RAISE(ABORT, 'episodes: span_start is immutable')
    WHEN OLD.span_end IS NOT NULL
         AND (NEW.span_end IS NULL OR NEW.span_end < OLD.span_end)
    THEN RAISE(ABORT, 'episodes: span_end on a closed row may only grow')
    WHEN NEW.span_end IS NOT NULL
         AND EXISTS (SELECT 1 FROM episodes
                      WHERE session_id = NEW.session_id
                        AND episode_id != NEW.episode_id
                        AND span_start <= NEW.span_end
                        AND (span_end IS NULL OR span_end >= NEW.span_start))
    THEN RAISE(ABORT, 'episodes: update would overlap another episode in this session')
  END;
END;
    )";
}

// turn_summaries — one row per summarized turn. Rebuilt at 0.17 to add
// episode_id (recorded membership; replaces the BETWEEN heuristic) and to
// place it in canonical column order. session_id gains ON DELETE SET NULL.
// X22: `stale` counts merges of the source turn that the summary
// text does not reflect yet — the refresh queue's persistent retry counter.
inline std::string turn_summaries(const std::string& name) {
    return std::format(R"(CREATE TABLE {} (
                turn_summary_id  INTEGER PRIMARY KEY AUTOINCREMENT,
                text             TEXT,
                turn_id          INTEGER REFERENCES turns(turn_id) ON DELETE SET NULL,
                session_id       INTEGER REFERENCES sessions(session_id) ON DELETE SET NULL,
                episode_id       INTEGER REFERENCES episodes(episode_id) ON DELETE SET NULL,
                turn_model_id    INTEGER REFERENCES models(model_id),
                summary_model_id INTEGER REFERENCES models(model_id),
                turn_datetime    INTEGER NOT NULL,
                summarized_on    INTEGER NOT NULL DEFAULT (unixepoch()),
                unigram_count    INTEGER NOT NULL DEFAULT 0,
                bigram_count     INTEGER NOT NULL DEFAULT 0,
                -- number of merges of the source turn not yet reflected in `text`; 0 = fresh
                stale            INTEGER NOT NULL DEFAULT 0,
                embedding_version INTEGER,
                embedding        BLOB
            ))", name);
}

// Indexes + the orphan-protection trigger. The trigger names the FINAL table
// (no parameter): call it after the rebuild's RENAME (dropping a table drops
// its triggers). ''-text marker rows stay deletable so
// reset_abandoned_turn_summaries() keeps working.
inline std::string turn_summaries_indexes_and_trigger() {
    return R"(
        CREATE INDEX idx_turn_summaries_turn_id    ON turn_summaries(turn_id);
        CREATE INDEX idx_turn_summaries_session_id ON turn_summaries(session_id);
        CREATE INDEX idx_turn_summaries_episode_id ON turn_summaries(episode_id);
        CREATE INDEX idx_turn_summaries_datetime   ON turn_summaries(turn_datetime);
        CREATE INDEX idx_turn_summaries_embedding_version ON turn_summaries(embedding_version);
        CREATE INDEX idx_turn_summaries_stale ON turn_summaries(turn_summary_id) WHERE stale > 0;
        CREATE UNIQUE INDEX idx_turn_summaries_turn_id_uniq
            ON turn_summaries(turn_id) WHERE turn_id IS NOT NULL;
        CREATE TRIGGER protect_orphan_turn_summaries
        BEFORE DELETE ON turn_summaries
        WHEN OLD.turn_id IS NULL AND OLD.text <> ''
        BEGIN SELECT RAISE(ABORT, 'orphaned turn summary has no source turn'); END;
    )";
}

} // namespace ragger::sqlite::ddl
