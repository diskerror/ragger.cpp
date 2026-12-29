/**
 * HTTP server for Ragger Memory implementation
 */

#include "build_info.h"
#include "server.h"
#include "memory.h"
#include "message_archive.h"
#include "mcp.h"
#include "agent_api.h"
#include "openai_shim.h"
#include "user_store.h"
#include "sqlite/backend.h"
#include "lang.h"
#include "Logger.h"
#include "auth.h"
#include "config.h"
#include "config_access.h"
#include "embedder.h"
#include "util/fs.h"
#include "util/parse.h"
#include "inference.h"

#include <curl/curl.h>
#include "summarizer.h"
#include "summarizer_service.h"
#include "jobs.h"
#include "nlohmann_json.hpp"

#include "httplib.h"

// Dashboard HTML/JS, embedded at build time (web/dashboard.html -> generated
// dashboard_html.inc). Provides `static const char* DASHBOARD_HTML`.
#include "dashboard_html.inc"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <set>
#include <mutex>
#include <iostream>
#include <optional>
#include <pwd.h>
#include <format>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <atomic>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

namespace ragger {
namespace fs = std::filesystem;

using json = nlohmann::json;

// Global signal flags (async-signal-safe)
static std::atomic<bool> g_housekeeping_requested{false};
static std::atomic<bool> g_config_reload_requested{false};
static std::atomic<bool> g_shutdown_requested{false};
// Set by POST /restart: like shutdown, but main() re-execs the daemon in
// place afterward (rebinding listeners — the only way a port change takes).
static std::atomic<bool> g_restart_requested{false};

static void sigusr1_handler(int) {
    g_housekeeping_requested.store(true, std::memory_order_relaxed);
}

static void sighup_handler(int) {
    g_config_reload_requested.store(true, std::memory_order_relaxed);
}

static void sigterm_handler(int) {
    g_shutdown_requested.store(true, std::memory_order_relaxed);
}

// Serializes a json body with the "application/json" content-type and an
// optional non-200 status, replacing the repeated
// res.set_content(json{...}.dump(), "application/json") pattern used
// throughout this file's handlers.
static void respond_json(httplib::Response& res, const json& body, int status = 200) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

// Serialise a vector of SearchResults to a JSON array.
// score is always included (0.0 for metadata-only searches).
static json search_results_to_json(const std::vector<SearchResult>& results) {
    json arr = json::array();
    for (const auto& r : results)
        arr.push_back({{"id", r.id}, {"text", r.text}, {"score", r.score},
                       {"metadata", r.metadata}, {"timestamp", r.timestamp}});
    return arr;
}

struct Server::Impl {
    // Two listener instances so we can bind AF_UNIX and AF_INET at the same
    // time. cpp-httplib::Server::listen() blocks the calling thread and binds
    // exactly one socket, so each listener gets its own Server and its own
    // thread. Routes are registered on both via setup_routes(httplib::Server&).
    //
    // tcp_svr is a pointer because it's either a plain httplib::Server or an
    // httplib::SSLServer, decided once at construction time from [server]
    // cert/key. httplib::SSLServer derives from Server (virtual dtor), so a
    // base-class pointer works for both; setup_routes()/listen()/stop() are
    // all virtual or take the base type.
    httplib::Server                  unix_svr;
    std::unique_ptr<httplib::Server> tcp_svr;
    bool                              tls_enabled_ = false;
    RaggerMemory&   memory;
    UserStore       users_;
    std::string     host;
    int             port;
    std::string     server_token_;
    std::optional<UserInfo> default_user_;
    std::shared_ptr<InferenceClient>    inference_;
    mutable std::mutex                  inference_mu_;  // guards inference_ (C §1.3)
    std::unique_ptr<SummarizerService>  summarizer_;
    // LR S91 (D4, D-6): single-flight maintenance jobs (reindex,
    // housekeeping, backfill:<kind>). Built before setup_routes() so the
    // routes can capture it; shut down with the background threads.
    std::unique_ptr<JobRunner>          jobs_;

    /// Snapshot accessor: callers hold the returned shared_ptr for as long
    /// as they need the client, independent of any concurrent reload.
    std::shared_ptr<InferenceClient> inference() const {
        std::lock_guard<std::mutex> lk(inference_mu_);
        return inference_;
    }
    void set_inference(std::shared_ptr<InferenceClient> c) {
        std::lock_guard<std::mutex> lk(inference_mu_);
        inference_ = std::move(c);
    }

    // SSE activity-log tailing moved to per-subscriber offsets (S17).

    // Housekeeping timer
    std::atomic<bool> timer_running_{false};
    std::thread timer_thread_;
    std::atomic<bool> poller_running_{false};
    std::thread poller_thread_;
    std::string pid_file_;

    Impl(RaggerMemory& mem, const std::string& h, int p)
        : memory(mem), users_(config().resolved_db_path()), host(h), port(p)
    {
        bootstrap_auth();
        init_inference();
        jobs_ = std::make_unique<JobRunner>(
            memory, [this] { return inference(); }, [this] { run_housekeeping(); });
        tcp_svr = make_tcp_server();
        if (!config().server_name.empty()) {
            httplib::Headers server_header{{"Server", config().server_name}};
            unix_svr.set_default_headers(server_header);
            tcp_svr->set_default_headers(server_header);
        }
        setup_routes(unix_svr);
        setup_routes(*tcp_svr);
        warmup();
    }

    /// Build the TCP listener — plain httplib::Server, or an SSLServer when
    /// [server] cert + key are both configured and load successfully. Any
    /// TLS problem (partial config, unloadable cert/key, construction
    /// failure) is logged as a warning (stderr + activity.log) and the
    /// daemon falls back to plain HTTP rather than refusing to start — a
    /// working insecure daemon beats a daemon that won't come up at all.
    std::unique_ptr<httplib::Server> make_tcp_server() {
        const auto& cfg = config();
        const bool have_cert = !cfg.tls_cert.empty();
        const bool have_key  = !cfg.tls_key.empty();

        if (have_cert != have_key) {
            // Only one of cert/key set — misconfiguration. Warn and fall
            // back to plain HTTP; enforcing TLS on a half-configured pair
            // isn't possible.
            std::string msg = std::format(lang::WARN_TLS_PARTIAL_CONFIG,
                have_cert ? "cert" : "key");
            Diskerror::Logger::warn(msg);
            std::cerr << msg << "\n";
            return std::make_unique<httplib::Server>();
        }

        if (!have_cert && !have_key) {
            return std::make_unique<httplib::Server>();
        }

        try {
            auto svr = std::make_unique<httplib::SSLServer>(
                cfg.tls_cert.c_str(), cfg.tls_key.c_str());
            if (!svr->is_valid()) {
                std::string msg = std::format(lang::WARN_TLS_INVALID_CERT,
                    cfg.tls_cert, cfg.tls_key);
                Diskerror::Logger::warn(msg);
                std::cerr << msg << "\n";
                return std::make_unique<httplib::Server>();
            }
            tls_enabled_ = true;
            Diskerror::Logger::info(std::format(lang::MSG_TLS_ENABLED, cfg.tls_cert));
            return svr;
        } catch (const std::exception& e) {
            std::string msg = std::format(lang::WARN_TLS_SETUP_FAILED, e.what());
            Diskerror::Logger::warn(msg);
            std::cerr << msg << "\n";
            return std::make_unique<httplib::Server>();
        }
    }

    void warmup() {
        // Pre-load embedding cache so first request isn't slow
        try {
            auto result = memory.search("warmup", 1, 0.0f);
            Diskerror::Logger::info(std::format(lang::MSG_WARMUP_EMBEDDING_CACHE, memory.count()));
        } catch (const std::exception& e) {
            Diskerror::Logger::info(std::format(lang::MSG_WARMUP_ERROR, e.what()));
        }
        // Preload default model on local inference engines
        if (auto inf = inference()) {
            preload_local_model(inf, inf->model);
        }
    }

    /// Preload a model if its endpoint is local (non-commercial).
    /// Runs in background thread to avoid blocking startup. Takes the
    /// client by shared_ptr copy — the detached thread must not capture
    /// `this` and race a reload/teardown (C §1.3).
    void preload_local_model(std::shared_ptr<InferenceClient> inf,
                             const std::string& model_name) {
        if (model_name.empty() || !inf) return;
        try {
            auto& ep = inf->resolve_endpoint(model_name);
            if (!ep.is_local()) return;
        } catch (...) {
            return;
        }
        std::thread([inf, model_name]() {
            auto err = inf->ensure_model_loaded(model_name);
            if (err.empty()) {
                Diskerror::Logger::info(std::format(lang::MSG_PRELOADED_MODEL, model_name));
            } else {
                // WARN, not info — preload is best-effort but a misconfigured or
                // unreachable management endpoint is the kind of thing the user
                // wants to see (issue #47). The err string already carries the
                // tried URL via ERR_ENGINE_UNREACHABLE / ERR_MODEL_LOAD_*.
                Diskerror::Logger::warn(std::format(lang::MSG_MODEL_PRELOAD_SKIPPED, err));
            }
        }).detach();
    }

    /// Run one housekeeping pass: catch up missing summaries, and backfill
    /// any NULL embeddings.
    void run_housekeeping() {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        // 1. X47/X68: soft-close idle message groups — build each idle
        //    group's turn and KEEP its staged rows (design:
        //    messages-and-turn-archive.md, Revision 2026-12-01). The window is
        //    config's turn_soft_close_minutes. Runs before the embedding
        //    backfill below so a freshly built turn is embedded on this same
        //    tick. Capture must never raise (rule 11): the backend guards each
        //    group; this wrapper is the belt for the sweep itself.
        try {
            const int assembled = memory.soft_close_idle_groups(now_ms);
            if (assembled > 0) {
                Diskerror::Logger::info(std::format(
                    "Housekeeping: assembled {} turn(s) from idle message groups",
                    assembled));
            }
        } catch (const std::exception& e) {
            Diskerror::Logger::warn(std::format(
                "Housekeeping: message assembly failed: {}", e.what()));
        }

        // 1b. X50: rotate finished months of the message archive to
        //     .jsonl.gz (gzip -9, verified before the plain file is
        //     deleted; design §5). Background work on a few hundred KB —
        //     rotate() logs its own errors and a later tick retries.
        try {
            MessageArchive archive(message_archive_dir());
            const int rotated = archive.rotate(now_ms);
            if (rotated > 0) {
                Diskerror::Logger::info(std::format(
                    "Housekeeping: rotated {} message archive file(s) to .gz",
                    rotated));
            }
        } catch (const std::exception& e) {
            Diskerror::Logger::warn(std::format(
                "Housekeeping: message archive rotation failed: {}", e.what()));
        }

        // 2. Catch up unsummarized turns.
        if (summarizer_) {
            summarizer_->enqueue_catch_up();
        }

        // 3. Backfill NULL embeddings (deferred stores, partial rebuilds).
        //    If embeddings are degraded, try to recover first — a rebuild may
        //    have fixed the drift since the last housekeeping tick.
        if (memory.embeddings_degraded()) {
            memory.try_recover_embeddings();
        }
        if (!memory.embeddings_degraded()) {
            try {
                // Finish an interrupted re-embed before the ordinary backfill.
                // This resumes the remaining rows with the promoted identity;
                // the plain backfill below then handles deferred stores.
                memory.resume_interrupted_reembed();
                int filled = memory.backfill_embeddings();
                if (filled > 0) {
                    Diskerror::Logger::info(std::format(
                        lang::MSG_BACKFILLED_EMBEDDINGS, filled));
                }
            } catch (const std::exception& e) {
                Diskerror::Logger::warn(std::format(lang::ERR_CLEANUP_DB, e.what()));
            }
        }

        // 4. (Reindex housekeeping removed in Step 10 — the custom text index
        //    is maintained incrementally by the write path; use
        //    `ragger reindex [table|all]` for manual rebuilds.)
    }

    /// Start background timer for periodic housekeeping.
    void start_background_threads() {
        start_signal_poller();
        start_housekeeping_timer();
    }

    /// Signal handling thread — ALWAYS started, even with
    /// housekeeping_interval == 0 (C §1.5): shutdown, restart, and SIGHUP
    /// reload must not depend on the housekeeping thread existing. With
    /// SA_RESTART, accept() resumes after a signal, so without this poller
    /// SIGTERM was swallowed and POST /restart answered "restarting" but
    /// nothing happened.
    void start_signal_poller() {
        poller_running_ = true;
        poller_thread_ = std::thread([this]() {
            while (poller_running_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                // (1) shutdown / restart — stop the listeners exactly as the
                // old housekeeping-thread block did; main() re-execs on
                // restart after the listeners return.
                if (g_shutdown_requested.load(std::memory_order_relaxed) ||
                    g_restart_requested.load(std::memory_order_relaxed)) {
                    Diskerror::Logger::info(
                        g_restart_requested.load(std::memory_order_relaxed)
                            ? "Restart signal received; stopping listeners to re-exec"
                            : "Shutdown signal received; stopping listeners");
                    if (unix_svr.is_running()) unix_svr.stop();
                    if (tcp_svr && tcp_svr->is_running()) tcp_svr->stop();
                    return;
                }
                // (2) Reload (SIGHUP): config, plus the search caches — the
                // DB file may have been changed by another process (CLI
                // import/delete, a hand edit). SIGHUP, not a new signal, so
                // a newer CLI can never kill an older daemon. Lives here so
                // reload works with housekeeping disabled (every CLI write
                // sends SIGHUP).
                if (g_config_reload_requested.exchange(false)) {
                    memory.backend()->invalidate_all_caches();
                    Diskerror::Logger::info(lang::MSG_CACHE_RELOADED);
                    int n = reload_config();
                    if (n > 0) {
                        Diskerror::Logger::info(std::format(ragger::lang::MSG_CONFIG_RELOADED_N, n));
                        // Re-initialize inference client if endpoints changed
                        reload_inference();
                    } else {
                        Diskerror::Logger::info(lang::MSG_CONFIG_RELOADED_NONE);
                    }
                }
            }
        });
    }

    /// Periodic housekeeping only. The interval is re-read every iteration
    /// so a changed setting takes effect without a restart; 0 still means
    /// the thread is not started at all.
    void start_housekeeping_timer() {
        if (config().housekeeping_interval == 0) {
            Diskerror::Logger::info(lang::MSG_HOUSEKEEPING_DISABLED);
            return;
        }
        timer_running_ = true;
        timer_thread_ = std::thread([this]() {
            while (timer_running_) {
                const int interval = config().housekeeping_interval;  // live
                if (interval <= 0) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    continue;
                }
                for (int i = 0; i < interval && timer_running_; ++i) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    // Check for signal-triggered housekeeping
                    if (g_housekeeping_requested.exchange(false)) {
                        Diskerror::Logger::info(lang::MSG_HOUSEKEEPING_SIGNAL);
                        run_housekeeping();
                    }
                }
                if (timer_running_) {
                    run_housekeeping();
                }
            }
        });
    }

    void stop_background_threads() {
        // LR S91: a running job is cancelled and joined BEFORE the timer
        // stops, so shutdown never leaves a half-run worker (the S90 cancel
        // contract keeps the DB consistent).
        if (jobs_) jobs_->shutdown();
        timer_running_ = false;
        poller_running_ = false;
        if (timer_thread_.joinable()) {
            timer_thread_.join();
        }
        if (poller_thread_.joinable()) {
            poller_thread_.join();
        }
    }

    /// Rebuild the inference client from the current config. The client
    /// copies the model names, endpoints and max_tokens when it is built, so
    /// a change to any of them takes effect only through a rebuild. Callers
    /// holding the old snapshot (inference()) finish with it.
    void reload_inference() {
        try {
            auto fresh = std::make_shared<InferenceClient>(
                InferenceClient::from_config(config()));
            set_inference(std::move(fresh));
            Diskerror::Logger::info(lang::MSG_INFERENCE_CLIENT_OK);
        } catch (const std::exception& e) {
            Diskerror::Logger::critical(std::format(lang::ERR_INFERENCE_CLIENT_FAIL, e.what()));
        }
    }

    /// Settings InferenceClient::from_config reads: saving one of these
    /// through PUT /config must rebuild the client, or the daemon keeps
    /// calling the old model/endpoint until a restart or SIGHUP.
    static bool affects_inference(std::string_view key) {
        return key == "summarizer_model" || key == "summarizer_api_url" ||
               key == "summarizer_api_key" ||
               key.starts_with("inference_");
    }

    void init_inference() {
        const auto& cfg = config();
        auto client = InferenceClient::from_config(cfg);
        if (!client.endpoints.empty()) {
            auto n = client.endpoints.size();
            set_inference(std::make_shared<InferenceClient>(std::move(client)));
            Diskerror::Logger::info(std::format(lang::MSG_INFERENCE_ENABLED, n));
        }
    }

    void bootstrap_auth() {
        // Single-user mode: ensure token exists
        server_token_ = ensure_token();
        
        if (!server_token_.empty()) {
            std::string token_hash = hash_token(server_token_);
            auto user = users_.get_user_by_token_hash(token_hash);

            if (!user) {
                // Auto-create the single user
                std::string username = "default";
                struct passwd* pw = getpwuid(getuid());
                if (pw) username = pw->pw_name;

                int user_id = users_.create_user(username, token_hash);
                user = UserInfo{user_id, username, token_hash};
                Diskerror::Logger::info(std::format(lang::MSG_CREATED_USER, username, user_id));
            }
            default_user_ = user;
        }
        Diskerror::Logger::info(lang::MSG_SINGLE_USER_MODE);
    }

    /// True if this request must present a valid token. False for requests
    /// arriving on the unix socket (empty remote_addr) or from loopback — but
    /// a loopback peer is only trusted when its Host header also names
    /// loopback (X7/C4). A DNS-rebinding page reaches us over loopback while
    /// sending its own Host, so it is no longer pre-authenticated; it must
    /// present a token (this is not a 403 — a token holder still works).
    bool request_requires_auth(const httplib::Request& req) const {
        if (req.remote_addr.empty()) return false;  // unix socket (no Host check)
        if (req.remote_addr == "127.0.0.1" || req.remote_addr == "::1") {
            return !host_is_loopback(req.get_header_value("Host"));
        }
        return true;
    }

    std::optional<UserInfo> _check_auth(const httplib::Request& req) {
        const auto& cfg = config();

        // Auth bypass: unix socket and localhost requests are pre-authenticated
        // as the default (single) user.
        if (!request_requires_auth(req) && default_user_) {
            return default_user_;
        }

        // Parse "Bearer <token>" from the Authorization header.
        auto auth_header = req.get_header_value("Authorization");
        const std::string bearer_prefix = "Bearer ";
        std::string token;
        if (auth_header.substr(0, bearer_prefix.size()) == bearer_prefix) {
            token = auth_header.substr(bearer_prefix.size());
        } else if (req.has_param("token")) {
            // Browser navigation / EventSource can't set headers — accept the
            // token as a query parameter (?token=...) for the dashboard and
            // its SSE stream. Same trust model: holding the token = authorized.
            token = req.get_param_value("token");
        } else {
            return std::nullopt;
        }

        // Hash and lookup in database
        std::string token_hash = hash_token(token);
        auto user = users_.get_user_by_token_hash(token_hash);
        if (user) {
            return user;
        }

        // Fallback: direct comparison with server token
        if (token == server_token_ && default_user_) {
            return default_user_;
        }

        return std::nullopt;
    }

    // ---- Route handlers (named for navigability) ---------------------------

    // LR S70 (R4): the verb body is agent_store (agent_api.h), shared with
    // MCP `store` and the CLI. This handler is envelope only: parse, call,
    // respond. Validation failures throw std::invalid_argument and map to
    // 400 "ERROR: <msg>" via guarded() (D-4: mapping shared, envelope kept).
    void handle_store(const UserInfo& user, const httplib::Request& req,
                      httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_store(memory, body, user.username));
    }

    // POST /decision -- structured decision (agent API Phase 1, db 0.17).
    // Body: {text, trigger, rationale?, scope?, tags?, status?, supersedes?,
    //        session?, evidence?: [episode_id,...] (LR S80)}
    // tags may be a string ("a,b") or an array of strings.
    // LR S72 (R4): verb body moved to agent_memory_decision (agent_api.h);
    // validation failures map to 400 "ERROR: <msg>" via guarded() (D-4).
    void handle_decision(const UserInfo& /*user*/, const httplib::Request& req,
                         httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_decision(memory, body));
    }

    // POST /memory/note — agent note (agent API Phase 3).
    // Body: {text, tags?, evidence?}. Stores via store(), so the row lands
    // where ragger_store notes land (knowledge kind='note'). The response carries
    // possible_supersedes exactly like /decision — compared against current
    // decisions, hint only, nothing is changed.
    // Phase 5 step 6 + LR S80: `evidence: [episode_id]` routes the write to
    // store_knowledge(kind="insight") instead — a synthesized insight linked
    // to its sources, and the response carries "kind":"insight". Without evidence nothing
    // changes.
    // LR S72 (R4): the whole body — including the insight routing that used
    // to be written twice (inventory D14) — lives in agent_memory_note
    // (agent_api.h). The empty-text 400 message unified there too (D6).
    void handle_memory_note(const UserInfo& user, const httplib::Request& req,
                            httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_note(memory, body, user.username));
    }

    // POST /memory/timeline — deterministic newest-first range scan
    // (agent API Phase 4). Body: {session?, since?, until?,
    // granularity?, limit?, cursor?}. Returns {items, next_cursor}.
    // LR S71 (R4): verb body moved to agent_memory_timeline (agent_api.h).
    void handle_memory_timeline(const UserInfo& /*user*/, const httplib::Request& req,
                                httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_timeline(memory, body));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/memory/timeline", "200"));
    }

    // POST /memory/update — metadata-only curation (agent API Phase 4).
    // Body: {id, status?, tags?, text?}. `text` present is always
    // rejected: text changes go through a new decision/note with supersedes.
    // LR S72 (R4): verb body moved to agent_memory_update (agent_api.h).
    void handle_memory_update(const UserInfo& /*user*/, const httplib::Request& req,
                              httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_update(memory, body));
    }

    // POST /memory/review — pending-decision queue (agent API Phase 4).
    // Body: {action: list|approve|reject, ids?: [handles]}.
    // LR S72 (R4): verb body moved to agent_memory_review (agent_api.h);
    // the action/ids extraction moved to parse_review_request (D18).
    void handle_memory_review(const UserInfo& /*user*/, const httplib::Request& req,
                              httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_review(memory, body));
    }

    // POST /memory/search — layered agent search (agent API Phase 2).
    // Body = AgentSearchQuery fields: {query, layers?: [..], since?, until?,
    // status?, session?, exclude_session?, limit?, max_tokens?}.
    // Returns {"results":[AgentHit...]}. Validation failures are 400.
    // LR S71 (R4): verb body moved to agent_memory_search (agent_api.h).
    void handle_memory_search(const UserInfo& /*user*/, const httplib::Request& req,
                              httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_search(memory, body));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/memory/search", "200"));
    }

    // POST /memory/documents — LR S76 (D-7): documents' own search verb.
    // Body = {query, source?, limit?}; same hit shape as /memory/search.
    void handle_memory_documents(const UserInfo& /*user*/, const httplib::Request& req,
                                 httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_document_search(memory, body));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/memory/documents", "200"));
    }

    // POST /memory/get — agent row reads (agent API Phase 2).
    // Body = AgentGetQuery fields: {ids?: [handles], expand?, session?,
    // after_turn?, before_turn?, limit?}. Exactly one mode per call.
    // LR S71 (R4): verb body moved to agent_memory_get (agent_api.h).
    void handle_memory_get(const UserInfo& /*user*/, const httplib::Request& req,
                           httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_memory_get(memory, body));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/memory/get", "200"));
    }

    // LR S71 (R4): flat search body moved to agent_search (agent_api.h).
    // The empty-query 400 message unified there ("query is required").
    void handle_search(const UserInfo& /*user*/, const httplib::Request& req,
                       httplib::Response& res) {
        auto body = json::parse(req.body);
        respond_json(res, agent_search(memory, body));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/search", "200"));
    }

    // POST /turn: ingest one agent-pushed conversation turn for background
    // summarization. No-op unless [server] capture_turns is true.
    // LR S72 (R4): arg rules + capture + payload via agent_capture_turn
    // (the missing-user 400 body unified into the shared mapping, D16).
    // The eager summarizer handoff stays HTTP-only (D17: MCP turns are
    // found by the daemon's periodic tick — no in-process summarizer).
    void handle_turn(const UserInfo& /*user*/, const httplib::Request& req,
                     httplib::Response& res) {
        auto body = json::parse(req.body);
        const auto result = agent_capture_turn(memory, body);
        // PHASE6 2.2: hand the fresh turn straight to the summarizer so turn summary
        // runs as soon as the single worker is free (the periodic tick is
        // the safety net, not the primary path). Non-blocking: enqueue only,
        // the request never waits for inference. summarizer_ is assigned in
        // serve() before the listeners start, so every request thread sees a
        // fully-constructed pointer without locking.
        if (result.captured && summarizer_) {
            // X22: after a same-exchange merge the request's
            // `assistant` fragment is NOT the whole reply — enqueue the
            // turn's CURRENT assistant_text so a first-time turn summary for a turn
            // that was merged before its first summary summarizes
            // everything. Fall back to the fragment when the read fails or
            // comes back empty.
            std::string assistant = body.value("assistant", std::string());
            if (const auto full = memory.backend()->turn_assistant_text(result.turn_id);
                full && !full->empty())
                assistant = *full;
            if (!assistant.empty())
                summarizer_->enqueue_turn(result.turn_id, result.clean_user, assistant,
                                          body.value("model", std::string()),
                                          body.value("session_id", std::string()),
                                          /*source_timestamp=*/"");
        }
        respond_json(res, capture_turn_payload(result));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/turn", "200"));
    }

    // POST /message: stage one arriving message (X46, design §4) — the
    // message-workspace intake path. Mirrors handle_turn's shape; a
    // validation failure (std::invalid_argument from agent_capture_message
    // or store_message) becomes HTTP 400 with the exception's text via the
    // guarded wrapper; a malformed body is a json::exception and 400s the
    // same way (never 500). Shared body with the MCP capture_message tool
    // (X54). Body fields: role, text, session_guid, model, agent,
    // source_id, created_ms, session_name, name_source. Returns
    // {"message_id": N|null, "archived": bool}.
    void handle_message(const UserInfo& /*user*/, const httplib::Request& req,
                        httplib::Response& res) {
        json body;
        try {
            body = json::parse(req.body);
        } catch (const json::exception&) {
            // X54 item 3b: every /message rejection logs one warn line —
            // route + reason, never the message text.
            Diskerror::Logger::warn("POST /message rejected: malformed JSON body");
            throw;
        }
        try {
            respond_json(res, agent_capture_message(memory, body));
        } catch (const std::invalid_argument& e) {
            const auto field = [&](const char* key) -> std::string {
                if (body.is_object() && body.contains(key) && body[key].is_string())
                    return body[key].get<std::string>();
                return "<unset>";
            };
            Diskerror::Logger::warn(std::format(
                "POST /message rejected: {} (agent={}, session_guid={})",
                e.what(), field("agent"), field("session_guid")));
            throw;
        }
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/message", "200"));
    }

    // POST /session/<guid>/boundary (X55, empty body): the manual
    // compaction boundary — close this session's open turn and queue its
    // episode close. Shared body with the MCP session_boundary tool
    // (RaggerMemory::session_boundary). Empty guid -> 400 (warn-logged per
    // X54 rule 3b); unknown guid -> 200 turn_closed: 0 (nothing open is not
    // an error). Returns {"turn_closed": n, "episode_close_queued": bool}.
    void handle_session_boundary(const UserInfo& /*user*/, const httplib::Request& req,
                                 httplib::Response& res) {
        const std::string guid = req.matches[1];
        try {
            respond_json(res, memory.session_boundary(guid, summarizer_.get()));
        } catch (const std::invalid_argument& e) {
            Diskerror::Logger::warn(std::format(
                "POST /session/{}/boundary rejected: {}", guid, e.what()));
            throw;
        }
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/session/boundary", "200"));
    }

    // POST /backup (X75/X77): the snapshot verb — close every open episode
    // (unless the body says close=false), WAL-truncate checkpoint, sqlite3
    // online backup copy to a sibling .db, gzip -9 it, then VACUUM the live
    // DB. Optional JSON body {to, close}; no body is equivalent to all
    // defaults. Returns {db_path, db_bytes, sessions_closed, vacuum_ok,
    // vacuum_error}. invalid_argument (existing target, .gz suffix) -> 400
    // via guarded(); a true backup failure (the snapshot did not write) ->
    // 500. A VACUUM failure stays 200 — the payload tells the whole story.
    // Shared body with the MCP backup tool (StorageBackend::backup).
    void handle_backup(const UserInfo& /*user*/, const httplib::Request& req,
                       httplib::Response& res) {
        BackupOptions bopts;
        if (!req.body.empty()) {
            json body;
            try {
                body = json::parse(req.body);
            } catch (const json::exception&) {
                Diskerror::Logger::warn("POST /backup rejected: malformed JSON body");
                throw;   // guarded(): malformed body is a 400, never a 500
            }
            if (body.contains("to") && body["to"].is_string())
                bopts.to = body["to"].get<std::string>();
        }
        try {
            const auto r = memory.backend()->backup(bopts);
            respond_json(res, json{
                {"db_path", r.db_path},
                {"db_bytes", r.db_bytes},
                {"sessions_closed", r.sessions_closed},
                {"vacuum_ok", r.vacuum_ok},
                {"vacuum_error", r.vacuum_error}});
        } catch (const std::invalid_argument& e) {
            Diskerror::Logger::warn(std::format(
                "POST /backup rejected: {} (to={})", e.what(), bopts.to));
            throw;
        }
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "POST", "/backup", "200"));
    }

    // GET /session/<guid>[?recipe=name][&trigger=…][&keep_first=N]
    // [&keep_last=N][&budget=N]: assemble a recipe-shaped context payload.
    // LR S72 (R4): verb body moved to agent_build_context (agent_api.h);
    // the handler only maps path + query onto the shared args object (D21).
    // X67: the four compaction options arrive as query strings;
    // agent_build_context validates them (malformed integer or unknown
    // trigger -> 400 via the guarded wrapper).
    void handle_session(const UserInfo& /*user*/, const httplib::Request& req,
                        httplib::Response& res) {
        json args{{"session_id", std::string(req.matches[1])},
                  {"recipe", req.get_param_value("recipe")}};
        for (const char* k : {"trigger", "keep_first", "keep_last", "budget"})
            if (req.has_param(k)) args[k] = req.get_param_value(k);
        respond_json(res, agent_build_context(memory, args));
        Diskerror::Logger::debug(std::format(lang::DBG_HTTP, "GET", "/session", "200"));
    }

    void handle_search_by_metadata(const UserInfo& /*user*/, const httplib::Request& req,
                                    httplib::Response& res) {
        auto body = json::parse(req.body);
        if (!body.contains("metadata") || !body["metadata"].is_object()) {
            Diskerror::Logger::debug("POST /search_by_metadata 400");
            res.status = 400; res.set_content(lang::HTTP_MISSING_METADATA, "text/plain"); return;
        }
        auto results = memory.search_by_metadata(
            body["metadata"], body.value("limit", 0),
            body.value("after", ""), body.value("before", ""));
        Diskerror::Logger::debug("POST /search_by_metadata 200");
        respond_json(res, json{{"results", search_results_to_json(results)},
                             {"count",   results.size()}});
    }

    // ---- Route registration -----------------------------------------------

    void setup_routes(httplib::Server& svr) {
        // GET /health — no auth required
        svr.Get("/health", [this](const httplib::Request&, httplib::Response& res) {
            json body{{"status",   "ok"},
                      {"version",  RAGGER_VERSION},
                      {"commit",   RAGGER_COMMIT},
                      {"built",    RAGGER_BUILD_DATE},
                      {"memories", memory.count()},
                      {"embeddable_rows", memory.count_embeddable_rows()},
                      {"degraded", memory.embeddings_degraded()}};
            // capture_turns + summarizer_model/engine: lets a plugin say WHY
            // nothing is captured or summarized (see capture_summarizer_flags).
            if (auto inf = inference())
                body.update(capture_summarizer_flags(config(), *inf));
            else
                body.update(capture_summarizer_flags(config(), InferenceClient({}, "")));
            respond_json(res, body);
            Diskerror::Logger::debug("GET /health 200");
        });

        // Wrap a handler with bearer auth + uniform error handling.
        auto guarded = [this](auto handler) {
            return [this, handler](const httplib::Request& req, httplib::Response& res) {
                auto user = _check_auth(req);
                if (!user) {
                    Diskerror::Logger::debug(std::format("{} {} 401", req.method, req.path));
                    res.status = 401;
                    res.set_content(lang::HTTP_UNAUTHORIZED, "text/plain");
                    return;
                }
                // Cross-origin write guard (C §1.8): after auth, before the
                // handler. A browser sends Origin on cross-site writes; the
                // authority must match Host. GET/HEAD/OPTIONS and requests
                // with no Origin (curl, CLI, plugin, MCP) pass through.
                if (!request_origin_allowed(req.method,
                                            req.get_header_value("Origin"),
                                            req.get_header_value("Host"))) {
                    Diskerror::Logger::debug(std::format("{} {} 403 (origin)", req.method, req.path));
                    res.status = 403;
                    res.set_content("ERROR: cross-origin request refused", "text/plain");
                    return;
                }
                try {
                    handler(*user, req, res);
                } catch (const json::exception& e) {
                    Diskerror::Logger::debug(std::format("{} {} 400", req.method, req.path));
                    res.status = 400;
                    res.set_content(std::format(lang::HTTP_JSON_ERROR, e.what()), "text/plain");
                } catch (const std::invalid_argument& e) {
                    // Malformed inputs (bad ids, bad ports, validation failures)
                    // are client errors, not server faults (C §1.10).
                    Diskerror::Logger::debug(std::format("{} {} 400", req.method, req.path));
                    res.status = 400;
                    res.set_content(std::string("ERROR: ") + e.what(), "text/plain");
                } catch (const std::exception& e) {
                    Diskerror::Logger::critical(std::format(lang::ERR_ROUTE_FAILED, req.method, req.path, e.what()));
                    res.status = 500;
                    res.set_content(std::string("ERROR: ") + e.what(), "text/plain");
                }
            };
        };

        svr.Get("/count", guarded([this](const UserInfo& /*user*/, const httplib::Request&,
                                         httplib::Response& res) {
            respond_json(res, json{{"count", memory.count()}});
            Diskerror::Logger::debug("GET /count 200");
        }));

        svr.Post("/store",              guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_store(u, req, res); }));
        svr.Post("/decision",           guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_decision(u, req, res); }));
        svr.Post("/search",             guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_search(u, req, res); }));
        svr.Post("/memory/search",      guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_search(u, req, res); }));
        svr.Post("/memory/documents",   guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_documents(u, req, res); }));
        svr.Post("/memory/get",         guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_get(u, req, res); }));
        svr.Post("/memory/note",        guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_note(u, req, res); }));
        svr.Post("/memory/timeline",    guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_timeline(u, req, res); }));
        svr.Post("/memory/update",      guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_update(u, req, res); }));
        svr.Post("/memory/review",      guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_memory_review(u, req, res); }));
        svr.Post("/turn",               guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_turn(u, req, res); }));
        svr.Post("/message",            guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_message(u, req, res); }));
        svr.Get(R"(/session/([^/]+))",  guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_session(u, req, res); }));
        // Phase B: OpenAI-compatible compaction endpoint (see openai_shim.h).
        // GET /v1/models lists the recipes as models; POST /v1/chat/completions
        // wraps agent_build_context() as a chat-completion payload. guarded()
        // maps a thrown std::invalid_argument (missing session id / unknown
        // recipe) to 400; the shim's status (200 / 503-when-disabled) is set
        // from ShimResponse::status.
        svr.Get("/v1/models", guarded([this](const UserInfo&, const httplib::Request&,
                                             httplib::Response& res) {
            respond_json(res, openai_models_json());
            Diskerror::Logger::debug("GET /v1/models 200");
        }));
        svr.Post("/v1/chat/completions", guarded([this](const UserInfo&, const httplib::Request& req,
                                                        httplib::Response& res) {
            auto body = json::parse(req.body);
            auto shim = openai_chat_completion(memory, body,
                                               req.get_header_value("X-Ragger-Session-Id"));
            // CX4: the verb's wall-clock time, so hosts and dashboards can
            // watch the sub-100ms budget without reading server logs.
            res.set_header("X-Ragger-Elapsed-Ms", std::to_string(shim.elapsed_ms));
            respond_json(res, shim.body, shim.status);
            Diskerror::Logger::debug(std::format("POST /v1/chat/completions {}", shim.status));
        }));
        // X55: the boundary verb. `[^/]*` (not `+`) so /session//boundary
        // reaches the handler and 400s there instead of 404-ing.
        svr.Post(R"(/session/([^/]*)/boundary)", guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_session_boundary(u, req, res); }));
        // X75: the backup verb (see handle_backup).
        svr.Post("/backup", guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_backup(u, req, res); }));
        svr.Post("/search_by_metadata", guarded([this](const UserInfo& u, const httplib::Request& req, httplib::Response& res) { handle_search_by_metadata(u, req, res); }));

        // ---- Dashboard (embedded HTML/JS) --------------------------------
        // GET /dashboard[?token=...] -> the single-page control panel. The
        // page then talks to /config and /events with the same token.
        svr.Get("/dashboard", guarded([this](const UserInfo&, const httplib::Request&,
                                             httplib::Response& res) {
            res.set_content(DASHBOARD_HTML, "text/html; charset=utf-8");
            Diskerror::Logger::debug("GET /dashboard 200");
        }));

        // ---- Config API (dashboard + programmatic) -----------------------
        // GET /config          -> all settings as {key: {value, ...schema}}
        // GET /config/<key>    -> one setting
        // PUT /config/<key>    -> set one setting (body: {"value": "..."})
        //                         empty value reverts to schema default.
        svr.Get("/config", guarded([this](const UserInfo&, const httplib::Request&,
                                          httplib::Response& res) {
            res.set_content(build_config_json().dump(), "application/json");
            Diskerror::Logger::debug("GET /config 200");
        }));

        svr.Get(R"(/config/([A-Za-z0-9_]+))", guarded([this](const UserInfo&,
                const httplib::Request& req, httplib::Response& res) {
            std::string key = req.matches[1];
            const auto* meta = lang::config_meta(key);
            if (!meta) { res.status = 404; res.set_content(R"({"error":"unknown key"})", "application/json"); return; }
            auto v = get_config_value(config(), key);
            res.set_content(config_entry_json(*meta, v.value_or("")).dump(), "application/json");
        }));

        svr.Put(R"(/config/([A-Za-z0-9_]+))", guarded([this](const UserInfo&,
                const httplib::Request& req, httplib::Response& res) {
            std::string key = req.matches[1];
            std::string value;
            if (!req.body.empty()) {
                auto body = json::parse(req.body);
                value = body.value("value", "");
            }
            auto r = set_config_persisted(key, value);
            if (!r) {
                switch (r.error()) {
                    case ConfigSetError::UnknownKey:
                        res.status = 404; res.set_content(R"({"error":"unknown key"})", "application/json"); break;
                    case ConfigSetError::Locked:
                        res.status = 403; res.set_content(R"({"error":"key is locked"})", "application/json"); break;
                    case ConfigSetError::InvalidValue:
                        res.status = 400; res.set_content(R"({"error":"invalid value"})", "application/json"); break;
                }
                Diskerror::Logger::debug(std::format("PUT /config/{} {}", key, res.status));
                return;
            }
            if (affects_inference(key)) reload_inference();
            // Echo the resolved (post-default) value plus apply flags.
            auto v = get_config_value(config(), key);
            json out = {{"key", key}, {"value", v.value_or("")},
                        {"restart_required", r->restart_required},
                        {"rebuild_required", r->rebuild_required}};
            res.set_content(out.dump(), "application/json");
            // S27 (C §4): a config change is an audit event — info level
            // with key and new value. A secret's value never reaches the
            // log (the response body is the caller's own submission).
            if (const auto* meta = lang::config_meta(key); meta && meta->secret)
                Diskerror::Logger::info(std::format("PUT /config/{} 200 (secret: value not logged)", key));
            else
                Diskerror::Logger::info(std::format("PUT /config/{} 200 -> {}", key, v.value_or("")));
        }));

        // GET /stats -> one-shot status snapshot (server + table sizes).
        svr.Get("/stats", guarded([this](const UserInfo&, const httplib::Request&,
                                         httplib::Response& res) {
            res.set_content(build_stats_json().dump(), "application/json");
        }));

        // GET /models -> ONNX embedding model choices from ~/.ragger/models/.
        // Scans for provider/model dirs (two-level: sentence-transformers/all-MiniLM-L6-v2)
        // and legacy flat dirs (all-MiniLM-L6-v2). A directory is a valid ONNX model
        // when it contains tokenizer.json AND (model.onnx or onnx/model.onnx).
        // Returns {models: [{name:"all-MiniLM-L6-v2", path:"sentence-transformers/all-MiniLM-L6-v2"}, ...]}
        // "name" is the display name (model only, unless two providers share a
        // model name — then "provider/model"). "path" is the canonical key to
        // store in the config and resolve with resolved_model_dir().
        svr.Get("/models", guarded([this](const UserInfo&, const httplib::Request&,
                                          httplib::Response& res) {
            namespace fs = std::filesystem;
            std::error_code ec;
            const std::string dir = ragger_base_dir() + "/models";

            auto is_onnx_model = [](const fs::path& p) -> bool {
                return fs::exists(p / "tokenizer.json") &&
                       (fs::exists(p / "model.onnx") || fs::exists(p / "onnx" / "model.onnx"));
            };

            // Collect all valid models as (display_name, canonical_path) pairs.
            // canonical_path is relative to the models dir.
            struct ModelInfo { std::string name; std::string path; };
            std::vector<ModelInfo> models;
            // Track model-name frequency for collision detection.
            std::map<std::string, int> name_count;

            for (auto& top : fs::directory_iterator(dir, ec)) {
                if (!top.is_directory(ec)) continue;
                std::string top_name = top.path().filename().string();
                if (!top_name.empty() && top_name[0] == '.') continue;

                // Only scan provider/model two-level layout. Legacy flat
                // model dirs (e.g. all-MiniLM-L6-v2/ at the top level) are
                // kept for backward compat but not offered as new choices.
                for (auto& sub : fs::directory_iterator(top.path(), ec)) {
                    if (!sub.is_directory(ec)) continue;
                    std::string sub_name = sub.path().filename().string();
                    if (!sub_name.empty() && sub_name[0] == '.') continue;
                    if (is_onnx_model(sub.path())) {
                        models.push_back({sub_name, top_name + "/" + sub_name});
                        name_count[sub_name]++;
                    }
                }
            }

            // Build response: disambiguate colliding display names with provider prefix.
            json arr = json::array();
            for (auto& m : models) {
                std::string display = (name_count[m.name] > 1) ? m.path : m.name;
                arr.push_back(json{{"name", display}, {"path", m.path}});
            }
            // Sort by display name for stable UI ordering.
            std::sort(arr.begin(), arr.end(),
                [](const json& a, const json& b) { return a["name"] < b["name"]; });
            respond_json(res, json{{"models", arr}});
        }));

        // GET /models/info?path=<provider/model> -> read config.json from a
        // local model dir and return embedding dimensions and metadata.
        // Returns {dimensions: N, model_type: "...", hidden_size: N}
        svr.Get("/models/info", guarded([this](const UserInfo&, const httplib::Request& req,
                                                httplib::Response& res) {
            std::string model_path = req.get_param_value("path");
            if (model_path.empty()) {
                res.status = 400;
                res.set_content(R"({"error":"path required"})", "application/json");
                return;
            }
            std::string dir = ragger_base_dir() + "/models/" + model_path;
            std::string cfg_file = dir + "/config.json";
            if (!std::filesystem::exists(cfg_file)) {
                res.status = 404;
                res.set_content(R"({"error":"config.json not found"})", "application/json");
                return;
            }
            std::ifstream ifs(cfg_file);
            auto cfg_json = json::parse(ifs, nullptr, false);
            if (cfg_json.is_discarded()) {
                res.status = 500;
                res.set_content(R"({"error":"failed to parse config.json"})", "application/json");
                return;
            }
            int hidden_size = cfg_json.value("hidden_size", 0);
            std::string model_type = cfg_json.value("model_type", "");
            respond_json(res, json{
                {"dimensions", hidden_size},
                {"model_type", model_type},
                {"hidden_size", hidden_size}
            });
        }));

        // GET /models/external?host=X&port=Y&key=Z -> query a remote
        // /v1/models endpoint and return available model names.
        svr.Get("/models/external", guarded([this](const UserInfo&, const httplib::Request& req,
                                                    httplib::Response& res) {
            std::string host = req.get_param_value("host");
            std::string port_s = req.get_param_value("port");
            // The API key is an environment variable the daemon resolves itself;
            // a `key` query parameter is no longer needed (and would put a
            // credential in a URL).
            std::string key = config().embedding_external_api_key;
            if (host.empty() || port_s.empty()) {
                res.status = 400;
                res.set_content(R"({"error":"host and port required"})", "application/json");
                return;
            }
            int port = 0;
            if (!util::parse_positive_int(port_s, port))
                throw std::invalid_argument("port must be a positive integer");
            Embedder probe_emb(host, port, "", key);
            auto models = probe_emb.list_remote_models();
            json arr = json::array();
            for (const auto& m : models) arr.push_back(m);
            respond_json(res, json{{"models", arr}});
        }));

        // POST /models/external/probe -> send a test embedding request to a
        // remote endpoint and return the vector dimensionality.
        // Body: {"host":"...", "port":N, "model":"..."} — the API key is NOT
        // read from the body; it comes from config (embedding_external_api_key).
        svr.Post("/models/external/probe", guarded([this](const UserInfo&, const httplib::Request& req,
                                                          httplib::Response& res) {
            auto body = json::parse(req.body, nullptr, false);
            if (body.is_discarded()) {
                res.status = 400;
                res.set_content(R"({"error":"invalid JSON"})", "application/json");
                return;
            }
            std::string host = body.value("host", "");
            int port = body.value("port", 0);
            std::string model = body.value("model", "");
            std::string key = config().embedding_external_api_key;   // from the env var
            if (host.empty() || port == 0 || model.empty()) {
                res.status = 400;
                res.set_content(R"({"error":"host, port, and model required"})", "application/json");
                return;
            }
            Embedder probe_emb(host, port, model, key);
            int dims = probe_emb.probe_dimensions();
            if (dims == 0) {
                res.status = 502;
                res.set_content(R"({"error":"probe failed — endpoint unreachable or returned no embedding"})",
                                "application/json");
                return;
            }
            if (!probe_emb.last_probe_sane()) {
                respond_json(res, json{
                    {"error", "probe returned an implausible embedding — "
                              "this model likely isn't an embedding model"},
                    {"dimensions", dims}
                }, 502);
                return;
            }
            std::string served = probe_emb.last_served_model();
            bool mismatch = !served.empty() && served != model;
            respond_json(res, json{
                {"dimensions", dims},
                {"served_model", served},
                {"model_mismatch", mismatch}
            });
        }));

        // GET /models/huggingface?q=<search> -> search HuggingFace for ONNX
        // embedding models. Returns {models: [{id, downloads}, ...]} sorted
        // by popularity. Combines sentence-similarity + feature-extraction.
        svr.Get("/models/huggingface", guarded([this](const UserInfo&, const httplib::Request& req,
                                                       httplib::Response& res) {
            std::string query = req.get_param_value("q");
            // Build HF API URL — search both pipeline tags for embedding models.
            auto fetch_hf = [&](const std::string& tag) -> json {
                std::string url = "https://huggingface.co/api/models?"
                    "pipeline_tag=" + tag +
                    "&library=onnx&sort=downloads&direction=-1&limit=20"
                    // full=true returns each repo's file list. HuggingFace
                    // IGNORES library=onnx once a search term is present —
                    // it happily returns GGUF, FP8 and plain safetensors
                    // repos — so the tag cannot be trusted and the files are
                    // checked directly below.
                    "&full=true";
                if (!query.empty()) url += "&search=" + query;
                CURL* curl = curl_easy_init();
                if (!curl) return json::array();
                std::string buf;
                curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                    +[](char* p, size_t s, size_t n, void* ud) -> size_t {
                        static_cast<std::string*>(ud)->append(p, s * n);
                        return s * n;
                    });
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
                CURLcode rc = curl_easy_perform(curl);
                curl_easy_cleanup(curl);
                if (rc != CURLE_OK) return json::array();
                auto j = json::parse(buf, nullptr, false);
                return j.is_array() ? j : json::array();
            };

            // Merge results from both pipeline tags, dedup by modelId.
            json results = json::array();
            std::set<std::string> seen;
            for (const auto& tag : {"sentence-similarity", "feature-extraction"}) {
                for (const auto& m : fetch_hf(tag)) {
                    std::string mid = m.value("modelId", "");
                    if (mid.empty() || seen.count(mid)) continue;
                    // Offer only what this engine can actually load. Listing a
                    // safetensors or GGUF repo just moves the failure to the
                    // download button, which is where it was being discovered.
                    std::vector<std::string> files;
                    if (m.contains("siblings")) {
                        for (const auto& s : m["siblings"])
                            if (s.contains("rfilename"))
                                files.push_back(s["rfilename"].get<std::string>());
                    }
                    const auto pick = choose_onnx_files(files);
                    if (pick.model.empty() && pick.candidates.empty()) continue;
                    seen.insert(mid);
                    results.push_back(json{
                        {"id", mid},
                        {"downloads", m.value("downloads", 0)}
                    });
                }
            }
            respond_json(res, json{{"models", results}});
        }));

        // POST /models/download -> download an ONNX model from HuggingFace
        // to ~/.ragger/models/<provider>/<model>/.
        // Body: {"repo": "sentence-transformers/all-MiniLM-L6-v2"}
        svr.Post("/models/download", guarded([this](const UserInfo&, const httplib::Request& req,
                                                     httplib::Response& res) {
            auto body = json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.contains("repo")) {
                res.status = 400;
                res.set_content(R"({"error":"'repo' required"})", "application/json");
                return;
            }
            std::string repo = body["repo"].get<std::string>();
            // Validate repo format: "provider/model" — strict, so no
            // traversal into or out of the models directory (C §1.6).
            if (!is_safe_model_repo(repo)) {
                res.status = 400;
                res.set_content(R"({"error":"repo must be 'provider/model'"})", "application/json");
                return;
            }

            std::string dest = ragger_base_dir() + "/models/" + repo;
            // Belt and braces: the canonical destination must still live
            // under <base>/models (defense in depth against a future
            // base-dir quirk slipping past the syntax check).
            {
                namespace stdfs = std::filesystem;
                const auto dest_canon   = stdfs::weakly_canonical(dest).string();
                const auto models_root  = stdfs::weakly_canonical(ragger_base_dir() + "/models").string();
                if (dest_canon.size() <= models_root.size() + 1 ||
                    dest_canon.compare(0, models_root.size() + 1, models_root + "/") != 0) {
                    res.status = 400;
                    res.set_content(R"({"error":"repo must be 'provider/model'"})", "application/json");
                    return;
                }
            }
            std::string hf_base = "https://huggingface.co/" + repo + "/resolve/main";

            // Check if already present (model.onnx or onnx/model.onnx)
            if (std::filesystem::exists(dest + "/model.onnx") ||
                std::filesystem::exists(dest + "/onnx/model.onnx")) {
                respond_json(res, json{{"status", "already_present"}, {"path", repo}});
                return;
            }

            auto dl = [&](const std::string& remote, const std::string& local) -> bool {
                CURL* curl = curl_easy_init();
                if (!curl) return false;
                FILE* fp = fopen(local.c_str(), "wb");
                if (!fp) { curl_easy_cleanup(curl); return false; }
                curl_easy_setopt(curl, CURLOPT_URL, remote.c_str());
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 300L);
                CURLcode rc = curl_easy_perform(curl);
                long http = 0;
                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
                curl_easy_cleanup(curl);
                fclose(fp);
                if (rc != CURLE_OK || http != 200) {
                    std::filesystem::remove(local);  // clean up partial
                    return false;
                }
                return true;
            };

            // PRE-FLIGHT: ask HuggingFace what the repo actually contains
            // before creating anything on disk. Downloading first and failing
            // at model.onnx left a directory holding config + tokenizer and an
            // empty onnx/ — a half-model the user then has to find and delete,
            // reported only as "failed to download model.onnx", which reads
            // like a network fault rather than "this repo ships safetensors".
            std::vector<std::string> repo_files;
            {
                std::string api_url = "https://huggingface.co/api/models/" + repo;
                std::string buf;
                CURL* curl = curl_easy_init();
                if (curl) {
                    curl_easy_setopt(curl, CURLOPT_URL, api_url.c_str());
                    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
                    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
                    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                        +[](char* p, size_t s, size_t n, void* ud) -> size_t {
                            static_cast<std::string*>(ud)->append(p, s * n);
                            return s * n;
                        });
                    CURLcode rc = curl_easy_perform(curl);
                    long http = 0;
                    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
                    curl_easy_cleanup(curl);
                    if (rc != CURLE_OK || http != 200) {
                        respond_json(res, json{{"error",
                            "Could not reach HuggingFace for " + repo +
                            " (HTTP " + std::to_string(http) + ")."}}, 502);
                        return;
                    }
                }
                auto meta_json = json::parse(buf, nullptr, false);
                if (meta_json.is_discarded() || !meta_json.contains("siblings")) {
                    respond_json(res, json{{"error",
                        "HuggingFace returned no file list for " + repo + "."}}, 502);
                    return;
                }
                for (const auto& s : meta_json["siblings"]) {
                    if (s.contains("rfilename"))
                        repo_files.push_back(s["rfilename"].get<std::string>());
                }
            }

            const auto pick = choose_onnx_files(repo_files);
            if (pick.model.empty()) {
                std::string msg = repo + ": " + pick.reason;
                if (!pick.candidates.empty()) {
                    msg += " Found:";
                    for (const auto& c : pick.candidates) msg += " " + c;
                }
                respond_json(res, json{{"error", msg}}, 422);
                return;
            }

            std::filesystem::create_directories(dest);
            std::filesystem::create_directories(dest + "/onnx");
            // Any failure from here leaves nothing behind.
            bool ok = false;
            struct Cleanup {
                const std::string& dir; const bool& ok;
                ~Cleanup() { if (!ok) { std::error_code ec; std::filesystem::remove_all(dir, ec); } }
            } cleanup{dest, ok};

            // Download metadata files (small, quick).
            std::vector<std::string> meta = {
                "config.json", "tokenizer.json", "tokenizer_config.json",
                "special_tokens_map.json", "vocab.txt"
            };
            for (const auto& f : meta) {
                dl(hf_base + "/" + f, dest + "/" + f);
                // Non-fatal — some models don't have all files.
            }

            // Fetch exactly the file the pre-flight chose, at the same
            // repo-relative path, so an onnx/ export lands in onnx/.
            if (!dl(hf_base + "/" + pick.model, dest + "/" + pick.model)) {
                respond_json(res, json{{"error",
                    "Failed to download " + pick.model + " from " + repo + "."}}, 502);
                return;
            }
            // Weights above 2 GB live in a sidecar; the .onnx alone is a stub
            // that loads and then fails at inference.
            if (!pick.data.empty() &&
                !dl(hf_base + "/" + pick.data, dest + "/" + pick.data)) {
                respond_json(res, json{{"error",
                    "Downloaded " + pick.model + " but its weights file " +
                    pick.data + " failed; the model would not run."}}, 502);
                return;
            }

            ok = true;   // keep the directory
            respond_json(res, json{{"status", "downloaded"}, {"path", repo}});
        }));

        // GET /models/summarizer -> query the summarizer endpoint's /v1/models
        // (or the inference endpoint if summarizer URL is not separately set).
        // Returns {models: ["model-name", ...]} for the dashboard to populate
        // the summarizer_model dropdown.
        svr.Get("/models/summarizer", guarded([this](const UserInfo&, const httplib::Request&,
                                                      httplib::Response& res) {
            // Resolve which URL to probe: summarizer_api_url if set, else
            // inference_api_url (the summarizer falls back to it at runtime).
            std::string url = config().summarizer_api_url;
            if (url.empty()) url = config().inference_api_url;
            if (url.empty()) {
                res.set_content(R"({"models":[]})", "application/json");
                return;
            }
            // Use an Endpoint object to probe — it already handles /v1/models.
            Endpoint ep("summarizer", url);

            // Prefer LM Studio's own authoritative model-type classification
            // (GET /api/v0/models, "type": "llm"/"embeddings"/"vlm") when the
            // endpoint is LM Studio and answers it. This replaces the
            // name-based keyword filter below for LM Studio specifically —
            // llama.cpp/Ollama/vLLM don't expose this and keep using the
            // keyword heuristic.
            auto typed = ep.list_models_lmstudio_typed();
            json arr = json::array();
            if (!typed.empty()) {
                for (const auto& m : typed) {
                    if (m.type == "embeddings") continue;  // not useful for summarization
                    arr.push_back(m.id);
                }
                respond_json(res, json{{"models", arr}});
                return;
            }

            auto ids = ep.list_models();
            for (const auto& id : ids) {
                // Skip embedding models — they aren't useful for summarization.
                std::string lower = id;
                std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                if (lower.find("embed") != std::string::npos) continue;
                if (lower.find("minilm") != std::string::npos) continue;
                arr.push_back(id);
            }
            respond_json(res, json{{"models", arr}});
        }));

        // GET /models/embedding-external -> query the local inference endpoint
        // for embedding models only (the inverse of /models/summarizer).
        // Prefers LM Studio's own authoritative model-type classification
        // (GET /api/v0/models, "type": "embeddings") when available; falls
        // back to a name-based substring prefilter for backends that don't
        // expose it (llama.cpp/Ollama/vLLM — explicitly out of scope for the
        // authoritative path) or when the LM Studio call fails for any
        // reason (see /models/embedding-external/probe for a runtime
        // plausibility check on top of either path).
        svr.Get("/models/embedding-external", guarded([this](const UserInfo&, const httplib::Request&,
                                                              httplib::Response& res) {
            std::string url = config().summarizer_api_url;
            if (url.empty()) url = config().inference_api_url;
            if (url.empty()) {
                res.set_content(R"({"models":[]})", "application/json");
                return;
            }
            Endpoint ep("embedding-external", url);

            auto typed = ep.list_models_lmstudio_typed();
            if (!typed.empty()) {
                json arr = json::array();
                for (const auto& m : typed) {
                    if (m.type == "embeddings") arr.push_back(m.id);
                }
                respond_json(res, json{{"models", arr}});
                return;
            }

            auto ids = ep.list_models();
            static const std::vector<std::string> kEmbeddingHints = {
                "embed", "minilm", "bge", "gte", "e5-", "nomic", "gist",
                "sentence-t5", "sentence-transformer", "arctic-embed", "uae-"
            };
            json arr = json::array();
            for (const auto& id : ids) {
                std::string lower = id;
                std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
                bool hit = false;
                for (const auto& hint : kEmbeddingHints) {
                    if (lower.find(hint) != std::string::npos) { hit = true; break; }
                }
                if (hit) arr.push_back(id);
            }
            respond_json(res, json{{"models", arr}});
        }));

        // POST /models/embedding-external/probe -> send a test embedding to
        // the local inference endpoint and return the vector dimensions.
        // Body: {"model": "text-embedding-nomic-embed-text-v1.5"}
        svr.Post("/models/embedding-external/probe", guarded([this](const UserInfo&, const httplib::Request& req,
                                                                     httplib::Response& res) {
            auto body = json::parse(req.body, nullptr, false);
            std::string model = body.is_object() ? body.value("model", "") : "";
            if (model.empty()) {
                res.status = 400;
                res.set_content(R"({"error":"model required"})", "application/json");
                return;
            }
            // Use the configured inference/summarizer URL as the embedding endpoint.
            std::string url = config().summarizer_api_url;
            if (url.empty()) url = config().inference_api_url;
            if (url.empty()) {
                res.status = 400;
                res.set_content(R"({"error":"no inference endpoint configured"})", "application/json");
                return;
            }
            // Parse host/port from URL (http://host:port/v1)
            std::string host; int port = 0;
            auto proto_end = url.find("://");
            std::string rest = (proto_end != std::string::npos) ? url.substr(proto_end + 3) : url;
            auto slash = rest.find('/');
            std::string hp = (slash != std::string::npos) ? rest.substr(0, slash) : rest;
            auto colon = hp.rfind(':');
            if (colon != std::string::npos) {
                host = hp.substr(0, colon);
                try { port = std::stoi(hp.substr(colon + 1)); }
                catch (const std::exception& e) { Diskerror::Logger::debug(std::format("origin host:port parse: {}", e.what())); }
                catch (...) { Diskerror::Logger::debug("origin host:port parse: unknown exception"); }
            } else {
                host = hp; port = 80;
            }

            Embedder probe_emb(host, port, model, "");
            int dims = probe_emb.probe_dimensions();
            if (dims <= 0) {
                res.status = 502;
                res.set_content(R"({"error":"probe failed"})", "application/json");
                return;
            }
            if (!probe_emb.last_probe_sane()) {
                // Model returned a fixed-size vector but it doesn't look like
                // a real embedding (all-zero/constant/NaN) — most likely a
                // non-embedding model (chat LLM) misidentified by the
                // name-based prefilter and picked from the dropdown.
                respond_json(res, json{
                    {"error", "probe returned an implausible embedding — "
                              "this model likely isn't an embedding model"},
                    {"dimensions", dims}
                }, 502);
                return;
            }
            // Surface which model the server actually used — llama-swap /
            // LM Studio may serve a different loaded model than requested.
            std::string served = probe_emb.last_served_model();
            bool mismatch = !served.empty() && served != model;
            respond_json(res, json{
                {"dimensions", dims},
                {"served_model", served},
                {"model_mismatch", mismatch}
            });
        }));

        // GET /embedding/status -> current vs desired identity + flags.
        svr.Get("/embedding/status", guarded([this](const UserInfo&, const httplib::Request&,
                                                    httplib::Response& res) {
            auto s = memory.embedding_status();
            respond_json(res, json{
                {"current", {{"model", s.current_model}, {"vector_type", s.current_vtype},
                             {"dimensions", s.current_dims}, {"engine", s.current_engine}}},
                {"desired", {{"model", s.desired_model}, {"vector_type", s.desired_vtype},
                             {"dimensions", s.desired_dims}, {"engine", s.desired_engine}}},
                {"needs_update", s.needs_update},
                {"reembedding",  s.reembedding},
                {"repair_pending", s.repair_pending},
                {"degraded",     memory.embeddings_degraded()},
            });
        }));

        // POST /embedding/update -> run the staged re-embed now. Runs in a
        // detached thread so the request returns immediately; progress is
        // reflected via /embedding/status (reembedding flag) and SSE stats.
        svr.Post("/embedding/update", guarded([this](const UserInfo&, const httplib::Request&,
                                                     httplib::Response& res) {
            if (memory.is_reembedding()) {
                res.status = 409;
                res.set_content(R"({"error":"re-embedding already in progress"})", "application/json");
                return;
            }
            auto s = memory.embedding_status();
            if (!s.needs_update) {
                res.set_content(R"({"status":"up-to-date","reembedding":false})", "application/json");
                return;
            }
            std::thread([this]() {
                try { memory.update_embeddings(); }
                catch (const std::exception& e) {
                    Diskerror::Logger::critical(std::format("re-embed failed: {}", e.what()));
                }
            }).detach();
            res.set_content(R"({"status":"started","reembedding":true})", "application/json");
        }));

        // GET /restart/status -> bound (current) vs configured (desired) port
        // and whether a restart is needed to apply it. Same current-vs-desired
        // shape as embedding, but "current" is the port bound at startup and
        // "desired" is the live config port (no separate desired_port key).
        svr.Get("/restart/status", guarded([this](const UserInfo&, const httplib::Request&,
                                                  httplib::Response& res) {
            const bool tls = !config().tls_cert.empty() && !config().tls_key.empty();
            // "current" = the port bound at startup (Impl::port). "desired" =
            // the editable desired_port the dashboard writes (falls back to the
            // committed port when unset). needs_restart when they differ — the
            // startup rectify will adopt desired_port on the next restart.
            int desired = config().desired_port != 0 ? config().desired_port
                                                     : config().port;
            respond_json(res, json{
                {"bound_port",      port},
                {"configured_port", desired},
                {"bound_bind",      host},
                {"configured_bind", config().bind_address},
                {"needs_restart",   (port != desired) ||
                                    (host != config().bind_address &&
                                     !(host == "127.0.0.1" && config().bind_address.empty()))},
                {"scheme",          tls ? "https" : "http"},
            });
        }));

        // POST /restart -> re-exec the daemon in place. Returns immediately
        // with the URL the dashboard should reconnect to (new port/scheme),
        // then the listeners tear down and main() re-execs. The dashboard
        // polls that URL and redirects the browser once it answers.
        svr.Post("/restart", guarded([this](const UserInfo&, const httplib::Request&,
                                            httplib::Response& res) {
            const bool tls = !config().tls_cert.empty() && !config().tls_key.empty();
            std::string h = config().bind_address.empty() ? "127.0.0.1" : config().bind_address;
            if (h == "0.0.0.0" || h == "::") h = "127.0.0.1";
            // Reconnect on the port the restart will bind: desired_port (which
            // the startup rectify adopts), falling back to the committed port.
            int new_port = config().desired_port != 0 ? config().desired_port
                                                       : config().port;
            std::string url = std::format("{}://{}:{}/dashboard",
                                          tls ? "https" : "http", h, new_port);
            respond_json(res, json{{"status", "restarting"},
                                 {"reconnect_url", url},
                                 {"port", new_port}});
            Diskerror::Logger::info("POST /restart -> re-exec requested");
            // Trigger after the response flushes; the timer loop stops the
            // listeners and run() returns true so main() re-execs.
            g_restart_requested.store(true, std::memory_order_relaxed);
        }));

        // LR S91 (D4, D-6): maintenance jobs — same `guarded` auth as every
        // other route (no separate admin token exists; the only separation
        // is that these are NEVER added to the MCP tools or the plugin
        // schemas). Jobs are the S90 verbs: reindex, housekeeping,
        // backfill:<kind>. There is no re-embed job (Reid runs it, rule 17).
        // Register /jobs/cancel BEFORE the name pattern so it wins.
        svr.Post("/jobs/cancel", guarded([this](const UserInfo&, const httplib::Request&,
                                                httplib::Response& res) {
            jobs_->cancel();
            respond_json(res, json{{"status", "cancel-requested"}});
        }));
        svr.Post(R"(/jobs/([A-Za-z0-9_:.-]+))",
                 guarded([this](const UserInfo&, const httplib::Request& req,
                                httplib::Response& res) {
            const std::string name = req.matches[1];
            // X6 (M7): a non-empty body must be a JSON object, and a
            // present `dry_run` must be a boolean — rejected BEFORE
            // jobs_->start() so a malformed body never starts a real job.
            // guarded() maps invalid_argument to 400 "ERROR: <msg>".
            bool dry_run = false;
            if (!req.body.empty()) {
                auto body = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
                if (body.is_discarded() || !body.is_object())
                    throw std::invalid_argument("body must be a JSON object");
                if (body.contains("dry_run")) {
                    if (!body["dry_run"].is_boolean())
                        throw std::invalid_argument("dry_run must be a boolean");
                    dry_run = body["dry_run"].get<bool>();
                }
            }
            std::string error;
            switch (jobs_->start(name, dry_run, error)) {
                case JobRunner::StartResult::Started:
                    Diskerror::Logger::info(std::format(
                        "POST /jobs/{} -> started{}", name, dry_run ? " (dry run)" : ""));
                    respond_json(res, json{{"status", "started"},
                                           {"job", name},
                                           {"dry_run", dry_run}}, 202);
                    break;
                case JobRunner::StartResult::Busy:
                    res.status = 409;
                    res.set_content("ERROR: " + error, "text/plain");
                    break;
                case JobRunner::StartResult::Unknown:
                    res.status = 400;
                    res.set_content("ERROR: " + error, "text/plain");
                    break;
            }
        }));
        svr.Get("/jobs", guarded([this](const UserInfo&, const httplib::Request&,
                                        httplib::Response& res) {
            respond_json(res, jobs_->status_json());
        }));

        // LR S95 (P12): the tool definitions over HTTP — the exact array MCP
        // tools/list returns (same tools/*.json source of truth, same
        // capture_turns/build_context gates). Token-guarded like everything
        // else; agents still discover tools through MCP, this is for
        // inspection and cross-surface parity tests.
        svr.Get("/tools", guarded([this](const UserInfo&, const httplib::Request&,
                                         httplib::Response& res) {
            respond_json(res, mcp_tools_list(config().capture_turns,
                                             config().build_context));
        }));

        // GET /events -> Server-Sent Events stream. Pushes a "stats" event
        // (server status + table sizes) and any new activity-log lines every
        // few seconds. One-directional; the dashboard subscribes with
        // EventSource. Config writes go through PUT /config, not this stream.
        svr.Get("/events", guarded([this](const UserInfo&, const httplib::Request&,
                                          httplib::Response& res) {
            res.set_header("Cache-Control", "no-cache");
            res.set_header("Connection", "keep-alive");
            res.set_chunked_content_provider(
                "text/event-stream",
                [this, offset = std::uintmax_t{},
                       last_job_seq = std::uint64_t{}](size_t /*offset_arg*/, httplib::DataSink& sink) mutable {
                    // Emit a stats frame.
                    std::string frame = "event: stats\ndata: " +
                                        build_stats_json().dump() + "\n\n";
                    if (!sink.write(frame.data(), frame.size())) return false;

                    // Emit any new activity-log lines as "activity" events.
                    for (auto& line : drain_activity_lines(offset)) {
                        std::string a = "event: activity\ndata: " +
                                        json{{"line", line}}.dump() + "\n\n";
                        if (!sink.write(a.data(), a.size())) return false;
                    }

                    // LR S91: a "job" frame whenever the job state or
                    // progress changed since THIS subscriber's last frame
                    // (the S17 per-subscriber offset pattern — log tailing
                    // is never disturbed by job events).
                    const std::uint64_t jseq = jobs_ ? jobs_->event_seq() : 0;
                    if (jseq != last_job_seq) {
                        last_job_seq = jseq;
                        std::string jf = "event: job\ndata: " +
                                         jobs_->status_json().dump() + "\n\n";
                        if (!sink.write(jf.data(), jf.size())) return false;
                    }

                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    return true;   // keep the stream open
                });
        }));
    }

    // ---- Config/stats helpers ---------------------------------------------

    // JSON for a single config entry: current value + schema metadata so the
    // dashboard can render the right control without a second lookup.
    json config_entry_json(const lang::ConfigMeta& m, const std::string& value) {
        return ragger::config_entry_json(m, value);
    }

    // Full config: array of entries in schema (dashboard tab) order.
    json build_config_json() {
        return ragger::build_config_json(config());
    }

    // Server status + table sizes for the top status pane.
    json build_stats_json() {
        json tables = json::object();
        try {
            for (auto& [name, n] : memory.backend()->table_row_counts())
                tables[name] = n;
        } catch (const std::exception& e) {   // S27 (C §4): never silent
            Diskerror::Logger::debug(std::format("stats: table counts failed: {}", e.what()));
        } catch (...) {
            Diskerror::Logger::debug("stats: table counts failed: unknown exception");
        }
        return json{
            {"status",   "running"},
            {"version",  RAGGER_VERSION},
            {"memories", memory.count()},
            {"tables",   tables},
        };
    }

    // Return activity-log lines appended since the CALLER's byte offset
    // (S17, C M6): each /events subscriber owns its offset, so two dashboard
    // tabs each receive every line instead of splitting one shared stream.
    // Best-effort: first read starts at EOF (only NEW activity); a shrunk
    // file means rotation -> reset to 0; capped at the last ~20 lines.
    std::vector<std::string> drain_activity_lines(std::uintmax_t& offset) {
        std::vector<std::string> out;
        const std::string path = config().resolved_log_file_path();
        std::error_code ec;
        auto size = std::filesystem::file_size(path, ec);
        if (ec) return out;
        if (offset == 0 && size > 0) {
            // First read: start at EOF so we only stream NEW activity.
            offset = size;
            return out;
        }
        if (size < offset) offset = 0;  // rotated
        if (size == offset) return out;
        std::ifstream f(path, std::ios::binary);
        if (!f) return out;
        f.seekg(static_cast<std::streamoff>(offset));
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty()) out.push_back(line);
        }
        offset = size;
        // Cap to the last ~20 lines so a burst doesn't flood the client.
        if (out.size() > 20) out.erase(out.begin(), out.end() - 20);
        return out;
    }
};


Server::Server(RaggerMemory& memory,
               const std::string& host,
               int port)
    : pImpl(std::make_unique<Impl>(memory, host, port))
{
}

Server::~Server() = default;

static bool is_port_available(const std::string& host, int port) {
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return false;

    // Allow binding to TIME_WAIT sockets (SO_REUSEADDR, same as the real bind)
    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);

    int result = ::bind(sock, (struct sockaddr*)&addr, sizeof(addr));
    ::close(sock);
    return result == 0;
}

bool Server::run() {
    const auto& cfg = config();
    const bool want_unix = cfg.socket_enabled;
    const bool want_tcp  = cfg.tcp_enabled && !pImpl->host.empty();

    if (want_tcp && !is_port_available(pImpl->host, pImpl->port)) {
        // S18 (C M6): report failure to the caller — std::exit here skipped
        // destructors with three DB connections already open.
        Diskerror::Logger::critical(std::format(lang::ERR_PORT_IN_USE, pImpl->port));
        return false;
    }

    std::string addr;
    if (want_unix && want_tcp) {
        addr = cfg.resolved_socket_path() + " + " + pImpl->host + ":" + std::to_string(pImpl->port);
    } else if (want_unix) {
        addr = cfg.resolved_socket_path();
    } else {
        addr = pImpl->host + ":" + std::to_string(pImpl->port);
    }
    Diskerror::Logger::info(std::format(lang::MSG_SERVER_STARTING, addr));
    if (want_tcp) {
        Diskerror::Logger::info(std::format(lang::MSG_HEALTH_CHECK_TCP,
                                            pImpl->host + ":" + std::to_string(pImpl->port)));
    }
    if (want_unix) {
        Diskerror::Logger::info(std::format(lang::MSG_HEALTH_CHECK_UNIX, cfg.resolved_socket_path()));
    }

    // Write PID file (per-port)
    std::string port_str = std::to_string(pImpl->port);
    fs::create_directories("/tmp/ragger");
    pImpl->pid_file_ = "/tmp/ragger/server-" + port_str + ".pid";
    {
        std::ofstream pf(pImpl->pid_file_);
        if (pf) {
            pf << getpid();
            Diskerror::Logger::info(std::format(lang::MSG_PID_FILE, pImpl->pid_file_));
        }
    }

    // Install signal handlers
    struct sigaction sa{};
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);

    sa.sa_handler = sigusr1_handler;
    sigaction(SIGUSR1, &sa, nullptr);

    sa.sa_handler = sighup_handler;
    sigaction(SIGHUP, &sa, nullptr);


    sa.sa_handler = sigterm_handler;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT,  &sa, nullptr);

    // Start the daemon-resident summarizer (per-turn turn summaries + episode
    // close on idle).
    // Only the HTTP daemon runs this: it keeps the inference + embedder warm
    // and catches up any turns that were captured via MCP while the daemon
    // was down. See SummarizerService doc for the timestamp-linkage rule.
    // S18 (C M6): created and started BEFORE the background threads — the
    // housekeeping timer reads summarizer_.
    pImpl->summarizer_ = std::make_unique<SummarizerService>(
        *pImpl->memory.backend(), [impl = pImpl.get()] { return impl->inference(); });
    pImpl->summarizer_->start();

    // X69: manual compaction runs the summary chain first. build_context
    // (trigger compaction_manual) calls run_session_chain, which runs
    // SummarizerService::run_session_now on the existing worker thread and
    // waits up to manual_compaction_wait_seconds. between_phases runs the
    // embedding backfill (episode candidates need BOTH embeddings); it is
    // bounded by the worker's CancelFlag — embed_tables checks it between
    // rows and throws cancelled_error, which is logged and swallowed: the
    // chain continues and the daemon's housekeeping finishes the rest.
    // (`ragger mcp` never sets this — run_session_chain returns false and
    // build_context proceeds with what exists.)
    pImpl->memory.set_session_chain_runner(
        [impl = pImpl.get()](const std::string& guid) {
            const int wait_s =
                std::max(1, config().manual_compaction_wait_seconds);
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(wait_s);
            auto between_phases = [impl, deadline] {
                CancelFlag cancel{false};
                std::atomic<bool> backfill_done{false};
                std::thread watchdog([&cancel, &backfill_done, deadline] {
                    while (!backfill_done.load() &&
                           std::chrono::steady_clock::now() < deadline)
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    cancel.store(true);   // no-op if the backfill already ended
                });
                try {
                    impl->memory.backfill_embeddings(&cancel);
                } catch (const std::exception& e) {
                    Diskerror::Logger::info(std::format(
                        "manual compaction: embedding backfill stopped early: {}",
                        e.what()));
                }
                backfill_done.store(true);
                watchdog.join();
            };
            return impl->summarizer_->run_session_now(
                guid, std::chrono::seconds(wait_s), std::move(between_phases));
        });

    // Start background threads: the always-on signal poller plus the
    // periodic housekeeping timer (runs every interval + on SIGUSR1).
    pImpl->start_background_threads();

    // Launch each enabled listener on its own thread. listen() blocks until
    // the corresponding Server::stop() is called, so the main thread blocks
    // on whichever listener it runs last (kept on the main thread when only
    // one is enabled). When both run, the TCP listener is moved to a worker
    // and main blocks on the unix listener.
    std::thread tcp_thread;
    auto run_tcp = [this]() {
        Diskerror::Logger::info(std::format(ragger::lang::MSG_BIND_TCP, pImpl->host, std::to_string(pImpl->port)));
        bool ok = pImpl->tcp_svr->listen(pImpl->host, pImpl->port);
        if (!ok) {
            Diskerror::Logger::error(std::format(ragger::lang::ERR_LISTEN_TCP, std::to_string(errno)));
        }
    };
    auto run_unix = [this, &cfg]() {
        std::string sock_path = cfg.resolved_socket_path();
        fs::create_directories(fs::path(sock_path).parent_path());
        std::filesystem::remove(sock_path);  // clear stale socket
        pImpl->unix_svr.set_address_family(AF_UNIX);

        // Chmod the socket 0600 once it appears. httplib::listen blocks,
        // so do this from a short-lived helper thread.
        std::thread chmod_thread([sock_path]() {
            for (int i = 0; i < 50; ++i) {  // up to ~1s
                if (std::filesystem::exists(sock_path)) {
                    ::chmod(sock_path.c_str(), 0600);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            Diskerror::Logger::info(std::format(lang::MSG_UNIX_CHMOD_TIMEOUT, sock_path));
        });
        chmod_thread.detach();

        Diskerror::Logger::info(std::format(lang::MSG_BIND_UNIX_SOCKET, sock_path));
        // NOTE: port must be non-zero even for AF_UNIX. httplib's bind_internal
        // only calls getsockname() when port==0, and that path only handles
        // AF_INET/AF_INET6 — for AF_UNIX it returns UnsupportedAddressFamily
        // AFTER a successful bind, causing listen() to fail silently.
        bool ok = pImpl->unix_svr.listen(sock_path, 80);  // port value ignored for AF_UNIX
        if (!ok) {
            Diskerror::Logger::error(std::format(ragger::lang::ERR_LISTEN_UNIX, sock_path, std::to_string(errno)));
        }
    };

    if (want_unix && want_tcp) {
        tcp_thread = std::thread(run_tcp);
        run_unix();
    } else if (want_unix) {
        run_unix();
    } else {
        run_tcp();
    }

    // If TCP was on its own thread, join it before returning. The listeners
    // were already stopped above (timer loop on shutdown/restart, or
    // Server::stop from a signal) — calling stop() again here races httplib's
    // shutdown (is_running_ still true while svr_sock_ is already invalid) and
    // trips an assert, so we only join.
    if (tcp_thread.joinable()) {
        tcp_thread.join();
    }

    // Cleanup
    if (pImpl->summarizer_) pImpl->summarizer_->stop();
    pImpl->stop_background_threads();
    if (!pImpl->pid_file_.empty()) std::remove(pImpl->pid_file_.c_str());

    // Ran and stopped normally; a pending restart is read by the caller via
    // Server::restart_requested() (S18: false is reserved for start failure).
    return true;
}

bool Server::restart_requested() {
    return g_restart_requested.load(std::memory_order_relaxed);
}

void Server::stop() {
    if (pImpl->summarizer_) pImpl->summarizer_->stop();
    pImpl->stop_background_threads();
    if (pImpl->unix_svr.is_running()) pImpl->unix_svr.stop();
    if (pImpl->tcp_svr && pImpl->tcp_svr->is_running()) pImpl->tcp_svr->stop();
}

} // namespace ragger
