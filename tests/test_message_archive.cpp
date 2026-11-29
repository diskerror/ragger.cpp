/**
 * X45 tests for ragger::MessageArchive (design §5) — append-only JSONL
 * archive, role/party mapping, and the seconds<->milliseconds helpers.
 *
 * Isolation (RULES.md #17 / step rule 2): TestEnv first; every directory is
 * under env.base(). No test may write ~/.ragger.
 */
#include "message_archive.h"

#include "Logger.h"
#include "check.h"
#include "nlohmann_json.hpp"
#include "test_env.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace fs = std::filesystem;
using namespace ragger;

// --- helpers (x45_ prefix per rule 7) --------------------------------------

/// Epoch ms for a LOCAL wall-clock instant, so month-file selection is
/// pinned regardless of the machine's timezone.
static int64_t x45_local_ms(int year, int mon, int day, int hour = 12) {
    std::tm tmv{};
    tmv.tm_year = year - 1900;
    tmv.tm_mon = mon - 1;
    tmv.tm_mday = day;
    tmv.tm_hour = hour;
    tmv.tm_isdst = -1;
    const std::time_t t = std::mktime(&tmv);
    CHECK(t != static_cast<std::time_t>(-1));
    return epoch_ms_from_seconds(static_cast<int64_t>(t));
}

static std::string x45_read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    CHECK(f.is_open());
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/// Split file content into lines; a trailing newline yields no empty line.
static std::vector<std::string> x45_lines(const fs::path& p) {
    std::vector<std::string> lines;
    std::istringstream in(x45_read(p));
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    return lines;
}

static ArchiveMessage x45_msg(std::string party, std::string text, int64_t d_ms) {
    ArchiveMessage m;
    m.party = std::move(party);
    m.text = std::move(text);
    m.model = "gpt-test";
    m.session_guid = "20261126_102529_ca3a189d";
    m.d_ms = d_ms;
    m.agent = "Hermes CLI";
    m.r = 0;
    m.source_id = "42280";
    return m;
}

// --- cases ------------------------------------------------------------------

/// Append one message: file YYYY-MM.jsonl exists with exactly one line;
/// parsing it yields all eight keys, in contract order, with the values given.
static void x45_append_one(const fs::path& base) {
    const fs::path dir = base / "append_one" / "messages";
    MessageArchive ar(dir);
    const int64_t d = x45_local_ms(2026, 3, 10);
    CHECK(ar.append(x45_msg("user", "hello world", d)));

    const fs::path file = dir / "2026-03.jsonl";
    CHECK(fs::exists(file));
    const auto lines = x45_lines(file);
    CHECK(lines.size() == 1);

    auto j = nlohmann::ordered_json::parse(lines[0]);
    const std::vector<std::string> want_keys =
        {"p", "t", "m", "s", "d", "a", "r", "i"};
    std::vector<std::string> got_keys;
    for (auto& [k, v] : j.items()) got_keys.push_back(k);
    CHECK(got_keys == want_keys);  // all eight, in order, nothing omitted
    CHECK(j["p"].get<std::string>() == "user");
    CHECK(j["t"].get<std::string>() == "hello world");
    CHECK(j["m"].get<std::string>() == "gpt-test");
    CHECK(j["s"].get<std::string>() == "20261126_102529_ca3a189d");
    CHECK(j["d"].get<int64_t>() == d);
    CHECK(j["a"].get<std::string>() == "Hermes CLI");
    CHECK(j["r"].get<int>() == 0);
    CHECK(j["i"].get<std::string>() == "42280");
}

/// Text containing ", \, newline and a ``` fence round-trips byte-identical
/// through parse — the escaping contract that hand-built JSON would break.
static void x45_text_roundtrip(const fs::path& base) {
    const fs::path dir = base / "roundtrip" / "messages";
    MessageArchive ar(dir);
    const std::string nasty =
        "he said \"hi\"\nbackslash \\ here\n"
        "```cpp\nint x = 1;  // fence\n```\nend\ttab";
    CHECK(ar.append(x45_msg("agent", nasty, x45_local_ms(2026, 5, 2))));

    const auto lines = x45_lines(dir / "2026-05.jsonl");
    CHECK(lines.size() == 1);
    auto j = nlohmann::json::parse(lines[0]);
    CHECK(j["t"].get<std::string>() == nasty);
}

/// Two appends: two lines, order preserved, first line unchanged.
static void x45_two_appends(const fs::path& base) {
    const fs::path dir = base / "two_appends" / "messages";
    MessageArchive ar(dir);
    const int64_t d = x45_local_ms(2026, 6, 1);
    CHECK(ar.append(x45_msg("user", "first", d)));
    const fs::path file = dir / "2026-06.jsonl";
    const std::string after_first = x45_read(file);
    CHECK(ar.append(x45_msg("agent", "second", d + 1000)));

    const auto lines = x45_lines(file);
    CHECK(lines.size() == 2);
    CHECK(nlohmann::json::parse(lines[0])["t"].get<std::string>() == "first");
    CHECK(nlohmann::json::parse(lines[1])["t"].get<std::string>() == "second");
    // The first line is byte-identical to what it was after the first append.
    CHECK(x45_read(file).rfind(after_first, 0) == 0);
}

/// `p` mapping: an assistant role writes "p":"agent"; reverse returns
/// "assistant". user passes through both ways.
static void x45_party_mapping(const fs::path& base) {
    CHECK(party_for_role("assistant") == "agent");
    CHECK(party_for_role("user") == "user");
    CHECK(role_for_party("agent") == "assistant");
    CHECK(role_for_party("user") == "user");

    const fs::path dir = base / "party" / "messages";
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg(party_for_role("assistant"), "reply",
                            x45_local_ms(2026, 7, 4))));
    const auto lines = x45_lines(dir / "2026-07.jsonl");
    CHECK(lines.size() == 1);
    CHECK(lines[0].find("\"p\":\"agent\"") != std::string::npos);
    CHECK(nlohmann::json::parse(lines[0])["p"].get<std::string>() == "agent");
}

/// The ms-conversion table from the step, including the truncation case.
static void x45_ms_helpers() {
    CHECK(epoch_ms_from_seconds(0) == 0);
    CHECK(epoch_ms_from_seconds(1) == 1000);
    CHECK(epoch_ms_from_seconds(1764300123) == 1764300123000LL);
    // 1764300123 + 0.456 s -> 1764300123456 ms
    CHECK(epoch_ms_from_seconds(1764300123) + 456 == 1764300123456LL);
    CHECK(epoch_ms_from_seconds(2147483648) == 2147483648000LL);  // past 32-bit
    // Round-trip truncates toward zero — the case a reviewer will doubt.
    CHECK(epoch_seconds_from_ms(1764300123999) == 1764300123);
    CHECK(epoch_seconds_from_ms(epoch_ms_from_seconds(1764300123)) == 1764300123);
}

/// Unwritable directory (chmod 0500): append returns false, does not throw,
/// logs at warning level. Permissions restored before teardown.
static void x45_unwritable_dir(const fs::path& base) {
    const fs::path dir = base / "locked" / "messages";
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);
    CHECK(chmod(dir.c_str(), 0500) == 0);

    const fs::path log_file = base / "x45_unwritable.log";
    bool ok = true;
    {
        Diskerror::Logger log(log_file.string(), "info");
        MessageArchive ar(dir);
        ok = ar.append(x45_msg("user", "must not crash",
                               x45_local_ms(2026, 8, 8)));  // never throws
    }
    chmod(dir.c_str(), 0700);  // restore so TestEnv teardown can remove_all

    CHECK(!ok);  // returned false
    const std::string logged = x45_read(log_file);
    CHECK(logged.find("WARN") != std::string::npos);
    CHECK(logged.find("message archive:") != std::string::npos);
}

/// Two messages in different months: two files, one line each.
static void x45_two_months(const fs::path& base) {
    const fs::path dir = base / "two_months" / "messages";
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "january", x45_local_ms(2026, 1, 15))));
    CHECK(ar.append(x45_msg("agent", "february", x45_local_ms(2026, 2, 15))));

    CHECK(fs::exists(dir / "2026-01.jsonl"));
    CHECK(fs::exists(dir / "2026-02.jsonl"));
    CHECK(x45_lines(dir / "2026-01.jsonl").size() == 1);
    CHECK(x45_lines(dir / "2026-02.jsonl").size() == 1);
}

int main() {
    TestEnv env("message_archive");  // must be FIRST (RULES.md #17)
    const fs::path base = env.base();

    x45_append_one(base);
    x45_text_roundtrip(base);
    x45_two_appends(base);
    x45_party_mapping(base);
    x45_ms_helpers();
    x45_unwritable_dir(base);
    x45_two_months(base);

    std::printf("test_message_archive: all X45 checks passed\n");
    return 0;
}
