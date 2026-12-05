/**
 * X72 tests for the multi-source conversation import: OpenClaw session
 * JSONL, Hermes state.db (SQLite), Gemini CLI chat JSON — parsers,
 * format detection, the shared filter chain, the archive write path
 * (event log: no dedup), and the existing DB dedup (find_turn_fuzzy).
 *
 * Isolation (rule 2 / RULES.md #17): TestEnv first; every path is a
 * fixture under tests/fixtures/import/ (synthetic — never a real
 * transcript) or a scratch file under env.base(). The Hermes reader is
 * only ever pointed at a scratch db built from hermes-sample.sql.
 */
#include "import.h"
#include "import_sources.h"
#include "message_archive.h"
#include "memory.h"

#include "check.h"
#include "nlohmann_json.hpp"
#include "test_env.h"

#include <sqlite3.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <print>
#include <sstream>
#include <string>
#include <vector>

#ifndef X72_FIXTURES_DIR
#define X72_FIXTURES_DIR "tests/fixtures/import"
#endif
#ifndef RAGGER_BIN
#define RAGGER_BIN "ragger"
#endif

namespace fs = std::filesystem;
using namespace ragger;
using json = nlohmann::json;

// --- helpers (x72_ prefix per rule 7) --------------------------------------

static std::string x72_fixture(const std::string& rel) {
    return std::string(X72_FIXTURES_DIR) + "/" + rel;
}

/// Write `content` to a scratch file, returning its path.
static fs::path x72_write(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    CHECK(out.is_open());
    out << content;
    out.close();
    return p;
}

/// Build a scratch Hermes db by applying tests/fixtures/import/hermes-sample.sql.
static fs::path x72_make_hermes_db(const fs::path& db_path) {
    std::ifstream in(x72_fixture("hermes-sample.sql"), std::ios::binary);
    CHECK(in.is_open());
    std::ostringstream ss;
    ss << in.rdbuf();
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.string().c_str(), &db) == SQLITE_OK);
    char* err = nullptr;
    const int rc = sqlite3_exec(db, ss.str().c_str(), nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::fprintf(stderr, "hermes-sample.sql failed: %s\n", err ? err : "?");
        sqlite3_free(err);
    }
    CHECK(rc == SQLITE_OK);
    sqlite3_close(db);
    return db_path;
}

/// Epoch ms for a LOCAL wall-clock instant (store_turn parses a
/// source_timestamp string as local time via resolve_epoch).
static int64_t x72_local_ms(int y, int mon, int d, int h, int mi, int s) {
    std::tm tmv{};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = mon - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_sec = s;
    tmv.tm_isdst = -1;
    const std::time_t t = std::mktime(&tmv);
    CHECK(t != static_cast<std::time_t>(-1));
    return static_cast<int64_t>(t) * 1000;
}

/// main.cpp's to_db_ts (kept in sync verbatim): ISO -> "YYYY-MM-DD HH:MM:SS".
static std::string x72_to_db_ts(std::string s) {
    if (s.empty()) return s;
    for (auto& c : s) if (c == 'T') c = ' ';
    auto cut = s.find_first_of(".Z+");
    if (cut != std::string::npos) s.erase(cut);
    if (s.size() == 10) s += " 00:00:00";
    return s;
}

static std::vector<std::string> x72_lines(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    CHECK(f.is_open());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(f, line)) if (!line.empty()) lines.push_back(line);
    return lines;
}

static int x72_count_turns(const std::string& db_path) {
    sqlite3* db = nullptr;
    CHECK(sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    int n = -1;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM turns", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
    }
    if (st) sqlite3_finalize(st);
    sqlite3_close(db);
    return n;
}

// --- OpenClaw ---------------------------------------------------------------

/// 2-turn session: right turn count, session guid, ms timestamps, ids.
static void x72_openclaw_user_assistant_ok() {
    std::println("  x72_openclaw_user_assistant_ok...");
    const auto turns = parse_openclaw(x72_fixture("openclaw/s-a-two-turn.jsonl"));
    CHECK(turns.size() == 2);
    CHECK(turns[0].session_id == "x72-guid-two-turn");
    CHECK(turns[1].session_id == "x72-guid-two-turn");
    CHECK(turns[0].user_text == "What is the capital of France?");
    CHECK(turns[0].assistant_text == "Paris.");
    CHECK(turns[1].user_text == "And its population?");
    CHECK(turns[1].assistant_text == "About 2.1 million in the city proper.");
    // message.timestamp (ms) wins; canonical ISO carries the ms.
    CHECK(turns[0].timestamp == "2026-02-21T00:42:26.390Z");
    CHECK(turns[1].timestamp == "2026-02-21T00:45:00.000Z");
    CHECK(iso8601_to_epoch_ms(turns[0].timestamp) == 1771634546390LL);
    CHECK(iso8601_to_epoch_ms(turns[1].timestamp) == 1771634700000LL);
    CHECK(turns[0].source_id == "m1" && turns[0].assistant_source_id == "m2");
    CHECK(turns[1].source_id == "m3" && turns[1].assistant_source_id == "m4");
}

/// Assistant content [text, toolCall, thinking, text] -> the two text
/// parts joined with "\n\n" (X73: one reply, two paragraphs); the rest dropped.
static void x72_openclaw_drops_tool_and_thinking_parts() {
    std::println("  x72_openclaw_drops_tool_and_thinking_parts...");
    const auto turns = parse_openclaw(x72_fixture("openclaw/s-b-parts.jsonl"));
    CHECK(turns.size() == 1);
    CHECK(turns[0].assistant_text == "First part.\n\nSecond part.");
    CHECK(turns[0].assistant_text.find("hidden reasoning") == std::string::npos);
    CHECK(turns[0].assistant_text.find("terminal") == std::string::npos);
}

/// A role:toolResult message between two assistant messages never appears.
static void x72_openclaw_drops_toolresult_role() {
    std::println("  x72_openclaw_drops_toolresult_role...");
    const auto turns = parse_openclaw(x72_fixture("openclaw/s-c-toolresult.jsonl"));
    CHECK(turns.size() == 1);
    CHECK(turns[0].assistant_text == "Running now.");
    for (const auto& t : turns) {
        CHECK(t.user_text.find("42 passed") == std::string::npos);
        CHECK(t.assistant_text.find("42 passed") == std::string::npos);
    }
}

/// custom / model_change / reset / compaction lines never affect output.
static void x72_openclaw_drops_non_message_types() {
    std::println("  x72_openclaw_drops_non_message_types...");
    const auto turns = parse_openclaw(x72_fixture("openclaw/s-d-nontypes.jsonl"));
    CHECK(turns.size() == 1);
    CHECK(turns[0].user_text == "Any news?");
    CHECK(turns[0].assistant_text == "None.");
}

/// A bare "/clear" user line drops, and its assistant reply drops with it.
static void x72_openclaw_bare_user_command_drops_next_assistant() {
    std::println("  x72_openclaw_bare_user_command_drops_next_assistant...");
    const auto turns = parse_openclaw(x72_fixture("openclaw/s-e-bare-command.jsonl"));
    CHECK(turns.size() == 1);
    CHECK(turns[0].user_text == "Hello there.");
    CHECK(turns[0].assistant_text == "Hi! How can I help?");
    for (const auto& t : turns) {
        CHECK(t.user_text != "/clear");
        CHECK(t.assistant_text.find("Context cleared") == std::string::npos);
    }
}

/// A Hermes-rendered status preamble (pictograph line + fenced command)
/// is stripped; only the real reply is kept.
static void x72_openclaw_assistant_tool_preamble_stripped() {
    std::println("  x72_openclaw_assistant_tool_preamble_stripped...");
    const auto turns = parse_openclaw(x72_fixture("openclaw/s-f-preamble.jsonl"));
    CHECK(turns.size() == 1);
    CHECK(turns[0].assistant_text == "The notes said the build is green.");
}

/// Default run imports only *.jsonl; --include-deleted also imports
/// *.jsonl.deleted.*.
static void x72_openclaw_include_deleted_flag(const fs::path& base) {
    std::println("  x72_openclaw_include_deleted_flag...");
    const fs::path dir = base / "x72-oc-deleted";
    const std::string live =
        R"({"type":"session","version":3,"id":"x72-live"})" "\n"
        R"({"type":"message","id":"l1","message":{"role":"user","content":"live prompt","timestamp":1771634546390}})" "\n"
        R"({"type":"message","id":"l2","message":{"role":"assistant","content":[{"type":"text","text":"live reply"}],"timestamp":1771634600100}})" "\n";
    const std::string deleted =
        R"({"type":"session","version":3,"id":"x72-deleted"})" "\n"
        R"({"type":"message","id":"d1","message":{"role":"user","content":"deleted prompt","timestamp":1771634546390}})" "\n"
        R"({"type":"message","id":"d2","message":{"role":"assistant","content":[{"type":"text","text":"deleted reply"}],"timestamp":1771634600100}})" "\n";
    x72_write(dir / "a.jsonl", live);
    x72_write(dir / "b.jsonl.deleted.2026-04-01T00-00-00.000Z", deleted);

    const auto def = parse_openclaw(dir.string());
    CHECK(def.size() == 1);
    CHECK(def[0].session_id == "x72-live");

    const auto with_del = parse_openclaw(dir.string(), /*include_deleted=*/true);
    CHECK(with_del.size() == 2);
    CHECK(with_del[0].session_id == "x72-live");
    CHECK(with_del[1].session_id == "x72-deleted");
}

/// c.trajectory.jsonl and d.jsonl.reset.<ts> (plus sessions.json and a
/// .bak) are never read as transcripts.
static void x72_openclaw_skips_trajectory_and_reset(const fs::path& base) {
    std::println("  x72_openclaw_skips_trajectory_and_reset...");
    const fs::path dir = base / "x72-oc-skip";
    const std::string live =
        R"({"type":"session","version":3,"id":"x72-skip-live"})" "\n"
        R"({"type":"message","id":"k1","message":{"role":"user","content":"keep me","timestamp":1771634546390}})" "\n"
        R"({"type":"message","id":"k2","message":{"role":"assistant","content":[{"type":"text","text":"kept"}],"timestamp":1771634600100}})" "\n";
    const std::string noise =
        R"({"type":"session","version":3,"id":"x72-skip-noise"})" "\n"
        R"({"type":"message","id":"z1","message":{"role":"user","content":"MUST-NOT-APPEAR","timestamp":1771634546390}})" "\n";
    x72_write(dir / "live.jsonl", live);
    x72_write(dir / "c.trajectory.jsonl", noise);
    x72_write(dir / "d.jsonl.reset.2026-04-01T00-00-00.000Z", noise);
    x72_write(dir / "sessions.json", R"([{"agentId":"main"}])");
    x72_write(dir / "old.jsonl.bak", noise);

    const auto turns = parse_openclaw(dir.string());
    CHECK(turns.size() == 1);
    CHECK(turns[0].session_id == "x72-skip-live");
    for (const auto& t : turns) {
        CHECK(t.user_text.find("MUST-NOT-APPEAR") == std::string::npos);
        CHECK(t.assistant_text.find("MUST-NOT-APPEAR") == std::string::npos);
    }
}

// --- Hermes -----------------------------------------------------------------

/// Four turns from the sample db; the tool / NULL-content /
/// _compressed_summary rows are absent; the archived+hidden row IS
/// present; agent labels and model come from sessions.
static void x72_hermes_tiny_db(const fs::path& base) {
    std::println("  x72_hermes_tiny_db...");
    const auto db = x72_make_hermes_db(base / "hermes-tiny.db");
    const auto turns = parse_hermes(db.string());
    CHECK(turns.size() == 4);

    // Filtered rows never appear.
    for (const auto& t : turns) {
        CHECK(t.user_text.find("tool output that must not appear") == std::string::npos);
        CHECK(t.assistant_text.find("tool output that must not appear") == std::string::npos);
        CHECK(t.assistant_text.find("synthetic compressed summary") == std::string::npos);
    }
    // The archived+hidden user row imports (Reid: import liberally).
    bool archived_hidden_present = false;
    for (const auto& t : turns)
        if (t.user_text == "Telegram prompt two") archived_hidden_present = true;
    CHECK(archived_hidden_present);

    // Sessions in started_at order: cli first, then telegram.
    CHECK(turns[0].session_id == "x72-sess-cli");
    CHECK(turns[0].agent == "hermes-cli");
    CHECK(turns[0].model == "claude-test-model");
    CHECK(turns[2].session_id == "x72-sess-tg");
    CHECK(turns[2].agent == "hermes-telegram");
    CHECK(turns[2].model == "gemini-test-model");

    // REAL seconds -> ms -> canonical ISO.
    CHECK(turns[0].timestamp == "2026-02-21T00:42:26.500Z");
    CHECK(iso8601_to_epoch_ms(turns[0].timestamp) == 1771634546500LL);
}

/// i = COALESCE(NULLIF(message_uid,''), CAST(id AS TEXT)).
static void x72_hermes_source_id_prefers_message_uid(const fs::path& base) {
    std::println("  x72_hermes_source_id_prefers_message_uid...");
    const auto db = x72_make_hermes_db(base / "hermes-uid.db");
    const auto turns = parse_hermes(db.string());
    CHECK(turns.size() == 4);
    // Row 1 has message_uid='abc'; row 2 has none -> its integer id.
    CHECK(turns[0].source_id == "abc");
    CHECK(turns[0].assistant_source_id == "2");
    // Rows 3/4 have no message_uid -> integer ids as strings.
    CHECK(turns[1].source_id == "3");
    CHECK(turns[1].assistant_source_id == "4");
}

/// The read-only open flags reject a write.
static void x72_hermes_readonly_open_rejects_writes(const fs::path& base) {
    std::println("  x72_hermes_readonly_open_rejects_writes...");
    const auto db_path = x72_make_hermes_db(base / "hermes-ro.db");
    sqlite3* db = nullptr;
    const std::string uri = "file:" + db_path.string() + "?mode=ro&immutable=1";
    CHECK(sqlite3_open_v2(uri.c_str(), &db,
                          SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    const int prc = sqlite3_prepare_v2(
        db, "INSERT INTO messages (session_id, role, content) VALUES ('x','user','nope')",
        -1, &st, nullptr);
    // SQLite rejects the write: either at prepare or at step.
    bool rejected = (prc != SQLITE_OK);
    if (!rejected && st) rejected = (sqlite3_step(st) != SQLITE_DONE);
    CHECK(rejected);
    if (st) sqlite3_finalize(st);
    sqlite3_close_v2(db);
}

// --- Gemini CLI ---------------------------------------------------------------

static void x72_gemini_user_gemini_turns() {
    std::println("  x72_gemini_user_gemini_turns...");
    const auto turns = parse_gemini_cli(
        x72_fixture("gemini/chats/session-2026-02-21T00-42-26-x72aaa.json"));
    CHECK(turns.size() == 2);
    CHECK(turns[0].session_id == "x72-gemini-two-turn");
    CHECK(turns[0].user_text == "Explain RAG in one line.");
    CHECK(turns[0].assistant_text ==
          "Retrieval-augmented generation: fetch relevant text, then answer from it.");
    CHECK(turns[0].source_id == "g1" && turns[0].assistant_source_id == "g2");
    CHECK(turns[1].source_id == "g3" && turns[1].assistant_source_id == "g4");
    CHECK(turns[0].timestamp == "2026-02-21T00:42:26.390Z");
    CHECK(iso8601_to_epoch_ms(turns[0].timestamp) == 1771634546390LL);
    CHECK(iso8601_to_epoch_ms(turns[1].timestamp) == 1771634700000LL);
    CHECK(turns[0].agent == "gemini-cli");
}

static void x72_gemini_drops_info_and_tool() {
    std::println("  x72_gemini_drops_info_and_tool...");
    const auto turns = parse_gemini_cli(
        x72_fixture("gemini/chats/session-2026-02-21T01-00-00-x72bbb.json"));
    CHECK(turns.size() == 1);
    CHECK(turns[0].user_text == "Check the disk.");
    CHECK(turns[0].assistant_text == "Plenty of space left.");
    for (const auto& t : turns) {
        CHECK(t.user_text.find("Session started") == std::string::npos);
        CHECK(t.assistant_text.find("df -h") == std::string::npos);
    }
}

static void x72_gemini_empty_content_dropped() {
    std::println("  x72_gemini_empty_content_dropped...");
    const auto turns = parse_gemini_cli(
        x72_fixture("gemini/chats/session-2026-02-21T02-00-00-x72ccc.json"));
    // The empty gemini message is dropped; the prompt survives as a
    // user-only turn, and no assistant text was invented for it.
    CHECK(turns.size() == 1);
    CHECK(turns[0].user_text == "Just a tool call, no reply text.");
    CHECK(turns[0].assistant_text.empty());
    CHECK(turns[0].assistant_source_id.empty());
}

// --- Dispatcher / detection ---------------------------------------------------

static void x72_detect_openclaw_dir() {
    std::println("  x72_detect_openclaw_dir...");
    CHECK(detect_conversation_format(x72_fixture("openclaw")) ==
          ConversationFormat::OpenClaw);
}

static void x72_detect_openclaw_file() {
    std::println("  x72_detect_openclaw_file...");
    CHECK(detect_conversation_format(x72_fixture("openclaw/s-a-two-turn.jsonl")) ==
          ConversationFormat::OpenClaw);
}

static void x72_detect_hermes_db(const fs::path& base) {
    std::println("  x72_detect_hermes_db...");
    const auto db = x72_make_hermes_db(base / "hermes-detect.db");
    CHECK(detect_conversation_format(db.string()) == ConversationFormat::Hermes);
    // A non-Hermes sqlite file (no sessions table) is not Hermes.
    const fs::path other = base / "not-hermes.db";
    sqlite3* h = nullptr;
    CHECK(sqlite3_open(other.string().c_str(), &h) == SQLITE_OK);
    CHECK(sqlite3_exec(h, "CREATE TABLE turns(turn_id INTEGER PRIMARY KEY);",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(h);
    CHECK(detect_conversation_format(other.string()) != ConversationFormat::Hermes);
}

static void x72_detect_gemini_file() {
    std::println("  x72_detect_gemini_file...");
    CHECK(detect_conversation_format(
              x72_fixture("gemini/chats/session-2026-02-21T00-42-26-x72aaa.json")) ==
          ConversationFormat::GeminiCli);
}

static void x72_detect_gemini_dir() {
    std::println("  x72_detect_gemini_dir...");
    CHECK(detect_conversation_format(x72_fixture("gemini")) ==
          ConversationFormat::GeminiCli);
}

/// No path and no --format is an error (spawned CLI), and the in-process
/// default-path table only answers for the three new formats.
static void x72_default_path_requires_format_when_no_arg(const fs::path& base) {
    std::println("  x72_default_path_requires_format_when_no_arg...");
    CHECK(default_import_path("").empty());
    CHECK(default_import_path("code").empty());
    CHECK(default_import_path("web").empty());
    CHECK(default_import_path("telegram").empty());
    CHECK(default_import_path("openclaw").find("/.openclaw/agents/main/sessions") !=
          std::string::npos);
    CHECK(default_import_path("hermes").find("/.hermes/state.db") != std::string::npos);
    CHECK(default_import_path("gemini_cli").find("/.gemini/tmp") != std::string::npos);

    // The real arg-parse: `ragger import-conversations` with no path and
    // no --format exits non-zero with the guidance message. The child
    // works on a scratch base and an unreachable port — never ~/.ragger.
    const fs::path cli_base = base / "cli-base";
    fs::create_directories(cli_base);
    const std::string cmd = std::string(RAGGER_BIN) + " --ragger-base " +
                            cli_base.string() + " --port 59999 import-conversations 2>&1";
    std::string out;
    FILE* pipe = popen(cmd.c_str(), "r");
    CHECK(pipe != nullptr);
    char buf[4096];
    while (fgets(buf, sizeof(buf), pipe) != nullptr) out += buf;
    const int raw = pclose(pipe);
    const int code = WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
    CHECK(code != 0);
    CHECK(out.find("pass a path, or a format with --format=<openclaw|hermes|gemini_cli>") !=
          std::string::npos);
}

// --- Archive (event log: no dedup) -------------------------------------------

/// One import of a 2-message fixture writes two history lines with the
/// right p/t/s/d/m. The unchanged store_turn archive path carries no
/// per-message host id, so i and a are empty (item 7: write.cpp untouched).
/// Both lines carry the turn's created_at (one row timestamp), converted
/// seconds -> ms.
static void x72_archive_writes_line_per_import(const fs::path& base) {
    std::println("  x72_archive_writes_line_per_import...");
    const auto turns = parse_gemini_cli(
        x72_fixture("gemini/chats/session-2026-02-23T00-00-00-x72ddd.json"));
    CHECK(turns.size() == 1);
    const std::string db_path = (base / "archive1.db").string();
    RaggerMemory mem(db_path);
    const std::string ts = x72_to_db_ts(turns[0].timestamp);
    const fs::path hist = base / "history" / "messages-2026-02.jsonl";
    const size_t before = fs::exists(hist) ? x72_lines(hist).size() : 0;
    mem.store_turn(turns[0].user_text, turns[0].assistant_text,
                   turns[0].source + "-import", /*defer_embedding=*/true,
                   turns[0].session_id, ts);

    const auto lines = x72_lines(hist);
    CHECK(lines.size() == before + 2);
    const json u = json::parse(lines[before]);
    const json a = json::parse(lines[before + 1]);
    CHECK(u["p"] == "user");
    CHECK(u["t"] == "Archive prompt");
    CHECK(u["s"] == "x72-gemini-archive");
    CHECK(u["d"] == x72_local_ms(2026, 2, 23, 0, 0, 0));
    CHECK(u["m"] == "gemini-cli-import");
    CHECK(u["i"] == "");
    CHECK(u["a"] == "");
    CHECK(a["p"] == "agent");
    CHECK(a["t"] == "Archive reply");
    CHECK(a["s"] == "x72-gemini-archive");
    CHECK(a["d"] == x72_local_ms(2026, 2, 23, 0, 0, 0));
}

/// Importing the same fixture twice writes FOUR lines, not two — the
/// archive is an event log; DB dedup is separate.
static void x72_archive_duplicates_on_reimport_ok(const fs::path& base) {
    std::println("  x72_archive_duplicates_on_reimport_ok...");
    const auto turns = parse_gemini_cli(
        x72_fixture("gemini/chats/session-2026-02-23T00-00-00-x72ddd.json"));
    CHECK(turns.size() == 1);
    const std::string db_path = (base / "archive2.db").string();
    RaggerMemory mem(db_path);
    const std::string ts = x72_to_db_ts(turns[0].timestamp);
    const fs::path hist = base / "history" / "messages-2026-02.jsonl";
    const size_t before = fs::exists(hist) ? x72_lines(hist).size() : 0;
    for (int pass = 0; pass < 2; ++pass)
        mem.store_turn(turns[0].user_text, turns[0].assistant_text,
                       turns[0].source + "-import", /*defer_embedding=*/true,
                       turns[0].session_id, ts);

    CHECK(x72_lines(hist).size() == before + 4);
}

// --- DB dedup (existing find_turn_fuzzy + splice path, no new code) ----------

static void x72_db_dedup_via_find_turn_fuzzy(const fs::path& base) {
    std::println("  x72_db_dedup_via_find_turn_fuzzy...");
    const std::string db_path = (base / "dedup.db").string();
    RaggerMemory mem(db_path);
    const std::string ts = "2026-02-23 00:00:00";
    mem.store_turn("Already captured prompt", "Already captured reply",
                   "gemini-cli-import", /*defer_embedding=*/true,
                   "x72-dedup-sess", ts);
    CHECK(x72_count_turns(db_path) == 1);

    // Re-import the same exchange through the loop's dedup calls: the
    // fuzzy match hits, the splice grows nothing, and no second row lands.
    auto hit = mem.find_turn_fuzzy("Already captured prompt", ts, 90, 3600);
    CHECK(hit.has_value());
    const auto sp = mem.splice_turn_text(hit->turn_id, "Already captured prompt",
                                         "Already captured reply", ts, false);
    CHECK(!sp.grew_user);
    CHECK(!sp.grew_assistant);
    CHECK(x72_count_turns(db_path) == 1);
}

// --- Shared filter helper ------------------------------------------------------

static void x72_apply_import_filters_bare_command_chain() {
    std::println("  x72_apply_import_filters_bare_command_chain...");
    std::vector<ImportTurn> turns;
    turns.push_back({"t0", "hello", "hi", "s", "x"});
    turns.push_back({"t1", "/model", "gpt-x selected", "s", "x"});
    turns.push_back({"t2", "next question", "real reply", "s", "x"});
    turns.push_back({"t3", "", "orphan assistant text", "s", "x"});
    turns.push_back({"t4", "preamble?", "\xF0\x9F\x93\x96 Reading notes\nThe answer.",
                     "s", "x"});
    apply_import_filters(turns);
    // t0 kept; t1 dropped as a bare command and its bot reply cleared
    // from t2; t3 dropped (empty user); t4's preamble stripped.
    CHECK(turns.size() == 3);
    CHECK(turns[0].user_text == "hello" && turns[0].assistant_text == "hi");
    CHECK(turns[1].user_text == "next question");
    CHECK(turns[1].assistant_text.empty());
    CHECK(turns[2].user_text == "preamble?");
    CHECK(turns[2].assistant_text == "The answer.");
}

// --- main ---------------------------------------------------------------------

int main() {
    TestEnv env("x72_import_sources");
    const fs::path base = env.base();

    x72_openclaw_user_assistant_ok();
    x72_openclaw_drops_tool_and_thinking_parts();
    x72_openclaw_drops_toolresult_role();
    x72_openclaw_drops_non_message_types();
    x72_openclaw_bare_user_command_drops_next_assistant();
    x72_openclaw_assistant_tool_preamble_stripped();
    x72_openclaw_include_deleted_flag(base);
    x72_openclaw_skips_trajectory_and_reset(base);

    x72_hermes_tiny_db(base);
    x72_hermes_source_id_prefers_message_uid(base);
    x72_hermes_readonly_open_rejects_writes(base);

    x72_gemini_user_gemini_turns();
    x72_gemini_drops_info_and_tool();
    x72_gemini_empty_content_dropped();

    x72_detect_openclaw_dir();
    x72_detect_openclaw_file();
    x72_detect_hermes_db(base);
    x72_detect_gemini_file();
    x72_detect_gemini_dir();
    x72_default_path_requires_format_when_no_arg(base);

    x72_archive_writes_line_per_import(base);
    x72_archive_duplicates_on_reimport_ok(base);
    x72_db_dedup_via_find_turn_fuzzy(base);

    x72_apply_import_filters_bare_command_chain();

    std::println("test_import_sources: all checks passed");
    return 0;
}
