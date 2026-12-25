#pragma once
// Private implementation header for Backend::Impl.
// Declarations only -- method bodies live in schema.cpp, admin.cpp,
// cache.cpp, write.cpp, search.cpp, maintenance.cpp (see backend.cpp
// for the free helpers and public Backend:: wrapper methods).
//
// Purely-internal schema-migration helpers (pre-migration backup, reopen,
// PRAGMA reads, table rebuild, FK guard) are NOT declared here at all:
// they are file-local free functions taking Impl& in schema.cpp, so the
// module boundary is enforced by the compiler rather than convention.
#include "sqlite/backend.h"
#include "sqlite/status.h"
#include "sqlite/text_index.h"
#include "vector_codec.h"
#include "nlohmann_json.hpp"
#include <sqlite3.h>
#include <Eigen/Dense>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ragger::sqlite {

using json = nlohmann::json;

struct Backend::Impl {
    sqlite3*    db       = nullptr;
    // Custom v0.16 inverted-index engine (schema + reindex + TF-IDF scoring).
    // Holds a non-owning copy of `db`; constructed once `db` is open.
    std::optional<TextIndex> text_index_;
    Embedder*   embedder = nullptr;    // nullable — null for DB-only (user mgmt) mode
    bool        readonly_ = false;     // true for export-path readonly connections
    std::string db_path;
    // On-disk vector dtype (from config vector_type). All in-memory math is
    // f32; this only governs how embeddings are packed into the stored BLOB.
    vector_codec::VectorType vtype_ = vector_codec::VectorType::F16;
    // Current embedding version — read from settings at startup, written into
    // byte 0 of every new blob. Stale blobs (different version byte) are
    // re-embedded on cache load or by rebuild_embeddings().
    uint8_t embedding_version_ = 0;

    // Bind a float vector as the embedding blob (payload only, no version
    // byte — see bind_embedding_version) in the configured storage dtype.
    void bind_embedding(sqlite3_stmt* s, int idx,
                        const std::vector<float>& emb) const {
        // An empty vector means the embedder could not produce one — the
        // configured model is missing or unloadable, so Embedder is in its
        // disabled state and encode() returns {}. Store NULL rather than
        // encoding an empty vector. NULL is what the housekeeping backfill
        // looks for, so these rows are re-embedded automatically once the
        // configuration is fixed. This is the single choke point for every
        // write path, so no individual store() needs to know the embedder
        // is unavailable.
        if (emb.empty()) {
            sqlite3_bind_null(s, idx);
            return;
        }
        std::vector<uint8_t> blob = vector_codec::encode(vtype_, emb, /*offset=*/0);
        sqlite3_bind_blob(s, idx, blob.data(),
                          static_cast<int>(blob.size()),
                          SQLITE_TRANSIENT);
    }

    // Bind the embedding_version column that accompanies an embedding blob.
    // NULL iff the embedding itself is NULL (mirrors bind_embedding's own
    // empty-vector -> NULL rule) — the two columns are always NULL/non-NULL
    // together. Every INSERT/UPDATE that writes `embedding` must also write
    // `embedding_version` via this at the paired column index.
    void bind_embedding_version(sqlite3_stmt* s, int idx,
                                const std::vector<float>& emb) const {
        if (emb.empty()) {
            sqlite3_bind_null(s, idx);
            return;
        }
        sqlite3_bind_int(s, idx, static_cast<int>(embedding_version_));
    }

    // Embedding caches (review 2C): one struct, four instances — the four
    // cache tables (documents, knowledge, turn_summaries, episodes) each
    // hold the same six members. Vector scores come from the caches; keyword
    // scores come from the custom text index at query time, blended in
    // search(). Each cache is invalidated on writes to its table.
    struct EmbeddingCache {
        bool                        valid = false;
        std::vector<int>            ids;
        std::vector<std::string>    texts;
        Eigen::MatrixXf             embeddings;   // rows × dims, L2-normalized
        std::vector<json>           metadata;
        std::vector<std::string>    timestamps;
    };

    // PHASE8: the old summaries vector cache member is gone with its table.
    EmbeddingCache doc_cache_;       // documents
    EmbeddingCache knowledge_cache_; // knowledge (PHASE7 replaced decisions + insights)
    EmbeddingCache turn_cache_;      // turn_summaries
    EmbeddingCache episode_cache_;   // episodes (db 0.17, PHASE5 B.3)
    // LR S75: raw exchanges (turns) as an OPT-IN agent corpus — loaded and
    // scored only when layers explicitly names `turn`, never in the default
    // set, so existing results are unchanged.
    EmbeddingCache raw_turn_cache_;

    // Serializes all public-API access (H1): two httplib thread pools, the
    // housekeeping timer, and the SummarizerService worker share one backend.
    // The non-thread-safe Embedder and the four embedding caches are guarded
    // by this. Locked once at the Backend:: public boundary; Impl methods
    // never re-lock, so no recursive deadlock is possible.
    mutable std::mutex mu;

    // --- schema ---

    Impl(Embedder& emb, const std::string& path);

    /// DB-only constructor — no embedder.
    /// readonly=true: opens SQLITE_OPEN_READONLY, skips schema creation (for export).
    /// readonly=false: opens read-write and creates users/settings tables.
    explicit Impl(const std::string& path, bool readonly);

    ~Impl();

    // LR S66/S67: the back-fill candidate structs are declared on the
    // StorageBackend interface; a nested class does not see the enclosing
    // class's *inherited* names by lookup, so re-export them here.
    using TurnSummaryBackfillCandidate = StorageBackend::TurnSummaryBackfillCandidate;
    using TriggerCandidate    = StorageBackend::TriggerCandidate;
    using StrandedCandidate   = StorageBackend::StrandedCandidate;
    using SessionNameCandidate = StorageBackend::SessionNameCandidate;
    using StaleTurnSummaryCandidate    = StorageBackend::StaleTurnSummaryCandidate;
    using HousekeepingPlan  = StorageBackend::HousekeepingPlan;

    // ---- helpers -------------------------------------------------------
    void exec(const char* sql);
    void exec(const std::string& sql);

    /// True if `table` has a column named `col`. Used to guard one-time
    /// ADD COLUMN migrations (SQLite has no ADD COLUMN IF NOT EXISTS).
    /// The table name is inlined (PRAGMA table_info doesn't take a bound
    /// parameter reliably); callers pass internal constants, never user input.
    bool column_exists(const std::string& table, const std::string& col) const;

    bool table_exists(const std::string& table) const;

    void create_schema();


    // ---- schema version --------------------------------------------------
    // The DB's schema version lives in settings['db_version'] as a string
    // (e.g. "0.12"). Absent means pre-versioning (legacy v3/v4 DB from
    // before this key existed) -- returns "" in that case. Startup hard-gates
    // on this via kExpectedDbVersion below; there is no in-binary migration.
    static constexpr std::string_view kExpectedDbVersion = "0.17";

    std::string db_version() const;

    void set_db_version(const std::string& v);

    /// X16 clause 3: the `reindexing` state flag in `settings` —
    /// 'stopped' (idle / finished cleanly) | 'all' | '<table name>' (a run is
    /// in progress or was interrupted). Absent means 'stopped'. One statement,
    /// so it commits on its own in autocommit and joins an outer transaction
    /// only when the caller owns one; the return value is checked, so a failed
    /// write throws before any index work starts. Never reset on exception or
    /// cancel: the stale value IS the signal that the index may be incomplete.
    void set_reindexing(std::string_view value);

    // ---- in-binary version migrations ------------------------------------
    // Historically, DB schema upgrades were external shell scripts
    // (scripts/migrate_to_db*.sh) and the binary merely hard-gated on the
    // version. To make GitHub-cloned upgrades painless, the known upgrade
    // legs now run in-process on open, chained until the DB reaches
    // kExpectedDbVersion. Each leg mirrors migrate_0_16_to_0_17()'s
    // shape: one BEGIN/try/COMMIT/ROLLBACK transaction, Logger progress,
    // and post-migration verification that aborts (rolls back) on any
    // inconsistency rather than silently shipping a corrupt index.
    //
    // The legs below are called ONLY from within schema.cpp (constructors,
    // create_schema(), run_pending_migrations()); their supporting helpers
    // (backup/reopen/pragma) are file-local there.

    /// Chain the in-binary migration legs until the DB reaches
    /// kExpectedDbVersion (or a leg we don't know about is hit -> leave it for
    /// the hard gate to reject). `from_version` is the on-disk version captured
    /// before create_schema() mutated anything. Each leg advances db_version;
    /// the loop re-reads it under the single backup taken above (since
    /// PHASE9A there is one leg: 0.16 -> 0.17).
    void run_pending_migrations(const std::string& from_version);

    /// PHASE9: the in-binary migration legs — ONE source of truth used by
    /// both migration_pending() and run_pending_migrations() (replaces the
    /// two per-version if-chains). `to` documents the chain (asserted
    /// by a p9 test); the chain loop still re-reads db_version() after each
    /// leg rather than trusting `to`. PHASE9A: upgrades are supported from
    /// 0.16 only, so this is the single 0.16 -> 0.17 leg; anything older is
    /// refused by create_schema() before the file is touched.
    struct Leg { std::string_view from; std::string_view to; void (Impl::*fn)(); };

    /// True iff `current_version` is a kLegs origin (a version this binary
    /// migrates FROM in-process) and not already current. Fresh /
    /// pre-version DBs ("") and unknown versions return false — those are
    /// rejected by the hard gate without mutation.
    static bool migration_pending(const std::string& current_version);


    /// 0.16 -> 0.17 migration: the whole agent-API schema in one step.
    /// Rebuilds `sessions` from ddl::sessions (drops project_id, adds
    /// started_on/ended_on span columns computed from the session's turns,
    /// plus the unigram_count/bigram_count TF denominators for the
    /// FTS-only title corpus — no embedding column), moves the episode
    /// rows out of `summaries` into the new `episodes` table and rebuilds
    /// `turn_summaries` with `episode_id`, creates `knowledge` + the two
    /// evidence tables and moves decisions in (kind='decision', ids
    /// PRESERVED) plus the remaining summaries rows (kind='note'), drops the
    /// old decisions/insights/summaries objects (their junction and evidence
    /// tables included), and moves stray category words that leaked into
    /// decisions.status ('fact', 'lesson') into tags, setting status
    /// 'current'. Inside its transaction it wipes the terms index
    /// (reset_terms_table), stamps db_version = 0.17 AND `reindexing` = 'all';
    /// the reindex of every kTextTables entry (sessions included) then runs in
    /// per-batch commits AFTER that transaction commits, and the flag goes
    /// back to 'stopped' (X16 clause 5 — inside one transaction SQLite cannot
    /// checkpoint). It also deletes the dead settings keys (the two boundary
    /// watermarks, phon_weight, ini_migrated). The turn_summaries indexes and
    /// the orphan-protection trigger are recreated by create_schema()
    /// afterward.
    void migrate_0_16_to_0_17();
    /// Rebuild a pre-release-0.17 episodes table (supersedes column,
    /// created_at instead of modified_on, partial unique index) into the
    /// released shape. Shape-gated, one transaction, no-op when correct.
    void reconcile_episodes_shape();

    /// X74: relax episodes.span_end's NOT NULL in place on existing 0.17 DBs
    /// (open episodes: span_end NULL = open). PRAGMA table_info gated — a
    /// second run sees notnull = 0 and exits immediately. Rebuilds the table
    /// via the rename/copy/drop pattern preserving every row's episode_id
    /// and values; db_version stays "0.17" (release 0.17.1, no migration leg).
    void relax_episodes_span_end_in_place();

    /// PHASE9: the migration chain, declared after the leg methods it names.
    static constexpr Leg kLegs[] = {
        {"0.16", "0.17", &Impl::migrate_0_16_to_0_17},
    };

    /// Custom terms index (v0.16) — replaces both FTS5 layers with a single
    /// flat term table + per-content-type junction tables. See
    /// ownCloud/Ragger/custom-search-schema.md for the design rationale and
    /// docs/plans/migration-plan-fts-index.md for the step-by-step build plan.
    ///
    /// The `terms` table holds literal (stemmed) AND metaphone tokens in ONE
    /// flat list with no type/flag column — they self-filter at query time
    /// because a stemmed word and its DMP code are different strings that both
    /// resolve to the same term_id. No doc_frequency column: df is computed
    /// live via COUNT(*) on the per-table *_terms join (Decision C).
    void create_terms_schema();

    // --- admin ---

    /// Users + settings tables — declarative, no in-place migration
    /// (single-user app; pre-v2 data is exported out-of-band). `users` mirrors
    /// the reference DDL plus `password_hash` for credentialed access.
    /// Shared by both constructors.
    void create_user_schema();

    // ---- User / settings CRUD (gap closure) --------------------------------

    std::optional<UserInfo> get_user_by_username(const std::string& username);

    std::optional<UserInfo> get_user_by_token_hash(const std::string& token_hash);

    std::optional<std::string> get_user_password(const std::string& username);

    void set_user_password(const std::string& username, const std::string& pw_hash);

    int create_user(const std::string& username, const std::string& token_hash);

    bool delete_user(const std::string& username);

    void update_user_token(const std::string& username, const std::string& new_hash);

    std::optional<std::string> get_setting(const std::string& key) const;

    void set_setting(const std::string& key, const std::string& value);

    std::optional<std::string> get_semqlite_config(const std::string& key) const;

    void set_semqlite_config(const std::string& key, const std::string& value);

    // ---- Schema introspection (gap closure) --------------------------------

    std::vector<SchemaObject> list_schema_objects() const;

    std::vector<std::string> table_column_names(const std::string& table) const;

    int iterate_table_rows(const std::string& table,
                           const std::function<void(const ExportRow&)>& cb);

    /// Convenience views: epoch ints rendered as local datetime, embedding
    /// BLOBs collapsed to a has_embedding flag, and term_ids resolved to the
    /// readable term. These exist purely for human inspection (sqlite3 CLI,
    /// GUI browsers) -- no application code reads them.
    ///
    /// DROP-then-CREATE, deliberately NOT "CREATE VIEW IF NOT EXISTS". A view
    /// holds no data, so recreating is free -- and IF NOT EXISTS meant an
    /// existing DB kept a stale view definition FOREVER after this DDL changed
    /// (exactly how the v0.16 views were left still selecting the retired
    /// `phon` column). Unconditional recreation keeps every DB's views in
    /// lockstep with this code on every open.
    void create_views();

    // --- cache ---

    // Decode an embedding BLOB into a float vector of `dims`. Uses decode_any
    // which handles the current version-tagged format AND legacy formats (RV1
    // headers, raw f16/f32). On any failure (NULL, deferred-but-unbackfilled
    // row, corruption, or a dimension mismatch) a zero vector is returned;
    // the failures are counted into `bad_count`; load_cache logs ONE warn line
    // per load with the first offender and the total (S39).
    std::vector<float> decode_embedding_blob(const void* blob, int blob_bytes,
                                             int dims, const char* table,
                                             int row_id, int& bad_count);

    // ---- epoch timestamp for INTEGER columns --------------------------
    // resolve_epoch(caller_ts_string): callers (importers) sometimes supply
    // a specific historical timestamp as a "%F %T" string rather than "now".
    // Parse it via the shared parse_db_timestamp() and convert to epoch
    // seconds; empty input -> current time. A non-empty string that fails
    // to parse is a caller error (malformed import timestamp) -- surfaced
    // as a thrown exception rather than silently binding garbage, matching
    // how other malformed-input cases in this file are handled.
    static int64_t resolve_epoch(const std::string& caller_ts);

    // ---- cache --------------------------------------------------------
    void invalidate_doc_cache();
    void invalidate_knowledge_cache();
    void invalidate_turn_cache();
    void invalidate_episode_cache();
    void invalidate_raw_turn_cache();
    /// Drop all four warm caches (documents, knowledge, turn_summaries,
    /// episodes). Use after any write that can change rows across several
    /// tables (embedding backfill/rebuild) so no table's stale rows survive.
    void invalidate_all_caches();

    // Shared body of all five ensure_*_cache() loaders (PHASE3 Step 5):
    // run `sql` (columns: id, text, embedding blob, ..., timestamp at
    // index 5), decode blobs under `label`, and let fill_meta build each
    // row's metadata JSON. Column layout stays per-table; only the loop
    // shape is shared. SQL text must match the pre-refactor loaders.
    void load_cache(EmbeddingCache& c, const char* label,
                    const std::string& sql,
                    const std::function<void(Stmt&, nlohmann::json&)>& fill_meta);

    // Loads the documents table into the vector cache: vector scores
    // come from here, keyword scores from the custom terms index at query
    // time. Metadata carries source="document" plus the title so search()
    // consumers can distinguish documents from other corpora.
    void ensure_doc_cache();

    // knowledge cache (PHASE7): loads active knowledge rows; metadata
    // carries kind, status, trigger, tags, session_id.
    void ensure_knowledge_cache();

    // Loads the turn_summaries table into the parallel vector cache.
    // Vector scores come from here, keyword scores from the custom text
    // index at query time. WHERE text != '' excludes marker rows
    // (known-empty skips) and legacy NULL rows — these must never surface
    // in search results or feed the embedding
    // similarity matrix. Metadata carries source="turn_summary" plus
    // turn_id/session_id (turn_summaries has no tags/status/level columns).
    void ensure_turn_cache();
    /// Episode corpus (db 0.17, PHASE5 B.3): loaded from `episodes` through
    /// the shared load_cache(); marker rows (text='') never load.
    void ensure_episode_cache();
    void ensure_raw_turn_cache();

    // --- agent API Phase 2 reads (src/sqlite/agent_read.cpp) ---

    // Layered hybrid search over all caches with post-filters; see
    // StorageBackend::agent_search for the contract.
    std::vector<AgentHit> agent_search(const AgentSearchQuery& q);
    std::vector<AgentHit> agent_document_search(const DocumentSearchQuery& q);

    // Full-row reads / hierarchy expansion / history paging; see
    // StorageBackend::agent_get for the contract.
    json agent_get(const AgentGetQuery& q);

    // --- agent API Phase 4 timeline/curation/review (src/sqlite/agent_read.cpp) ---

    // Deterministic newest-first range scan, key-paginated; see
    // StorageBackend::agent_timeline for the contract.
    json agent_timeline(const TimelineQuery& q);

    // Metadata-only curation with the Phase 4 transition table; see
    // StorageBackend::agent_update for the contract.
    json agent_update(const UpdateRequest& req);

    // Pending-decision queue; reuses agent_update's transition code.
    json agent_review(const std::string& action,
                      const std::vector<std::string>& ids);

    // --- write ---

    // ---- path normalization -------------------------------------------
    static std::string normalize_path(const std::string& text);

    // Strip a leading "Decision #NNN", "Design Decision #NNN", or
    // "Decision Log #NNN" label (optionally with a "(context)" aside
    // and/or the word "Logged") from decision text, e.g.
    // "Decision #122 (Vienna, June 2026): Ragger adds ..." ->
    // "Ragger adds ...". The row's own decision_id + created_at already
    // carry this information — a hand/agent-authored numeric label baked
    // into the text is pure duplication that dilutes embedding/FTS search
    // (and drifts out of sync with the real decision_id over time).
    // Markdown emphasis markers ("**"/"*") wrapping the label are also
    // consumed. No-op if the text doesn't start with this pattern.
    static std::string strip_decision_number_prefix(const std::string& text);

    // ---- public API ---------------------------------------------------

    // The generic store API writes a knowledge row (kind='note'). `status`
    // and `tags` come from metadata when supplied (status must be creatable);
    // metadata fields are either promoted to columns or dropped. The text
    // index is updated in code, so there is no explicit BM25 step.
    std::string store(const std::string& raw_text, json metadata, bool defer_embedding);

    // ---- store_document: write a RAG chunk ----------------------------

    // Resolve a (path, title) document to its document_sources row, inserting
    // one on first sighting. Returns {document_source_id, imported_at_epoch}.
    // imported_at_text is the caller's timestamp (TEXT 'YYYY-MM-DD HH:MM:SS'
    // or 'YYYYMMDD', interpreted LOCAL); empty -> now. On an existing source
    // the stored epoch is returned (the first import's time wins), so every
    // chunk of a document shares one imported_at.
    std::pair<long long, long long> get_or_create_document_source(
            const std::string& path, const std::string& title,
            int year, const std::string& tags,
            const std::string& imported_at_text);

    int store_document(const DocumentChunk& chunk, bool defer_embedding);

    // ---- turns raw exchange capture ------------------------------
    // Resolve a model name to its models.model_id, creating the row if it
    // doesn't exist. Empty name → 0 (callers bind NULL).
    int get_or_create_model(const std::string& name);

    /// Resolve a session GUID to its compact integer id, inserting on first
    /// sighting. Empty guid → 0 (NULL session_id), mirroring get_or_create_model.
    /// If session_name is non-empty, sets sessions.name (and name_source) on
    /// first sighting or updates it if the title has changed since last capture.
    int get_or_create_session(const std::string& guid,
                              const std::string& session_name = "",
                              const std::string& name_source = "");

    /// Statuses a NEW row may start in. The message is byte-identical to the
    /// one the two call sites used to repeat (PHASE9B step 6 extraction).
    void validate_creatable_status(const std::string& status);

    /// PHASE9B step 5 / X16: full text-index rebuild in PER-BATCH COMMITS —
    /// no outer transaction (SQLite cannot checkpoint inside one; the live
    /// run grew an 85 GB -wal). reset_terms_table() autocommits, then every
    /// batch of every registry table commits on its own. Returns {table, rows}
    /// per table. cancel (LR S90): checked between batches and records; a
    /// cancel throws cancelled_error and the batches already committed STAY —
    /// `reindexing` keeps its 'all' value as the signal, and re-running
    /// finishes the rest.
    std::vector<std::pair<std::string, int>> reindex_all(const ProgressFn& progress,
                                                             const CancelFlag* cancel = nullptr);

    /// X16: the per-registry reindex loop behind reindex_all(), shared with
    /// the 0.16 -> 0.17 leg's post-commit reindex. Does NOT touch the
    /// `reindexing` flag — the caller owns it.
    std::vector<std::pair<std::string, int>> reindex_tables(
        const ProgressFn& progress, const CancelFlag* cancel = nullptr);

    /// Resolve a session GUID to its compact integer id WITHOUT creating it.
    /// nullopt = no such session. Callers decide whether that is an error
    /// (store, store_episode_close) or merely absent provenance (store_knowledge).
    std::optional<int> find_session(const std::string& guid);

    /// Push the current tunable FTS weights (config()) into the text engine.
    /// S43: the single implementation behind the three former copies.
    void push_text_weights();

    // Embedding for a turn is over the joined exchange (user + assistant),
    // using the same U+001F unit-separator as chat's summary turns.
    static std::string turn_embed_text(const std::string& u, const std::string& a);

    // Store a raw turn. An empty assistant_text writes a *partial* row
    // (assistant + embedding NULL) for the prompt-arrival/finalize flow;
    // otherwise the exchange is embedded unless defer_embedding. The text
    // index covers user_text/assistant_text. Returns turn_id.
    // `source_timestamp` (non-empty, db format) overrides created_at for
    // historical imports; the regeneration-dedup window is skipped in that
    // case (it reasons about "now", which is meaningless for old turns).
    // X70: sessions.started_on/ended_on are no longer written (the old
    // touch_session_span is gone) — readers derive the span from turns.
    int store_turn(const std::string& user_text, const std::string& assistant_text,
                   const std::string& model_name, bool defer_embedding,
                   const std::string& session_guid,
                   const std::string& source_timestamp = "",
                   const std::string& session_name = "",
                   const std::string& name_source = "",
                   int64_t started_epoch = 0);

    // X46: stage one arriving message in `messages` and append its archive
    // line. Contract in storage_backend.h (store_message). Validation throws
    // std::invalid_argument BEFORE anything is written. X54: empty
    // session_guid is archive-only (message_id 0); session_name/name_source
    // follow the store_turn get_or_create_session rule.
    MessageStoreResult store_message(const std::string& role,
                                     const std::string& text,
                                     const std::string& session_guid,
                                     const std::string& model_name,
                                     const std::string& agent,
                                     const std::string& source_id,
                                     int64_t created_ms,
                                     const std::string& session_name,
                                     const std::string& name_source);

    // X47/X68: soft-close sweep of idle staged message groups — builds each
    // idle group's turn, never deletes its rows. Window: config's
    // turn_soft_close_minutes. Contract in storage_backend.h
    // (soft_close_idle_groups).
    int soft_close_idle_groups(int64_t now_ms);

    // X47: assemble one session's staged group into a turn (write or
    // rewrite, resolved by (session_id, started_on) — see the comment at
    // the definition). `close_group` also deletes the group's staged
    // rows, in the SAME transaction as the assembly. Returns 1 when a
    // turn was written or rewritten, 0 when nothing changed (idempotent:
    // a tick that would store exactly what is already stored writes
    // nothing). Throws on a write failure — the RAII Transaction rolls
    // the whole unit back so the staged rows survive for a retry.
    int assemble_one_group(int session_id, bool close_group);

    // X49: close one session's open group immediately (the compaction
    // trigger). Resolve the GUID WITHOUT creating a session row; if it
    // exists, assemble its staged group regardless of age and delete the
    // staged rows (assemble_one_group with close_group=true). Unknown
    // session or nothing staged -> 0. Throws on a write failure; the caller
    // guards it (rule 11).
    int close_session_group(const std::string& session_guid);

    // X75: the backup verb (see StorageBackend::backup for the contract).
    // Assumes the Backend-level lock is held; calls close_session_group
    // directly for the open-episode close loop.
    BackupResult backup(const BackupOptions& opts);

    // X48/X68 hard close (store_message) — one of the three hard closes: the
    // next user message in the session. (The others: a manual compaction /
    // boundary verb via close_session_group, and a session end or switch.) A
    // hard close is the only thing that deletes staged rows. The turn boundary
    // is the staged group's newest ASSISTANT message's created_at vs the
    // arriving user message's created_at (new_user_created_ms, event time) — no
    // assistant message or a gap under kTurnGapMs (2000 ms): the new message
    // JOINS the group; a gap of kTurnGapMs or more: the group HARD-CLOSES
    // (assemble if needed + delete its staged rows, one transaction) and the
    // new message starts a fresh group. received_at plays no part here; the
    // idle window gates only the housekeeping sweep.
    void hard_close_group(int session_id, int64_t new_user_created_ms);

    // Shared implementation for turn queries over a session GUID.
    // asc=true → oldest-first (ORDER BY turn_id ASC, no limit).
    // asc=false → newest-first (ORDER BY timestamp DESC, turn_id DESC) with optional limit.
    std::vector<TurnRecord> turns_by_session_impl(
            const std::string& session_guid, bool asc, int limit = 0);

    /// All turns belonging to a session GUID, oldest first.
    std::vector<TurnRecord> turns_by_session(const std::string& session_guid);

    // Finalize a partial turn: set assistant_text, (re)embed the exchange,
    // and record the model. Returns false if the turn doesn't exist.
    bool finalize_turn(int turn_id, const std::string& assistant_text,
                       const std::string& model_name);

    // PHASE8: the old summary-store entry point is gone — importers write notes via
    // store_knowledge (kind='note'); store() covers the generic path.

    // ---- store_decision: write Level 6 curated decision/lesson ----------
    // Mirrors the old summary-store but the decisions table has no level/model/session
    // columns — just text/embedding/status/tags/timestamp. defer_embedding
    // leaves embedding NULL for a later backfill pass.
    int store_decision(const std::string& text, const std::string& status,
                       const std::string& tags,
                       const std::string& source_timestamp,
                       bool defer_embedding);

    // ---- store_knowledge: the ONE structured write path (PHASE7) ---------
    // Replaces store_structured_decision + store_insight + StructuredRowSpec:
    // kind selects the rules (status::kKinds) — decision requires a trigger,
    // insight requires >=1 evidence, note neither. supersedes may point at
    // ANY kind (insight -> decision promotion). Validates, embeds
    // trigger+text, then in ONE transaction inserts the row, flips the
    // superseded row (if any) to 'superseded', and links the evidence
    // episodes (LR S80). Throws std::invalid_argument on bad input.
    KnowledgeResult store_knowledge(const KnowledgeInput& in);

    // X73: one-shot knowledge.model_id filler (see StorageBackend docs).
    // Selects NULL-model_id rows that have a session, resolves each from the
    // session's turns (mode, tie-break newest) then messages (newest), and
    // UPDATEs only where found. dry_run counts without writing.
    KnowledgeModelBackfillResult backfill_knowledge_model_id(bool dry_run);

    // Shared INSERT used by store_knowledge and the legacy store_decision
    // wrapper (PHASE7 B.3). No validation here — callers own the rules.
    // created_at is explicit (unixepoch() at the call site for "now").
    int insert_knowledge_row(const std::string& kind,
                             const std::string& text,
                             const std::string& status,
                             const std::string& tags,
                             const std::string& trigger,
                             const std::string& rationale,
                             const std::string& scope,
                             std::optional<int> supersedes,
                             std::optional<int> session_id,
                             std::optional<int> model_id,
                             int64_t created_at,
                             const std::vector<float>& emb);

    // Document source by unique path (null json when absent).
    json find_document_source(const std::string& path);
    json list_document_sources();
    json delete_document_source(int document_source_id);

    // Cosine near-duplicate scan over active knowledge rows (possible_
    // supersedes hint; Phase 2 step 5, PHASE7: one table). `kind_filter` is
    // an optional SQL fragment restricting kinds (e.g.
    // "kind IN ('decision','insight')"); nullptr = all kinds.
    std::vector<std::pair<int,float>> supersede_hints(
        const std::vector<float>& emb, const std::vector<int>& exclude_ids,
        const char* kind_filter = nullptr);

    // Embed `text` (when the embedder is usable) and run supersede_hints
    // over it. Used by the Phase 3 note surface, where the stored row is a
    // summary but the hint compares against current decisions.
    std::vector<std::pair<int,float>> possible_supersedes_for_text(
        const std::string& text);

    // ---- catch-up / recipe helpers ------------------------------------
    // Turns lacking a turn summary, linked by (session_id, timestamp).
    // LEFT JOIN keeps turns whose summary row doesn't exist; ordered
    // newest-first so the summarizer works on the most recently active
    // turns first. This matters most for a manual resummarize (nulling
    // model_id on a batch of `summaries` rows via direct SQL): the turns
    // the user actually cares about right now are usually the recent
    // ones, and with catch_up_batch_size capping each tick, newest-first
    // means those show up with real summaries soonest instead of waiting
    // behind a long tail of old backlog.
    std::vector<TurnRecord> unsummarized_turns(int limit);

    // ---- turn_id-based turn_summaries helpers (v0.12.0) ----------------
    bool turn_summary_exists(int turn_id) const;

    // Housekeeping retry for poison-abandoned turns: mark_turn_summarized()
    // permanently stamps a turn_summaries row with model "bad" and text=''
    // when a turn hits max_turn_failures (summarizer_service.cpp). That row
    // deliberately blocks re-enqueue via unsummarized_turns()'s LEFT JOIN
    // exclusion -- otherwise a persistently-poison turn would spin forever.
    // But whatever caused the failure (inference outage, config regression)
    // may since be fixed, and there's no other path back for these turns.
    // Deleting the abandoned row here lets the turn fall back into
    // unsummarized_turns()'s normal candidate set on the very next
    // enqueue_catch_up() pass, giving it a fresh set of max_turn_failures
    // attempts. Trivial-turn skips are NOT touched -- those are tagged with
    // the real summarizer model name, never "bad", so this only targets
    // genuine poison-abandon rows.
    int reset_abandoned_turn_summaries(int limit);

    // ---- LR S66/S67 back-fill primitives (see storage_backend.h) --------
    std::vector<TurnSummaryBackfillCandidate> turn_summary_backfill_candidates(
        const std::string& kind, const std::string& model_name,
        const std::vector<int>& ids, bool all);
    bool apply_turn_summary_text(int turn_summary_id, const std::string& text,
                       const std::string& summary_model_name,
                       bool overwrite);
    // X22: stale turn-summary selection + in-place refresh (see storage_backend.h).
    std::vector<StaleTurnSummaryCandidate> stale_turn_summary_candidates(int limit);
    bool refresh_turn_summary(int turn_summary_id, const std::string& text,
                              const std::string& summary_model_name,
                              int observed_stale, bool clear_stale);
    std::vector<TriggerCandidate> trigger_backfill_candidates();
    bool apply_trigger(int knowledge_id, const std::string& trigger);
    std::vector<StrandedCandidate> stranded_turn_summary_candidates(int& ties);
    bool attach_stranded_turn_summary(int turn_summary_id, int episode_id);
    int stranded_open_tail_count();
    // X31: read-only lock probe (see storage_backend.h).
    bool episode_is_locked(int episode_id);
    // X23: episode-regeneration primitives (see storage_backend.h).
    std::vector<int> episode_backfill_candidates(const std::string& model_name,
                                                 const std::vector<int>& ids,
                                                 bool all);
    std::vector<EpisodeMember> episode_members(int episode_id);
    std::optional<EpisodeMember> turn_summary_member_by_id(int turn_summary_id);
    bool replace_episode_text(int episode_id, const std::string& text,
                              const std::string& model_name,
                              const std::vector<std::pair<int,int>>& cleared,
                              const std::vector<int>& attach_ids);
    std::vector<SessionNameCandidate> unnamed_session_candidates();
    bool apply_session_name(int session_id, const std::string& name,
                            const std::string& name_source);

    // S44: the turn-row facts both turn_summaries writers need, read once.
    // nullopt = no such turn. model_id/session_id are the NULLable columns.
    struct TurnMeta {
        int64_t             created_at;
        std::optional<int>  model_id;
        std::optional<int>  session_id;
    };
    std::optional<TurnMeta> turn_meta(int turn_id);

    // S44: the ONE turn_summaries INSERT (real summary and skip/abandon
    // marker alike: empty text + empty emb = marker). Performs the S37
    // contract (UNIQUE -> false, any other failure -> throw), the FTS index
    // write and the turn-cache invalidation atomically. Returns true on
    // insert, false on UNIQUE.
    bool insert_turn_summary(const TurnMeta& meta, int turn_id,
                             const std::string& text, int summary_model_id,
                             const std::vector<float>& emb);

    bool finalize_turn_summary(int turn_id, const std::string& text,
                                const std::string& summary_model_name);

    // Create a turn_summaries row marking a turn as "done" with no summary
    // text (trivial-turn skip, or poison-turn abandonment) — mirrors
    // finalize_turn_summary's turns lookup, just with text left as ''
    // (empty string, not NULL -- an empty string unambiguously means
    // "intentionally blank"; NULL in this column would look like a data
    // integrity error rather than a deliberate skip/abandon marker).
    // Reid's design decision: no placeholder mechanism, so a turn_summaries
    // row now always represents completed work (real summary, trivial-skip,
    // or poison-abandon), never an in-progress sentinel.
    bool mark_turn_summarized(int turn_id, const std::string& model_name);


    // ---- episode layer (EPISODE_PLAN Phase 1) --------------------------
    // Most recent episode's span-end (stored in updated_at) for a session.
    // Empty when the session has no episode rows yet.
    std::string last_episode_end(const std::string& session_guid);

    // Non-draft turn summaries for a session with timestamp > since_ts
    // (empty since_ts = all), oldest-first. Composes the closing episode.
    // since_ts arrives as a "%F %T" string (from last_episode_end(), which
    // renders the epoch column back to that format) -- parse it back to
    // epoch seconds to compare against the INTEGER created_at column.
    std::vector<SummaryRecord> turn_summary_summaries_since(
            const std::string& session_guid, const std::string& since_ts);

    // Candidate turns for similarity-based episode detection: joins
    // turn_summaries against turns to fetch both embeddings (turn + summary)
    // plus the turn-summary text. Rows where EITHER embedding is NULL are
    // skipped (boundary detection requires both signals).
    std::vector<EpisodeCandidateTurn> episode_candidate_turns(
            const std::string& session_guid, const std::string& since_ts);

    // Close an episode (PHASE5 B.1): insert one `episodes` row and set
    // episode_id on every member turn_summary in ONE transaction — any bad
    // member (other session, already assigned, marker, missing) rolls the
    // whole close back. Unique-key collision on (session, span_start)
    // returns 0. See storage_backend.h for the full contract.
    // X74: when the session has an OPEN episode (span_end NULL), the close
    // UPDATEs that row in place (text/span_end/model/embedding; span_start
    // never moves) instead of INSERTing; no open row falls through to the
    // INSERT path (pre-X74 sessions keep working).
    int store_episode_close(const EpisodeClose& close);

    // X74: the session's open episode (span_end IS NULL), created on demand.
    // The first user message of a session calls this so `episode:current`
    // evidence has a citation target before the episode closes. Returns the
    // episode_id.
    int get_or_create_open_episode(int session_id, int64_t user_ts);

    // Sessions whose open episode is ready to close: they have >=1 non-empty
    // Turn summary past the last episode's span_end, and their newest
    // turn is older than idle_minutes. Returns session GUIDs.
    std::vector<std::string> episodes_needing_close(int idle_minutes);

    // Turn summaries for a session, newest-first (reads turn_summaries
    // directly; PHASE5 B.5).
    std::vector<SummaryRecord> turn_summaries_by_session_desc(
            const std::string& session_guid, int limit);

    // This session's episodes, newest-first (span_start DESC).
    std::vector<SummaryRecord> episodes_by_session_desc(
            const std::string& session_guid, int limit);
    std::vector<TurnRecord> turns_by_session_desc(
            const std::string& session_guid, int limit);

    // X67: the coverage path's reads (see storage_backend.h for the
    // contract) — turns in position order with summary + episode
    // membership, and the session's episodes.
    std::vector<CoverageTurnRow> coverage_turns(const std::string& session_guid);
    std::vector<CoverageEpisodeRow> coverage_episodes(const std::string& session_guid);


    // Exact-match existence check for import idempotency: same text +
    // same created_at timestamp already present among knowledge notes
    // (PHASE8; formerly the summaries-table probe). Used by the
    // importers so re-running an import (or feeding overlapping exports)
    // doesn't duplicate rows. Normalizes `text` the same way the note write
    // path does (Decision/Design-number strip + home-dir "~/" collapse) —
    // otherwise a chunk containing e.g. "/Users/reid/..." never matches what
    // is actually in the table and gets re-inserted on every run.
    bool note_exists_exact(const std::string& text, const std::string& created_at);

    // Mirrors note_exists_exact for the decisions table (same
    // normalize-before-compare fix applies here too — plus the
    // decision-number-prefix strip, since store_decision() strips that
    // before storing too).
    bool decision_exists_exact(const std::string& text, const std::string& created_at);

    // Fuzzy dedup against live-captured turns: exact user_text, timestamp
    // within ±window_seconds. Catches import overlap with turns Ragger
    // captured live (identical content, a few seconds of clock skew —
    // message send time vs. capture time, plus any tz-conversion rounding).
    std::string session_guid_at(const std::string& ts);
    bool turn_exists_fuzzy(const std::string& user_text, const std::string& ts,
                           int back_seconds, int forward_seconds);

    // Collapse whitespace, drop zero-width/variation-selector/control
    // characters, and case-fold so the same exchange pasted through two
    // different clients (Telegram markdown escaping vs. Claude.ai's raw
    // text) compares equal. Comparison-only — never used for storage.
    static std::string normalize_for_compare(const std::string& s);

    // Cross-source overlap lookup: scan turns for a user_text that
    // normalizes-equal (see normalize_for_compare), ignoring timestamp
    // entirely. Used to reconcile the same exchange captured from two
    // different importers whose timestamps have no reason to agree.
    std::optional<TurnRecord> find_turn_by_text(const std::string& user_text);

    // Upgrade an existing turn's timestamp/session_guid in place. Empty
    // args leave that field untouched. session_guid resolves/creates a
    // sessions row same as store_turn.
    std::optional<TurnRecord> find_turn_fuzzy(const std::string& user_text,
                                              const std::string& ts,
                                              int back_seconds, int forward_seconds);
    std::optional<TurnRecord> find_turn_by_assistant(const std::string& assistant_text,
                                                     const std::string& ts,
                                                     int back_seconds, int forward_seconds);
    SpliceResult splice_turn_text(int turn_id, const std::string& user_text,
                                  const std::string& assistant_text,
                                  const std::string& started_ts, bool dry_run);
    bool update_turn_meta(int turn_id, const std::string& timestamp,
                          const std::string& session_guid);
    // X22: the turn's current assistant_text (see storage_backend.h).
    std::optional<std::string> turn_assistant_text(int turn_id);

    // Recipe ingredients (issue #23): current decisions — fetched by recency
    // (not semantic search) for the default tiered payload. Returned
    // newest-first. (PHASE8: the old recent-summary fetch is gone with its
    // table.)
    std::vector<std::string> current_decisions(int limit);

    // Decisions with an arbitrary status, most recent first — e.g.
    // status="roadmap" to list planned/future work explicitly (roadmap
    // entries are deliberately excluded from current_decisions()'s
    // recall-pipeline query so unfinished plans don't clutter every
    // session's context).
    std::vector<std::string> decisions_by_status(const std::string& status, int limit);

    // X37: knowledge rows for a context layer, newest-first — the read
    // behind the `knowledge` ingredient. See storage_backend.h for the
    // filter contract; the `status == ""` case reuses current_decisions()'s
    // active-set predicate verbatim (the two must never disagree).
    std::vector<KnowledgeRow> knowledge_for_context(const std::string& kind,
                                                    const std::string& status,
                                                    const std::string& session_guid,
                                                    int limit);

    // X39: named sessions for the `sessions` ingredient, most recently
    // active first. X70: "most recently active" is the DERIVED end
    // (MAX(turns.created_at)), falling back to sessions.created_at when
    // the session has no turns; the started_on/ended_on columns are not
    // read. See storage_backend.h for the filter contract.
    std::vector<SessionTitleRow> recent_session_titles(int limit,
                                                       const std::string& exclude_guid);

    // PHASE8: the old summary text-update / tag-setter / generic update_text are gone
    // (text is never rewritten in place; tags/status change via agent_update).

    // --- search ---

    // Hybrid search over the four corpora (turn_summaries, episodes,
    // knowledge, documents): vector cosine (cached embeddings) blended
    // with the custom TF-IDF text index (literal + metaphone, v0.16). Both are
    // min-max normalized and combined with vector_weight/fts_weight (fts_weight
    // is now the single text-index blend weight; the old separate phon_weight
    // signal is folded into score_query() itself via fts_w_metaphone).
    //
    // NOTE: the lean schema has no collection column, so the
    // `collections` filter is currently a no-op (kept for API/source compat).
    // Each SearchResult's metadata["source"] is "turn_summary", "episode",
    // "knowledge" or "document" so callers can tell the corpora apart.
    SearchResponse search(const std::string& query, int limit,
                          float min_score,
                          std::vector<std::string> /*collections*/,
                          const std::string& exclude_session);

    // Text-only search: text-index keyword + phonetic scoring across all four
    // corpora. No embedding caches, no embedder call. Used when embeddings
    // are degraded (drift mismatch at startup).
    SearchResponse search_text_only(const std::string& query, int limit,
                                    const std::string& exclude_session);

    // ---- shared corpus scoring (LR S74) ---------------------------------
    // Blend one hybrid corpus (every row, unsorted): raw cosine + text-index
    // signal, each min-max normalized WITHIN the corpus. One implementation
    // shared by search() (merged pools) and hybrid_pools() (per-corpus pools
    // for agent_search).
    std::vector<SearchResult> blend_hybrid_corpus(
        const EmbeddingCache& c, const Eigen::VectorXf& q_norm,
        const std::unordered_map<int, float>& kw);
    // Per-corpus hybrid pools (agent_search, review #2): one pass per
    // requested source label, each corpus capped at its OWN pool (blended
    // desc); the query is embedded once. Throws runtime_error when the
    // embedder is not ready (search()'s gate). `use_kw=false` (LR S77
    // semantic mode) drops the text-index signal: pure normalized cosine.
    std::map<std::string, std::vector<SearchResult>>
        hybrid_pools(const std::string& query,
                     const std::set<std::string>& sources, int pool,
                     bool use_kw = true);
    // Score one text corpus: text-index hits joined back to the row's text
    // + timestamp. Shared by search_text_only() and text_pools().
    // X52: `session_col` names the corpus's integer session_id column (empty
    // for session-less corpora); when `exclude_session_id` != 0 and
    // `session_col` is set, rows of that session are filtered out in SQL.
    std::vector<SearchResult> text_score_corpus(
        const std::string& query, const char* table, const char* id_col,
        const char* text_col, const char* source_label, const char* ts_expr,
        const std::string& extra_where, const char* from_clause,
        const char* session_col = "", int exclude_session_id = 0);
    // Text-only counterpart of hybrid_pools (degraded path, no embedder).
    std::map<std::string, std::vector<SearchResult>>
        text_pools(const std::string& query,
                   const std::set<std::string>& sources, int pool);

    // --- maintenance ---

    int count() const;

    std::vector<std::pair<std::string, int64_t>> table_row_counts() const;

    // Total rows across the five embedded tables (turns, turn_summaries,
    // episodes, knowledge, documents) — i.e. how many rows
    // `rebuild_embeddings()` will re-encode. (count() alone is just
    // knowledge rows, which understates the rebuild scope.)
    int count_embeddable_rows(const std::string& table = "all") const;

    // True if any embedded table holds a non-NULL embedding. EXISTS short-
    // circuits on the first hit. Deferred (NULL-embedding) rows don't count —
    // they get the current model on backfill, so they aren't incompatible.
    bool has_embeddings() const;

    // The lean knowledge table has no collection column; the `collection`
    // argument is ignored (kept for API compat). Returns every knowledge
    // row, score 0.
    std::vector<SearchResult> load_all(const std::string& /*collection*/);

    // Re-encode embeddings across all five embedded tables (turns,
    // turn_summaries, episodes, knowledge, documents). Two modes, selected by `only_missing`:
    //   * false → re-encode every row (full rebuild; used by CLI
    //             `ragger re-embed` after a model/dtype change)
    //   * true  → only rows whose embedding is NULL or whose embedding_version
    //             column doesn't match the current version (cheap backfill
    //             at server startup) — a plain indexed integer comparison
    //             against the embedding_version column (db_version 0.15+),
    //             not a per-row blob decode.
    // When `progress` is set, it receives (table, done, total) per row and
    // (table, -1, total) at each table's end (see ragger::ProgressFn).
    // Returns the number of rows (re-)embedded.
    // The embed/index text formulas (documents' title suffix, knowledge's
    // trigger prefix) live in sqlite/tables.h -- the registry is the single
    // source shared with TextIndex::text_select_of() and the store paths.
    int embed_tables(Embedder& emb_ref, bool only_missing,
                      const ProgressFn& progress,
                      const std::string& table_filter = "all",
                      const CancelFlag* cancel = nullptr);

    // Full re-encode of every embedded row (progress callback optional),
    // or one table when `table` != "all".
    int rebuild_embeddings(Embedder& emb_ref, const ProgressFn& progress,
                           const std::string& table,
                           const CancelFlag* cancel = nullptr);

    // Cheap backfill: embed rows left NULL or with stale version byte,
    // scoped to one table when `table` != "all".
    int backfill_embeddings(Embedder& emb_ref, const std::string& table,
                             const CancelFlag* cancel = nullptr);

    // A disabled embedder returns {} from encode(), which bind_embedding()
    // turns into NULL. That is right for a single store, but catastrophic for
    // a bulk pass: a full rebuild would walk every table replacing good
    // vectors with NULL. Refuse instead.
    bool embedder_usable(const Embedder& emb_ref) const;

    /// The embedder, or throw. Every write path that must encode calls
    /// this instead of dereferencing `embedder` directly: the DB-only
    /// constructor leaves it null, and a silent crash there is worse than
    /// an exception the caller can report (B §1.17).
    Embedder& require_embedder();

    uint8_t get_embedding_version() const;

    uint8_t increment_embedding_version();

    // (Re)build the custom index for a single text table. Delegates to the
    // TextIndex engine (schema + tokenize + TF-IDF live there now).
    // X16 clause 3: the direct single-table entry point owns the flag —
    // `reindexing` = <table> first, 'stopped' only after the last batch
    // committed; a cancel or failure leaves the table name set.
    int reindex_table(const std::string& table_name, const ProgressFn& progress = {},
                        const CancelFlag* cancel = nullptr);
    HousekeepingPlan housekeeping_plan() const;
    std::vector<std::pair<std::string, int>> reindex_plan(const std::string& table) const;

    // Truncate the shared `terms` table + reset its AUTOINCREMENT counter.
    // Delegates to TextIndex; see its header comment for the "only
    // safe immediately before reindexing ALL six text tables" caveat
    // (kTextTables: turns, knowledge, documents, turn_summaries, episodes,
    // sessions — sessions is FTS-only, no embedding).
    void reset_terms_table();

    // Set a document's embedding (used by the import path to write vectors
    // back after chunking). Returns true on a row update.
    // PHASE3 Step 6: shared write-back + per-table cache invalidation.
    void invalidate_cache_for(const TextTable& t);
    bool update_embedding(const TextTable& t, int id, const std::vector<float>& emb);

    // S47: the per-table entry points are gone except the one with a live
    // caller (update_decision_embedding, used by p3_test_update_embedding);
    // it invalidates the cache that backs its table's vector search.
    bool update_decision_embedding(int knowledge_id, const std::vector<float>& emb);

    std::vector<std::string> collections() const;

    // Returns true if the knowledge row exists and has a "keep" tag.
    bool has_keep_tag(int knowledge_id) const;

    std::vector<SearchResult> search_by_metadata(const json& metadata_filter, int limit,
                                                 const std::string& after = "",
                                                 const std::string& before = "");

    void close();
};

} // namespace ragger::sqlite
