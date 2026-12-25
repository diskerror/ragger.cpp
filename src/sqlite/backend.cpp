/**
 * SQLite backend for Ragger Memory (C++ port)
 */
#include "sqlite/backend.h"
#include "sqlite/backend_impl.h"
#include "config.h"
#include "util/time.h"
#include "nlohmann_json.hpp"

#include <sqlite3.h>

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ragger::sqlite {

using json = nlohmann::json;


// -----------------------------------------------------------------------
// Public API (delegates to Impl)
// -----------------------------------------------------------------------
Backend::Backend(Embedder& embedder, const std::string& db_path)
    : pImpl(std::make_unique<Impl>(embedder, db_path)) {}

Backend::Backend(const std::string& db_path, bool readonly)
    : pImpl(std::make_unique<Impl>(db_path, readonly)) {}

Backend::~Backend() = default;

bool Backend::migration_pending(const std::string& version) {
    return Impl::migration_pending(version);
}

std::string Backend::db_path() const { return pImpl->db_path; }

std::string Backend::store(const std::string& text, json metadata, bool defer_embedding) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store(text, std::move(metadata), defer_embedding);
}

int Backend::store_document(const DocumentChunk& chunk, bool defer_embedding) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store_document(chunk, defer_embedding);
}

int Backend::store_turn(const std::string& user_text,
                              const std::string& assistant_text,
                              const std::string& model_name, bool defer_embedding,
                              const std::string& session_guid,
                              const std::string& source_timestamp,
                              const std::string& session_name,
                              const std::string& name_source,
                              int64_t started_epoch) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store_turn(user_text, assistant_text, model_name,
                             defer_embedding, session_guid, source_timestamp,
                             session_name, name_source, started_epoch);
}

MessageStoreResult Backend::store_message(const std::string& role,
                                          const std::string& text,
                                          const std::string& session_guid,
                                          const std::string& model_name,
                                          const std::string& agent,
                                          const std::string& source_id,
                                          int64_t created_ms,
                                          const std::string& session_name,
                                          const std::string& name_source) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store_message(role, text, session_guid, model_name, agent,
                                source_id, created_ms, session_name, name_source);
}

// X47/X68: soft-close sweep of idle message groups (see storage_backend.h).
int Backend::soft_close_idle_groups(int64_t now_ms) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->soft_close_idle_groups(now_ms);
}

// X49: hard-close one session's open group immediately (compaction trigger;
// see storage_backend.h).
int Backend::close_session_group(const std::string& session_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->close_session_group(session_guid);
}

// X75: the backup verb (see storage_backend.h).
BackupResult Backend::backup(const BackupOptions& opts) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->backup(opts);
}

std::vector<TurnRecord> Backend::turns_by_session(
        const std::string& session_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turns_by_session(session_guid);
}

bool Backend::finalize_turn(int turn_id, const std::string& assistant_text,
                                  const std::string& model_name) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->finalize_turn(turn_id, assistant_text, model_name);
}

// PHASE8: the old summary-store forwarder is gone with its table.

bool Backend::note_exists_exact(const std::string& text, const std::string& created_at) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->note_exists_exact(text, created_at);
}

bool Backend::decision_exists_exact(const std::string& text, const std::string& created_at) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->decision_exists_exact(text, created_at);
}

std::string Backend::session_guid_at(const std::string& ts) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->session_guid_at(ts);
}

bool Backend::turn_exists_fuzzy(const std::string& user_text, const std::string& ts,
                                      int back_seconds, int forward_seconds) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_exists_fuzzy(user_text, ts, back_seconds, forward_seconds);
}

std::optional<TurnRecord> Backend::find_turn_by_text(const std::string& user_text) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->find_turn_by_text(user_text);
}

std::optional<TurnRecord> Backend::find_turn_fuzzy(const std::string& user_text,
                                                   const std::string& ts,
                                                   int back_seconds, int forward_seconds) {
    return pImpl->find_turn_fuzzy(user_text, ts, back_seconds, forward_seconds);
}

std::optional<TurnRecord> Backend::find_turn_by_assistant(const std::string& assistant_text,
                                                          const std::string& ts,
                                                          int back_seconds, int forward_seconds) {
    return pImpl->find_turn_by_assistant(assistant_text, ts, back_seconds, forward_seconds);
}

SpliceResult Backend::splice_turn_text(int turn_id, const std::string& user_text,
                                       const std::string& assistant_text,
                                       const std::string& started_ts, bool dry_run) {
    return pImpl->splice_turn_text(turn_id, user_text, assistant_text, started_ts, dry_run);
}

bool Backend::update_turn_meta(int turn_id, const std::string& timestamp,
                                     const std::string& session_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->update_turn_meta(turn_id, timestamp, session_guid);
}

// X22: the turn's current assistant_text (see storage_backend.h).
std::optional<std::string> Backend::turn_assistant_text(int turn_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_assistant_text(turn_id);
}

// PHASE8: the old summary text-update forwarder is gone.

bool Backend::turn_summary_exists(int turn_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_summary_exists(turn_id);
}

bool Backend::finalize_turn_summary(int turn_id, const std::string& text,
                                          const std::string& summary_model_name) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->finalize_turn_summary(turn_id, text, summary_model_name);
}

bool Backend::mark_turn_summarized(int turn_id, const std::string& model_name) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->mark_turn_summarized(turn_id, model_name);
}

int Backend::reset_abandoned_turn_summaries(int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->reset_abandoned_turn_summaries(limit);
}

// LR S66/S67: back-fill primitives (see storage_backend.h for contracts).
std::vector<StorageBackend::TurnSummaryBackfillCandidate>
Backend::turn_summary_backfill_candidates(const std::string& kind,
                                const std::string& model_name,
                                const std::vector<int>& ids, bool all) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_summary_backfill_candidates(kind, model_name, ids, all);
}

std::vector<int>
Backend::episode_backfill_candidates(const std::string& model_name,
                                     const std::vector<int>& ids, bool all) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->episode_backfill_candidates(model_name, ids, all);
}

bool Backend::apply_turn_summary_text(int turn_summary_id, const std::string& text,
                            const std::string& summary_model_name, bool overwrite) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->apply_turn_summary_text(turn_summary_id, text, summary_model_name, overwrite);
}

// X22: stale turn-summary selection + in-place refresh (see storage_backend.h).
std::vector<StorageBackend::StaleTurnSummaryCandidate>
Backend::stale_turn_summary_candidates(int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->stale_turn_summary_candidates(limit);
}

bool Backend::refresh_turn_summary(int turn_summary_id, const std::string& text,
                                   const std::string& summary_model_name,
                                   int observed_stale, bool clear_stale) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->refresh_turn_summary(turn_summary_id, text, summary_model_name,
                                       observed_stale, clear_stale);
}

std::vector<StorageBackend::TriggerCandidate>
Backend::trigger_backfill_candidates() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->trigger_backfill_candidates();
}

bool Backend::apply_trigger(int knowledge_id, const std::string& trigger) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->apply_trigger(knowledge_id, trigger);
}

std::vector<StorageBackend::StrandedCandidate>
Backend::stranded_turn_summary_candidates(int& ties) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->stranded_turn_summary_candidates(ties);
}

bool Backend::attach_stranded_turn_summary(int turn_summary_id, int episode_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->attach_stranded_turn_summary(turn_summary_id, episode_id);
}

int Backend::stranded_open_tail_count() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->stranded_open_tail_count();
}

// X31: read-only lock probe (see storage_backend.h).
bool Backend::episode_is_locked(int episode_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->episode_is_locked(episode_id);
}

// X23: episode-regeneration primitives (see storage_backend.h).
std::vector<StorageBackend::EpisodeMember>
Backend::episode_members(int episode_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->episode_members(episode_id);
}

std::optional<StorageBackend::EpisodeMember>
Backend::turn_summary_member_by_id(int turn_summary_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_summary_member_by_id(turn_summary_id);
}

bool Backend::replace_episode_text(int episode_id, const std::string& text,
                                   const std::string& model_name,
                                   const std::vector<std::pair<int,int>>& cleared,
                                   const std::vector<int>& attach_ids) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->replace_episode_text(episode_id, text, model_name, cleared,
                                       attach_ids);
}

std::vector<StorageBackend::SessionNameCandidate>
Backend::unnamed_session_candidates() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->unnamed_session_candidates();
}

bool Backend::apply_session_name(int session_id, const std::string& name,
                                 const std::string& name_source) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->apply_session_name(session_id, name, name_source);
}

// PHASE8: the old summary tag-setter / recent-list forwarders are gone.

std::vector<std::string> Backend::current_decisions(int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->current_decisions(limit);
}

std::vector<std::string> Backend::decisions_by_status(const std::string& status, int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->decisions_by_status(status, limit);
}

std::vector<KnowledgeRow> Backend::knowledge_for_context(
        const std::string& kind, const std::string& status,
        const std::string& session_guid, int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->knowledge_for_context(kind, status, session_guid, limit);
}

std::vector<SessionTitleRow> Backend::recent_session_titles(
        int limit, const std::string& exclude_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->recent_session_titles(limit, exclude_guid);
}

std::vector<TurnRecord> Backend::unsummarized_turns(int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->unsummarized_turns(limit);
}

std::string Backend::last_episode_end(const std::string& session_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->last_episode_end(session_guid);
}

std::vector<SummaryRecord> Backend::turn_summary_summaries_since(
        const std::string& session_guid, const std::string& since_ts) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_summary_summaries_since(session_guid, since_ts);
}

std::vector<EpisodeCandidateTurn> Backend::episode_candidate_turns(
        const std::string& session_guid, const std::string& since_ts) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->episode_candidate_turns(session_guid, since_ts);
}

// X5 (M1): hold the backend mutex for the whole run, like every sibling
// forwarder. JobRunner::run calls this from a worker thread while HTTP
// handlers, the summarizer and housekeeping use the same sqlite3* and the
// text index's cached statements — unlocked, that was a data race. Same-
// process callers stall during a reindex (accepted; per-batch locking is a
// possible later refinement). RAII: a cancel or a throwing callback releases
// the lock on the way out. Impl::reindex_all/reindex_table and TextIndex only
// touch Impl members (never a Backend:: method), and the jobs.cpp/CLI progress
// callbacks only update their own state or stdout, so nothing here re-enters
// this mutex (std::mutex is not recursive).
std::vector<std::pair<std::string, int>> Backend::reindex_all(
        const ProgressFn& progress, const CancelFlag* cancel) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->reindex_all(progress, cancel);
}


int Backend::store_episode_close(const EpisodeClose& close) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store_episode_close(close);
}

std::vector<std::string> Backend::episodes_needing_close(int idle_minutes) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->episodes_needing_close(idle_minutes);
}

std::vector<TurnRecord> Backend::turns_by_session_desc(
        const std::string& session_guid, int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turns_by_session_desc(session_guid, limit);
}

std::vector<SummaryRecord>
Backend::turn_summaries_by_session_desc(
        const std::string& session_guid, int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->turn_summaries_by_session_desc(session_guid, limit);
}

std::vector<SummaryRecord>
Backend::episodes_by_session_desc(
        const std::string& session_guid, int limit) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->episodes_by_session_desc(session_guid, limit);
}

std::vector<Backend::CoverageTurnRow>
Backend::coverage_turns(const std::string& session_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->coverage_turns(session_guid);
}

std::vector<Backend::CoverageEpisodeRow>
Backend::coverage_episodes(const std::string& session_guid) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->coverage_episodes(session_guid);
}

// PHASE8: update_text forwarder is gone (text is never rewritten in place).

SearchResponse Backend::search(const std::string& query, int limit,
                                     float min_score,
                                     std::vector<std::string> collections,
                                     const std::string& exclude_session) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->search(query, limit, min_score, std::move(collections),
                         exclude_session);
}

SearchResponse Backend::search_text_only(const std::string& query,
                                               int limit,
                                               const std::string& exclude_session) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->search_text_only(query, limit, exclude_session);
}

int Backend::count() const { std::lock_guard<std::mutex> lk(pImpl->mu); return pImpl->count(); }

std::vector<std::pair<std::string, int64_t>> Backend::table_row_counts() const { std::lock_guard<std::mutex> lk(pImpl->mu); return pImpl->table_row_counts(); }

bool Backend::has_embeddings() const { std::lock_guard<std::mutex> lk(pImpl->mu); return pImpl->has_embeddings(); }

int Backend::count_embeddable_rows(const std::string& table) const { std::lock_guard<std::mutex> lk(pImpl->mu); return pImpl->count_embeddable_rows(table); }

std::vector<SearchResult> Backend::load_all(const std::string& collection) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->load_all(collection);
}

int Backend::rebuild_embeddings(Embedder& embedder, const ProgressFn& progress,
                                const std::string& table, const CancelFlag* cancel) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->rebuild_embeddings(embedder, progress, table, cancel);
}

// RaggerMemory swaps its Embedder object on recovery/update; the backend must
// be repointed immediately or the next store/search is a use-after-free.
void Backend::set_embedder(Embedder& e) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->embedder = &e;
}

void Backend::set_vector_type(vector_codec::VectorType t) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->vtype_ = t;
}

int Backend::backfill_embeddings(Embedder& embedder, const std::string& table,
                                 const CancelFlag* cancel) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->backfill_embeddings(embedder, table, cancel);
}

uint8_t Backend::embedding_version() const {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->get_embedding_version();
}

uint8_t Backend::increment_embedding_version() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->increment_embedding_version();
}

int Backend::reindex_table(const std::string& table, const ProgressFn& progress,
                           const CancelFlag* cancel) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->reindex_table(table, progress, cancel);
}

Backend::HousekeepingPlan Backend::housekeeping_plan() const {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->housekeeping_plan();
}

std::vector<std::pair<std::string, int>> Backend::reindex_plan(const std::string& table) const {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->reindex_plan(table);
}

void Backend::reset_terms_table() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->reset_terms_table();
}

int Backend::store_decision(const std::string& text,
                                  const std::string& status,
                                  const std::string& tags,
                                  const std::string& source_timestamp,
                                  bool defer_embedding) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store_decision(text, status, tags, source_timestamp, defer_embedding);
}

KnowledgeResult Backend::store_knowledge(const KnowledgeInput& in) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->store_knowledge(in);
}

KnowledgeModelBackfillResult Backend::backfill_knowledge_model_id(bool dry_run) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    auto res = pImpl->backfill_knowledge_model_id(dry_run);
    if (!dry_run && res.updated > 0)
        pImpl->invalidate_knowledge_cache();
    return res;
}

void Backend::invalidate_all_caches() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->invalidate_all_caches();
}

json Backend::list_document_sources() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->list_document_sources();
}

json Backend::delete_document_source(int document_source_id) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->delete_document_source(document_source_id);
}

json Backend::find_document_source(const std::string& path) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->find_document_source(path);
}



std::vector<AgentHit> Backend::agent_search(const AgentSearchQuery& q) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->agent_search(q);
}

std::vector<AgentHit> Backend::agent_document_search(const DocumentSearchQuery& q) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->agent_document_search(q);
}

json Backend::agent_get(const AgentGetQuery& q) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->agent_get(q);
}

json Backend::agent_timeline(const TimelineQuery& q) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->agent_timeline(q);
}

json Backend::agent_update(const UpdateRequest& req) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->agent_update(req);
}

json Backend::agent_review(const std::string& action,
                           const std::vector<std::string>& ids) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->agent_review(action, ids);
}

std::vector<std::pair<int,float>> Backend::possible_supersedes_for_text(
        const std::string& text) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->possible_supersedes_for_text(text);
}

bool Backend::update_decision_embedding(int knowledge_id,
                                              const std::vector<float>& emb) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->update_decision_embedding(knowledge_id, emb);
}

// PHASE8: the old summary embedding write-back forwarder is gone.

std::vector<std::string> Backend::collections() const {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->collections();
}

void Backend::close() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->close();
}

std::vector<SearchResult> Backend::search_by_metadata(const json& metadata_filter, int limit,
                                                           const std::string& after,
                                                           const std::string& before) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->search_by_metadata(metadata_filter, limit, after, before);
}

// ---- users / settings CRUD (delegate through mutex) -----------------------

std::optional<UserInfo> Backend::get_user_by_username(const std::string& username) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->get_user_by_username(username);
}

std::optional<std::string> Backend::get_user_password(const std::string& username) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->get_user_password(username);
}

void Backend::update_user_token(const std::string& username, const std::string& new_hash) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->update_user_token(username, new_hash);
}

int Backend::create_user(const std::string& username, const std::string& token_hash) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->create_user(username, token_hash);
}

bool Backend::delete_user(const std::string& username) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->delete_user(username);
}

void Backend::set_user_password(const std::string& username,
                                      const std::string& password_hash) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->set_user_password(username, password_hash);
}

std::optional<UserInfo> Backend::get_user_by_token_hash(const std::string& token_hash) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->get_user_by_token_hash(token_hash);
}

std::optional<std::string> Backend::get_setting(const std::string& key) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->get_setting(key);
}

std::optional<std::string> Backend::get_semqlite_config(const std::string& key) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->get_semqlite_config(key);
}

void Backend::set_semqlite_config(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->set_semqlite_config(key, value);
}

void Backend::set_setting(const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->set_setting(key, value);
}

// ---- schema introspection (delegate through mutex) ------------------------

std::vector<SchemaObject> Backend::list_schema_objects() {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->list_schema_objects();
}

std::vector<std::string> Backend::table_column_names(const std::string& table) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    return pImpl->table_column_names(table);
}

void Backend::iterate_table_rows(const std::string& table,
                                       const std::function<void(const ExportRow&)>& cb) {
    std::lock_guard<std::mutex> lk(pImpl->mu);
    pImpl->iterate_table_rows(table, cb);
}

} // namespace ragger::sqlite
