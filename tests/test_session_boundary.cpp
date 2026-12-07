/**
 * test_session_boundary.cpp — X55: session boundary verb.
 *
 * POST /session/<guid>/boundary closes one session's open message group
 * (assembles its turn ignoring the settle timer, deletes the staged rows)
 * and queues an EpisodeClose job; the MCP tool session_boundary shares the
 * one implementation (RaggerMemory::session_boundary).
 *
 * One daemon (harness/http_fixture.h) inside the TestEnv scratch base. The
 * queue-dedupe check uses a second, NOT-started SummarizerService built on
 * the fixture's backend: enqueue_episode_close must work without a running
 * worker so queue_size() is observable.
 */
#include "harness/http_fixture.h"

#include "Logger.h"
#include "nlohmann_json.hpp"
#include "summarizer_service.h"

#include <fstream>
#include <print>
#include <sqlite3.h>
#include <string>
#include <vector>

using nlohmann::json;
using ragger_test::HttpFixture;

namespace {

/// POST a raw body and return {status, parsed-or-empty, raw}.
struct Reply {
    int status = 0;
    json body = json::object();
    std::string raw;
};

Reply post_raw(HttpFixture& fx, const std::string& path, const std::string& body) {
    auto r = fx.client.post(fx.url(path), body, fx.auth());
    CHECK(r.ok());   // transport-level ok; the HTTP status is asserted by callers
    Reply out;
    out.status = static_cast<int>(r.status);
    out.raw = r.body;
    auto parsed = json::parse(r.body, nullptr, /*allow_exceptions=*/false);
    if (!parsed.is_discarded() && parsed.is_object()) out.body = parsed;
    return out;
}

Reply post_json(HttpFixture& fx, const std::string& path, const json& body) {
    return post_raw(fx, path, body.dump());
}

/// Minimal read access to the fixture DB (same pattern as test_message_capture).
struct RawDb {
    sqlite3* h = nullptr;
    explicit RawDb(const std::string& path) {
        CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
    }
    ~RawDb() { if (h) sqlite3_close(h); }
    RawDb(const RawDb&) = delete;
    RawDb& operator=(const RawDb&) = delete;
    long long scalar(const std::string& sql) {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(h, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    }
};

long long staged_count(RawDb& db, const std::string& guid) {
    return db.scalar("SELECT COUNT(*) FROM messages m JOIN sessions s "
                     "ON m.session_id = s.session_id WHERE s.guid = '" + guid + "'");
}

long long turn_count(RawDb& db, const std::string& guid) {
    return db.scalar("SELECT COUNT(*) FROM turns t JOIN sessions s "
                     "ON t.session_id = s.session_id WHERE s.guid = '" + guid + "'");
}

/// Stage one user + one assistant message for `guid` over HTTP.
void stage_pair(HttpFixture& fx, const std::string& guid, const std::string& tag) {
    const auto r1 = post_json(fx, "/message", {
        {"role", "user"}, {"text", "boundary user " + tag}, {"session_guid", guid}});
    CHECK(r1.status == 200);
    const auto r2 = post_json(fx, "/message", {
        {"role", "assistant"}, {"text", "boundary assistant " + tag},
        {"session_guid", guid}});
    CHECK(r2.status == 200);
}

// ---------------------------------------------------------------------------
// X55 item 1/3: boundary on A assembles A's turn (turn_closed >= 1, staged
// rows deleted) and leaves B's staged rows untouched.
// ---------------------------------------------------------------------------

void x55_boundary_closes_A_leaves_B(HttpFixture& fx) {
    std::println("  x55_boundary_closes_A_leaves_B...");
    stage_pair(fx, "guid-x55-A", "A");
    stage_pair(fx, "guid-x55-B", "B");
    RawDb db(fx.env.base() + "/http_test.db");
    CHECK(staged_count(db, "guid-x55-A") == 2);
    CHECK(staged_count(db, "guid-x55-B") == 2);
    CHECK(turn_count(db, "guid-x55-A") == 0);
    CHECK(turn_count(db, "guid-x55-B") == 0);

    const auto r = post_raw(fx, "/session/guid-x55-A/boundary", "");
    CHECK(r.status == 200);
    CHECK(r.body.value("turn_closed", -1) == 1);
    CHECK(r.body.contains("episode_close_queued"));
    CHECK(r.body.value("episode_close_queued", false) == true);

    CHECK(turn_count(db, "guid-x55-A") == 1);
    CHECK(staged_count(db, "guid-x55-A") == 0);
    CHECK(staged_count(db, "guid-x55-B") == 2);   // untouched
    CHECK(turn_count(db, "guid-x55-B") == 0);
}

// ---------------------------------------------------------------------------
// X55 item 3/5: boundary twice — the second returns turn_closed: 0 (nothing
// open is not an error). The duplicate-job assertion lives in
// x55_no_duplicate_episode_job (the daemon's queue is not observable over
// HTTP).
// ---------------------------------------------------------------------------

void x55_boundary_twice(HttpFixture& fx) {
    std::println("  x55_boundary_twice...");
    const auto r = post_raw(fx, "/session/guid-x55-A/boundary", "");
    CHECK(r.status == 200);
    CHECK(r.body.value("turn_closed", -1) == 0);
}

// ---------------------------------------------------------------------------
// X75/X77: POST /backup with an empty body — all defaults. 200 with the
// result fields of the v2 shape (X77: no history_*; vacuum_ok/vacuum_error
// instead); the gzipped snapshot exists under the fixture base.
// ---------------------------------------------------------------------------

void x77_http_post_backup(HttpFixture& fx) {
    std::println("  x77_http_post_backup...");
    const auto r = post_raw(fx, "/backup", "");
    CHECK(r.status == 200);
    CHECK(r.body.contains("db_path"));
    CHECK(r.body.contains("db_bytes"));
    CHECK(r.body.contains("sessions_closed"));
    CHECK(r.body.contains("vacuum_ok"));
    CHECK(r.body.contains("vacuum_error"));
    // X75's history fields are gone from the payload
    CHECK(!r.body.contains("history_path"));
    CHECK(!r.body.contains("history_bytes"));
    const auto db_path = r.body.value("db_path", std::string());
    CHECK(!db_path.empty());
    std::error_code ec;
    CHECK(std::filesystem::exists(db_path, ec));
    CHECK(r.body.value("db_bytes", int64_t(0)) > 0);
    std::filesystem::remove(db_path, ec);   // keep the scratch base tidy
}

// ---------------------------------------------------------------------------
// X55 item 3: empty guid -> 400 (never 500), and per X54 rule 3b the
// rejection logs one warn line naming the route and the reason.
// ---------------------------------------------------------------------------

void x55_empty_guid_400(HttpFixture& fx) {
    std::println("  x55_empty_guid_400...");
    std::vector<std::string> warns;
    auto saved = Diskerror::Logger::warn;
    Diskerror::Logger::warn = [&](const std::string& m) { warns.push_back(m); };
    const auto r = post_raw(fx, "/session//boundary", "");
    Diskerror::Logger::warn = saved;
    CHECK(r.status == 400);
    bool logged = false;
    for (const auto& m : warns)
        if (m.find("/boundary") != std::string::npos &&
            m.find("must not be empty") != std::string::npos) logged = true;
    CHECK(logged);
}

// ---------------------------------------------------------------------------
// X55 item 1/5: enqueue_episode_close builds the job and does NOT push a
// second job for a guid already queued. Direct call with a NOT-started
// SummarizerService on the fixture's backend, so the queue is observable.
// ---------------------------------------------------------------------------

void x55_no_duplicate_episode_job(HttpFixture& fx) {
    std::println("  x55_no_duplicate_episode_job...");
    stage_pair(fx, "guid-x55-C", "C");
    ragger::SummarizerService svc(*fx.mem->backend(), nullptr);
    CHECK(svc.queue_size() == 0);

    const auto r1 = fx.mem->session_boundary("guid-x55-C", &svc);
    CHECK(r1.value("turn_closed", -1) == 1);
    CHECK(r1.value("episode_close_queued", false) == true);
    CHECK(svc.queue_size() == 1);

    const auto r2 = fx.mem->session_boundary("guid-x55-C", &svc);
    CHECK(r2.value("turn_closed", -1) == 0);
    CHECK(r2.value("episode_close_queued", false) == false);   // deduped
    CHECK(svc.queue_size() == 1);                              // no second job
}

} // namespace

int main() {
    std::println("Running X55 session-boundary tests:");
    HttpFixture fx("x55bnd");
    CHECK(fx.ready);

    x55_boundary_closes_A_leaves_B(fx);
    x55_boundary_twice(fx);
    x55_empty_guid_400(fx);
    x55_no_duplicate_episode_job(fx);
    x77_http_post_backup(fx);

    std::println("All X55 session-boundary tests passed");
    return 0;
}
