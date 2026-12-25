/**
 * SQLite backend for memory storage
 *
 * The `sqlite::Backend` facade: one class whose implementation lives in
 * src/sqlite/ (schema, admin, cache, write, search, maintenance).
 */
#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "storage_types.h"
#include "storage_backend.h"
#include "nlohmann_json.hpp"

namespace ragger::sqlite {

using json = nlohmann::json;

using ragger::Embedder;

class Backend : public StorageBackend {
public:
    Backend(Embedder& embedder, const std::string& db_path = "");

    /// DB-only constructor — no embedder required.
    /// readonly=true: opens with SQLITE_OPEN_READONLY, skips schema creation (for export).
    /// readonly=false (default): opens read-write and creates users/settings tables.
    explicit Backend(const std::string& db_path, bool readonly = false);
    ~Backend() override;

    /// PHASE9: true iff this binary migrates FROM `version` in-process
    /// (a kLegs origin, not already current). Thin public window onto the
    /// Impl::kLegs chain for tests and tooling.
    static bool migration_pending(const std::string& version);

    /// Path to the database file.
    std::string db_path() const override;

    /// Store text with metadata. Returns memory ID.
    std::string store(const std::string& text, json metadata = {},
                      bool defer_embedding = false) override;

    /// Store a Level 5 RAG document chunk.
    int store_document(const DocumentChunk& chunk,
                       bool defer_embedding = false) override;

    /// Store / finalize a raw conversation turn (turns table).
    /// `started_epoch` (X32; 0 = not given) stores turns.started_on.
    int store_turn(const std::string& user_text,
                   const std::string& assistant_text,
                   const std::string& model_name = "",
                   bool defer_embedding = false,
                   const std::string& session_guid = "",
                   const std::string& source_timestamp = "",
                   const std::string& session_name = "",
                   const std::string& name_source = "",
                   int64_t started_epoch = 0) override;
    /// Stage one arriving message (messages table) + archive line (X46).
    /// See StorageBackend::store_message for the contract.
    MessageStoreResult store_message(const std::string& role,
                                     const std::string& text,
                                     const std::string& session_guid,
                                     const std::string& model_name = "",
                                     const std::string& agent      = "",
                                     const std::string& source_id  = "",
                                     int64_t created_ms            = 0,
                                     const std::string& session_name = "",
                                     const std::string& name_source  = "") override;
    /// X47/X68: soft-close idle staged message groups (build, keep rows).
    /// See StorageBackend::soft_close_idle_groups for the contract.
    int soft_close_idle_groups(int64_t now_ms) override;
    /// X49: hard-close one session's open group immediately (compaction trigger).
    /// See StorageBackend::close_session_group for the contract.
    int close_session_group(const std::string& session_guid) override;
    /// X75: snapshot verb — close open episodes, WAL checkpoint, VACUUM INTO
    /// a sibling .db, optional history tarball.
    /// See StorageBackend::backup for the contract.
    BackupResult backup(const BackupOptions& opts) override;
    std::vector<TurnRecord> turns_by_session(
        const std::string& session_guid) override;
    bool finalize_turn(int turn_id,
                       const std::string& assistant_text,
                       const std::string& model_name = "") override;

    /// Store a curated decision (knowledge kind='decision'). Returns
    /// knowledge_id.
    int store_decision(const std::string& text,
                       const std::string& status = "current",
                       const std::string& tags = "",
                       const std::string& source_timestamp = "",
                       bool defer_embedding = false) override;

    KnowledgeResult store_knowledge(const KnowledgeInput& in) override;
    KnowledgeModelBackfillResult backfill_knowledge_model_id(bool dry_run) override;
    json find_document_source(const std::string& path) override;
    json list_document_sources() override;
    void invalidate_all_caches() override;
    json delete_document_source(int document_source_id) override;

    /// Agent API Phase 2 reads (see StorageBackend docs).
    std::vector<AgentHit> agent_search(const AgentSearchQuery& q) override;
    std::vector<AgentHit> agent_document_search(const DocumentSearchQuery& q) override;
    json agent_get(const AgentGetQuery& q) override;

    /// Agent API Phase 4: timeline / curation / review (see StorageBackend docs).
    json agent_timeline(const TimelineQuery& q) override;
    json agent_update(const UpdateRequest& req) override;
    json agent_review(const std::string& action,
                      const std::vector<std::string>& ids) override;

    /// Near-duplicate decision hints for free text (Phase 3 note surface).
    std::vector<std::pair<int,float>> possible_supersedes_for_text(
        const std::string& text) override;

    /// Write back a single row's embedding for any embedded context table.
    bool update_decision_embedding(int knowledge_id,
                                   const std::vector<float>& emb) override;

    bool note_exists_exact(const std::string& text,
                           const std::string& created_at) override;
    bool decision_exists_exact(const std::string& text,
                               const std::string& created_at) override;
    std::string session_guid_at(const std::string& ts) override;
    bool turn_exists_fuzzy(const std::string& user_text,
                           const std::string& ts,
                           int back_seconds,
                           int forward_seconds) override;
    std::optional<TurnRecord> find_turn_by_text(
        const std::string& user_text) override;
    std::optional<TurnRecord> find_turn_fuzzy(const std::string& user_text,
                                              const std::string& ts,
                                              int back_seconds,
                                              int forward_seconds) override;
    std::optional<TurnRecord> find_turn_by_assistant(const std::string& assistant_text,
                                                     const std::string& ts,
                                                     int back_seconds,
                                                     int forward_seconds) override;
    SpliceResult splice_turn_text(int turn_id, const std::string& user_text,
                                  const std::string& assistant_text,
                                  const std::string& started_ts,
                                  bool dry_run) override;
    bool update_turn_meta(int turn_id,
                          const std::string& timestamp = "",
                          const std::string& session_guid = "") override;
    std::optional<std::string> turn_assistant_text(int turn_id) override;
    std::vector<std::string> current_decisions(int limit) override;
    std::vector<std::string> decisions_by_status(const std::string& status, int limit) override;
    std::vector<KnowledgeRow> knowledge_for_context(
        const std::string& kind, const std::string& status,
        const std::string& session_guid, int limit) override;
    std::vector<SessionTitleRow> recent_session_titles(
        int limit, const std::string& exclude_guid) override;
    std::vector<TurnRecord> unsummarized_turns(int limit = 0) override;

    // --- v0.12.0 turn_id-based turn-summary methods (schema migration) ---
    bool turn_summary_exists(int turn_id) override;
    bool finalize_turn_summary(int turn_id, const std::string& text,
                               const std::string& summary_model_name) override;
    bool mark_turn_summarized(int turn_id, const std::string& model_name) override;
    int  reset_abandoned_turn_summaries(int limit = 0) override;

    // --- LR S66/S67 back-fill primitives (see storage_backend.h) ---------
    std::vector<TurnSummaryBackfillCandidate> turn_summary_backfill_candidates(
        const std::string& kind, const std::string& model_name,
        const std::vector<int>& ids, bool all = false) override;
    bool apply_turn_summary_text(int turn_summary_id, const std::string& text,
                       const std::string& summary_model_name,
                       bool overwrite) override;
    std::vector<StaleTurnSummaryCandidate> stale_turn_summary_candidates(int limit) override;
    bool refresh_turn_summary(int turn_summary_id, const std::string& text,
                              const std::string& summary_model_name,
                              int observed_stale, bool clear_stale) override;
    std::vector<TriggerCandidate> trigger_backfill_candidates() override;
    bool apply_trigger(int knowledge_id, const std::string& trigger) override;
    std::vector<StrandedCandidate> stranded_turn_summary_candidates(int& ties) override;
    bool attach_stranded_turn_summary(int turn_summary_id, int episode_id) override;
    int stranded_open_tail_count() override;
    bool episode_is_locked(int episode_id) override;
    std::vector<int> episode_backfill_candidates(const std::string& model_name,
                                                 const std::vector<int>& ids,
                                                 bool all) override;
    std::vector<EpisodeMember> episode_members(int episode_id) override;
    std::optional<EpisodeMember> turn_summary_member_by_id(int turn_summary_id) override;
    bool replace_episode_text(int episode_id, const std::string& text,
                              const std::string& model_name,
                              const std::vector<std::pair<int,int>>& cleared,
                              const std::vector<int>& attach_ids) override;
    std::vector<SessionNameCandidate> unnamed_session_candidates() override;
    bool apply_session_name(int session_id, const std::string& name,
                            const std::string& name_source) override;

    std::string last_episode_end(const std::string& session_guid) override;
    std::vector<SummaryRecord> turn_summary_summaries_since(
        const std::string& session_guid, const std::string& since_ts) override;
    std::vector<EpisodeCandidateTurn> episode_candidate_turns(
        const std::string& session_guid, const std::string& since_ts) override;
    int store_episode_close(const EpisodeClose& close) override;
    std::vector<std::string> episodes_needing_close(int idle_minutes) override;
    std::vector<TurnRecord> turns_by_session_desc(
        const std::string& session_guid, int limit = 0) override;
    std::vector<SummaryRecord> turn_summaries_by_session_desc(
        const std::string& session_guid, int limit = 0) override;
    std::vector<SummaryRecord> episodes_by_session_desc(
        const std::string& session_guid, int limit = 0) override;
    std::vector<CoverageTurnRow> coverage_turns(
        const std::string& session_guid) override;
    std::vector<CoverageEpisodeRow> coverage_episodes(
        const std::string& session_guid) override;

    // PHASE8: update_text is gone (text is never rewritten in place).

    /// Hybrid search across the four corpora: vector cosine blended with the
    /// custom terms-index keyword relevance. (`collections` is currently a
    /// no-op; kept for API compat.) X52: `exclude_session` drops that session's
    /// turn-summary / episode rows; empty excludes nothing.
    SearchResponse search(const std::string& query,
                          int limit = 5,
                          float min_score = 0.0f,
                          std::vector<std::string> collections = {},
                          const std::string& exclude_session = "") override;

    /// Text-only fallback: text-index keyword + phonetic scoring, no embeddings.
    SearchResponse search_text_only(const std::string& query,
                                    int limit = 5,
                                    const std::string& exclude_session = "") override;

    /// Number of stored memories.
    int count() const override;

    std::vector<std::pair<std::string, int64_t>> table_row_counts() const override;

    /// True if any table holds a non-NULL embedding.
    bool has_embeddings() const override;

    /// Total rows across the four embedded tables (rebuild scope).
    int count_embeddable_rows(const std::string& table = "all") const override;

    /// Load all memories. Returns vector of SearchResult (score=0).
    std::vector<SearchResult> load_all(const std::string& collection = "") override;

    /// Rebuild embeddings for all stored documents. Returns doc count.
    int rebuild_embeddings(Embedder& embedder, const ProgressFn& progress = {},
                           const std::string& table = "all",
                           const CancelFlag* cancel = nullptr) override;
    void set_embedder(Embedder& embedder) override;
    void set_vector_type(vector_codec::VectorType t) override;
    int backfill_embeddings(Embedder& embedder,
                            const std::string& table = "all",
                            const CancelFlag* cancel = nullptr) override;
    uint8_t embedding_version() const override;
    uint8_t increment_embedding_version() override;
    int reindex_table(const std::string& table, const ProgressFn& progress = {},
                        const CancelFlag* cancel = nullptr) override;
    void reset_terms_table() override;

    /// Get distinct collection names.
    std::vector<std::string> collections() const override;

    /// PHASE9B step 5: atomic full text-index rebuild (see backend_impl.h).
    std::vector<std::pair<std::string, int>> reindex_all(
        const ProgressFn& progress = {},
        const CancelFlag* cancel = nullptr) override;
    HousekeepingPlan housekeeping_plan() const override;
    std::vector<std::pair<std::string, int>> reindex_plan(
        const std::string& table = "all") const override;

    /// Search by metadata field matching with optional temporal filtering. Returns vector of results.
    std::vector<SearchResult> search_by_metadata(const json& metadata_filter, int limit = 0,
                                                 const std::string& after = "",
                                                 const std::string& before = "") override;

    void close() override;

    // --- Users / settings ---
    std::optional<UserInfo> get_user_by_username(const std::string& username) override;
    std::optional<std::string> get_user_password(const std::string& username) override;
    void update_user_token(const std::string& username, const std::string& new_hash) override;
    int  create_user(const std::string& username, const std::string& token_hash) override;
    bool delete_user(const std::string& username) override;
    void set_user_password(const std::string& username, const std::string& password_hash) override;
    std::optional<UserInfo> get_user_by_token_hash(const std::string& token_hash) override;
    std::optional<std::string> get_setting(const std::string& key) override;
    void set_setting(const std::string& key, const std::string& value) override;
    std::optional<std::string> get_semqlite_config(const std::string& key) override;
    void set_semqlite_config(const std::string& key, const std::string& value) override;

    // --- Schema introspection ---
    std::vector<SchemaObject> list_schema_objects() override;
    std::vector<std::string>  table_column_names(const std::string& table) override;
    void iterate_table_rows(const std::string& table,
                            const std::function<void(const ExportRow&)>& cb) override;

private:
    struct Impl;
    std::unique_ptr<Impl> pImpl;
};

} // namespace ragger::sqlite
