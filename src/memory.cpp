/**
 * RaggerMemory - high-level facade implementation
 */

#include "memory.h"
#include "sqlite/backend.h"
#include "embedder.h"
#include "config.h"
#include "coverage.h"
#include "util/fs.h"
#include "util/time.h"
#include "Logger.h"
#include "lang.h"
#include "recipe.h"
#include "summarizer.h"
#include "summarizer_service.h"
#include "vector_codec.h"
#ifdef RAGGER_STATS
#include "stats_logger.h"
#endif
#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <format>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>
#include <csignal>
#include <unistd.h>

namespace ragger {
using sqlite::Backend;

RaggerMemory::RaggerMemory(const std::string& db_path,
                           bool skip_embedding_guard)
{
    if (db_path.empty()) {
        throw std::invalid_argument("RaggerMemory: db_path must not be empty");
    }

    // Model directory always comes from config — hardcoded relative to
    // ragger_base_dir() (see config.cpp), same as every other Ragger path.
    // Engine choice: "external" uses a remote /v1/embeddings endpoint;
    // "internal" (default) loads an ONNX model from the models directory.
    // A bad embedding-model configuration must NOT stop the daemon. Ragger's
    // job is to record conversations; losing vector search is a degradation,
    // losing capture is data loss. So on failure we log a loud, actionable
    // error and fall back to a disabled Embedder: turns keep being recorded,
    // their embedding column is left NULL, and the housekeeping backfill
    // re-embeds them the moment the configuration is corrected.
    // Ragger-managed ONNX models live at ~/.ragger/models/<provider>/<model>/,
    // so a valid internal model name is always "provider/model". The dashboard
    // only ever offers paths that exist in that layout, so a bare name means
    // the value was hand-edited. Diagnose it explicitly — the generic load
    // failure below would just report a missing directory — but never repair
    // it by assuming a provider: a wrong guess resolves to a real model that
    // is not the one whose vectors are in the DB.
    if (config().embedding_engine != "external") {
        const std::string& m = config().embedding_model;
        if (!m.empty() && m.find('/') == std::string::npos) {
            Diskerror::Logger::critical(std::format(
                lang::ERR_EMBED_MODEL_NO_PROVIDER, m, m));
        }
    }

    try {
        embedder_ = make_embedder_from_config(config());
    } catch (const std::exception& e) {
        Diskerror::Logger::critical(std::format(
            lang::ERR_EMBED_MODEL_UNUSABLE,
            config().embedding_model,
            config().resolved_model_dir(), e.what()));
        embedder_ = std::make_shared<Embedder>();   // disabled
        embeddings_degraded_ = true;
    }

    // The resolved path — used for both the storage backend and the user store.
    const std::string resolved_db = expand_path(db_path);

    backend_    = std::make_unique<sqlite::Backend>(*embedder_snapshot(), resolved_db);
    user_store_ = std::make_unique<UserStore>(resolved_db);

    // NOTE: no legacy "prepend a provider" migration here. A stored value that
    // is not in provider/model form is reported (above) and left alone; the
    // drift guard below then degrades to text-only search rather than
    // re-embedding the corpus against a model nobody chose.

    // --- Embedding identity drift guard (model + dtype + dimensions) -------
    // The settings table records what built this DB. On startup we compare it
    // to the current config; thereafter the stored values are authoritative.
    //   - first use (no stored value)        → record it
    //   - match                              → fine
    //   - mismatch + DB has embeddings       → STOP (rebuild or revert the value)
    //   - mismatch + empty DB                → re-adopt the new value (nothing to
    //                                          invalidate yet)
    //   - skip_embedding_guard (rebuild)     → don't touch settings; the
    //                                          rebuild path rewrites them after
    //                                          re-encoding (so an aborted rebuild
    //                                          leaves settings≠config and the
    //                                          guard still catches it next time).
    const std::string current_model = config().embedding_identity_model();
    const std::string current_vtype =
        vector_codec::canonical(config().embedding_vector_type);
    const std::string current_dims = std::to_string(config().embedding_dimensions);

    if (!skip_embedding_guard) {
        const bool has_data = backend_->has_embeddings();
        auto guard = [&](const char* key, const std::string& current,
                         const std::string& err) {
            auto stored = user_store_->get_setting(key);
            if (!stored.has_value() || *stored == current) {
                if (!stored.has_value()) user_store_->set_setting(key, current);
                return;
            }
            if (has_data) throw std::runtime_error(err);
            user_store_->set_setting(key, current);  // empty DB: re-adopt
        };
        try {
            guard("embedding_model", current_model,
                  std::format(lang::ERR_EMBEDDING_MISMATCH,
                              user_store_->get_setting("embedding_model").value_or(""), current_model));
            guard("vector_type", current_vtype,
                  std::format(lang::ERR_VECTOR_TYPE_MISMATCH,
                              user_store_->get_setting("vector_type").value_or(""), current_vtype));
            guard("dimensions", current_dims,
                  std::format(lang::ERR_DIMENSIONS_MISMATCH,
                              user_store_->get_setting("dimensions").value_or(""), current_dims));
        } catch (const std::runtime_error& e) {
            // Degrade gracefully: log the error and disable vector search.
            // The custom terms index still works.
            Diskerror::Logger::error(std::format(
                "Embedding drift detected — vector search disabled, "
                "falling back to custom terms index search only. {}", e.what()));
            embeddings_degraded_ = true;
        }
    }

    // Tell SemanticSQLite how this file's vectors are made (embedder, offset,
    // API-key variable name). Never when degraded: the recorded identity is
    // then unproven and must not be restated as fact.
    if (!skip_embedding_guard && !embeddings_degraded_)
        publish_semqlite_identity();

    // NOTE: embedding backfill no longer runs here. A large backfill (e.g.
    // after a blob-format or version change touching every row) used to run
    // synchronously in this constructor and could block daemon startup for
    // minutes — long enough that deploy health checks reported failure while
    // the daemon was actually fine. Backfill is now owned by the server's
    // housekeeping tick (background, ~60s after start). CLI paths that need
    // it immediately use `ragger re-embed`.

#ifdef RAGGER_STATS
    // Opt-in retrieval instrumentation. Construction never throws into the
    // caller; if the stats DB can't be opened the logger disables itself.
    stats_ = std::make_unique<StatsLogger>();
#endif
}

RaggerMemory::~RaggerMemory() {
    close();
}

std::vector<TurnRecord> RaggerMemory::turns_by_session_desc(
        const std::string& session_guid, int limit) {
    return backend_->turns_by_session_desc(session_guid, limit);
}

void RaggerMemory::publish_semqlite_identity() {
    // The model, vector type and dimensions are already recorded in
    // semqlite_config under SemanticSQLite's names (get/set_setting redirect
    // them). This adds the three facts Ragger derives rather than stores.
    const auto& c = config();
    std::string embedder = "onnx";
    if (c.embedding_engine == "external") {
        if (c.embedding_external_host.empty() || c.embedding_external_port <= 0)
            return;   // not configured: nothing truthful to publish
        embedder = std::format("http://{}:{}", c.embedding_external_host,
                               c.embedding_external_port);
    }
    user_store_->set_semqlite_config("embedding_embedder", embedder);
    // 0.17 stores the bare vector payload (the version byte lives in the
    // embedding_version column), so there is no header to skip.
    user_store_->set_semqlite_config("embedding_offset", "0");
    user_store_->set_semqlite_config("embedding_api_key_env", c.embedding_api_key_env);
}

std::optional<std::string> RaggerMemory::get_setting(const std::string& key) {
    return user_store_->get_setting(key);
}
void RaggerMemory::set_setting(const std::string& key, const std::string& value) {
    user_store_->set_setting(key, value);
}

std::string RaggerMemory::store(const std::string& text, json metadata,
                                 bool defer_embedding) {
    return backend_->store(text, std::move(metadata), defer_embedding);
}

int RaggerMemory::store_document(const DocumentChunk& chunk, bool defer_embedding) {
    return backend_->store_document(chunk, defer_embedding);
}

int RaggerMemory::store_turn(const std::string& user_text,
                             const std::string& assistant_text,
                             const std::string& model_name, bool defer_embedding,
                             const std::string& session_guid,
                             const std::string& source_timestamp,
                             const std::string& session_name,
                             const std::string& name_source,
                             int64_t started_epoch) {
    return backend_->store_turn(user_text, assistant_text, model_name,
                                defer_embedding, session_guid, source_timestamp,
                                session_name, name_source, started_epoch);
}

MessageStoreResult RaggerMemory::store_message(const std::string& role,
                                               const std::string& text,
                                               const std::string& session_guid,
                                               const std::string& model_name,
                                               const std::string& agent,
                                               const std::string& source_id,
                                               int64_t created_ms,
                                               const std::string& session_name,
                                               const std::string& name_source) {
    return backend_->store_message(role, text, session_guid, model_name,
                                   agent, source_id, created_ms,
                                   session_name, name_source);
}

int RaggerMemory::soft_close_idle_groups(int64_t now_ms) {
    return backend_->soft_close_idle_groups(now_ms);
}

// X55: the ONE session-boundary body behind POST /session/<guid>/boundary
// and the MCP session_boundary tool. (a) close the open message group
// synchronously — same unit the idle sweep and the X49 compaction close
// use; (b) queue the episode close, never awaited. A failure in (a) is
// logged and (b) still runs (rule: the boundary must not half-apply).
json RaggerMemory::session_boundary(const std::string& session_guid,
                                    SummarizerService* summarizer) {
    if (session_guid.empty())
        throw std::invalid_argument("session_id must not be empty");
    int turn_closed = 0;
    try {
        turn_closed = backend_->close_session_group(session_guid);
    } catch (const std::exception& e) {
        Diskerror::Logger::warn(std::format(
            "session_boundary: close_session_group failed for session {}: {}; "
            "episode close still queued", session_guid, e.what()));
    }
    const bool queued = summarizer && summarizer->enqueue_episode_close(session_guid);
    return json{{"turn_closed", turn_closed},
                {"episode_close_queued", queued}};
}

bool RaggerMemory::finalize_turn(int turn_id, const std::string& assistant_text,
                                 const std::string& model_name) {
    return backend_->finalize_turn(turn_id, assistant_text, model_name);
}

int RaggerMemory::store_decision(const std::string& text,
                                 const std::string& status,
                                 const std::string& tags,
                                 const std::string& source_timestamp,
                                 bool defer_embedding) {
    return backend_->store_decision(text, status, tags, source_timestamp, defer_embedding);
}

KnowledgeResult RaggerMemory::store_knowledge(const KnowledgeInput& in) {
    return backend_->store_knowledge(in);
}

json RaggerMemory::list_document_sources() {
    return backend_->list_document_sources();
}

json RaggerMemory::delete_document_source(int document_source_id) {
    return backend_->delete_document_source(document_source_id);
}

json RaggerMemory::find_document_source(const std::string& path) {
    return backend_->find_document_source(path);
}
std::vector<AgentHit> RaggerMemory::agent_search(const AgentSearchQuery& q) {
    return backend_->agent_search(q);
}

std::vector<AgentHit> RaggerMemory::agent_document_search(const DocumentSearchQuery& q) {
    return backend_->agent_document_search(q);
}

json RaggerMemory::agent_get(const AgentGetQuery& q) {
    return backend_->agent_get(q);
}

json RaggerMemory::agent_timeline(const TimelineQuery& q) {
    return backend_->agent_timeline(q);
}

json RaggerMemory::agent_update(const UpdateRequest& req) {
    return backend_->agent_update(req);
}

json RaggerMemory::agent_review(const std::string& action,
                                const std::vector<std::string>& ids) {
    return backend_->agent_review(action, ids);
}

std::vector<std::pair<int,float>> RaggerMemory::possible_supersedes_for_text(
        const std::string& text) {
    return backend_->possible_supersedes_for_text(text);
}

int RaggerMemory::store_note(const std::string& text, const std::string& tags,
                             const std::string& source_timestamp,
                             const std::string& model_name,
                             const std::string& session_guid) {
    KnowledgeInput in;
    in.kind = "note";
    in.text = text;
    in.tags = tags.empty() ? "imported" : tags + ",imported";
    in.source_timestamp = source_timestamp;
    in.model_name = model_name;
    in.session_guid = session_guid;
    return backend_->store_knowledge(in).id;
}

std::vector<std::string> RaggerMemory::current_decisions(int limit) {
    return backend_->current_decisions(limit);
}

std::vector<std::string> RaggerMemory::decisions_by_status(const std::string& status, int limit) {
    return backend_->decisions_by_status(status, limit);
}

bool RaggerMemory::note_exists_exact(const std::string& text, const std::string& created_at) {
    return backend_->note_exists_exact(text, created_at);
}

bool RaggerMemory::decision_exists_exact(const std::string& text, const std::string& created_at) {
    return backend_->decision_exists_exact(text, created_at);
}

std::string RaggerMemory::session_guid_at(const std::string& ts) {
    return backend_->session_guid_at(ts);
}

bool RaggerMemory::turn_exists_fuzzy(const std::string& user_text, const std::string& ts,
                                     int back_seconds, int forward_seconds) {
    return backend_->turn_exists_fuzzy(user_text, ts, back_seconds, forward_seconds);
}

std::optional<TurnRecord> RaggerMemory::find_turn_by_text(const std::string& user_text) {
    return backend_->find_turn_by_text(user_text);
}

std::optional<TurnRecord> RaggerMemory::find_turn_fuzzy(const std::string& user_text,
                                                        const std::string& ts,
                                                        int back_seconds, int forward_seconds) {
    return backend_->find_turn_fuzzy(user_text, ts, back_seconds, forward_seconds);
}

std::optional<TurnRecord> RaggerMemory::find_turn_by_assistant(const std::string& assistant_text,
                                                               const std::string& ts,
                                                               int back_seconds, int forward_seconds) {
    return backend_->find_turn_by_assistant(assistant_text, ts, back_seconds, forward_seconds);
}

SpliceResult RaggerMemory::splice_turn_text(int turn_id, const std::string& user_text,
                                            const std::string& assistant_text,
                                            const std::string& started_ts, bool dry_run) {
    return backend_->splice_turn_text(turn_id, user_text, assistant_text, started_ts, dry_run);
}

bool RaggerMemory::update_turn_meta(int turn_id, const std::string& timestamp,
                                    const std::string& session_guid) {
    return backend_->update_turn_meta(turn_id, timestamp, session_guid);
}

// PHASE8: update_text is gone (text is never rewritten in place).

SearchResponse RaggerMemory::search(const std::string& query,
                                    int limit,
                                    float min_score,
                                    std::vector<std::string> collections,
                                    const std::string& exclude_session) {
    // While a re-embed is in progress the vectors are being rewritten, so a
    // vector query would mix old/new spaces or hit half-updated rows. Fall
    // back to text-only search (custom terms index) exactly like the degraded
    // path below, rather than returning a stub record — callers
    // (MCP clients especially) get real, if unranked, results instead of a
    // single unusable row.
    if (is_reembedding() || repair_pending()) {
        SearchResponse busy = backend_->search_text_only(query, limit, exclude_session);
        if (!busy.timing.is_object()) busy.timing = json::object();
        busy.timing["reembedding"] = true;
        return busy;
    }
    // When embeddings are degraded (drift mismatch at startup), fall back to
    // text-only search (custom terms index). Vector similarity is
    // unavailable but lookups still work. S20: one snapshot per call.
    auto emb = embedder_snapshot();
    if (embeddings_degraded_ || !emb->ready()) {
        return backend_->search_text_only(query, limit, exclude_session);
    }
    SearchResponse resp = backend_->search(query, limit, min_score,
                                           std::move(collections), exclude_session);
#ifdef RAGGER_STATS
    if (stats_ && stats_->enabled()) {
        double elapsed = -1.0;
        try {
            if (resp.timing.contains("total_ms") && resp.timing["total_ms"].is_number())
                elapsed = resp.timing["total_ms"].get<double>();
        } catch (...) {}
        stats_->log_lookup(query, limit, min_score, resp.results, elapsed);
    }
#endif
    return resp;
}

int RaggerMemory::count() const {
    return backend_->count();
}

int RaggerMemory::count_embeddable_rows() const {
    return backend_->count_embeddable_rows();
}

std::vector<SearchResult> RaggerMemory::load_all(const std::string& collection) {
    return backend_->load_all(collection);
}

int RaggerMemory::rebuild_embeddings(const ProgressFn& progress, const std::string& table,
                                     const CancelFlag* cancel) {
    auto emb = embedder_snapshot();
    return backend_->rebuild_embeddings(*emb, progress, table, cancel);
}

RaggerMemory::EmbeddingStatus RaggerMemory::embedding_status() {
    EmbeddingStatus s;
    // Current = what the stored vectors are (drift-guard settings keys).
    s.current_model = user_store_->get_setting("embedding_model")
                          .value_or(config().embedding_identity_model());
    s.current_vtype = user_store_->get_setting("vector_type")
                          .value_or(config().embedding_vector_type);
    s.current_dims  = std::stoi(user_store_->get_setting("dimensions")
                          .value_or(std::to_string(config().embedding_dimensions)));
    s.current_engine = config().embedding_engine;
    // Desired = staged config target (seeded from current when unset).
    // The recorded identity names the endpoint's own model when the engine is
    // external, so the desired side must be compared in the same terms.
    const std::string desired_engine_now =
        config().desired_embedding_engine.empty() ? s.current_engine
                                                  : config().desired_embedding_engine;
    s.desired_model =
        desired_engine_now == "external"
            ? config().embedding_external_model
            : (config().desired_embedding_model.empty()
                   ? (s.current_engine == "external" ? config().embedding_model
                                                     : s.current_model)
                   : config().desired_embedding_model);
    s.desired_vtype = config().desired_embedding_vector_type.empty()
                          ? s.current_vtype : config().desired_embedding_vector_type;
    s.desired_dims  = config().desired_embedding_dimensions == 0
                          ? s.current_dims : config().desired_embedding_dimensions;
    s.desired_engine = config().desired_embedding_engine.empty()
                          ? s.current_engine : config().desired_embedding_engine;
    s.needs_update = (s.current_model != s.desired_model) ||
                     (s.current_vtype != s.desired_vtype) ||
                     (s.current_dims  != s.desired_dims)  ||
                     (s.current_engine != s.desired_engine);
    s.reembedding = is_reembedding();
    s.repair_pending = repair_pending();
    return s;
}

bool RaggerMemory::embeddings_unavailable() const {
    auto emb = embedder_snapshot();
    return !emb || !emb->ready();
}

bool RaggerMemory::try_recover_embeddings() {
    if (!embeddings_degraded_) return false;  // nothing to recover

    const std::string current_model = config().embedding_identity_model();
    const std::string current_vtype =
        vector_codec::canonical(config().embedding_vector_type);
    const std::string current_dims = std::to_string(config().embedding_dimensions);

    auto stored_model = user_store_->get_setting("embedding_model");
    auto stored_vtype = user_store_->get_setting("vector_type");
    auto stored_dims  = user_store_->get_setting("dimensions");

    // All three must match for recovery.
    if (stored_model.value_or("") != current_model ||
        stored_vtype.value_or("") != current_vtype ||
        stored_dims.value_or("")  != current_dims) {
        return false;  // still mismatched
    }

    // If we came up with a disabled embedder (bad model path at startup), the
    // identity matching again is not enough — there is still nothing that can
    // embed. Build the real one now. Until this succeeds we stay degraded, so
    // a config that is merely self-consistent but still wrong does not flip
    // semantic search back on and start writing vectors nobody can use.
    auto emb = embedder_snapshot();
    if (!emb->ready()) {
        try {
            std::shared_ptr<Embedder> fresh = make_embedder_from_config(config());
            // Swap the member under the mutex (S20); the old Embedder stays
            // alive until every in-flight snapshot drops its reference. The
            // backend holds a raw pointer — repoint it NOW (C §1.2).
            { std::lock_guard<std::mutex> lk(embedder_mu_); embedder_ = fresh; }
            emb = std::move(fresh);
            backend_->set_embedder(*emb);
            Diskerror::Logger::warn(std::format(
                lang::MSG_EMBED_MODEL_RECOVERED, current_model));
        } catch (const std::exception& e) {
            Diskerror::Logger::error(std::format(
                lang::ERR_EMBED_MODEL_UNUSABLE, current_model,
                config().resolved_model_dir(), e.what()));
            return false;   // still unusable — stay degraded
        }
    }

    // Settings match config — embeddings are valid again.
    embeddings_degraded_ = false;
    Diskerror::Logger::info(
        "Embedding drift resolved — semantic search re-enabled.");

    // Backfill any rows left without embeddings.
    try {
        int filled = backend_->backfill_embeddings(*emb);
        if (filled > 0) {
            Diskerror::Logger::info(
                std::format(lang::MSG_BACKFILLED_EMBEDDINGS, filled));
        }
    } catch (const std::exception& e) {
        Diskerror::Logger::warn(std::format(
            "Backfill after recovery failed: {}", e.what()));
    }
    return true;
}

bool RaggerMemory::is_reembedding() {
    auto v = user_store_->get_setting("reembedding");
    if (!v.has_value() || *v != "true") return false;

    // The flag is persisted so a crash mid-update is visible on restart — but
    // that also means a killed process leaves it set forever, wedging search
    // (which short-circuits on it) and /embedding/update (which 409s on it).
    // Nothing else clears it, so self-heal here: the writer records its PID
    // alongside the flag, and a flag whose owner is gone is stale by
    // definition. Checking the PID rather than clearing unconditionally at
    // startup matters because several processes share the DB (daemon, CLI,
    // `ragger mcp`) — an MCP subprocess starting up must not clear a flag the
    // daemon legitimately holds.
    auto owner = user_store_->get_setting("reembedding_pid");
    if (owner.has_value() && !owner->empty()) {
        pid_t pid = 0;
        try { pid = static_cast<pid_t>(std::stol(*owner)); } catch (...) { pid = 0; }
        if (pid > 0 && pid != ::getpid()) {
            // kill(pid, 0) succeeds for a live process we own; EPERM means it
            // exists but belongs to someone else — also "alive".
            if (::kill(pid, 0) == 0 || errno == EPERM) return true;
        } else if (pid == ::getpid()) {
            return true;   // this process is the one doing the work
        }
    }

    Diskerror::Logger::error(std::format(
        lang::WARN_REEMBED_STALE_FLAG, owner.value_or("<unset>")));
    user_store_->set_setting("reembedding", "false");
    user_store_->set_setting("reembedding_pid", "");
    // The run was interrupted, so rows are half-converted. Mark the repair as
    // owed: search degrades to keyword-only and housekeeping finishes the job.
    user_store_->set_setting("reembed_repair_pending", "true");
    return false;
}

int RaggerMemory::update_embeddings() {
    // Guard: the flag is persisted so a crash mid-update is visible on
    // restart, and search short-circuits for anyone reading concurrently.
    // The PID goes with it so is_reembedding() can tell "in progress" from
    // "the owner died and never cleared it" — see is_reembedding().
    user_store_->set_setting("reembedding", "true");
    user_store_->set_setting("reembedding_pid", std::to_string(::getpid()));

    // Set once the identity has been promoted. After that point the old
    // embedder must NOT be restored on failure — settings now name the new
    // model, so putting the old one back would make the live embedder
    // disagree with the recorded identity.
    bool promoted = false;
    std::shared_ptr<Embedder> previous_embedder;
    try {
        const std::string desired_model_name =
            config().desired_embedding_model.empty()
                ? config().embedding_model
                : config().desired_embedding_model;
        const std::string desired_engine =
            config().desired_embedding_engine.empty()
                ? config().embedding_engine
                : config().desired_embedding_engine;

        // Build the embedder BEFORE touching any persisted state. A missing or
        // unreadable model must fail here, with nothing promoted — promoting
        // first would record an identity the daemon cannot load, and the next
        // startup would throw out of the constructor and refuse to boot.
        // dims is passed explicitly (0 = probe the endpoint) so the configured
        // embedding_dimensions of the OLD identity never leak into the new one.
        std::shared_ptr<Embedder> desired_embedder = make_embedder_from_config(
            config(), desired_engine, desired_model_name,
            config().desired_embedding_dimensions > 0
                ? config().desired_embedding_dimensions : 0);
        Embedder& active = *desired_embedder;

        const std::string vtype = vector_codec::canonical(
            config().desired_embedding_vector_type.empty()
                ? config().embedding_vector_type
                : config().desired_embedding_vector_type);
        const int dims = config().desired_embedding_dimensions == 0
            ? active.dimensions() : config().desired_embedding_dimensions;

        // Increment the embedding version so every existing blob reads stale.
        backend_->increment_embedding_version();

        // --- Promote the identity UP FRONT, before re-encoding a single row.
        //
        // This is what makes an interrupted run resumable. The rebuild is a
        // "re-encode every row whose version byte is old" operation, and the
        // only thing that says which model those rows should be re-encoded
        // WITH is the recorded identity. Promote afterwards and an interrupted
        // run leaves the DB half-converted while the settings still name the
        // OLD model — so the daemon restarts on the old model and the
        // housekeeping backfill happily "resumes" by writing old-model vectors
        // under the new version byte. Same width, same blob format, no way to
        // tell them apart afterwards: it would quietly poison every row the
        // interrupted run hadn't reached yet.
        //
        // Promoting first also swaps the live embedder before any re-encoding,
        // so turns captured *during* the rebuild land in the new space too.
        //
        // The safety this gives up — an aborted rebuild used to leave
        // settings != config so the startup drift guard degraded to text-only
        // search — is replaced by the repair_pending marker below, which
        // degrades search the same way but is also actionable: housekeeping
        // knows to finish the job instead of waiting for a human.
        user_store_->set_setting("reembed_repair_pending", "true");
        // Recorded identity: the endpoint's own model name when external.
        user_store_->set_setting(
            "embedding_model",
            desired_engine == "external" ? config().embedding_external_model
                                         : desired_model_name);
        user_store_->set_setting("vector_type", vtype);
        user_store_->set_setting("dimensions", std::to_string(dims));
        // Write the same identity to both the settings table and the live
        // config: the startup drift guard compares the stored embedding_model
        // against the live one, and if they record the same model in different
        // spellings it degrades. Models are stored canonically (provider/model,
        // LM Studio-style) under base_dir/models, so desired_model_name is
        // already the canonical form — just keep both sides symmetric.
        update_config([&](Config& c) {
            c.embedding_model       = desired_model_name;
            c.embedding_vector_type = vtype;
            c.embedding_dimensions  = dims;
            c.embedding_engine      = desired_engine;
            return true;
        });
        // The backend's frozen dtype must follow the config BEFORE any
        // rebuild, or rebuild writes old-dtype blobs under the new name.
        backend_->set_vector_type(
            vector_codec::parse(vtype).value_or(vector_codec::VectorType::F16));
        publish_semqlite_identity();   // embedder / offset now match the new engine
        {
            // S20: pointer swap under the mutex; request threads keep the old
            // Embedder alive in their snapshots until they finish.
            std::lock_guard<std::mutex> lk(embedder_mu_);
            previous_embedder = std::exchange(embedder_, std::move(desired_embedder));
        }
        // Repoint the backend at the new Embedder before the first re-encode
        // (the previous one is held in previous_embedder, still alive).
        backend_->set_embedder(*embedder_snapshot());
        promoted = true;

        // warn, not info: the daemon's default log_level is "warn", and an
        // operation that takes vector search offline for minutes should not be
        // invisible at the default level. The 1000-row progress lines stay at
        // info for anyone who turns the level up.
        Diskerror::Logger::warn(std::format(
            lang::MSG_REEMBED_STARTED,
            desired_model_name, desired_engine));

        int count = backend_->rebuild_embeddings(active, /*progress=*/{});

        // Verify rather than trust. A rebuild that stops partway leaves rows
        // at the previous embedding version — same width, same blob format,
        // silently a different vector space. backfill_embeddings() re-encodes
        // exactly those rows, so a non-zero return means the main pass came up
        // short and we just repaired it. Say so loudly; a quiet partial
        // rebuild is what made this failure so hard to see.
        int repaired = backend_->backfill_embeddings(active);
        if (repaired > 0) {
            Diskerror::Logger::warn(std::format(
                lang::WARN_REEMBED_REPAIRED, repaired));
            count += repaired;
        }

        user_store_->set_setting("reembed_repair_pending", "false");
        user_store_->set_setting("reembedding", "false");
        user_store_->set_setting("reembedding_pid", "");
        Diskerror::Logger::warn(std::format(
            lang::MSG_REEMBED_FINISHED, count,
            desired_model_name, vtype, dims));
        return count;
    } catch (...) {
        // Only unwind the embedder if we never promoted. Once promoted, the
        // new model IS the recorded identity and repair_pending stays set so
        // housekeeping finishes the remaining rows.
        if (!promoted) {
            if (previous_embedder) {
                { std::lock_guard<std::mutex> lk(embedder_mu_); embedder_ = previous_embedder; }
                backend_->set_embedder(*previous_embedder);  // restore the binding too
            }
            user_store_->set_setting("reembed_repair_pending", "false");
        }
        user_store_->set_setting("reembedding", "false");
        user_store_->set_setting("reembedding_pid", "");
        try { throw; }
        catch (const std::exception& e) {
            Diskerror::Logger::critical(std::format(lang::ERR_REEMBED_FAILED, e.what()));
        }
        catch (...) {
            Diskerror::Logger::critical(lang::ERR_REEMBED_FAILED_UNKNOWN);
        }
        throw;
    }
}

bool RaggerMemory::repair_pending() {
    auto v = user_store_->get_setting("reembed_repair_pending");
    return v.has_value() && *v == "true";
}

int RaggerMemory::resume_interrupted_reembed() {
    if (!repair_pending() || is_reembedding()) return 0;

    // Resume, don't restart. Every row the interrupted run finished already
    // carries the current version byte; backfill_embeddings() re-encodes only
    // the ones that don't, so the work left is exactly the work that remains.
    // The identity was promoted before the rebuild began, so embedder_ is
    // already the right model to finish with.
    Diskerror::Logger::warn(lang::MSG_REEMBED_RESUMING);

    int total = 0;
    // backfill is idempotent and converges: the first pass fixes the stale
    // rows, a second confirms none are left. Loop rather than wait for the
    // next housekeeping tick, but bound it so a row that somehow never
    // stabilises can't spin forever.

    constexpr int kMaxPasses = 5;
    auto emb = embedder_snapshot();
    for (int pass = 0; pass < kMaxPasses; ++pass) {
        int n = backend_->backfill_embeddings(*emb);
        total += n;
        if (n == 0) {
            user_store_->set_setting("reembed_repair_pending", "false");
            Diskerror::Logger::warn(std::format(
                lang::MSG_REEMBED_RESUME_DONE, total));
            return total;
        }
    }
    Diskerror::Logger::error(std::format(
        lang::ERR_REEMBED_RESUME_STUCK, kMaxPasses, total));
    return total;
}

int RaggerMemory::backfill_embeddings(const CancelFlag* cancel) {
    auto emb = embedder_snapshot();
    return backend_->backfill_embeddings(*emb, "all", cancel);
}

// X69: the daemon wires the chain runner where it creates the
// SummarizerService; run_session_chain is build_context's door to it.
// Unset (no in-process summarizer — `ragger mcp`) -> false.
void RaggerMemory::set_session_chain_runner(
        std::function<bool(const std::string&)> runner) {
    session_chain_runner_ = std::move(runner);
}

bool RaggerMemory::run_session_chain(const std::string& guid) {
    if (!session_chain_runner_ || guid.empty()) return false;
    return session_chain_runner_(guid);
}

std::vector<std::string> RaggerMemory::collections() const {
    return backend_->collections();
}

std::vector<SearchResult> RaggerMemory::search_by_metadata(const json& metadata_filter, int limit,
                                                           const std::string& after,
                                                           const std::string& before) {
    return backend_->search_by_metadata(metadata_filter, limit, after, before);
}

void RaggerMemory::close() {
    if (backend_) backend_->close();
}

CaptureResult capture_turn(RaggerMemory& memory,
                           const std::string& user,
                           const std::string& assistant,
                           const std::string& model,
                           const std::string& session_id,
                           const std::string& session_name,
                           const std::string& name_source,
                           int64_t started_at,
                           int64_t ended_at) {
    // Gate: turn capture is opt-in. Agent-driven store/search are unaffected.
    if (!config().capture_turns) return {false, -1, {}};

    // Strip any leading Hermes system-injected annotation (interruption
    // notices, model-switch notes, compaction handoffs, bg-process reports)
    // from the user side at capture time, so the raw `turns` row stores only
    // what the human actually typed. "[System note: ...]\n\nstop" → "stop";
    // a note with no trailing message → "". This is the single capture entry
    // point for both HTTP /turn and the MCP capture_turn tool.
    const std::string clean_user = strip_system_injected_prefix(user);

    // Skip empty pushes. A turn needs real content on at least one side: keep
    // assistant-only turns (interrupted turn the agent still answered), but
    // drop a turn that was nothing but a system note with no assistant output.
    if (clean_user.empty() && assistant.empty()) return {false, -1, {}};

    int turn_id = memory.store_turn(clean_user, assistant, model,
                                    /*defer_embedding=*/false, session_id,
                                    /*source_timestamp=*/ended_at ? db_timestamp(static_cast<std::time_t>(ended_at)) : std::string(),
                                    session_name, name_source, started_at);
    return {true, turn_id, clean_user};
}

namespace {

// Process-local cache of loaded recipes. Loaded lazily on first call;
// re-loaded when the config's recipes_dir changes (covers SIGHUP) or when
// the directory's contents change (X65: a user edits a recipe mid-session
// and the next compaction must use the edit — design "Re-compaction with
// an edited recipe").
// X67 (cache snapshot): the vector lives behind a shared_ptr. A reload
// builds a NEW vector and swaps the pointer under the mutex; every caller
// copies the shared_ptr and holds it for its whole call, so a concurrent
// recipe-file edit on another server thread can never dangle a
// `const Recipe*` a caller took into the old vector.
struct RecipeCache {
    std::mutex mu;
    std::shared_ptr<const std::vector<Recipe>> recipes;  // swapped on reload
    std::string         loaded_dir;       // path the cache was built from
    std::string         loaded_signature; // X65 dir signature it was built from
    bool                dir_warned = false;  // X65: warn once per process
};

RecipeCache& recipe_cache() {
    static RecipeCache c;
    return c;
}

// X65: cheap change-detector for the recipes dir — the sorted list of
// (filename, file_size, last_write_time) for every *.json in `dir`
// (missing dir = empty list). A directory listing only; no file reads.
// `ok` is false when the directory itself cannot be listed.
std::string recipes_dir_signature(const std::string& dir, bool& ok) {
    ok = true;
    std::vector<std::string> parts;
    std::error_code ec;
    namespace fs = std::filesystem;
    if (!dir.empty() && fs::exists(dir, ec)) {
        fs::directory_iterator it(dir, ec);
        if (ec) { ok = false; return {}; }
        const fs::directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) { ok = false; return {}; }
            const auto path = it->path();
            if (path.extension() != ".json") continue;
            if (!it->is_regular_file(ec) || ec) continue;
            const auto mtime = fs::last_write_time(path, ec);
            if (ec) continue;
            const auto size = fs::file_size(path, ec);
            if (ec) continue;
            parts.push_back(path.filename().string() + "|" +
                            std::to_string(size) + "|" +
                            std::to_string(static_cast<long long>(
                                mtime.time_since_epoch().count())));
        }
    }
    std::sort(parts.begin(), parts.end());
    std::string sig;
    for (const auto& p : parts) { sig += p; sig += '\n'; }
    return sig;
}

// X67: returns the snapshot shared_ptr BY VALUE (copied under the mutex).
// Callers keep it alive for their whole call; a reload swaps in a new
// vector without invalidating anything a caller holds.
std::shared_ptr<const std::vector<Recipe>> cached_recipes() {
    auto& c = recipe_cache();
    std::lock_guard<std::mutex> lk(c.mu);
    const std::string dir = config().resolved_recipes_dir();
    bool dir_ok = true;
    const std::string signature = recipes_dir_signature(dir, dir_ok);
    if (!dir_ok) {
        // Failure path: keep the previous cache; log once at warn.
        if (!c.dir_warned) {
            c.dir_warned = true;
            Diskerror::Logger::warn(
                "recipes: cannot list recipes dir '" + dir +
                "'; keeping the previously loaded recipes");
        }
        if (c.recipes && c.loaded_dir == dir) return c.recipes;
    }
    if (!c.recipes || c.loaded_dir != dir || c.loaded_signature != signature) {
        auto fresh = std::make_shared<std::vector<Recipe>>(load_recipes_from_dir(dir));
        if (fresh->empty()) *fresh = builtin_recipes();
        c.recipes = std::move(fresh);   // the swap (old vectors live until
                                        // their last holder drops them)
        c.loaded_dir = dir;
        c.loaded_signature = signature;
    }
    return c.recipes;
}

// Format a raw turn into "User: ...\n\nAssistant: ..." for the chunk text.
std::string format_raw_turn(const TurnRecord& t) {
    return "User: " + t.user_text + "\n\nAssistant: " + t.assistant_text;
}

// Approximate token cost using the recipe's chars_per_token. Cheap and
// good enough for ceiling enforcement; precise tokenization would tie
// us to a specific model's tokenizer.
int approx_tokens(const std::string& s, float chars_per_token) {
    if (chars_per_token <= 0) chars_per_token = 4.0f;
    return static_cast<int>(static_cast<float>(s.size()) / chars_per_token);
}

} // namespace

const char* context_trigger_name(ContextTrigger t) {
    switch (t) {
        case ContextTrigger::Inject:           return "inject";
        case ContextTrigger::CompactionAuto:   return "compaction_auto";
        case ContextTrigger::CompactionManual: return "compaction_manual";
    }
    return "inject";
}

namespace {

// X67: the JSON layer-kind name used in coverage-path warn lines.
const char* layer_kind_name(LayerKind k) {
    switch (k) {
        case LayerKind::RawTurn:        return "turns";
        case LayerKind::TurnSummary:    return "turn_summaries";
        case LayerKind::Episode:        return "episodes";
        case LayerKind::ProjectSummary: return "project_summary";
        case LayerKind::Decisions:      return "decisions";
        case LayerKind::GeneralSearch:  return "search";
        case LayerKind::Knowledge:      return "knowledge";
        case LayerKind::Document:       return "documents";
        case LayerKind::SessionTitle:   return "sessions";
    }
    return "?";
}

// X67: the coverage path (design "Band by coverage"). Reads the
// session's turns (position order, with summary + episode membership)
// and its episodes, maps the recipe's layers to coverage rungs, runs
// the X66 planner and emits the units as chunks. Knowledge rows go
// FIRST; kinds the coverage path has no meaning for are ignored with
// one warn line each per build. This path never calls the walk code
// and never reads consumed_turn_ts.
void build_coverage_context(RaggerMemory& /*memory*/, StorageBackend* backend,
                            const Recipe& recipe, const std::string& session_id,
                            const ContextOptions& opt, SessionContext& out) {
    const float cpt = recipe.chars_per_token;

    // Layers -> knowledge rows (oldest-first) + rungs.
    std::vector<CovRung> rungs;
    std::vector<KnowledgeRow> knowledge;
    bool warned_scope = false;
    std::set<LayerKind> warned_ignored;
    for (const auto& layer : recipe.layers) {
        switch (layer.kind) {
            case LayerKind::Knowledge: {
                // Scope is forced to the session: compaction never reads
                // other sessions (a `scope: all` layer is treated as
                // session with one warn line).
                if (layer.scope == LayerScope::All && !warned_scope) {
                    warned_scope = true;
                    Diskerror::Logger::warn(std::format(
                        "build_context: compaction recipe '{}': knowledge layer "
                        "scope 'all' is treated as 'session' — compaction never "
                        "reads other sessions", recipe.name));
                }
                auto rows = backend->knowledge_for_context(
                    layer.of_kind, layer.status, session_id, layer.limit);
                // newest-first -> append oldest-first.
                knowledge.insert(knowledge.end(), rows.rbegin(), rows.rend());
                break;
            }
            case LayerKind::RawTurn:
                rungs.push_back({CovKind::Raw, layer.limit, layer.min,
                                 layer.end == LayerEnd::Oldest});
                break;
            case LayerKind::TurnSummary:
                rungs.push_back({CovKind::Summary, layer.limit, layer.min,
                                 layer.end == LayerEnd::Oldest});
                break;
            case LayerKind::Episode:
                // Marks that the middle may use episodes; the rung's
                // limit/min/end are ignored (X66).
                rungs.push_back({CovKind::Episode, 0, 0, false});
                break;
            default:
                if (warned_ignored.insert(layer.kind).second)
                    Diskerror::Logger::warn(std::format(
                        "build_context: compaction recipe '{}': layer kind '{}' "
                        "is ignored on the coverage path",
                        recipe.name, layer_kind_name(layer.kind)));
                break;
        }
    }

    // Budget: opt.budget if set, else the recipe's max_tokens (0 = no
    // ceiling, today's meaning). Knowledge first: if its tokens exceed
    // the budget, drop knowledge rows oldest first until they fit; the
    // planner gets the remainder.
    const int cap = opt.budget.value_or(recipe.max_tokens);
    int kn_tokens = 0;
    for (const auto& k : knowledge) kn_tokens += approx_tokens(k.text, cpt);
    size_t kn_first = 0;
    while (cap > 0 && kn_tokens > cap && kn_first < knowledge.size()) {
        kn_tokens -= approx_tokens(knowledge[kn_first].text, cpt);
        ++kn_first;
    }

    // Planner input: one CovTurn per position (1-based, oldest first).
    // X69 (small fix from the X67 review): coverage_episodes() skips
    // empty-text episodes, but the member turn summaries still carry that
    // episode_id — an id absent from the episode rows would let the
    // planner emit a whole Episode unit that maps to no chunk row, and
    // those turns would vanish from the payload. Zero such ids so the
    // positions fall back to summary/raw.
    auto eps = backend->coverage_episodes(session_id);
    std::set<int> ep_ids;
    for (const auto& e : eps) ep_ids.insert(e.episode_id);
    auto rows = backend->coverage_turns(session_id);
    CovInput in;
    for (const auto& r : rows) {
        CovTurn ct;
        ct.has_summary = !r.summary_text.empty();
        ct.episode_id = (ct.has_summary && ep_ids.count(r.episode_id))
                            ? r.episode_id : 0;
        const TurnRecord tr{r.turn_id, r.user_text, r.assistant_text,
                            "", r.timestamp, session_id};
        ct.raw_tokens = approx_tokens(format_raw_turn(tr), cpt);
        ct.summary_tokens = approx_tokens(r.summary_text, cpt);
        in.turns.push_back(ct);
    }
    for (const auto& e : eps)
        in.episode_tokens[e.episode_id] = approx_tokens(e.text, cpt);
    in.rungs = rungs;
    in.keep_first = opt.keep_first;
    in.keep_last = opt.keep_last;
    if (cap > 0) in.budget = std::max(0, cap - kn_tokens);

    const CovResult res = plan_coverage(in);

    // Units -> chunks: knowledge first, then the planner's order. The
    // kind strings are the existing ones; timestamp = the row's display
    // timestamp.
    for (size_t i = kn_first; i < knowledge.size(); ++i)
        out.chunks.push_back({"knowledge", knowledge[i].text, knowledge[i].created_at});
    for (const auto& u : res.units) {
        if (u.kind == CovKind::Episode) {
            const auto it = std::find_if(
                eps.begin(), eps.end(),
                [&](const StorageBackend::CoverageEpisodeRow& e) {
                    return e.episode_id == u.episode_id;
                });
            if (it == eps.end()) continue;   // row vanished between reads
            out.chunks.push_back({"episode", it->text, it->timestamp});
        } else {
            const auto& r = rows[static_cast<size_t>(u.first_pos) - 1];
            if (u.kind == CovKind::Summary) {
                out.chunks.push_back({"turn_summary", r.summary_text, r.timestamp});
            } else {
                const TurnRecord tr{r.turn_id, r.user_text, r.assistant_text,
                                    "", r.timestamp, session_id};
                out.chunks.push_back({"raw_turn", format_raw_turn(tr), r.timestamp});
            }
        }
    }
    out.dropped_episodes = res.dropped_episodes;
    out.truncated = res.truncated;
    if (res.dropped_episodes > 0 || res.truncated)
        Diskerror::Logger::warn(std::format(
            "build_context: session {} compaction budget {}: "
            "dropped_episodes={} truncated={}",
            session_id, cap, res.dropped_episodes, res.truncated));
}

} // namespace

SessionContext build_context(RaggerMemory& memory,
                             const std::string& session_id,
                             const std::string& recipe_name,
                             const ContextOptions& opt) {
    // Gate: the read side requires both capture (something to read) and the
    // build-context toggle. Off → enabled=false, no chunks.
    if (!config().capture_turns || !config().build_context) {
        return {false, "", {}};
    }

    const bool compaction = opt.trigger != ContextTrigger::Inject;

    // X67 (cache snapshot): hold the shared_ptr for the whole call so
    // every `const Recipe*` taken below stays valid even when another
    // thread's recipe-file edit swaps in a freshly loaded vector.
    const auto recipes = cached_recipes();

    const Recipe* recipe = nullptr;
    Recipe builtin_compaction;   // storage for the built-in fallback
    if (compaction) {
        // X67 compaction resolution: explicit `recipe` argument (unknown
        // name is an error) > a cached recipe named `compaction` >
        // builtin_compaction_recipe().
        if (!recipe_name.empty()) {
            recipe = find_recipe(*recipes, recipe_name);
            if (!recipe)
                throw std::invalid_argument("unknown recipe '" + recipe_name + "'");
        } else {
            recipe = find_recipe(*recipes, "compaction");
            if (!recipe) {
                builtin_compaction = builtin_compaction_recipe();
                recipe = &builtin_compaction;
            }
        }
        if (recipe->role == RecipeRole::Add)
            throw std::invalid_argument(
                "recipe '" + recipe->name +
                "' has role add; compaction needs a replace recipe");
    } else {
        // Inject resolution (today's):
        //   1. DB `settings.recipe` (set by `ragger recipe`). The sentinel
        //      value "default" means "track the configured default" —
        //      equivalent to having no row.
        //   2. The configured `default_recipe` (compiled-in default,
        //      overlaid by the `settings` table).
        //   3. First built-in (last-resort fallback).
        // One keyed read per build_context call — cheap, and the user's
        // choice takes effect without a daemon restart.
        std::string effective_default = config().default_recipe;
        if (auto stored = memory.get_setting("recipe");
            stored && !stored->empty() && *stored != "default") {
            effective_default = *stored;
        }
        recipe = find_recipe(*recipes, recipe_name);
        if (!recipe) recipe = find_recipe(*recipes, effective_default);
        if (!recipe && !recipes->empty()) recipe = &recipes->front();
    }
    if (!recipe) return {true, "", {}};

    SessionContext out{true, recipe->name, {}, opt.trigger};
    if (session_id.empty()) return out;

    auto* backend = memory.backend();
    if (!backend) return out;

    // X67 closing (ruling 2026-11-29 + design "soft close and hard
    // close"): `inject` and `compaction_auto` close NOTHING — the
    // unconditional X49 close on every call is gone. `compaction_manual`
    // runs the X55 boundary verb (RaggerMemory::session_boundary) BEFORE
    // any rows are read: it hard-closes the session's open message group.
    // A throw is logged and the payload is still built (rule 11).
    //
    // X69: the boundary's queued episode close is replaced by the summary
    // chain — run_session_chain summarizes the session's unsummarized
    // turns, backfills embeddings, closes the open episode, and waits
    // (manual_compaction_wait_seconds). Called BEFORE any backend read of
    // the coverage path, and it holds no DB transaction or mutex the
    // worker needs. False (no summarizer wired — `ragger mcp` — or the
    // wait timed out) logs one info line and the build proceeds with what
    // exists; the coverage fallback (summary -> raw) covers the rest.
    if (opt.trigger == ContextTrigger::CompactionManual) {
        try {
            memory.session_boundary(session_id);
        } catch (const std::exception& e) {
            Diskerror::Logger::warn(std::format(
                "build_context: session_boundary failed for session {}: {}; "
                "building the payload anyway", session_id, e.what()));
        }
        if (!memory.run_session_chain(session_id))
            Diskerror::Logger::info(std::format(
                "manual compaction: summary chain incomplete after {}s; "
                "building with what exists",
                config().manual_compaction_wait_seconds));
    }

    if (compaction) {
        build_coverage_context(memory, backend, *recipe, session_id, opt, out);
        return out;
    }

    // ---- inject walk (today's path, unchanged by X67 except that the
    // X49 close above is gone) ------------------------------------------
    // The walk: turns + turn summaries newest-first. raw_turn / turn_summary
    // layers consume from these in chronological order (newest popped
    // first). Other layers (session/project/decisions) pull recent rows
    // independent of the walk.
    auto turns_desc        = backend->turns_by_session_desc(session_id, 0);
    auto turn_summaries    = backend->turn_summaries_by_session_desc(session_id, 0);

    // X40: the episode boundary for `since_episode_boundary` layers. Read
    // from STORED episodes rows only (last_episode_end) — never from a
    // queued or requested close (§1b-3b) — so a not-yet-written episode's
    // span is still emitted as turn summaries. An empty return means "no
    // boundary", NEVER "boundary at zero": the selector is then a no-op
    // and every summary qualifies.
    const std::string episode_boundary = backend->last_episode_end(session_id);

    // Walk pointers — index into the newest-first arrays. Turn summaries
    // for raw turns already consumed are skipped via the timestamp
    // overlap check (the chronology link).
    size_t walk_turn = 0;
    size_t walk_summary = 0;

    // Collect chunks newest-first; we reverse at the end so the agent
    // reads chronologically.
    std::vector<ContextChunk> rev;
    auto consumed_turn_ts = std::vector<std::string>{};  // for overlap skip

    // X38: the relevance query shared by every relevance-style layer
    // (GeneralSearch, Document): the current session's latest user turn +
    // up to the 2 most recent turn summaries, concatenated into one
    // string. Both layers MUST build their query through this helper so
    // they stay in step.
    auto relevance_query = [&]() -> std::string {
        std::string query;
        if (!turns_desc.empty() && !turns_desc[0].user_text.empty()) {
            query += turns_desc[0].user_text;
        }
        for (size_t i = 0; i < turn_summaries.size() && i < 2; ++i) {
            if (turn_summaries[i].text.empty()) continue;
            if (!query.empty()) query += "\n";
            query += turn_summaries[i].text;
        }
        return query;
    };

    for (const auto& layer : recipe->layers) {
        switch (layer.kind) {
            case LayerKind::RawTurn: {
                // X40: `skip` drops the N newest qualifying rows BEFORE
                // `limit`. Skipped rows are still marked consumed: the
                // host keeps them verbatim, so a later turn_summaries
                // layer must not re-emit their summaries. `turns_desc` is
                // ordered newest-first by COALESCE(started_on, created_at)
                // — §1b-1: skip counts from the newest started_on, never
                // created_at.
                int to_skip = layer.skip;
                int taken = 0;
                while (walk_turn < turns_desc.size() &&
                       (layer.limit == 0 || taken < layer.limit)) {
                    const auto& t = turns_desc[walk_turn++];
                    if (to_skip > 0) {
                        --to_skip;
                        consumed_turn_ts.push_back(t.timestamp);
                        continue;
                    }
                    rev.push_back({"raw_turn", format_raw_turn(t), t.timestamp});
                    consumed_turn_ts.push_back(t.timestamp);
                    ++taken;
                }
                break;
            }
            case LayerKind::TurnSummary: {
                // X40 `since_episode_boundary` (meaningful only here;
                // accepted and ignored on every other kind): restrict to
                // summaries after the last CLOSED episode's span_end —
                // the span no episode has absorbed. `episode_boundary`
                // is "" when no episode has ever closed for this session:
                // that means "no boundary", never "boundary at zero", so
                // the selector is a no-op and all summaries qualify.
                // Strictly-after, not at-or-after: an episode's span_end
                // IS its last member turn's timestamp (handle_episode_close
                // writes candidates[end-1].epoch), so including it would
                // re-emit a summary the episode already absorbed (§1b-3b:
                // no gap, no duplicate).
                int to_skip = layer.skip;
                int taken = 0;
                while (walk_summary < turn_summaries.size() &&
                       (layer.limit == 0 || taken < layer.limit)) {
                    const auto& s = turn_summaries[walk_summary++];
                    // Skip a summary whose source turn was already
                    // emitted raw — chronology link by timestamp. A
                    // consumed row is already handled: it does not
                    // consume a `skip` slot.
                    if (std::find(consumed_turn_ts.begin(),
                                  consumed_turn_ts.end(),
                                  s.timestamp) != consumed_turn_ts.end()) {
                        continue;
                    }
                    if (layer.since_episode_boundary &&
                        !episode_boundary.empty() &&
                        !(s.timestamp > episode_boundary)) {
                        continue;  // inside the closed span — not qualifying
                    }
                    if (to_skip > 0) {
                        // X40: a skipped summary's turn must be marked
                        // consumed in BOTH directions of the walk, or a
                        // later RawTurn layer re-emits the turn the host
                        // already keeps.
                        --to_skip;
                        while (walk_turn < turns_desc.size() &&
                               turns_desc[walk_turn].timestamp >= s.timestamp) {
                            consumed_turn_ts.push_back(
                                turns_desc[walk_turn].timestamp);
                            ++walk_turn;
                        }
                        continue;
                    }
                    rev.push_back({"turn_summary", s.text, s.timestamp});
                    // Also advance the raw-turn walk past this turn's
                    // timestamp so a later RawTurn layer doesn't re-emit
                    // it. (Layers can appear in any order; preserve the
                    // chronological exclusion in both directions.)
                    while (walk_turn < turns_desc.size() &&
                           turns_desc[walk_turn].timestamp >= s.timestamp) {
                        consumed_turn_ts.push_back(
                            turns_desc[walk_turn].timestamp);
                        ++walk_turn;
                    }
                    ++taken;
                }
                break;
            }
            case LayerKind::Episode: {
                // This session's episodes, newest-first (PHASE5 D.3).
                // X40: `skip` drops the N newest qualifying rows before
                // `limit` — over-fetch so `wanted` survivors remain.
                int wanted = layer.limit > 0 ? layer.limit : 1;
                int to_skip = layer.skip;
                int taken = 0;
                const int fetch = layer.skip > 0 ? wanted + layer.skip : wanted;
                for (const auto& e : backend->episodes_by_session_desc(session_id, fetch)) {
                    if (to_skip > 0) { --to_skip; continue; }
                    if (taken >= wanted) break;
                    rev.push_back({"episode", e.text, e.timestamp});
                    ++taken;
                }
                break;
            }
            case LayerKind::ProjectSummary: {
                // Parses for compatibility with user recipe copies; emits
                // nothing — the project rollup layer was removed at 0.17.
                break;
            }
            case LayerKind::Decisions: {
                // X40: `skip` — current_decisions() is newest-first, so
                // drop the first `skip` rows of an over-fetched page.
                int wanted = layer.limit > 0 ? layer.limit : 3;
                int to_skip = layer.skip;
                int taken = 0;
                for (const auto& text :
                         backend->current_decisions(wanted + to_skip)) {
                    if (to_skip > 0) { --to_skip; continue; }
                    if (taken >= wanted) break;
                    rev.push_back({"decision", text, ""});
                    ++taken;
                }
                break;
            }
            case LayerKind::Knowledge: {
                // X37: the generalized decisions layer. `of_kind` filters
                // knowledge.kind ("" = any), `status` filters
                // knowledge.status ("" = the default active set, exactly
                // current_decisions()'s definition), and `scope` picks the
                // corpus: Session (the default) passes this session's guid,
                // All passes "" (corpus-wide). `limit` counts rows; 0 means
                // unlimited, which is the backend's documented contract.
                const std::string scope_guid =
                    layer.scope == LayerScope::All ? std::string() : session_id;
                // ORDERING: knowledge_for_context returns newest-first and
                // `rev` is newest-first, so pushing in the returned order
                // pushes NEWEST-FIRST — the final reverse then makes this
                // block read oldest-first, matching every other
                // session-scoped layer (only GeneralSearch pushes the other
                // way, because it wants best-first output).
                // X40: `skip` drops the N newest qualifying rows before
                // `limit` (newest-first page; limit 0 = unlimited stays
                // unlimited when skip is 0).
                const int fetch =
                    layer.limit > 0 ? layer.limit + layer.skip : 0;
                int to_skip = layer.skip;
                int taken = 0;
                for (const auto& k : backend->knowledge_for_context(
                         layer.of_kind, layer.status, scope_guid, fetch)) {
                    if (to_skip > 0) { --to_skip; continue; }
                    if (layer.limit > 0 && taken >= layer.limit) break;
                    rev.push_back({"knowledge", k.text, k.created_at});
                    ++taken;
                }
                break;
            }
            case LayerKind::GeneralSearch: {
                // Relevance pass with the asking session EXCLUDED (X52, design
                // §6): surface the most relevant context from anywhere else in
                // the corpus (other sessions' summaries + documents +
                // knowledge) that earlier session-scoped layers did NOT
                // already emit. "Insight by association" — but the agent
                // already has its own session's material via RawTurn /
                // TurnSummary / Episode, so re-retrieving it here is noise.
                // The exclusion is applied at THIS call site (the relevance
                // pass), never in the shared session-scoped reads, so those
                // layers keep returning the current session's material.
                int wanted = layer.limit > 0 ? layer.limit : 5;

                // Query = current session's latest user turn + up to the 2
                // most recent turn summaries (shared helper, X38).
                const std::string query = relevance_query();
                if (query.empty()) break;  // nothing to search with → skip

                // Over-fetch so that after dedup we still have enough to emit
                // `wanted` survivors. K is a small buffer. X65: `skip` is
                // ignored on this kind — score-ranked rows have no "newest
                // N" (X40's timestamp-drop invented a meaning).
                const int K = 8;
                auto resp = memory.search(query, wanted + K,
                                          0.0f, {}, session_id);

                // Collect survivors best-first. Dedup against text already
                // pushed by earlier layers into `rev`.
                const auto& candidates = resp.results;
                std::vector<SearchResult> survivors;
                for (const auto& r : candidates) {
                    if (static_cast<int>(survivors.size()) >= wanted) break;
                    bool dup = false;
                    for (const auto& c : rev) {
                        if (c.text == r.text) { dup = true; break; }
                    }
                    if (dup) continue;
                    survivors.push_back(r);
                }

                // ORDERING: `rev` is built newest-first and the final step
                // assigns out.chunks = rev.rbegin()..rev.rend(), i.e. the
                // order within rev is FLIPPED. We want the general_search
                // block to read best-first in the final output, so push its
                // results worst-first into rev (the flip then yields
                // best-first). survivors is best-first, so iterate it in
                // reverse when pushing.
                for (auto it = survivors.rbegin(); it != survivors.rend(); ++it) {
                    rev.push_back({"general_search", it->text, it->timestamp});
                }
                break;
            }
            case LayerKind::Document: {
                // X38: document chunks ONLY — never diluted by
                // conversational rows the way GeneralSearch is. Reuses the
                // existing document-specific search path
                // (agent_document_search / DocumentSearchQuery); no new
                // SQL. The query string is the same one GeneralSearch
                // builds, via the shared relevance_query() helper above.
                int wanted = layer.limit > 0 ? layer.limit : 5;
                const std::string query = relevance_query();
                if (query.empty()) break;  // nothing to search with → skip

                DocumentSearchQuery q;
                q.query = query;
                // Over-fetch so that after dedup we still have `wanted`
                // survivors (same K convention as GeneralSearch). X65:
                // `skip` is ignored on this kind — score-ranked hits have
                // no "newest N" (X40's timestamp-drop invented a meaning).
                const int K = 8;
                q.limit = wanted + K;
                q.mode = "hybrid";  // falls back to text-only without an embedder
                auto hits = backend->agent_document_search(q);

                // Collect survivors best-first. Dedup against text already
                // pushed by earlier layers into `rev`, same as GeneralSearch.
                std::vector<AgentHit> survivors;
                for (const auto& h : hits) {
                    if (static_cast<int>(survivors.size()) >= wanted) break;
                    bool dup = false;
                    for (const auto& c : rev) {
                        if (c.text == h.snippet) { dup = true; break; }
                    }
                    if (dup) continue;
                    survivors.push_back(h);
                }

                // ORDERING: `rev` is built newest-first and the final step
                // assigns out.chunks = rev.rbegin()..rev.rend(), i.e. the
                // order within rev is FLIPPED. We want the documents block
                // to read best-first in the final output, so push its hits
                // worst-first into rev (the flip then yields best-first).
                // agent_document_search returns hits sorted best-first, so
                // iterate in reverse when pushing — exactly as
                // GeneralSearch does. The chunk label is "document"
                // (singular): it names one row, while the ingredient names
                // the table.
                for (auto it = survivors.rbegin(); it != survivors.rend(); ++it) {
                    rev.push_back({"document", it->snippet, it->created});
                }
                break;
            }
            case LayerKind::SessionTitle: {
                // X39: the `sessions` ingredient — the N most recently
                // active NAMED sessions as a scannable list, for the
                // session-start recipe (the only inject allowed to draw on
                // other sessions). The current session is ALWAYS excluded:
                // the agent is in it. `limit` counts rows; 0 = unlimited
                // (the backend's documented contract).
                // ORDERING (X70, Reid 2026-12-01): this block reads
                // NEWEST-first in the final output. `rev` is reversed at
                // the end, so push OLDEST-first: recent_session_titles
                // returns most-recently-active first and the loop below
                // walks that list backwards. (GeneralSearch/Document push
                // the same way for their own reasons; the other
                // session-scoped layers still read oldest-first.)
                // The chunk label is "session_title" (singular): it names
                // one row, while the ingredient names the table.
                // X40: `skip` drops the N most recently active qualifying
                // rows before `limit` (0 = unlimited stays unlimited when
                // skip is 0).
                const int fetch =
                    layer.limit > 0 ? layer.limit + layer.skip : 0;
                auto rows = backend->recent_session_titles(fetch, session_id);
                if (layer.skip > 0) {
                    const auto drop = std::min(rows.size(),
                                               static_cast<size_t>(layer.skip));
                    rows.erase(rows.begin(), rows.begin() + static_cast<long>(drop));
                }
                if (layer.limit > 0 && rows.size() > static_cast<size_t>(layer.limit))
                    rows.resize(static_cast<size_t>(layer.limit));
                for (auto it = rows.rbegin(); it != rows.rend(); ++it)
                    rev.push_back({"session_title", it->name, it->ended_on});
                break;
            }
        }
    }

    // Apply max_tokens by dropping from the *oldest* end (the back of
    // rev, since rev is newest-first). This keeps the most recent
    // context when we have to trim.
    if (recipe->max_tokens > 0) {
        int total = 0;
        size_t kept = 0;
        for (; kept < rev.size(); ++kept) {
            total += approx_tokens(rev[kept].text, recipe->chars_per_token);
            if (total > recipe->max_tokens) break;
        }
        if (kept < rev.size()) rev.resize(kept);
    }

    // Reverse to chronological (oldest-first) for the prompt-friendly
    // output. Within a layer the order matches the newest-first walk
    // and gets reversed; across layers the recipe author's intended
    // ordering is preserved (because earlier layers pushed first).
    out.chunks.assign(rev.rbegin(), rev.rend());
    return out;
}

} // namespace ragger
