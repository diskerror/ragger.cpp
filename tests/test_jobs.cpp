/**
 * test_jobs.cpp — LR S91: the daemon's maintenance jobs runner (D4, D-6).
 *
 * One daemon (harness/http_fixture.h) with its inference endpoint pointed at
 * a local stub BEFORE the Server is constructed (the fixture's after_env
 * hook), so the backfill jobs can run. The stub has three modes: reject
 * (HTTP 500 — the default, so the daemon's summarizer catch-up fails exactly
 * like it does with no endpoint configured), fast (immediate valid reply),
 * and slow (sleeps, the latch that keeps a job `running` long enough to
 * probe GET /jobs, the 409, and cancel).
 *
 * Pinned here (step contract): unknown job -> 400; dry-run jobs report
 * counts and write nothing; single-flight 409; cancel between batches leaves
 * a consistent DB and the rerun completes the rest; a rerun after completion
 * selects 0; a failing job ends `failed` with the message; the SSE /events
 * stream carries `job` frames with growing `done`; daemon shutdown while a
 * job runs cancels and joins (fixture destruction returns; the DB is
 * consistent).
 */
#include "harness/http_fixture.h"

#include "inference.h"
#include "jobs.h"
#include "nlohmann_json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <print>
#include <sqlite3.h>
#include <string>
#include <thread>
#include <vector>

using nlohmann::json;
using ragger_test::HttpFixture;

namespace {

// ---------------------------------------------------------------------------
// stub inference endpoint (bf_stub shape + latch modes)
// ---------------------------------------------------------------------------

struct job_stub {
    int ls = -1;
    int port = 0;
    std::atomic<bool> running{true};
    std::atomic<int> calls{0};
    // 0 = reject (500), 1 = fast 200, 2 = slow 200 (sleep slow_ms first)
    std::atomic<int> mode{0};
    std::atomic<int> slow_ms{1500};
    std::string reply = "when asked about the thing";
    std::thread srv;

    job_stub() {
        ls = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(ls >= 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        CHECK(::listen(ls, 8) == 0);
        socklen_t len = sizeof a;
        ::getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        srv = std::thread([this] {
            while (running.load()) {
                int c = ::accept(ls, nullptr, nullptr);
                if (c < 0) break;
                std::string req;
                char buf[8192];
                size_t hdr_end = std::string::npos;
                long long cl = -1;
                while (true) {
                    ssize_t n = ::recv(c, buf, sizeof buf, 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                    if (hdr_end == std::string::npos) {
                        hdr_end = req.find("\r\n\r\n");
                        if (hdr_end != std::string::npos) {
                            std::string head = req.substr(0, hdr_end);
                            for (auto& ch : head) ch = static_cast<char>(::tolower(ch));
                            auto p = head.find("content-length:");
                            if (p != std::string::npos)
                                cl = std::stoll(head.substr(p + 15));
                        }
                    }
                    if (cl >= 0 && req.size() >= hdr_end + 4 + static_cast<size_t>(cl))
                        break;
                }
                bool is_chat = false;
                if (cl >= 0) {
                    const std::string body = req.substr(hdr_end + 4, static_cast<size_t>(cl));
                    if (body.find("\"messages\"") != std::string::npos) {
                        ++calls;
                        is_chat = true;
                    }
                }
                if (!is_chat || mode.load() == 0) {
                    const std::string out = R"({"error":"stub refuses"})";
                    const std::string resp =
                        "HTTP/1.1 500 Internal Server Error\r\n"
                        "Content-Type: application/json\r\nContent-Length: " +
                        std::to_string(out.size()) +
                        "\r\nConnection: close\r\n\r\n" + out;
                    ::send(c, resp.data(), resp.size(), 0);
                    ::close(c);
                    continue;
                }
                if (mode.load() == 2) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(slow_ms.load()));
                }
                const std::string out =
                    R"({"choices":[{"message":{"content":")" + reply + R"("}}]})";
                const std::string resp =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                    "Content-Length: " + std::to_string(out.size()) +
                    "\r\nConnection: close\r\n\r\n" + out;
                ::send(c, resp.data(), resp.size(), 0);
                ::close(c);
            }
        });
    }
    ~job_stub() {
        running.store(false);
        ::close(ls);
        if (srv.joinable()) srv.join();
    }
};

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

template <typename F>
bool poll_until(F fn, int timeout_ms, int step_ms = 100) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (fn()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
    }
    return false;
}

json get_jobs(HttpFixture& fx) {
    auto r = fx.client.get(fx.url("/jobs"), fx.auth());
    CHECK(r.ok());
    CHECK(r.status == 200);
    return json::parse(r.body);
}

/// The finished job's state from GET /jobs ("" when there is none yet).
std::string last_state(HttpFixture& fx) {
    auto j = get_jobs(fx);
    return j["last"].is_null() ? "" : j["last"]["state"].get<std::string>();
}

/// Wait for the job `name` to finish in state `state` (matches the name so a
/// second job never passes on the first job's `last`).
bool wait_last(HttpFixture& fx, const std::string& name,
               const std::string& state, int timeout_ms = 10000) {
    return poll_until([&] {
        auto j = get_jobs(fx);
        return !j["last"].is_null() &&
               j["last"]["name"].get<std::string>() == name &&
               j["last"]["state"].get<std::string>() == state;
    }, timeout_ms);
}

/// The finished job's message ("" when there is none yet).
std::string last_message(HttpFixture& fx) {
    auto j = get_jobs(fx);
    return j["last"].is_null() ? "" : j["last"]["message"].get<std::string>();
}

long post_job(HttpFixture& fx, const std::string& name, bool dry_run = false) {
    json body = json{{"dry_run", dry_run}};
    auto r = fx.client.post(fx.url("/jobs/" + name), body.dump(), fx.auth());
    return r.status;
}

/// Seed a trigger-less decision. `/decision` (store_knowledge) requires a
/// trigger, and X19 removed the `/store category=decision` path too, so the
/// back-fill's input rows come from the legacy backend wrapper the importers
/// use: knowledge kind='decision' with trigger NULL. Embedding is deferred —
/// the back-fill selects on the trigger, not on the vector.
long seed_decision(HttpFixture& fx, const std::string& text) {
    const int id = fx.mem->store_decision(text, "current", "", "",
                                         /*defer_embedding=*/true);
    CHECK(id > 0);
    return id;
}

int triggers_set(sqlite3* db) {
    sqlite3_stmt* st = nullptr;
    CHECK(sqlite3_prepare_v2(
        db, "SELECT COUNT(*) FROM knowledge WHERE kind IN ('decision','insight')"
            " AND trigger IS NOT NULL AND trigger != ''",
        -1, &st, nullptr) == SQLITE_OK);
    int n = -1;
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return n;
}

// ---------------------------------------------------------------------------
// SSE reader: collects `event: job` frames from /events on its own client.
// ---------------------------------------------------------------------------

struct sse_reader {
    std::thread th;
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::vector<json> job_frames;   // parsed data of every `job` event

    void start(const std::string& url, const std::vector<std::string>& headers) {
        th = std::thread([this, url, headers] {
            ragger::util::HttpClient http;
            std::string buf;
            http.stream(url, headers,
                        [this, &buf](std::string_view chunk) {
                            if (stop.load()) return false;
                            buf.append(chunk);
                            // SSE frames are separated by a blank line.
                            size_t pos;
                            while ((pos = buf.find("\n\n")) != std::string::npos) {
                                const std::string frame = buf.substr(0, pos);
                                buf.erase(0, pos + 2);
                                const std::string ev = "event: job\ndata: ";
                                if (frame.rfind(ev, 0) == 0) {
                                    auto j = json::parse(frame.substr(ev.size()),
                                                         nullptr, false);
                                    if (!j.is_discarded()) {
                                        std::lock_guard<std::mutex> lk(mu);
                                        job_frames.push_back(std::move(j));
                                    }
                                }
                            }
                            return true;
                        },
                        120);
        });
    }
    void stop_and_join() {
        stop.store(true);
        if (th.joinable()) th.join();
    }
    size_t count() {
        std::lock_guard<std::mutex> lk(mu);
        return job_frames.size();
    }
    int max_done() {
        std::lock_guard<std::mutex> lk(mu);
        int m = 0;
        for (const auto& j : job_frames) {
            const auto& job = !j["current"].is_null() ? j["current"] : j["last"];
            if (job.is_null()) continue;
            m = std::max(m, job["done"].get<int>());
        }
        return m;
    }
};

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

void t_jobs_unknown(HttpFixture& fx) {
    CHECK(post_job(fx, "bogus") == 400);
    // re-embed is deliberately NOT a job (rule 17: Reid runs it).
    CHECK(post_job(fx, "re-embed") == 400);
    // No job ever started: nothing current, nothing last.
    auto j = get_jobs(fx);
    CHECK(j["current"].is_null());
    CHECK(j["last"].is_null());
}

// X6 (M7): POST /jobs/<name> body validation — one test per row of the
// step's table. Empty body and `{}` start a real job (dry_run=false);
// {"dry_run":true} starts a dry run; unknown extra keys are ignored
// (unchanged). A body that is not a JSON object, and an object whose
// `dry_run` is present but not boolean, is a 400 BEFORE anything starts:
// GET /jobs must show nothing queued/running afterwards.
void t_jobs_body_validation(HttpFixture& fx) {
    auto x6_post = [&](const std::string& body) {
        return fx.client.post(fx.url("/jobs/reindex"), body, fx.auth());
    };
    // `current` is only set while queued/running (jobs.h), so a null
    // `current` proves no job started.
    auto x6_idle = [&fx] { return get_jobs(fx)["current"].is_null(); };
    // Wait for the started reindex to finish. wait_last() alone cannot tell
    // two consecutive same-name jobs apart (`last` still holds the previous
    // job's `done` while the new one runs), so also require `current` to be
    // cleared — start() sets it synchronously before returning 202.
    auto x6_wait_done = [&fx] {
        CHECK(poll_until([&] {
            auto j = get_jobs(fx);
            return j["current"].is_null() && !j["last"].is_null() &&
                   j["last"]["name"] == "reindex" &&
                   j["last"]["state"] == "done";
        }, 10000));
    };

    // "" -> 202, a real job starts (dry_run defaults to false).
    {
        auto r = x6_post("");
        CHECK(r.status == 202);
        CHECK(json::parse(r.body)["dry_run"].get<bool>() == false);
    }
    x6_wait_done();

    // "{}" -> 202, a real job starts.
    {
        auto r = x6_post("{}");
        CHECK(r.status == 202);
        CHECK(json::parse(r.body)["dry_run"].get<bool>() == false);
    }
    x6_wait_done();

    // {"dry_run":true} -> 202, dry run.
    {
        auto r = x6_post(R"({"dry_run":true})");
        CHECK(r.status == 202);
        CHECK(json::parse(r.body)["dry_run"].get<bool>() == true);
    }
    x6_wait_done();

    // Unknown extra keys are ignored (unchanged contract).
    {
        auto r = x6_post(R"({"unknown_key":42})");
        CHECK(r.status == 202);
    }
    x6_wait_done();

    // The 400 rows: status, exact message, and nothing started.
    struct x6_bad { const char* body; const char* msg; };
    for (const x6_bad& bad : {
             x6_bad{R"({"dry_run":"yes"})", "ERROR: dry_run must be a boolean"},
             x6_bad{R"({"dry_run":1})", "ERROR: dry_run must be a boolean"},
             x6_bad{"[1]", "ERROR: body must be a JSON object"},
             x6_bad{"not json", "ERROR: body must be a JSON object"},
             x6_bad{"null", "ERROR: body must be a JSON object"}}) {
        auto r = x6_post(bad.body);
        if (r.status != 400 || r.body != bad.msg) {
            std::println(stderr, "DIAG x6 body '{}' -> status {} body '{}'",
                         bad.body, r.status, r.body);
            CHECK(false);
        }
        CHECK(x6_idle());
    }
}

void t_jobs_dry_runs(HttpFixture& fx) {
    CHECK(post_job(fx, "reindex", true) == 202);
    CHECK(wait_last(fx, "reindex", "done"));
    CHECK(last_message(fx).find("would reindex") != std::string::npos);

    CHECK(post_job(fx, "housekeeping", true) == 202);
    CHECK(wait_last(fx, "housekeeping", "done"));
    CHECK(last_message(fx).find("unsummarized") != std::string::npos);
}

void t_jobs_cancel_and_rerun(HttpFixture& fx, job_stub& stub, sqlite3* db,
                             sse_reader& sse) {
    seed_decision(fx, "The deployment target for the widget service is the beelink box.");
    seed_decision(fx, "Backups of the memories database run weekly to the external drive.");
    const int before = triggers_set(db);

    stub.mode.store(2);            // slow: each model call sleeps
    stub.slow_ms.store(1200);
    CHECK(post_job(fx, "backfill:triggers") == 202);

    // Running: observable via GET /jobs.
    if (!poll_until([&] {
            auto j = get_jobs(fx);
            return !j["current"].is_null() &&
                   j["current"]["state"].get<std::string>() != "queued";
        }, 3000)) {
        std::println(stderr, "DIAG jobs after 3s: {}", get_jobs(fx).dump());
        CHECK(false);
    }

    // Single-flight: a second start is refused while one runs.
    CHECK(post_job(fx, "backfill:triggers") == 409);

    // Cancel between batches: the first row completes (it was already in
    // flight), the second is never started.
    {
        auto r = fx.client.post(fx.url("/jobs/cancel"), "{}", fx.auth());
        CHECK(r.status == 200);
    }
    CHECK(wait_last(fx, "backfill:triggers", "cancelled"));

    const auto msg = last_message(fx);
    if (msg.find("1 applied") == std::string::npos) {
        std::println(stderr, "DIAG cancel msg: {} (stub calls: {})", msg,
                     stub.calls.load());
        CHECK(false);
    }
    // Consistent partial run: exactly one of the two rows gained a trigger.
    CHECK(triggers_set(db) == before + 1);

    // Rerun finishes the rest, and a rerun after completion selects 0.
    stub.mode.store(1);
    CHECK(post_job(fx, "backfill:triggers") == 202);
    CHECK(wait_last(fx, "backfill:triggers", "done"));
    CHECK(last_message(fx).find("1 applied") != std::string::npos);
    CHECK(triggers_set(db) == before + 2);

    CHECK(post_job(fx, "backfill:triggers") == 202);
    CHECK(wait_last(fx, "backfill:triggers", "done"));
    CHECK(last_message(fx).find("0 candidate") != std::string::npos);

    // The SSE stream carried job frames with growing `done` throughout.
    // The /events provider polls every 2 s, so wait for its frames rather
    // than assuming they landed mid-test.
    CHECK(poll_until([&] { return sse.count() >= 1 && sse.max_done() >= 1; },
                     15000));
}

void t_jobs_failed(HttpFixture& fx, job_stub& stub) {
    seed_decision(fx, "The summarizer prompt keeps decisions, names and dates from the span.");
    stub.mode.store(0);            // every model call fails
    CHECK(post_job(fx, "backfill:triggers") == 202);
    CHECK(wait_last(fx, "backfill:triggers", "failed"));
    CHECK(last_message(fx).find("1 failed") != std::string::npos);
}

// ---------------------------------------------------------------------------
// X76: the `backup` job (daemon verb behind the Dashboard 'Backup now' button)
// ---------------------------------------------------------------------------

void x76_known_job_includes_backup() {
    CHECK(ragger::JobRunner::known_job("backup"));
}

// Negative route check: only the exact name is a known job.
void x76_jobs_backup_unknown_route_rejected() {
    CHECK(!ragger::JobRunner::known_job("backup-now"));
}

/// Wait for the backup job to finish: `current` cleared (start() sets it
/// synchronously, so a running job is never mistaken for the previous
/// finished one — the x6 pattern) and `last` = backup/done.
bool x76_wait_backup_done(HttpFixture& fx, int timeout_ms = 15000) {
    return poll_until([&] {
        auto j = get_jobs(fx);
        return j["current"].is_null() && !j["last"].is_null() &&
               j["last"]["name"] == "backup" && j["last"]["state"] == "done";
    }, timeout_ms);
}

void x76_jobs_backup_runs_to_done(HttpFixture& fx) {
    CHECK(post_job(fx, "backup") == 202);
    if (!x76_wait_backup_done(fx)) {
        std::println(stderr, "DIAG x76 backup jobs state: {}", get_jobs(fx).dump());
        CHECK(false);
    }
    const auto msg = last_message(fx);
    CHECK(msg.rfind("wrote ", 0) == 0);
    // "wrote <db_path> (<bytes> bytes), closed N session(s)[, history: ...]"
    const auto sp = msg.find(' ', 6);
    CHECK(sp != std::string::npos);
    const std::string db_path = msg.substr(6, sp - 6);
    CHECK(!db_path.empty());
    CHECK(std::filesystem::exists(db_path));
    std::error_code ec;
    std::filesystem::remove(db_path, ec);
    std::filesystem::path tar(db_path);
    tar.replace_extension(".history.tar.gz");   // if the tarball ran
    std::filesystem::remove(tar, ec);
}

void x76_jobs_backup_dry_run_noop(HttpFixture& fx) {
    // Snapshot the scratch base: the dry run must create no new file.
    std::vector<std::string> before;
    for (const auto& e : std::filesystem::directory_iterator(fx.env.base()))
        before.push_back(e.path().filename().string());
    CHECK(post_job(fx, "backup", true) == 202);
    CHECK(x76_wait_backup_done(fx));
    CHECK(last_message(fx).find("does nothing") != std::string::npos);
    for (const auto& e : std::filesystem::directory_iterator(fx.env.base()))
        CHECK(std::find(before.begin(), before.end(),
                        e.path().filename().string()) != before.end());
}

} // namespace

int main() {
    using namespace ragger_test;

    // The stub exists before the daemon so its port can go into the config
    // the Server reads at startup (init_inference).
    job_stub stub;

    auto fx = std::make_unique<HttpFixture>("jobs", [&stub] {
        // Inference endpoint -> the stub. Until a test arms the stub it
        // answers 500, so the daemon's summarizer behaves exactly as it
        // does today with an unreachable endpoint (no new writes race the
        // tests).
        bool ok = ragger::update_config([&stub](ragger::Config& c) {
            c.inference_api_url =
                "http://127.0.0.1:" + std::to_string(stub.port) + "/v1";
            c.inference_model = "stub-model";
            // The scratch base inherits the developer's live
            // inference_endpoints (TestEnv captures them before the
            // override): drop them so EVERY model — including the
            // summarizer model — resolves to the stub, not localhost:1234.
            c.inference_endpoints.clear();
            c.summarizer_api_url.clear();
            c.summarizer_model = "stub-model";
            return true;
        });
        CHECK(ok);
        // Silence the housekeeping timer: its catch-up must never race the
        // job tests.
        auto r = ragger::set_config_persisted("housekeeping_interval", "0");
        CHECK(r.has_value());
    });
    CHECK(fx->ready);
    std::println("Running job-runner tests against 127.0.0.1:{}:", fx->port);

    sqlite3* db = nullptr;
    CHECK(sqlite3_open((fx->env.base() + "/http_test.db").c_str(), &db) == SQLITE_OK);

    sse_reader sse;
    sse.start(fx->url("/events"), {ragger::util::bearer_header(fx->token)});

    t_jobs_unknown(*fx);
    t_jobs_body_validation(*fx);
    t_jobs_dry_runs(*fx);
    // X76: the backup job.
    x76_known_job_includes_backup();
    x76_jobs_backup_unknown_route_rejected();
    x76_jobs_backup_runs_to_done(*fx);
    x76_jobs_backup_dry_run_noop(*fx);
    t_jobs_cancel_and_rerun(*fx, stub, db, sse);
    t_jobs_failed(*fx, stub);

    sse.stop_and_join();
    sqlite3_close(db);

    // Daemon shutdown while a job runs (LAST: destroys the fixture). The
    // worker is blocked in a slow model call; stop() -> run() returns ->
    // stop_background_threads cancels and joins it. Two pins:
    //  * the destructor returning at all = the worker was joined (a hung
    //    worker would hang this process and fail the CTest timeout);
    //  * the elapsed time < two slow calls = the cancel was observed at the
    //    batch boundary — the second candidate was never started (the DB
    //    consistency of a cancelled backfill is pinned by the cancel test).
    seed_decision(*fx, "Reindex rebuilds the text index for every registered text table.");
    stub.mode.store(2);
    stub.slow_ms.store(2500);
    CHECK(post_job(*fx, "backfill:triggers") == 202);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // running
    const auto t0 = std::chrono::steady_clock::now();
    fx.reset();   // stop + join (waits out the in-flight call, then cancels)
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    CHECK(elapsed < 4500);   // one slow call (2500) + slack, not two (5000)

    std::println("test_jobs: all passed");
    return 0;
}
