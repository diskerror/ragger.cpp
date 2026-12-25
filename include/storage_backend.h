/**
 * StorageBackend — Abstract interface for memory storage backends
 *
 * Defines the contract for storage implementations (e.g., SQLite).
 * Allows swapping implementations without changing client code.
 *
 * GAP CLOSED (fix/storage-gap):
 * UserStore (user_store.cpp) and export.cpp both previously bypassed this
 * interface with raw sqlite3_* calls. Both are now fully abstracted:
 *   - UserStore delegates all CRUD through sqlite::Backend (DB-only mode).
 *   - export.cpp uses list_schema_objects(), table_column_names(), and
 *     iterate_table_rows() from this interface. The db_path convenience
 *     overloads open a sqlite::Backend with readonly=true, which uses
 *     SQLITE_OPEN_READONLY and skips schema creation — a legitimate
 *     SQLite-level detail at the right abstraction level (interface specifies
 *     behavior; implementation optimizes with a readonly connection).
 * StatsLogger is intentionally exempt — separate SQLite instrumentation DB.
 */
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "storage_types.h"
#include "text_index.h"
#include "vector_codec.h"
#include "nlohmann_json.hpp"

namespace ragger {

using json = nlohmann::json;

class Embedder;

/// One raw turn as read back from the `turns` table. `model_name` is
/// empty when the turn recorded no model; `session_guid` is empty when the
/// turn was captured outside a session (turns.session_id IS NULL).
/// What a splice changed (or would change, under --dry-run). A turn can
/// grow on one side only: the two texts are spliced independently.
struct SpliceResult {
    bool grew_user      = false;
    bool grew_assistant = false;
    bool filled_started = false;   // a NULL started_on was supplied
    int  added_bytes    = 0;
    explicit operator bool() const {
        return grew_user || grew_assistant || filled_started;
    }
};

struct TurnRecord {
    int         turn_id;
    std::string user_text;
    std::string assistant_text;
    std::string model_name;
    std::string timestamp;
    std::string session_guid;
};

/// X75/X77/X78: what StorageBackend::backup wrote. `db_path` is the absolute
/// path of the gzipped safety snapshot (the .db.gz); `db_bytes` its size
/// post-compression. `sessions_closed` counts the sessions whose open
/// episode got boundary-closed before the copy (always runs; X78 dropped
/// the opt-out).
/// `vacuum_ok` / `vacuum_error` report the live-DB VACUUM that follows the
/// snapshot: a VACUUM failure never fails the backup, it is only reported.
struct BackupResult {
    std::string db_path;           ///< absolute path of the written .db.gz
    int64_t     db_bytes = 0;      ///< size of the .db.gz (post-compression)
    int         sessions_closed = 0;   ///< sessions whose open episode got boundary-closed
    bool        vacuum_ok = false;
    std::string vacuum_error;      ///< empty when vacuum_ok == true
};

/// X75/X77: options for StorageBackend::backup. `to` is an explicit target
/// path WITHOUT the .gz suffix ("" = default: a sibling of memories.db named
/// memories-<iso_ts>.db); `close` skips the open-episode close loop when
/// false. (X75's `history` field is removed — the history/ tarball is gone.)
struct BackupOptions {
    std::string to;             ///< explicit target path WITHOUT the .gz suffix;
                                ///< "" = default (sibling of memories.db)
    /// Per-phase progress callback (CLI prints to stderr; HTTP/MCP leave empty).
    /// Phase strings are short, e.g. "closing open episodes",
    /// "flushing WAL", "copying database", "compressing",
    /// "compacting live database", "flushing WAL after VACUUM".
    std::function<void(const std::string& phase)> progress;
};

/// X54: result of StorageBackend::store_message. `message_id` is the new
/// `messages` row id, or 0 when no message row was written (empty
/// session_guid → archive-only, or the after-close splice path).
/// `archived` is the MessageArchive::append() result for this arrival.
struct MessageStoreResult {
    int64_t message_id;
    bool    archived;
};

/**
 * Abstract base class for storage backends.
 *
 * This interface defines all methods that client code expects from a backend.
 * Concrete implementations (like sqlite::Backend) inherit from this and
 * implement the actual storage logic.
 *
 * One interface, deliberately (review 5B): splitting into narrower interfaces
 * (UserBackend / SchemaIntrospectable / EmbeddingManageable + multiple
 * inheritance) is deferred until a second implementation or a test-only
 * consumer actually needs a narrower type. Today every consumer talks to
 * RaggerMemory or the concrete sqlite::Backend, so a split would be pure
 * ceremony across ~80 methods. The section banners below are the navigability
 * aid; add new methods under the matching section, not at the end.
 */
class StorageBackend {
public:
    virtual ~StorageBackend() = default;

    /// Path to the database file.
    virtual std::string db_path() const = 0;

    // --- Core writes & document-source management -----------------------

    /// Store text with metadata. Returns memory ID.
    /// `defer_embedding`: write the row with embedding=NULL, skipping the
    /// embedder call. Caller is responsible for triggering a backfill.
    virtual std::string store(const std::string& text, json metadata = {},
                              bool defer_embedding = false) = 0;

    /// Store a RAG document chunk into the `documents` table. The row's text
    /// goes into the custom text index. Returns the new row id.
    /// `chunk.imported_at` is honoured when non-empty so every chunk of one
    /// import shares a single timestamp (issue #48).
    virtual int store_document(const DocumentChunk& chunk,
                               bool defer_embedding = false) = 0;

    /// Store a raw conversation turn into the `turns` table. An empty
    /// `assistant_text` writes a partial row (embedding NULL) for the
    /// prompt-arrival/finalize flow. `model_name` resolves/creates a models
    /// row (turns.model_id). `session_guid` resolves/creates a sessions row
    /// (turns.session_id) — empty leaves it NULL. Returns the new turn_id.
    /// `source_timestamp` (db format) overrides created_at for historical
    /// imports (also skips the regeneration-dedup window).
    /// `started_epoch` (X32) stores turns.started_on — the time the user
    /// prompt arrived (0 = not given -> NULL). On a same-exchange merge the
    /// EARLIER of stored and new value wins (NULL loses to any value).
    virtual int store_turn(const std::string& user_text,
                           const std::string& assistant_text,
                           const std::string& model_name = "",
                           bool defer_embedding = false,
                           const std::string& session_guid = "",
                           const std::string& source_timestamp = "",
                           const std::string& session_name = "",
                           const std::string& name_source = "",
                           int64_t started_epoch = 0) = 0;

    /// X46: stage one arriving message in the `messages` table and append
    /// its archive line, on arrival. `role` is the DB vocabulary — exactly
    /// "user" or "assistant"; any other value (including the archive's
    /// "agent") is rejected: the archive's vocabulary does not leak into the
    /// DB. `text` may be empty. `created_ms` == 0 means "not supplied" and
    /// is filled from the clock; `received_at` is always Ragger's own clock,
    /// never the caller's (epoch milliseconds for both). The session row is
    /// resolved/created exactly as store_turn does (X54: `session_name`/
    /// `name_source` follow the same get_or_create_session rule as
    /// store_turn — a non-empty name sets sessions.name, an absent name
    /// leaves it unchanged); `model_name` resolves through the models table
    /// (NULL = unknown, no placeholder). The archive write happens in the
    /// same call; its failure never fails the insert. X54: an EMPTY
    /// `session_guid` is no longer a validation failure — the message is
    /// archived only (archive line with an empty session, no `messages`
    /// row, no session row, no group touched) and the result reports
    /// message_id == 0. Returns {message_id, archived}: message_id is the
    /// new row's id, or 0 when no message row was written (archive-only);
    /// `archived` is the MessageArchive::append() result for this arrival.
    /// Throws std::invalid_argument on a validation failure.
    virtual MessageStoreResult store_message(const std::string& role,      // "user" | "assistant"
                                             const std::string& text,
                                             const std::string& session_guid,
                                             const std::string& model_name = "",
                                             const std::string& agent      = "",
                                             const std::string& source_id  = "",
                                             int64_t created_ms            = 0,
                                             const std::string& session_name = "",
                                             const std::string& name_source  = "") = 0;

    /// X47/X68: SOFT-close idle message groups — build their turns, keep the
    /// messages (design: messages-and-turn-archive.md, Revision 2026-12-01 +
    /// Addendum 2026-12-01). A group is the staged `messages` rows of one
    /// session_id. The sweep picks the groups whose newest received_at is older
    /// than `turn_soft_close_minutes` (a setting, default 10) AND that need a
    /// build: no turn exists at (session_id, started_on = MIN(created_at) in
    /// seconds), or that turn's created_at differs from MAX(created_at) in
    /// seconds. For each, write or rewrite the turn in one transaction:
    /// user_text and assistant_text are the group's messages of each role
    /// joined with a blank line in created_at order (the assistant side is
    /// re-joined from ALL of them every time, never appended to), started_on =
    /// MIN(created_at), created_at = MAX(created_at), both converted ms -> s,
    /// model_id from the newest assistant message. A user-only group is built
    /// too, with empty assistant_text. This NEVER deletes the staged rows —
    /// building early is what lets summaries and episodes proceed while the
    /// messages survive until the turn is closed for certain. Only a HARD close
    /// deletes them: the next user message (store_message's gap rule), a manual
    /// compaction / the boundary verb (close_session_group), or a session end.
    /// Known blind spot: an out-of-order message that changes neither MIN nor
    /// MAX created_at is invisible to the sweep; the hard close re-derives the
    /// whole turn and fixes it. A group whose session row vanished is logged and
    /// left in place. Assembly never raises (rule 11): a failure rolls that
    /// group's transaction back, keeps the staged rows, and the next tick
    /// retries — the repair is idempotent. Returns the number of turns written
    /// or rebuilt. Called from the housekeeping tick.
    virtual int soft_close_idle_groups(int64_t now_ms) = 0;

    /// X49: HARD-close ONE session's open group immediately — the compaction
    /// trigger (design §4), one of the three hard closes (X68). A host asking
    /// for compaction has certainly finished the turn: this is the only
    /// definite end-of-turn signal, and it ignores the idle soft-close window.
    /// Resolve `session_guid` to its session row WITHOUT creating one (an
    /// unknown session has nothing staged); if it exists, assemble its staged
    /// `messages` group regardless of age and delete the staged rows, in one
    /// transaction (the same unit assemble_one_group uses). A group with no
    /// assistant message assembles with empty assistant_text; nothing staged is
    /// a no-op. Only this session's rows are touched — other sessions are
    /// untouched. Returns the number of turns written or rebuilt (0 when
    /// nothing was staged). May throw on a write failure; the caller
    /// (build_context) guards it so a failed close never fails the compaction
    /// (rule 11).
    virtual int close_session_group(const std::string& session_guid) = 0;

    /// X75/X77/X78: snapshot the database (`ragger backup`, POST /backup, MCP
    /// `backup`) then reorganize the live DB. Order is the contract:
    ///  1. close every open episode (always — X78 dropped the opt-out):
    ///     for each session with an open episode (episodes.span_end IS NULL)
    ///     run the X55 boundary verb's synchronous half (close_session_group
    ///     — the hard close that assembles the staged group into its turn),
    ///     then seal the open episode's span at the session's last activity
    ///     (the summarizer's async episode-close needs inference and cannot
    ///     be awaited here; derived text keeps flowing through the normal
    ///     late-reply path, X22/X23). A per-session failure warns and the
    ///     loop continues (rule 11).
    ///  2. PRAGMA wal_checkpoint(TRUNCATE) on the source — merges the WAL
    ///     into the main DB and empties it; a warning only if it does not
    ///     drain (the online-backup copy is still correct).
    ///  3. sqlite3_backup_init/step/finish (the online backup API) writes
    ///     the raw copy to the target: opts.to (a leading ~ expanded, a .gz
    ///     suffix rejected) or the default memories-<iso_ts>.db beside the
    ///     base dir. An existing target (.db or .db.gz) throws
    ///     std::invalid_argument (the caller re-runs with an explicit
    ///     --to); a failed copy removes any partial file and throws
    ///     std::runtime_error.
    ///  4. gzip -9 the copy in place: <target>.db becomes <target>.db.gz;
    ///     db_path/db_bytes describe the .gz. A failed gzip removes the
    ///     partials and throws std::runtime_error.
    ///  5. VACUUM the live DB in place. Its outcome is REPORTED in
    ///     BackupResult (vacuum_ok / vacuum_error) and never thrown: once
    ///     the gzipped snapshot is on disk, a VACUUM failure does not fail
    ///     the backup — it can be retried.
    /// The live DB keeps moving afterwards; an in-flight reply that lands
    /// after the copy takes the normal late-reply path.
    virtual BackupResult backup(const BackupOptions& opts) = 0;

    /// All raw turns belonging to a session GUID, oldest first. Empty if the
    /// session is unknown. Grouping primitive for context building.
    virtual std::vector<TurnRecord> turns_by_session(
        const std::string& session_guid) = 0;

    /// Finalize a partial turn: set assistant_text, embed the exchange, and
    /// record the model. Returns false if the turn_id doesn't exist.
    virtual bool finalize_turn(int turn_id,
                               const std::string& assistant_text,
                               const std::string& model_name = "") = 0;

    /// Store a curated decision (knowledge kind='decision', trigger NULL).
    /// `status` defaults to "current" and must be creatable
    /// (current | provisional | pending) — legacy words such as
    /// "roadmap"/"deprecated" are rejected on write (TODO Q8).
    /// `tags` stored verbatim; `source_timestamp` overrides the row
    /// timestamp when non-empty. Returns the new knowledge_id.
    virtual int store_decision(const std::string& text,
                               const std::string& status = "current",
                               const std::string& tags = "",
                               const std::string& source_timestamp = "",
                               bool defer_embedding = false) = 0;

    /// Store a structured decision (agent API Phase 1, db 0.17). Throws
    /// std::invalid_argument on validation failure (empty text/trigger,
    /// bad status, unknown or inactive supersedes target, unknown evidence id).
    virtual KnowledgeResult store_knowledge(const KnowledgeInput& in) = 0;

    /// X73: one-shot filler for knowledge.model_id. Selects rows with
    /// model_id IS NULL AND session_id IS NOT NULL, resolves each from its
    /// session (mode of turns.model_id, tie-break newest; else newest
    /// messages.model_id), and writes only where a value is found. Rows that
    /// already carry a model_id are never touched. `dry_run` counts and
    /// reports without writing. Returns the candidate/updated/still-null tally.
    virtual KnowledgeModelBackfillResult backfill_knowledge_model_id(bool dry_run) = 0;

    /// Look up a document source by its (unique) path. Returns null when no
    /// document has that path, else {"id","title","imported_at"}. Used by the
    /// importer to refuse importing the same file twice.
    virtual json find_document_source(const std::string& path) = 0;

    /// Drop every in-memory search cache (documents, knowledge,
    /// turn_summaries, episodes). They are rebuilt lazily from the DB on the
    /// next lookup. Called when something outside this process may have changed
    /// the DB file (CLI import/delete, hand edits).
    virtual void invalidate_all_caches() = 0;

    /// All imported documents, ordered by document_source_id (gaps from
    /// deletions are shown as-is). Each item: {id, title, path, year, tags,
    /// imported_at, chunks}. title/path/year may be null.
    virtual json list_document_sources() = 0;

    /// Delete one imported document: all its chunks (and their term-index
    /// rows) and its document_sources row, in one transaction. Returns
    /// {id, title, path, chunks}. std::invalid_argument if no such id.
    virtual json delete_document_source(int document_source_id) = 0;

    // --- Agent API (typed handles; see PHASE2/3/4/5-STEPS.md) -----------

    /// Layered agent search (agent API Phase 2). Returns handles + snippets
    /// only (full text via agent_get). Throws std::invalid_argument on an
    /// unknown layer name or a malformed since/until bound.
    virtual std::vector<AgentHit> agent_search(const AgentSearchQuery& q) = 0;

    /// LR S76 (D-7): documents are searched through their own verb, never
    /// through agent_search's layer list.
    virtual std::vector<AgentHit> agent_document_search(const DocumentSearchQuery& q) = 0;

    /// Agent row reads (agent API Phase 2): full rows by typed handle with
    /// optional hierarchy expansion (mode 1), or paged conversation history
    /// for one session (mode 2). Exactly one mode per call; both or neither
    /// throws std::invalid_argument.
    virtual json agent_get(const AgentGetQuery& q) = 0;

    /// Near-duplicate decision hints for free text: embeds the text and runs
    /// the same cosine scan as possible_supersedes (compares against current
    /// decisions). Empty when the embedder is degraded. Used by the Phase 3
    /// note surface so a note can flag a ruling it may contradict.
    virtual std::vector<std::pair<int,float>> possible_supersedes_for_text(
        const std::string& text) = 0;

    /// Timeline (agent API Phase 4): deterministic range scan, newest first,
    /// key-paginated by "<created_epoch>:<rowid>" cursors. No embeddings.
    /// Returns {"items":[{id,created,session,text}...], "next_cursor":...|null}.
    /// Bad granularity or malformed cursor -> std::invalid_argument.
    virtual json agent_timeline(const TimelineQuery& q) = 0;

    /// Curation (agent API Phase 4): metadata-only update of one typed
    /// handle. Text present -> always rejected (a text change is a new row
    /// with supersedes). turn/turn_summary/document rows are not agent-
    /// editable; episodes are immutable. knowledge (any kind): status must
    /// be a legal transition (see the table in sqlite/status.h;
    /// 'superseded' is reached only via supersedes); tags free.
    /// Returns the updated row as agent_get would. std::invalid_argument on
    /// any rule violation.
    virtual json agent_update(const UpdateRequest& req) = 0;

    /// Review queue (agent API Phase 4): action "list" returns pending
    /// knowledge rows of any kind oldest first; "approve"/"reject" move each
    /// id pending->current / pending->retired through the agent_update
    /// transition code. ids are knowledge handles (bare integers also
    /// accepted). A non-pending id fails only that id.
    /// Returns {"done":[ids],"failed":[{"id":...,"error":...}]}.
    virtual json agent_review(const std::string& action,
                              const std::vector<std::string>& ids) = 0;

    // --- Embedding write-back (deferred-embedding path) ------------------

    /// Write back a single row's embedding for an embedded context table.
    /// Returns true if a row was updated. (S47: the document/turn twins of
    /// this entry point were deleted — no callers remained.)
    virtual bool update_decision_embedding(int knowledge_id,
                                           const std::vector<float>& emb) = 0;

    // PHASE8: the old summary-store and summary embedding write-back are gone
    // with the `summaries` table. Importers write knowledge rows of kind='note' via
    // store_knowledge; re-embedding goes through update_embedding(knowledge).

    /// Exact-match existence check among knowledge notes (kind='note'):
    /// does a row already exist with this text and created_at timestamp?
    /// Used by bulk importers (conversation/summary import) to make
    /// re-running an import idempotent — safe to feed the same export file
    /// (or an overlapping one) twice without duplicating rows.
    virtual bool note_exists_exact(const std::string& text,
                                   const std::string& created_at) = 0;

    /// Exact-match existence check on decision rows (kind='decision'):
    /// same text + same created_at already present? Mirrors
    /// note_exists_exact — used by importers (e.g. memories.json →
    /// decisions) to stay idempotent across re-runs.
    virtual bool decision_exists_exact(const std::string& text,
                                       const std::string& created_at) = 0;

    /// Fuzzy existence check on the `turns` table: does a live-captured
    /// turn already exist with this exact user_text and a created_at
    /// within ±window_seconds of `ts`? Used by conversation importers to
    /// skip exchanges Ragger already captured live — the text content is
    /// identical but timestamps skew by a few seconds (message send time
    /// vs. capture time) so an exact timestamp match would miss them.
    /// The window is asymmetric: `ts` is when the user's message was sent,
    /// while a live-captured turn is stamped when the reply FINISHED, which
    /// can be many minutes later. A symmetric few-second window missed every
    /// such pair and re-imported turns Ragger already had.
    /// Which real (non-synthetic) session was current at `ts`? Returns its
    /// guid, or "" when none fits. Used by the conversation importers so a
    /// turn that Ragger missed is filed under the session it actually
    /// belonged to instead of a synthetic import session. A session's start
    /// is the earlier of started_on and the timestamp in its guid — a
    /// session whose first turns were never captured has a started_on that
    /// begins too late.
    virtual std::string session_guid_at(const std::string& ts) = 0;

    virtual bool turn_exists_fuzzy(const std::string& user_text,
                                   const std::string& ts,
                                   int back_seconds,
                                   int forward_seconds) = 0;

    /// Cross-source overlap lookup: does a turn already exist whose
    /// user_text normalizes-equal to `user_text` (whitespace collapsed,
    /// control/zero-width/variation-selector chars stripped, case-folded)?
    /// Unlike turn_exists_fuzzy (same-source dedup, timestamp-windowed),
    /// this ignores timestamp entirely — it's for reconciling the *same*
    /// exchange captured from two different sources (e.g. pasted into
    /// Telegram vs. the original Claude.ai session) whose timestamps have
    /// no reason to agree. Returns the existing row so the caller can
    /// decide whether to upgrade its metadata via update_turn_meta().
    virtual std::optional<TurnRecord> find_turn_by_text(
        const std::string& user_text) = 0;

    /// Locate the turn an import would otherwise skip as a duplicate, so
    /// the caller can try to GROW it (see splice_turn_text) instead.
    /// Same predicate and window as turn_exists_fuzzy.
    virtual std::optional<TurnRecord> find_turn_fuzzy(
        const std::string& user_text, const std::string& ts,
        int back_seconds, int forward_seconds) {
        (void)user_text; (void)ts; (void)back_seconds; (void)forward_seconds;
        return std::nullopt;
    }

    /// Find a turn by its assistant text — the anchor for a user message the
    /// host merged into a turn but the export lists separately. An exactly
    /// equal reply of real length within the window is the same exchange,
    /// whatever the user side looks like.
    virtual std::optional<TurnRecord> find_turn_by_assistant(
        const std::string& assistant_text, const std::string& ts,
        int back_seconds, int forward_seconds) {
        (void)assistant_text; (void)ts; (void)back_seconds; (void)forward_seconds;
        return std::nullopt;
    }

    /// Grow a stored turn from a richer copy of the same exchange, adding
    /// only text that is missing and never rewriting text already stored.
    /// `dry_run` reports what would change and writes nothing.
    /// `started_ts` (db format, may be empty) is the time the user's message
    /// arrived, which is what started_on means. It is written ONLY into a
    /// NULL, and only when it precedes the row's created_at.
    virtual SpliceResult splice_turn_text(int turn_id,
                                          const std::string& user_text,
                                          const std::string& assistant_text,
                                          const std::string& started_ts,
                                          bool dry_run) {
        (void)turn_id; (void)user_text; (void)assistant_text;
        (void)started_ts; (void)dry_run;
        return {};
    }

    /// Upgrade an existing turn's timestamp and/or session_guid in place
    /// (e.g. a Telegram-import row gets corrected to the authoritative
    /// timestamp/session from a later Claude-export import, or vice versa
    /// if run in the other order). Empty `timestamp`/`session_guid` leaves
    /// that field untouched. Returns false if the turn_id doesn't exist.
    virtual bool update_turn_meta(int turn_id,
                                  const std::string& timestamp = "",
                                  const std::string& session_guid = "") = 0;

    /// X22: the turn's CURRENT assistant_text (a NULL column reads
    /// as empty), nullopt when no such turn exists. `/turn` after a merge
    /// must enqueue the whole reply for summarization, not just the fragment
    /// of the request that merged it.
    virtual std::optional<std::string> turn_assistant_text(int turn_id) = 0;

    // PHASE8: the old summary text-update / tag-setter / recent-list are gone
    // with the `summaries` table (text is never rewritten in place;
    // recipes read episodes since PHASE5).
    /// Current (active) decisions, newest first.
    virtual std::vector<std::string> current_decisions(int limit) = 0;

    /// Decisions with the given status, most recent first. Any stored status
    /// can be filtered, including legacy words (roadmap, deprecated).
    virtual std::vector<std::string> decisions_by_status(const std::string& status,
                                                         int limit) = 0;

    /// Knowledge rows for a context layer, newest-first.
    /// `kind`   — "" means any kind.
    /// `status` — "" means the default active set, exactly as
    ///            current_decisions() defines it; otherwise an exact match.
    /// `session_guid` — "" means corpus-wide; otherwise only rows whose
    ///            session_id resolves to that guid.
    /// `limit`  — 0 means unlimited.
    virtual std::vector<KnowledgeRow> knowledge_for_context(
        const std::string& kind, const std::string& status,
        const std::string& session_guid, int limit) = 0;

    /// Named sessions, most recently active first. Rows with a NULL or empty
    /// name are skipped. `exclude_guid` ("" = none) drops the current session.
    /// "Most recently active" = the session's DERIVED end — MAX of its
    /// turns' created_at — falling back to the sessions row's created_at
    /// when it has no turns (X70: the started_on/ended_on columns are
    /// ignored). `limit` 0 means unlimited.
    virtual std::vector<SessionTitleRow> recent_session_titles(
        int limit, const std::string& exclude_guid) = 0;

    /// Turns that don't yet have a `turn_summaries` row — LEFT JOIN
    /// turn_summaries ON turn_id WHERE none exists; partial turns
    /// (assistant_text NULL) are excluded.
    /// Returned newest-first, capped at `limit` (0 = unbounded). Powers the
    /// summarizer's startup catch-up and housekeeping retry pass.
    virtual std::vector<TurnRecord> unsummarized_turns(int limit = 0) = 0;

    // --- turn_id-based turn-summary methods ---
    virtual bool turn_summary_exists(int turn_id) = 0;
    virtual bool finalize_turn_summary(int turn_id, const std::string& text,
                                        const std::string& summary_model_name) = 0;
    virtual bool mark_turn_summarized(int turn_id, const std::string& model_name) = 0;

    /// Delete poison-abandoned turn_summaries rows (model "bad" with the
    /// known-empty marker text '', plus legacy NULL-text rows) so the
    /// underlying turn falls back into unsummarized_turns()'s candidate set
    /// on the next catch-up pass.
    /// Housekeeping retry for turns that hit max_turn_failures before
    /// whatever caused the failures was fixed. Returns rows deleted.
    /// Only touches poison-abandon rows (model "bad"); LR S63 removed the
    /// trivial-turn skip, so no other marker exists on new writes.
    virtual int reset_abandoned_turn_summaries(int limit = 0) = 0;

    // --- LR S66/S67 back-fill candidates + in-place writers -------------
    // Reid runs every data operation (rule 17); these are the primitives
    // ragger::backfill_* (src/backfill.cpp) drives from `ragger backfill`.
    // Selection is pure SELECT; the writers touch ONLY the columns the
    // step's in-place rules allow (turn_datetime/turn_id/session_id/
    // episode_id/summarized_on never change; knowledge: trigger only).

    /// One `turn_summaries` row selected for a turn summary back-fill kind, joined
    /// against its turn (the raw texts the summarizer consumes).
    struct TurnSummaryBackfillCandidate {
        int         turn_summary_id;
        int         turn_id;
        std::string user_text;
        std::string assistant_text;
        std::string turn_model_name;  // the turn's own model (NOT the copy stamp)
    };
    /// kind 'null': text IS NULL whose turn still exists.
    /// kind 'empty': text = '' AND model not 'bad' AND the turn has real
    ///   content (D6: a truly-empty turn keeps its '').
    /// kind 'regenerate': rows picked by an explicit filter — model name
    ///   (matches turn_model OR summary_model) and/or explicit
    ///   turn_summary_ids. NO filter = empty result (the verb refuses;
    ///   addendum 5: regeneration is eligible, not run by default).
    /// kind 'regenerate', `all` = every row whose turn still has content,
    /// whatever model is recorded. summary_model_id was only populated from
    /// 2026-12, so the stored model is NOT a reliable description of what
    /// wrote a row and a model filter cannot express "rebuild everything".
    /// Rows whose summary model is 'bad' are excluded in EVERY regenerate
    /// mode (D6 poison-abandon markers keep their '').
    virtual std::vector<TurnSummaryBackfillCandidate> turn_summary_backfill_candidates(
        const std::string& kind, const std::string& model_name,
        const std::vector<int>& ids, bool all = false) = 0;

    /// Episodes eligible for re-summarizing, oldest first, picked by an
    /// explicit filter: model name (the episode's OWN summary model, the one
    /// that wrote its text) and/or explicit episode_ids. NO filter = empty
    /// result, same rule as turn-summary-regenerate (addendum 5: regeneration
    /// is eligible, never run by default).
    /// `locked` episodes are never returned: a curated episode text is not
    /// derived data and a bulk pass must not overwrite it. OPEN episodes
    /// (span_end IS NULL) are never returned either, in any mode: membership
    /// is not final until the close, which would overwrite the text.
    /// `all` = every unlocked episode, whatever model wrote it: the live
    /// corpus was summarized by many models over time, so a model filter
    /// cannot express "rebuild everything" after a prompt change.
    virtual std::vector<int> episode_backfill_candidates(
        const std::string& model_name, const std::vector<int>& ids,
        bool all) = 0;

    /// Rewrite one turn-summary row in place: text, embedding, embedding_version,
    /// summary_model_id, terms. `overwrite=false` (kinds null/empty) guards
    /// `text IS NULL OR text = ''` so a concurrent real write is never
    /// clobbered; returns false when the guard rejects the row.
    /// `overwrite=true` (kind regenerate) replaces derived text by design.
    /// Embeds OUTSIDE the transaction; UPDATE + index inside (S37 order).
    virtual bool apply_turn_summary_text(int turn_summary_id, const std::string& text,
                               const std::string& summary_model_name,
                               bool overwrite) = 0;

    /// X22: one `turn_summaries` row whose source turn has been
    /// merged since its text was written (`stale > 0`, non-empty text, a
    /// live `turn_id`), ordered by turn_summary_id. `stale` is the counter
    /// observed at selection time — the refresher passes it back to
    /// refresh_turn_summary so a merge landing meanwhile keeps the row stale.
    /// `episode_id` is 0 when the row belongs to no episode (X22 refreshes
    /// only those; in-episode rows are for the episode-regeneration pass).
    struct StaleTurnSummaryCandidate {
        int         turn_summary_id;
        int         turn_id;
        int         stale;
        std::string user_text;
        std::string assistant_text;
        std::string turn_model_name;  // the turn's own model (NOT the copy stamp)
        std::string session_guid;     // "" when the row has no session
        int         episode_id;       // 0 when episode_id IS NULL
    };
    virtual std::vector<StaleTurnSummaryCandidate> stale_turn_summary_candidates(int limit) = 0;

    /// X22: rewrite a merged turn's turn-summary row in place with its refreshed
    /// summary — text, embedding, embedding_version, summary_model_id, terms
    /// (same normalizing + model lookup as apply_turn_summary_text). Order: validate ->
    /// embed outside the txn -> BEGIN -> UPDATE -> index -> COMMIT ->
    /// invalidate. Empty text -> std::invalid_argument. When `clear_stale`,
    /// `stale` resets to 0 ONLY where it still equals `observed_stale`: a
    /// merge that arrived while summarizing keeps the row stale for the next
    /// tick. episode_id, turn_id, session_id, turn_datetime and summarized_on
    /// are never touched. Returns true when the row existed.
    virtual bool refresh_turn_summary(int turn_summary_id, const std::string& text,
                                      const std::string& summary_model_name,
                                      int observed_stale, bool clear_stale) = 0;

    /// `knowledge` rows of kind decision|insight with no trigger yet.
    struct TriggerCandidate {
        int         knowledge_id;
        std::string kind;
        std::string text;
    };
    virtual std::vector<TriggerCandidate> trigger_backfill_candidates() = 0;

    /// Fill a NULL/empty trigger in place and re-embed + re-index the row:
    /// knowledge embeds trigger + '\n' + text (kKnowledgeEmbedTextSQL), so
    /// adding a trigger CHANGES the vector and the terms — both must be
    /// rewritten in the same call or the row's search identity drifts.
    /// Guarded on (trigger IS NULL OR trigger = '') — text, status,
    /// supersedes never change. Returns false when the guard rejects.
    virtual bool apply_trigger(int knowledge_id, const std::string& trigger) = 0;

    /// Stranded turn-summary rows (R12/#7): episode_id IS NULL, text != '', whose
    /// turn_datetime lies INSIDE a closed episode span of the SAME session.
    /// Where two spans cover the time, the episode with the greatest
    /// span_start <= t wins; `ties` counts the ambiguous rows.
    struct StrandedCandidate {
        int turn_summary_id;
        int episode_id;
    };
    virtual std::vector<StrandedCandidate> stranded_turn_summary_candidates(int& ties) = 0;

    /// Membership-only attach (no change to the episode's text/span/
    /// embedding/terms). Guarded on episode_id IS NULL AND text != '', and
    /// (X31) on the episode not being locked — a locked episode never
    /// receives late rows.
    virtual bool attach_stranded_turn_summary(int turn_summary_id, int episode_id) = 0;

    /// X31: the episode's `locked` flag (1 = it can no longer be rebuilt from
    /// its source: never re-summarized, never receives late rows). Read-only
    /// probe for the summarizer's enforcement; false when no such episode.
    /// Nothing in the product sets `locked` yet (the cull feature comes later).
    virtual bool episode_is_locked(int episode_id) = 0;

    /// X23: one `turn_summaries` row as the episode-regeneration
    /// pass sees it. user_text/assistant_text/turn_model_name come from the
    /// LIVE turn when turn_id is set (empty otherwise); model_name is the
    /// summary's provenance model. turn_datetime orders members; episode_id
    /// is 0 when the row belongs to no episode.
    struct EpisodeMember {
        int         turn_summary_id;
        std::string text;
        int         turn_id;          // 0 when turn_id IS NULL
        int         stale;
        std::string user_text;
        std::string assistant_text;
        std::string turn_model_name;
        std::string model_name;
        int64_t     turn_datetime;
        int         episode_id;       // 0 when episode_id IS NULL
    };

    /// X23: the episode's content members (non-empty text), ordered
    /// turn_datetime ASC, turn_summary_id ASC.
    virtual std::vector<EpisodeMember> episode_members(int episode_id) = 0;

    /// X23: read one turn_summaries row by id (the late turn-summary read of
    /// the episode-regeneration pass). nullopt when no such row.
    virtual std::optional<EpisodeMember> turn_summary_member_by_id(int turn_summary_id) = 0;

    /// X23: replace an episode's DERIVED text in place (no history)
    /// and, in the SAME transaction, clear the refreshed members' stale
    /// counters and attach late turn-summary rows. Order: validate -> embed outside
    /// the txn -> BEGIN -> UPDATE episodes (must change exactly 1 row, else
    /// roll back, return false) -> index -> per-cleared-pair
    /// `stale = 0 WHERE ... AND stale = observed` (zero rows changed is NOT
    /// an error: a newer merge keeps the row stale for the next tick) -> per
    /// attach `episode_id = ? WHERE ... episode_id IS NULL AND text != ''`
    /// (ZERO rows changed rolls EVERYTHING back and returns false — someone
    /// else attached it) -> COMMIT -> invalidate. Empty text ->
    /// std::invalid_argument. span_start, span_end and session_id are never
    /// touched; `modified_on` is stamped with unixepoch() on every write.
    virtual bool replace_episode_text(int episode_id, const std::string& text,
                                      const std::string& model_name,
                                      const std::vector<std::pair<int,int>>& cleared,
                                      const std::vector<int>& attach_ids) = 0;

    /// Content turn-summary rows left alone by the stranded pass: no episode, and no
    /// closed span of their session covers their time (the open tail after
    /// the last span, rows in a gap between spans, and sessions with no
    /// episodes at all). Counted for the report, never touched.
    virtual int stranded_open_tail_count() = 0;

    /// Sessions with name IS NULL that have at least one content turn-summary row
    /// (D5: the turn-summary texts are the title corpus).
    struct SessionNameCandidate {
        int         session_id;
        std::string guid;
        std::vector<std::string> turn_summary_texts;  // oldest-first
    };
    virtual std::vector<SessionNameCandidate> unnamed_session_candidates() = 0;

    /// Fill a NULL session name in place (a user/agent name always wins:
    /// guarded on name IS NULL).
    virtual bool apply_session_name(int session_id, const std::string& name,
                                    const std::string& name_source) = 0;

    // --- episode layer (db 0.17) ---
    /// The span end of the most recent episode for this session (rendered
    /// "%F %T" local time), or empty if the session has no episodes yet.
    /// Marks where the next open episode begins.
    virtual std::string last_episode_end(const std::string& session_guid) = 0;

    /// Turn summaries for a session with timestamp strictly greater than
    /// `since_ts` (pass the previous episode's end; empty = all), oldest-first.
    /// These compose the closing episode. Returned as SummaryRecords so the
    /// caller can read each row's timestamp to derive the episode span.
    virtual std::vector<SummaryRecord> turn_summary_summaries_since(
        const std::string& session_guid, const std::string& since_ts) = 0;

    /// Candidate turns for similarity-based episode detection: joins
    /// turn_summaries against turns to fetch both embeddings plus the
    /// Turn-summary text, for all turns after the last episode's end.
    /// Oldest-first, skipping rows where either embedding is NULL.
    virtual std::vector<EpisodeCandidateTurn> episode_candidate_turns(
        const std::string& session_guid, const std::string& since_ts) = 0;

    /// Close an episode: insert one immutable `episodes` row and record its
    /// membership by setting `episode_id` on each member turn_summary in the
    /// same transaction. Contract (the order is the point): validate ->
    /// embed outside the transaction -> INSERT -> per-member UPDATE requiring
    /// total changes == members.size() (any member from another session,
    /// already in an episode, a marker row, or missing fails the whole close
    /// and rolls back) -> index -> commit -> invalidate the episode cache.
    /// A unique-key collision on (session, span_start) — someone already
    /// closed this span — returns 0 (nothing written; caller must not retry).
    /// Returns the new episode_id.
    virtual int store_episode_close(const EpisodeClose& close) = 0;

    /// Sessions with at least one non-empty turn summary past their last
    /// episode's end AND whose most recent turn is older than `idle_minutes`
    /// (idle) — i.e. ready to have their open episode closed. Returns session
    /// GUIDs. Anonymous (session_id NULL) turns are skipped.
    virtual std::vector<std::string> episodes_needing_close(
        int idle_minutes) = 0;

    /// All turns belonging to a session GUID, newest-first up to `limit`
    /// (0 = unbounded). Mirrors `turns_by_session` but in reverse order and
    /// bounded — used by recipes that walk back from the latest prompt.
    virtual std::vector<TurnRecord> turns_by_session_desc(
        const std::string& session_guid, int limit = 0) = 0;

    /// Turn-level summaries for a session, newest-first up to `limit`
    /// (PHASE5 B.5: reads `turn_summaries` directly — the old
    /// summaries.level='turn' rows have been gone since 0.12). Empty-text
    /// marker rows are excluded.
    virtual std::vector<SummaryRecord> turn_summaries_by_session_desc(
        const std::string& session_guid, int limit = 0) = 0;

    /// This session's episodes, newest-first (span_start DESC) up to `limit`
    /// (0 = unbounded). `timestamp` carries the rendered span_end. Recipe
    /// episode layer (PHASE5 D.3).
    virtual std::vector<SummaryRecord> episodes_by_session_desc(
        const std::string& session_guid, int limit = 0) = 0;

    /// X67: one turn as the coverage planner (X66) sees it, in position
    /// order — the same order `turns_by_session_desc` uses, oldest first
    /// (position 1 = oldest): ORDER BY COALESCE(started_on, created_at),
    /// turn_id. `timestamp` is the display timestamp (local
    /// datetime(COALESCE(started_on, created_at)), the X40 format).
    /// `summary_text` is the turn's turn_summaries.text — empty when the
    /// turn has no summary (no row, or the '' poison-abandon marker).
    /// `episode_id` is that summary's episodes row id, 0 when the turn is
    /// in no episode or has no summary. Orphan turn summaries
    /// (turn_id IS NULL) have no position and never appear here.
    struct CoverageTurnRow {
        int         turn_id;
        std::string user_text;
        std::string assistant_text;
        std::string timestamp;
        std::string summary_text;
        int         episode_id;
    };

    /// X67: one of the session's episodes for the coverage planner.
    /// `timestamp` is the display span_end (same rendering as
    /// episodes_by_session_desc). Empty-text rows are skipped.
    struct CoverageEpisodeRow {
        int         episode_id;
        std::string text;
        std::string timestamp;
    };

    /// X67: the coverage path's turn read (see CoverageTurnRow). Empty
    /// when the session is unknown.
    virtual std::vector<CoverageTurnRow> coverage_turns(
        const std::string& session_guid) = 0;

    /// X67: the coverage path's episode read (see CoverageEpisodeRow).
    virtual std::vector<CoverageEpisodeRow> coverage_episodes(
        const std::string& session_guid) = 0;

    // PHASE8: update_text is gone — text is never rewritten in place;
    // corrections go through store_knowledge with supersedes, or
    // agent_update for status/tag changes.

    /// Hybrid search across the four corpora: vector cosine blended with the
    /// custom terms-index keyword relevance. (The `collections` filter is
    /// currently a no-op; kept for API compat.)
    /// X52: `exclude_session` is a session GUID; when non-empty, turn-summary
    /// and episode rows belonging to that session are dropped from the
    /// results. Documents and knowledge are global (no session) and never
    /// excluded. Empty (the default) excludes nothing — CLI search and agent
    /// tool calls outside a session pass nothing and see everything.
    virtual SearchResponse search(const std::string& query,
                                  int limit = 5,
                                  float min_score = 0.0f,
                                  std::vector<std::string> collections = {},
                                  const std::string& exclude_session = "") = 0;

    /// Text-only search using the custom text index (keyword + phonetic
    /// scoring, no embeddings). Used when embeddings are degraded (drift
    /// mismatch at startup). X52: `exclude_session` behaves as in search().
    virtual SearchResponse search_text_only(const std::string& query,
                                            int limit = 5,
                                            const std::string& exclude_session = "") = 0;

    /// Number of stored memories.
    virtual int count() const = 0;

    /// Row counts for the user-facing tables (turns, turn_summaries,
    /// episodes, knowledge, sessions, documents, models),
    /// for the dashboard status pane. Ordered, name -> count. Missing tables
    /// are simply omitted rather than erroring.
    virtual std::vector<std::pair<std::string, int64_t>> table_row_counts() const = 0;

    /// True if any table holds a non-NULL embedding — i.e. the DB has vectors
    /// that an embedding-config change would invalidate. Used by the startup
    /// drift guard to decide between hard-error and re-adopt on an empty DB.
    virtual bool has_embeddings() const = 0;

    /// Total rows across the four embedded tables (turns, summaries, decisions,
    /// documents), or just one table when `table` != "all" — the true scope of
    /// a `rebuild_embeddings()`/`backfill_embeddings()` pass.
    virtual int count_embeddable_rows(const std::string& table = "all") const = 0;

    /// Load all memories. Returns vector of SearchResult (score=0).
    virtual std::vector<SearchResult> load_all(const std::string& collection = "") = 0;

    /// Rebuild embeddings for all stored documents, or for one table when
    /// `table` != "all" (turns, turn_summaries, summaries, decisions,
    /// documents). Returns row count (re-)encoded. `progress` receives
    /// (table, done, total) per row and (table, -1, total) at each table's end.
    /// `cancel` (LR S90) is checked before each encode: when set, rows
    /// already written stay (autocommit), and cancelled_error is thrown.
    virtual int rebuild_embeddings(Embedder& embedder,
                                    const ProgressFn& progress = {},
                                    const std::string& table = "all",
                                    const CancelFlag* cancel = nullptr) = 0;

    /// Rebind the backend's embedder. RaggerMemory replaces its Embedder
    /// object (recovery, model update); the backend keeps a raw pointer, so
    /// every reassignment MUST be followed by this or the next store/search
    /// dereferences freed memory.
    virtual void set_embedder(Embedder& embedder) = 0;

    /// Set the dtype used to encode embedding blobs. Must be updated in
    /// lockstep with config().embedding_vector_type, BEFORE a rebuild —
    /// otherwise rebuild writes blobs in the old dtype under the new name.
    virtual void set_vector_type(vector_codec::VectorType t) = 0;

    /// Embed only rows whose embedding is NULL or has a stale version byte,
    /// scoped to one table when `table` != "all". Cheap; intended to run on
    /// startup and after deferred-embedding writes. Returns rows updated.
    virtual int backfill_embeddings(Embedder& embedder,
                                     const std::string& table = "all",
                                     const CancelFlag* cancel = nullptr) = 0;

    /// Get the current embedding version from the settings table.
    virtual uint8_t embedding_version() const = 0;

    /// Increment the embedding version (mod 256) in the settings table and
    /// update the in-memory cached value. Returns the new version.
    virtual uint8_t increment_embedding_version() = 0;

    /// (Re)build the custom FTS index for a single text table.
    /// Tokenizes every record's text, extracts/inserts terms, populates the
    /// <table>_terms junction table, and updates unigram_count/bigram_count.
    /// Idempotent: call multiple times with the same result.
    /// table: one of the registry's text tables (see sqlite/tables.h)
    /// progress: called (table, done, total) per record and (table, -1, total)
    ///           at the end (see ragger::ProgressFn)
    /// cancel:   LR S90 — checked between batches and between records; when
    ///           set, committed batches stay and cancelled_error is thrown.
    /// Returns: number of records reindexed.
    virtual int reindex_table(const std::string& table,
                              const ProgressFn& progress = {},
                              const CancelFlag* cancel = nullptr) = 0;

    /// Truncate the shared cross-table `terms` list and reset its
    /// AUTOINCREMENT counter (starts term_ids fresh from 1). ON DELETE
    /// CASCADE empties every <table>_terms junction row too. Only safe
    /// immediately before reindexing ALL six text tables in the same run --
    /// reindexing a subset afterward would leave the other tables' junction
    /// rows referencing term_ids that no longer exist.
    virtual void reset_terms_table() = 0;

    /// Get distinct collection names.
    virtual std::vector<std::string> collections() const = 0;

    // --- Memory operations ---

    /// PHASE9B step 5 / X16: full text-index rebuild in per-batch commits —
    /// no outer transaction (SQLite cannot checkpoint inside one). Returns
    /// {table, rows}. cancel (LR S90): checked between batches and records; a
    /// cancel throws cancelled_error and the batches already committed STAY
    /// committed; `settings.reindexing` keeps its 'all' value as the signal
    /// that the index is incomplete, and a rerun finishes the rest.
    virtual std::vector<std::pair<std::string, int>> reindex_all(
        const ProgressFn& progress = {},
        const CancelFlag* cancel = nullptr) = 0;

    /// LR S90: what one housekeeping pass WOULD do, computed with SELECTs
    /// only — the dry-run behind `ragger housekeeping --dry-run`. The
    /// predicates are shared with the real pass (no drift).
    struct HousekeepingPlan {
        int unsummarized = 0;    // turns awaiting turn-summary catch-up
        int embed_missing = 0;   // embeddable rows with no embedding
        int embed_stale = 0;     // embeddable rows at an old embedding_version
    };
    virtual HousekeepingPlan housekeeping_plan() const = 0;

    /// LR S90: what `reindex <table|all>` WOULD walk — row count per text
    /// table (reindex indexes every row; SELECT only).
    virtual std::vector<std::pair<std::string, int>> reindex_plan(
        const std::string& table = "all") const = 0;

    /// Search by metadata field matching with optional temporal filtering.
    virtual std::vector<SearchResult> search_by_metadata(const json& metadata_filter,
                                                         int limit = 0,
                                                         const std::string& after = "",
                                                         const std::string& before = "") = 0;

    /// Close the backend and release resources.
    virtual void close() = 0;

    // --- Users / settings table CRUD (gap closure: replaces UserStore's own sqlite3* connection) ---

    /// Look up a user by username. Returns nullopt if not found.
    virtual std::optional<UserInfo> get_user_by_username(const std::string& username) = 0;

    /// Get hashed password for a user. Returns nullopt if not set.
    virtual std::optional<std::string> get_user_password(const std::string& username) = 0;

    /// Replace the user's token hash.
    virtual void update_user_token(const std::string& username, const std::string& new_hash) = 0;

    /// Create a new user. Returns the new user_id, or -1 on failure (e.g. duplicate username).
    virtual int create_user(const std::string& username, const std::string& token_hash) = 0;

    /// Delete a user by username. Returns true if a row was deleted.
    virtual bool delete_user(const std::string& username) = 0;

    /// Set or clear the password hash for a user.
    virtual void set_user_password(const std::string& username, const std::string& password_hash) = 0;

    /// Look up a user by token hash. Returns nullopt if not found.
    virtual std::optional<UserInfo> get_user_by_token_hash(const std::string& token_hash) = 0;

    /// Get a settings value by key. Returns nullopt if not present.
    virtual std::optional<std::string> get_setting(const std::string& key) = 0;

    /// Set or replace a settings value.
    virtual void set_setting(const std::string& key, const std::string& value) = 0;

    /// Read a row of `semqlite_config` (the facts-about-the-file table shared
    /// with SemanticSQLite, keyed by SemanticSQLite's own names). nullopt if
    /// the key (or the table) is absent.
    virtual std::optional<std::string> get_semqlite_config(const std::string& key) = 0;

    /// Set or replace a `semqlite_config` row.
    virtual void set_semqlite_config(const std::string& key, const std::string& value) = 0;

    // --- Schema introspection (gap closure: replaces export.cpp's raw sqlite_master / PRAGMA calls) ---

    /// All schema objects (tables, indexes, triggers) from sqlite_master,
    /// ordered tables-first. Names containing "_fts" (legacy FTS5 shadow
    /// tables that can survive in migrated databases) are excluded.
    virtual std::vector<SchemaObject> list_schema_objects() = 0;

    /// Column names for a table, in schema order (PRAGMA table_info).
    virtual std::vector<std::string> table_column_names(const std::string& table) = 0;

    /// Iterate every row of `table`, calling `cb` once per row. Each ExportCell
    /// carries the runtime type tag (Null/Integer/Float/Text/Blob) and value.
    /// Used by export_sql to dump arbitrary tables without knowing their schema.
    virtual void iterate_table_rows(const std::string& table,
                                    const std::function<void(const ExportRow&)>& cb) = 0;
};

} // namespace ragger
