/**
 * SummarizerService — daemon-resident turn-summary + episode-close worker.
 *
 * Lifecycle is owned by the HTTP server. When the daemon is up, this
 * service keeps the inference + embedder warm; turns captured over HTTP or
 * MCP that lack a turn summary get one shortly after capture, and sessions
 * whose latest turn is older than `episode_idle_minutes` get their open
 * episode closed. When the daemon is *not* running, MCP-mode capture still
 * writes the raw turn (see `ragger::capture_turn`) and this service catches
 * up the moment the daemon next starts.
 *
 * Linkage rule: a turn summary row inherits the source turn's timestamp, so the
 * (session_id, timestamp) pair is the (turn → summary) join — no FK column
 * is needed, and rebuilding embeddings under a new model preserves the
 * link. See `StorageBackend::unsummarized_turns()`.
 *
 * Fallback: when the inference endpoint is unreachable, the turn simply
 * stays unsummarized and the next catch-up pass retries it (db 0.17: the
 * old `draft`-tagged heuristic path is gone — nothing ever wrote drafts
 * anymore, and the rollup layers they fed were removed).
 */
#pragma once

#include "backoff.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ragger {

class StorageBackend;
class InferenceClient;

class SummarizerService {
public:
    /// inference_provider is called ONCE per job (never cached across
    /// jobs): the daemon may replace the inference client on SIGHUP, and
    /// a job must hold the client it started with (shared_ptr) for its
    /// whole duration so a mid-job reload cannot free it. A null return
    /// means "no inference", same semantics as the old raw pointer.
    SummarizerService(StorageBackend& backend,
                      std::function<std::shared_ptr<InferenceClient>()> inference_provider);
    ~SummarizerService();

    /// Start worker + pause-timer threads. Enqueues the catch-up scan
    /// (un-summarized turns + ready-to-close episodes) before returning.
    /// Safe to call once.
    void start();

    /// Signal shutdown, wake worker, join threads. Safe to call multiple
    /// times; idempotent.
    void stop();

    /// Enqueue a summarization for a turn that just landed. Called
    /// from the capture path after the row commits. Non-blocking; safe to
    /// call from request handlers.
    void enqueue_turn(int turn_id,
                      const std::string& user_text,
                      const std::string& assistant_text,
                      const std::string& model_name,
                      const std::string& session_guid,
                      const std::string& source_timestamp);

    /// One-shot scan: enqueue every un-summarized turn (newest first) and
    /// any session with an idle open episode. Called by start(), by the
    /// pause timer, and by the housekeeping pass (SIGUSR1).
    void enqueue_catch_up();

    /// X55: queue one EpisodeClose job for `guid`, built exactly as the
    /// idle-scan pass in enqueue_catch_up() does. Deduped: if an
    /// EpisodeClose job for the same guid is already queued, push nothing.
    /// Returns true when this call pushed the job, false when suppressed
    /// (already queued) or on an empty guid. Not gated on running_ — a job
    /// queued before start() runs on the first worker pass.
    bool enqueue_episode_close(const std::string& guid);

    /// X69: run the summary chain for ONE session now and wait — used by
    /// manual compaction (build_context trigger `compaction_manual`) so
    /// the context is built over fresh summaries/episodes instead of
    /// whatever the idle passes happened to leave behind. Runs on the
    /// existing worker thread (keeps the single-worker invariant):
    ///  - Not started / stopping / empty guid -> false immediately.
    ///  - Phase 1: push to the FRONT of the queue, oldest first, a
    ///    TurnSummary job for every unsummarized turn of this session
    ///    (non-empty assistant text — the same skip the catch-up uses;
    ///    selection = the existing unsummarized_turns() read filtered to
    ///    the session) and a TurnSummaryRefresh job for every stale
    ///    summary of this session (the same selection rule the catch-up
    ///    uses — stale_turn_summary_candidates(), rows already in an
    ///    episode excluded, those are EpisodeRegen's job — filtered to
    ///    the session), then a Barrier job the worker signals. Wait on it
    ///    up to the remaining time.
    ///  - between_phases (if set) runs next — the caller's embedding
    ///    backfill, so episode candidates carry both embeddings.
    ///  - Phase 2: push EpisodeClose(guid) then a Barrier to the front;
    ///    wait up to the remaining time.
    /// Timeout -> false; queued jobs stay queued and run later (duplicates
    /// are harmless: handle_turn_summary's turn_summary_exists() guard and
    /// handle_episode_close's empty-candidates return). Returns true only
    /// when both barriers were reached.
    bool run_session_now(const std::string& guid,
                         std::chrono::milliseconds timeout,
                         std::function<void()> between_phases = {});

    /// Current queue depth (for tests).
    size_t queue_size() const;

private:
    // db 0.17: the session/project rollup and draft job kinds are gone with
    // session/project rollup layers (PHASE5 D.1). X22: TurnSummaryRefresh
    // re-summarizes a turn whose turn-summary row was flagged stale by a merge. X23
    // X23: EpisodeRegen rebuilds an episode — for its stale members, for
    // late turn-summary rows that must be attached to it, or both.
    // X69: Barrier carries a promise the worker fulfils when it reaches
    // the job — run_session_now() waits on it (jobs pushed to the front
    // run ahead of the trickle, so the barrier marks "everything I pushed
    // is done").
    enum class JobKind { TurnSummary, TurnSummaryRefresh, EpisodeClose, EpisodeRegen, Barrier };

    struct Job {
        JobKind     kind;
        int         turn_id      = -1;
        std::string user_text;
        std::string assistant_text;
        std::string model_name;
        std::string session_guid;
        std::string source_timestamp;
        // X22: TurnSummaryRefresh carries one stale candidate (the row to rewrite
        // and the counter observed at selection time).
        int         turn_summary_id = -1;
        int         observed_stale  = 0;
        // X23: EpisodeRegen carries the episode to rebuild plus the
        // late (stranded) turn-summary rows to attach to it. One job per episode per
        // pass: the attach ids are grouped, which is also the pass's dedupe
        // of (episode_id, attach id) — a stale member and a late row in the
        // same episode are ONE job, not two.
        int                    episode_id = -1;
        std::vector<int>       attach_ids;
        // X69: Barrier only — set_value() when the worker reaches the job.
        std::shared_ptr<std::promise<void>> barrier;
    };

    void worker_loop();
    void pause_timer_loop();

    /// Handlers — report through logs/DB state only (S25: void).
    void handle_turn_summary(const Job& j);
    void handle_turn_summary_refresh(const Job& j); // X22: rewrite a merged turn's turn summary in place
    void handle_episode_close(const Job& j); // close open episode(s) -> immutable episodes rows
    /// X23: rebuild one episode — refresh its stale members first,
    /// attach its late turn-summary rows, then replace its DERIVED text with the same
    /// rules a segment close uses. Nothing is written when inference fails.
    void handle_episode_regen(const Job& j);

    /// X22: the ONE block that turns {user, assistant} into a turn summary
    /// summary — system-injected blanking, the `user | assistant` source, the
    /// lang::SUMMARY_MIN_WORDS floor copy (no model call), summarize_transcript +
    /// choose_summary. Shared by handle_turn_summary and handle_turn_summary_refresh so both
    /// produce byte-identical text and provenance. Empty text = inference
    /// failed or not configured (the caller decides what that means; poison
    /// accounting stays in handle_turn_summary). `floor_copy` marks the verbatim path
    /// so handle_turn_summary keeps its exact pre-X22 logging.
    struct TurnSummaryText {
        std::string text;
        std::string model;
        std::string source;     // the joined source text (for the floor log)
        bool        floor_copy = false;
    };
    TurnSummaryText make_turn_summary_text(InferenceClient* inf,
                        const std::string& user,
                        const std::string& assistant,
                        const std::string& turn_model_name);

    StorageBackend&  backend_;
    std::function<std::shared_ptr<InferenceClient>()> inference_provider_;

    std::deque<Job>            queue_;
    mutable std::mutex         mutex_;
    // PHASE6 5: only one catch-up scan at a time. enqueue_catch_up is called
    // from the pause timer AND the server housekeeping thread; the queue_
    // guard alone releases the lock before the scans, so both could scan and
    // double-queue. A try_lock miss means the other caller is already doing
    // the work — returning is correct.
    std::mutex                 scan_mu_;
    std::condition_variable    cv_;
    std::atomic<bool>          running_{false};
    std::thread                worker_thread_;
    std::thread                pause_timer_thread_;

    // PHASE6 4: exponential back-off for the poison-abandon reset inside
    // enqueue_catch_up (5 min base, 6 h cap). Guarded by mutex_.
    Backoff reset_backoff_{std::chrono::seconds(300), std::chrono::seconds(21600)};

    // Per-turn failure counter keyed by turn_id (real FK, replaces the old
    // "session_guid\x1F timestamp" compound-string key). Guarded by mutex_.
    // Entries are removed on success or abandonment. NOT persisted (PHASE6 8):
    // a daemon restart gives every failing turn a fresh set of attempts —
    // bounded by reset_backoff_'s wait, not by max_turn_failures alone.
    std::unordered_map<int, int> turn_failures_;

    // S25 (C M10): "no inference endpoint configured" is logged once per
    // service lifetime, not once per skipped job.
    std::once_flag no_inference_warned_;
};

} // namespace ragger
