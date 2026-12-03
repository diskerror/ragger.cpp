/**
 * RaggerMemory — high-level facade
 *
 * Wraps the storage backend, embedder and user store behind the one API the
 * CLI, HTTP daemon and MCP surfaces share.
 */
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "storage_backend.h"
#include "user_store.h"

namespace ragger {

class SummarizerService;

using json = nlohmann::json;

class RaggerMemory {
public:
    /// Construct against a specific DB path. `skip_embedding_guard` bypasses
    /// the startup model/dtype/dimensions drift check (used by
    /// `re-embed`, which intentionally re-encodes at the new
    /// config and rewrites the settings afterward). The model directory is
    /// always resolved from config (Config::resolved_model_dir(), which
    /// itself honors the --model-dir override) — it is not a constructor
    /// parameter.
    /// Throws std::invalid_argument if db_path is empty.
    explicit RaggerMemory(const std::string& db_path,
                          bool skip_embedding_guard = false);
    ~RaggerMemory();

    /// Store a memory. Stores to the configured DB.
    /// `defer_embedding`: write embedding=NULL; caller (or startup) backfills.
    std::string    store(const std::string& text, json metadata = {},
                         bool defer_embedding = false);

    /// Store a Level 5 RAG document chunk. Pass the same `chunk.imported_at`
    /// for every chunk of one import so they share a single timestamp
    /// (issue #48). Returns the new document id.
    int store_document(const DocumentChunk& chunk, bool defer_embedding = false);

    /// Capture a raw conversation turn into the `turns` table. Empty
    /// assistant_text → partial row (finalize later). `session_guid` groups
    /// the turn under a session (empty leaves it NULL). Returns turn_id.
    /// `started_epoch` (X32; 0 = not given) stores turns.started_on.
    int store_turn(const std::string& user_text,
                   const std::string& assistant_text = "",
                   const std::string& model_name = "",
                   bool defer_embedding = false,
                   const std::string& session_guid = "",
                   const std::string& source_timestamp = "",
                   const std::string& session_name = "",
                   const std::string& name_source = "",
                   int64_t started_epoch = 0);
    /// X46: stage one arriving message (messages table) and append its
    /// archive line. X54: returns {message_id, archived} — message_id is 0
    /// for an archive-only message (empty session_guid) or the after-close
    /// splice path. Throws std::invalid_argument on a validation failure.
    /// See StorageBackend::store_message for the contract.
    MessageStoreResult store_message(const std::string& role,
                                     const std::string& text,
                                     const std::string& session_guid,
                                     const std::string& model_name = "",
                                     const std::string& agent      = "",
                                     const std::string& source_id  = "",
                                     int64_t created_ms            = 0,
                                     const std::string& session_name = "",
                                     const std::string& name_source  = "");
    /// X47/X68: soft-close idle message groups on the housekeeping tick —
    /// build their turns, keep the staged rows. Returns turns written or
    /// rebuilt. See StorageBackend::soft_close_idle_groups for the contract.
    int soft_close_idle_groups(int64_t now_ms);
    /// X55: manual session boundary (the host says "the user paused here",
    /// e.g. hand compaction). ONE function behind POST
    /// /session/<guid>/boundary and the MCP session_boundary tool. In order:
    /// (a) synchronously close the session's open message group into its
    /// turn (close_session_group — ignores the settle timer, deletes the
    /// staged rows); a failure is logged and (b) still runs; (b) queue an
    /// EpisodeClose job for the session (fire-and-forget, deduped — see
    /// SummarizerService::enqueue_episode_close). `summarizer` may be null
    /// (MCP mode runs no in-process summarizer; the daemon's catch-up finds
    /// the episode) — then episode_close_queued is false. Throws
    /// std::invalid_argument on an empty guid (unknown guid is NOT an
    /// error: turn_closed 0). Returns
    /// {"turn_closed": <n>, "episode_close_queued": bool}.
    json session_boundary(const std::string& session_guid,
                          SummarizerService* summarizer = nullptr);
    /// Finalize a partial turn (set assistant_text + embed + model).
    bool finalize_turn(int turn_id,
                       const std::string& assistant_text,
                       const std::string& model_name = "");

    /// Store a curated decision (knowledge kind='decision', no trigger).
    /// Embeds text unless deferred. `status` defaults to "current" and must
    /// be creatable (current | provisional | pending) — legacy words such as
    /// "roadmap"/"deprecated" are rejected on write (TODO Q8).
    int store_decision(const std::string& text,
                       const std::string& status = "current",
                       const std::string& tags = "",
                       const std::string& source_timestamp = "",
                       bool defer_embedding = false);

    /// Store a structured decision (agent API Phase 1). Throws
    /// std::invalid_argument on validation failure.
    KnowledgeResult store_knowledge(const KnowledgeInput& in);

    /// Document source for `path`, or null json if that path was never imported.
    json find_document_source(const std::string& path);

    /// Imported documents ({id,title,path,year,tags,imported_at,chunks}), by id.
    json list_document_sources();

    /// Delete a document (chunks + source row). Throws invalid_argument if absent.
    json delete_document_source(int document_source_id);

    /// Layered agent search (agent API Phase 2) — handles + snippets only.
    std::vector<AgentHit> agent_search(const AgentSearchQuery& q);

    /// LR S76: documents are searched through their own verb.
    std::vector<AgentHit> agent_document_search(const DocumentSearchQuery& q);

    /// Agent row reads (agent API Phase 2) — full rows / expansion / history.
    json agent_get(const AgentGetQuery& q);

    /// Timeline / curation / review (agent API Phase 4) — see StorageBackend docs.
    json agent_timeline(const TimelineQuery& q);
    json agent_update(const UpdateRequest& req);
    json agent_review(const std::string& action,
                      const std::vector<std::string>& ids);

    std::vector<std::pair<int,float>> possible_supersedes_for_text(
        const std::string& text);

    // PHASE8: the old summary-store / text-update / recent-list wrappers are gone
    // with the `summaries` table. Importers write knowledge notes instead.
    /// Insert a knowledge note (kind='note'): the importer-facing shorthand
    /// over store_knowledge. `source_timestamp` (non-empty) sets the row's
    /// created_at (historical imports); `tags` = caller tags with `imported`
    /// folded in (TODO Q4); `model_name`/`session_guid` carry provenance when
    /// the importer has them.
    int store_note(const std::string& text, const std::string& tags = "",
                   const std::string& source_timestamp = "",
                   const std::string& model_name = "",
                   const std::string& session_guid = "");
    std::vector<std::string> current_decisions(int limit);

    /// Decisions with the given status, most recent first. Any stored status
    /// can be filtered, including legacy words (roadmap, deprecated).
    std::vector<std::string> decisions_by_status(const std::string& status, int limit);

    /// Exact-match idempotency check for bulk importers: does a knowledge
    /// note already exist with this text and created_at timestamp?
    bool note_exists_exact(const std::string& text, const std::string& created_at);

    /// Exact-match idempotency check for decision rows. Mirrors
    /// note_exists_exact.
    bool decision_exists_exact(const std::string& text, const std::string& created_at);

    /// Guid of the real session current at `ts` ("" if none) — see
    /// StorageBackend::session_guid_at.
    std::string session_guid_at(const std::string& ts);

    /// Fuzzy overlap check for conversation importers: does a live-captured
    /// turn already exist with this exact user_text in the window
    /// [ts - back_seconds, ts + forward_seconds]? See StorageBackend.
    bool turn_exists_fuzzy(const std::string& user_text, const std::string& ts,
                           int back_seconds, int forward_seconds);

    /// Cross-source overlap lookup (ignores timestamp) — see
    /// StorageBackend::find_turn_by_text.
    std::optional<TurnRecord> find_turn_by_text(const std::string& user_text);

    /// Upgrade an existing turn's timestamp/session_guid in place — see
    /// StorageBackend::update_turn_meta.
    /// Import repair: find the turn a duplicate-looking import matches, and
    /// grow it from the richer copy. See StorageBackend::splice_turn_text.
    std::optional<TurnRecord> find_turn_fuzzy(const std::string& user_text,
                                              const std::string& ts,
                                              int back_seconds, int forward_seconds);
    std::optional<TurnRecord> find_turn_by_assistant(const std::string& assistant_text,
                                                     const std::string& ts,
                                                     int back_seconds, int forward_seconds);
    SpliceResult splice_turn_text(int turn_id, const std::string& user_text,
                                  const std::string& assistant_text,
                                  const std::string& started_ts, bool dry_run);
    bool update_turn_meta(int turn_id,
                          const std::string& timestamp = "",
                          const std::string& session_guid = "");

    // PHASE8: update_text is gone (text is never rewritten in place).

    /// Search. Returns results from the single configured DB.
    /// X52: `exclude_session` (a session GUID) drops that session's
    /// turn-summary / episode rows from the relevance results; empty excludes
    /// nothing. Forwarded to whichever backend path (hybrid or degraded) runs.
    SearchResponse search(const std::string& query,
                          int limit = 5,
                          float min_score = 0.0f,
                          std::vector<std::string> collections = {},
                          const std::string& exclude_session = "");
    /// Total count in the single DB.
    int  count() const;

    /// Total rows across all five embedded tables (turns, turn_summaries,
    /// episodes, knowledge, documents) — the rebuild/backfill scope, and a
    /// more accurate "how much is in here" figure than count() (knowledge rows only).
    int  count_embeddable_rows() const;

    /// Load all memories (for export). Optionally filter by collection.
    std::vector<SearchResult> load_all(const std::string& collection = "");

    /// Rebuild embeddings for all documents, or one table when `table` !=
    /// "all". Returns row count.
    /// `progress` receives (table, done, total) per row and (table, -1, total)
    /// at each table's end — the CLI passes a stdout printer; daemon callers
    /// pass nothing and get periodic Logger lines instead.
    int rebuild_embeddings(const ProgressFn& progress = {},
                           const std::string& table = "all",
                           const CancelFlag* cancel = nullptr);

    // ---- Embedding identity: current vs desired + re-embed control -------
    struct EmbeddingStatus {
        std::string current_model, current_vtype, current_engine;
        int         current_dims = 0;
        std::string desired_model, desired_vtype, desired_engine;
        int         desired_dims = 0;
        bool        needs_update = false;   // current != desired
        bool        reembedding  = false;   // an update is in progress
        bool        repair_pending = false; // a previous update was interrupted
    };

    /// Snapshot of current vs desired embedding identity, read from the
    /// settings table (current) and config (desired).
    EmbeddingStatus embedding_status();

    /// True when no usable embedding model is loaded: new rows are stored with
    /// a NULL embedding and search is keyword-only. Distinct from
    /// embeddings_degraded(), which also covers a drift mismatch where the
    /// model itself loads fine. Surfaced to agents via MCP because a log line
    /// is not something the user will ever see.
    bool embeddings_unavailable() const;

    /// True when the embedding drift guard failed at startup — vectors are
    /// unusable but text-index search still works. Log the error
    /// and keep serving rather than refusing to start.
    bool embeddings_degraded() const { return embeddings_degraded_; }

    /// Re-check the embedding drift guard. If the stored settings now match
    /// the config (e.g. after `ragger re-embed`), clear the
    /// degraded flag, backfill any NULL embeddings, and re-enable semantic
    /// search. Returns true if embeddings were recovered.
    bool try_recover_embeddings();

    /// True while a re-embed is running (search short-circuits on this).
    bool is_reembedding();

    /// Perform the staged re-embed: set the reembedding flag, re-encode every
    /// row with an embedder for the DESIRED model, promote current := desired
    /// in the settings table, swap the live embedder, then clear the flag.
    /// Returns rows re-encoded. Throws on failure (flag is always cleared).
    int update_embeddings();

    /// True when a re-embed was interrupted and the remaining rows still
    /// carry the previous model's vectors. Search degrades to text-only while
    /// this is set, and housekeeping finishes the job.
    bool repair_pending();

    /// Finish an interrupted re-embed. Resumes rather than restarts: only rows
    /// whose version byte is stale get re-encoded, using the identity that was
    /// promoted before the interrupted run began. No-op unless repair_pending()
    /// and no re-embed is currently running. Returns rows re-encoded.
    int resume_interrupted_reembed();

    /// Embed only rows whose embedding column is NULL. Returns count.
    int backfill_embeddings(const CancelFlag* cancel = nullptr);

    /// X69: the manual-compaction summary chain. The daemon wires this
    /// where it creates the SummarizerService (the lambda runs
    /// SummarizerService::run_session_now for the guid); processes with no
    /// in-process summarizer (e.g. `ragger mcp`) never set it.
    /// run_session_chain returns false when unset — the caller then builds
    /// with what exists (the coverage fallback covers the rest).
    void set_session_chain_runner(std::function<bool(const std::string&)> runner);
    bool run_session_chain(const std::string& guid);

    /// Get distinct collection names.
    std::vector<std::string> collections() const;

    /// Search by metadata field matching.
    std::vector<SearchResult> search_by_metadata(const json& metadata_filter, int limit = 0,
                                                 const std::string& after = "",
                                                 const std::string& before = "");

    /// Session turns newest-first (recipe walk-back direction).
    std::vector<TurnRecord> turns_by_session_desc(const std::string& session_guid,
                                                   int limit = 0);

    /// Record in semqlite_config the facts SemanticSQLite needs that Ragger
    /// derives rather than stores: embedder (onnx, or http://host:port when the
    /// engine is external), embedding_offset (0) and the API-key variable name.
    /// The model / vector type / dimensions rows are written by set_setting().
    /// Called at startup (when not degraded) and wherever the identity is
    /// promoted.
    void publish_semqlite_identity();

    /// Settings access (user_store).
    std::optional<std::string> get_setting(const std::string& key);
    void set_setting(const std::string& key, const std::string& value);

    /// Access primary backend (internal — prefer RaggerMemory methods where possible).
    StorageBackend* backend() { return backend_.get(); }

    void close();

private:
    /// S20 (C M6): the live embedder as a shared_ptr snapshot. POST
    /// /embedding/update swaps this member while request threads are calling
    /// through it; every user copies the pointer once per call
    /// (embedder_snapshot()) and uses only its copy, so the old Embedder
    /// stays alive until all in-flight calls drop theirs. The mutex guards
    /// ONLY the pointer copy/assign — never encode().
    std::shared_ptr<Embedder> embedder_snapshot() const {
        std::lock_guard<std::mutex> lk(embedder_mu_);
        return embedder_;
    }

    std::shared_ptr<Embedder>         embedder_;
    mutable std::mutex                embedder_mu_;    // guards embedder_ pointer only
    std::unique_ptr<StorageBackend> backend_;
    std::unique_ptr<UserStore>      user_store_;   // settings and user management
    std::atomic<bool>               embeddings_degraded_{false};   // S19 (C M6)
    // X69: set once by the daemon at startup (before any request thread
    // runs), never read elsewhere — no lock needed. See the public pair
    // set_session_chain_runner()/run_session_chain().
    std::function<bool(const std::string&)> session_chain_runner_;
#ifdef RAGGER_STATS
    std::unique_ptr<class StatsLogger> stats_;      // opt-in retrieval instrumentation
#endif
};

/// Outcome of capture_turn(). `captured` is false when turn capture is
/// disabled (config [server] capture_turns) or the turn is empty; `turn_id`
/// is the new turns row id when captured, else -1.
struct CaptureResult {
    bool captured;
    int  turn_id;
    /// The system-prefix-stripped user text actually stored (PHASE6 2.1).
    /// The summarizer's is_system_injected_turn() test must see the text as
    /// stored, not the raw envelope.
    std::string clean_user;
};

/// Shared entry point behind the `capture_turn` MCP tool and HTTP POST /turn:
/// ingest one agent-pushed raw turn (user+assistant) under a session GUID for
/// background summarization. No-op (captured=false) unless config [server]
/// capture_turns is true. Both transports disassemble their envelope and call
/// this; the gate and storage policy live here, once.
/// `started_at` (X32; 0 = not given) is the time the user prompt arrived
/// (epoch seconds), stored as turns.started_on.
/// `ended_at` (0 = now) is the turn's own time (epoch seconds), stored as
/// turns.created_at: a client replaying turns it could not deliver while the
/// daemon was down sends the time each turn really finished.
CaptureResult capture_turn(RaggerMemory& memory,
                           const std::string& user,
                           const std::string& assistant,
                           const std::string& model,
                           const std::string& session_id,
                           const std::string& session_name = "",
                           const std::string& name_source = "",
                           int64_t started_at = 0,
                           int64_t ended_at = 0);

/// One assembled chunk in a recipe-built context, ordered oldest-first
/// (chronological) when emitted so an agent can inject them as-is. `kind`
/// is one of the kinds the builder emits: raw_turn / turn_summary /
/// episode / decision / general_search. `timestamp` is the source-turn/source-row
/// timestamp where available (empty for cross-session items).
struct ContextChunk {
    std::string kind;
    std::string text;
    std::string timestamp;
};

/// X67: why build_context() is being called. `inject` is the per-turn
/// pre-inject (today's walk); the compaction triggers build the whole
/// compacted context band by coverage (X66 planner). Ruling 2026-11-29:
/// `inject` and `compaction_auto` close nothing; `compaction_manual`
/// hard-closes the session's open turn first (the X55 boundary verb).
enum class ContextTrigger { Inject, CompactionAuto, CompactionManual };

/// The JSON/MCP name of a trigger ("inject" | "compaction_auto" |
/// "compaction_manual").
const char* context_trigger_name(ContextTrigger t);

/// X67: options for build_context(). Default-constructed = today's
/// behaviour (inject walk). keep_first/keep_last count the session's
/// oldest/newest TURNS the host keeps verbatim — they count toward the
/// recipe's raw rungs. budget overrides the recipe's max_tokens ceiling
/// (tokens). The keep_*/budget fields apply to compaction triggers only.
struct ContextOptions {
    ContextTrigger trigger     = ContextTrigger::Inject;
    int            keep_first  = 0;
    int            keep_last   = 0;
    std::optional<int> budget;
};

/// Result of build_context(). `enabled` is false when the read side is off
/// (config [server] build_context, which requires capture_turns). When
/// enabled, `chunks` carries the recipe-assembled payload (oldest first);
/// `recipe_name` reports which recipe was applied (default or caller-named).
/// `trigger` echoes the request's trigger; `dropped_episodes` /
/// `truncated` report the coverage planner's fallback removals (X66/X67)
/// and are surfaced on compaction triggers only.
struct SessionContext {
    bool                       enabled;
    std::string                recipe_name;
    std::vector<ContextChunk>  chunks;
    ContextTrigger             trigger = ContextTrigger::Inject;
    int                        dropped_episodes = 0;
    bool                       truncated = false;
};

/// Shared entry point behind the `build_context` MCP tool and HTTP
/// GET /session/<id>: assemble a session's turns + summaries + decisions
/// into a recipe-shaped payload. Walks back from the latest turn in the
/// active session; each layer consumes a slice (raw_turn / turn_summary
/// pop turns chronologically; episode / decision / general_search pull
/// recent rows). max_tokens is enforced as a ceiling.
///
/// X67: `opt.trigger` selects the path. Inject = the walk above.
/// CompactionAuto / CompactionManual = the coverage path: the recipe's
/// `turns` / `turn_summaries` / `episodes` layers become coverage rungs
/// for the X66 planner (plan_coverage), `knowledge` rows are emitted
/// first, every other kind is ignored with one warn line. CompactionManual
/// first runs the X55 session-boundary close (hard close of the open turn)
/// before reading any rows. A compaction trigger with a `role: add` recipe
/// throws std::invalid_argument.
///
/// No-op (enabled=false) unless BOTH capture_turns and build_context are
/// on. `recipe_name` empty falls back to `[server] default_recipe`. If
/// that recipe doesn't exist, the first built-in is used. On compaction
/// triggers an empty `recipe_name` resolves to a cached recipe named
/// `compaction`, else builtin_compaction_recipe(); an unknown explicit
/// name throws std::invalid_argument.
SessionContext build_context(RaggerMemory& memory,
                             const std::string& session_id,
                             const std::string& recipe_name = "",
                             const ContextOptions& opt = {});

} // namespace ragger
