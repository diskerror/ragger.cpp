/**
 * test_message_capture.cpp — X54: POST /message session-title fields,
 * archive-only messages (empty session_guid), rejection logging.
 *
 * One daemon (harness/http_fixture.h) inside the TestEnv scratch base; the
 * archive lives at <base>/history. Log capture swaps the static
 * Diskerror::Logger::function seam (the repo's only log seam, see
 * test_sqlite_backend.cpp T4) — there is no log-capture fixture.
 */
#include "harness/http_fixture.h"

#include "Logger.h"
#include "message_archive.h"
#include "nlohmann_json.hpp"

#include <filesystem>
#include <fstream>
#include <print>
#include <sqlite3.h>
#include <string>
#include <vector>

namespace fs = std::filesystem;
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

/// Minimal read access to the fixture DB (same pattern as test_http.cpp).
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
    std::string text(const std::string& sql) {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(h, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW)
            v = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        return v;
    }
};

/// Total lines across the plain month files of the message archive.
long long archive_line_count() {
    const auto dir = ragger::message_archive_dir();
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return 0;
    long long n = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().extension() != ".jsonl") continue;
        std::ifstream f(e.path());
        std::string line;
        while (std::getline(f, line))
            if (!line.empty()) ++n;
    }
    return n;
}

/// The parsed archive line whose "t" equals `text` (CHECKs exactly one).
json find_archive_line(const std::string& text) {
    const auto dir = ragger::message_archive_dir();
    json found = json();
    int hits = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().extension() != ".jsonl") continue;
        std::ifstream f(e.path());
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty()) continue;
            auto j = json::parse(line, nullptr, /*allow_exceptions=*/false);
            if (!j.is_discarded() && j.value("t", "") == text) { ++hits; found = j; }
        }
    }
    CHECK(hits == 1);
    return found;
}

// ---------------------------------------------------------------------------
// X54 item 1: /message accepts optional session_name/name_source and stores
// them with the same rule /turn uses (get_or_create_session): a non-empty
// name sets sessions.name + name_source; a later message WITHOUT session_name
// leaves the stored title unchanged.
// ---------------------------------------------------------------------------

void x54_session_name_sets_title(HttpFixture& fx) {
    std::println("  x54_session_name_sets_title...");
    const auto r = post_json(fx, "/message", {
        {"role", "user"}, {"text", "hi x54 titled"},
        {"session_guid", "guid-x54-title"},
        {"session_name", "Trip Planning"}, {"name_source", "hermes_title"}});
    CHECK(r.status == 200);
    CHECK(r.body.value("message_id", -1) > 0);
    CHECK(r.body.value("archived", false) == true);
    RawDb db(fx.env.base() + "/http_test.db");
    CHECK(db.text("SELECT name FROM sessions WHERE guid = 'guid-x54-title'")
          == "Trip Planning");
    CHECK(db.text("SELECT name_source FROM sessions WHERE guid = 'guid-x54-title'")
          == "hermes_title");
}

void x54_without_name_title_unchanged(HttpFixture& fx) {
    std::println("  x54_without_name_title_unchanged...");
    const auto r = post_json(fx, "/message", {
        {"role", "assistant"}, {"text", "reply x54 titled"},
        {"session_guid", "guid-x54-title"}});
    CHECK(r.status == 200);
    CHECK(r.body.value("message_id", -1) > 0);
    RawDb db(fx.env.base() + "/http_test.db");
    CHECK(db.text("SELECT name FROM sessions WHERE guid = 'guid-x54-title'")
          == "Trip Planning");
}

// ---------------------------------------------------------------------------
// X54 item 3: validation errors are 400s (never 500).
// ---------------------------------------------------------------------------

void x54_bad_role_400(HttpFixture& fx) {
    std::println("  x54_bad_role_400...");
    const auto r = post_json(fx, "/message", {
        {"role", "system"}, {"text", "nope"}, {"session_guid", "guid-x54-err"}});
    CHECK(r.status == 400);
    CHECK(r.raw.find("role must be") != std::string::npos);
}

void x54_empty_text_400(HttpFixture& fx) {
    std::println("  x54_empty_text_400...");
    const auto r = post_json(fx, "/message", {
        {"role", "user"}, {"text", ""}, {"session_guid", "guid-x54-err"}});
    CHECK(r.status == 400);
    CHECK(r.raw.find("text must not be empty") != std::string::npos);
}

void x54_malformed_json_400(HttpFixture& fx) {
    std::println("  x54_malformed_json_400...");
    const auto r = post_raw(fx, "/message", "{not json at all");
    CHECK(r.status == 400);
}

// ---------------------------------------------------------------------------
// X54 item 3b: every rejection logs one Logger::warn line with the route and
// the reason (never the message text). Capture = swapping the static
// Diskerror::Logger::warn function.
// ---------------------------------------------------------------------------

void x54_rejection_warns(HttpFixture& fx) {
    std::println("  x54_rejection_warns...");
    std::vector<std::string> warns;
    auto saved = Diskerror::Logger::warn;
    Diskerror::Logger::warn = [&](const std::string& m) { warns.push_back(m); };
    const auto r = post_json(fx, "/message", {
        {"role", "system"}, {"text", "secret-text-never-logged"},
        {"session_guid", "guid-x54-warn"}, {"agent", "hermes"}});
    Diskerror::Logger::warn = saved;
    CHECK(r.status == 400);
    std::string hit;
    for (const auto& m : warns)
        if (m.find("/message") != std::string::npos &&
            m.find("role must be") != std::string::npos) hit = m;
    CHECK(!hit.empty());
    CHECK(hit.find("guid-x54-warn") != std::string::npos);
    CHECK(hit.find("hermes") != std::string::npos);
    for (const auto& m : warns)
        CHECK(m.find("secret-text-never-logged") == std::string::npos);
}

// ---------------------------------------------------------------------------
// X54 item 3a: an empty session_guid is archive-only — 200
// {"message_id": null, "archived": true}, exactly one new archive line with
// an empty "s", and ZERO new rows in messages/sessions/turns. A following
// message WITH a session id still stages and assembles normally.
// ---------------------------------------------------------------------------

void x54_empty_guid_archived_only(HttpFixture& fx) {
    std::println("  x54_empty_guid_archived_only...");
    RawDb db(fx.env.base() + "/http_test.db");
    const long long msgs_before = db.scalar("SELECT COUNT(*) FROM messages");
    const long long sess_before = db.scalar("SELECT COUNT(*) FROM sessions");
    const long long turns_before = db.scalar("SELECT COUNT(*) FROM turns");
    const long long arch_before = archive_line_count();

    const auto r = post_json(fx, "/message", {
        {"role", "user"}, {"text", "orphan x54 line"}, {"session_guid", ""}});
    CHECK(r.status == 200);
    CHECK(r.body.contains("message_id"));
    CHECK(r.body["message_id"].is_null());
    CHECK(r.body.value("archived", false) == true);

    CHECK(archive_line_count() == arch_before + 1);
    const auto line = find_archive_line("orphan x54 line");
    CHECK(line.value("s", "unset") == "");
    CHECK(line.value("p", "") == "user");

    CHECK(db.scalar("SELECT COUNT(*) FROM messages") == msgs_before);
    CHECK(db.scalar("SELECT COUNT(*) FROM sessions") == sess_before);
    CHECK(db.scalar("SELECT COUNT(*) FROM turns") == turns_before);

    // A following message WITH a session id still stages normally.
    const auto r2 = post_json(fx, "/message", {
        {"role", "user"}, {"text", "after orphan x54"},
        {"session_guid", "guid-x54-after"}});
    CHECK(r2.status == 200);
    CHECK(r2.body.value("message_id", -1) > 0);
    CHECK(r2.body.value("archived", false) == true);
    CHECK(db.scalar("SELECT COUNT(*) FROM messages") == msgs_before + 1);
    CHECK(db.scalar("SELECT COUNT(*) FROM sessions WHERE guid = 'guid-x54-after'") == 1);
}

} // namespace

int main() {
    std::println("Running X54 message-capture tests:");
    HttpFixture fx("x54msg");
    CHECK(fx.ready);

    x54_session_name_sets_title(fx);
    x54_without_name_title_unchanged(fx);
    x54_bad_role_400(fx);
    x54_empty_text_400(fx);
    x54_malformed_json_400(fx);
    x54_rejection_warns(fx);
    x54_empty_guid_archived_only(fx);

    std::println("All X54 message-capture tests passed");
    return 0;
}
