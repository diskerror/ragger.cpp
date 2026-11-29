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
#include <zlib.h>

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

/// Append one message: file messages-YYYY-MM.jsonl exists with exactly one line;
/// parsing it yields all eight keys, in contract order, with the values given.
static void x45_append_one(const fs::path& base) {
    const fs::path dir = base / "append_one" / kArchiveDirName;
    MessageArchive ar(dir);
    const int64_t d = x45_local_ms(2026, 3, 10);
    CHECK(ar.append(x45_msg("user", "hello world", d)));

    const fs::path file = dir / "messages-2026-03.jsonl";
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
    const fs::path dir = base / "roundtrip" / kArchiveDirName;
    MessageArchive ar(dir);
    const std::string nasty =
        "he said \"hi\"\nbackslash \\ here\n"
        "```cpp\nint x = 1;  // fence\n```\nend\ttab";
    CHECK(ar.append(x45_msg("agent", nasty, x45_local_ms(2026, 5, 2))));

    const auto lines = x45_lines(dir / "messages-2026-05.jsonl");
    CHECK(lines.size() == 1);
    auto j = nlohmann::json::parse(lines[0]);
    CHECK(j["t"].get<std::string>() == nasty);
}

/// Two appends: two lines, order preserved, first line unchanged.
static void x45_two_appends(const fs::path& base) {
    const fs::path dir = base / "two_appends" / kArchiveDirName;
    MessageArchive ar(dir);
    const int64_t d = x45_local_ms(2026, 6, 1);
    CHECK(ar.append(x45_msg("user", "first", d)));
    const fs::path file = dir / "messages-2026-06.jsonl";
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

    const fs::path dir = base / "party" / kArchiveDirName;
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg(party_for_role("assistant"), "reply",
                            x45_local_ms(2026, 7, 4))));
    const auto lines = x45_lines(dir / "messages-2026-07.jsonl");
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
    const fs::path dir = base / "locked" / kArchiveDirName;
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
    const fs::path dir = base / "two_months" / kArchiveDirName;
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "january", x45_local_ms(2026, 1, 15))));
    CHECK(ar.append(x45_msg("agent", "february", x45_local_ms(2026, 2, 15))));

    CHECK(fs::exists(dir / "messages-2026-01.jsonl"));
    CHECK(fs::exists(dir / "messages-2026-02.jsonl"));
    CHECK(x45_lines(dir / "messages-2026-01.jsonl").size() == 1);
    CHECK(x45_lines(dir / "messages-2026-02.jsonl").size() == 1);
}

// --- X50: monthly rotation (gzip -9, verified before delete) ----------------

/// "now" for the rotation tests: a fixed local instant in December 2026, so
/// the current-month boundary is pinned regardless of the machine's clock.
/// rotate() derives the current month from its now_ms argument, never from
/// the wall clock.
static int64_t x50_now_ms() { return x45_local_ms(2026, 12, 15); }

/// Read a whole file (already have x45_read for plain files).

/// Decompress a .gz fully; CHECKs the stream is valid (a corrupt CRC makes
/// gzread return -1).
static std::string x50_gunzip(const fs::path& p) {
    gzFile f = gzopen(p.c_str(), "rb");
    CHECK(f != nullptr);
    std::string out;
    char buf[4096];
    int n = 0;
    while ((n = gzread(f, buf, sizeof(buf))) > 0) out.append(buf, size_t(n));
    CHECK(n == 0);  // -1 => corrupt stream or CRC mismatch
    CHECK(gzclose(f) == Z_OK);
    return out;
}

/// Write a .gz fixture (used to simulate an already-rotated month).
static void x50_gzip_write(const fs::path& p, const std::string& data) {
    gzFile f = gzopen(p.c_str(), "wb9");
    CHECK(f != nullptr);
    size_t off = 0;
    while (off < data.size()) {
        const int w = gzwrite(f, data.data() + off, unsigned(data.size() - off));
        CHECK(w > 0);
        off += size_t(w);
    }
    CHECK(gzclose(f) == Z_OK);
}

/// The corruption seam: flip one byte of the stored CRC32 (8 bytes before
/// EOF) so the next decompression fails its integrity check.
static void x50_corrupt_gz(const fs::path& p) {
    const auto size = fs::file_size(p);
    CHECK(size > 8);
    std::fstream f(p, std::ios::binary | std::ios::in | std::ios::out);
    CHECK(f.is_open());
    f.seekp(std::streamoff(size - 8));
    char c = 0;
    f.read(&c, 1);
    f.seekp(std::streamoff(size - 8));
    f.put(static_cast<char>(c ^ 0x5A));
    f.flush();
}

/// One previous-month file: .gz created, plain file gone, decompressed
/// content byte-identical to the original. The current month's file is left
/// alone by the same call.
static void x50_rotate_previous_month(const fs::path& base) {
    const fs::path dir = base / "rotate_prev" / kArchiveDirName;
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "november line", x45_local_ms(2026, 11, 3))));
    CHECK(ar.append(x45_msg("agent", "december line", x45_local_ms(2026, 12, 3))));
    const std::string nov_plain = x45_read(dir / "messages-2026-11.jsonl");

    CHECK(ar.rotate(x50_now_ms()) == 1);

    CHECK(!fs::exists(dir / "messages-2026-11.jsonl"));
    CHECK(fs::exists(dir / "messages-2026-11.jsonl.gz"));
    CHECK(x50_gunzip(dir / "messages-2026-11.jsonl.gz") == nov_plain);
    // Current month untouched, still plain.
    CHECK(fs::exists(dir / "messages-2026-12.jsonl"));
    CHECK(!fs::exists(dir / "messages-2026-12.jsonl.gz"));
}

/// Current month's file: untouched, still plain; rotate counts nothing.
static void x50_current_month_untouched(const fs::path& base) {
    const fs::path dir = base / "rotate_current" / kArchiveDirName;
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "december", x45_local_ms(2026, 12, 10))));

    CHECK(ar.rotate(x50_now_ms()) == 0);

    CHECK(fs::exists(dir / "messages-2026-12.jsonl"));
    CHECK(!fs::exists(dir / "messages-2026-12.jsonl.gz"));
}

/// Corrupt the .gz after writing, before verify (injected via the test hook):
/// both files still present, nothing deleted, error logged, nothing counted.
static void x50_corrupt_gz_kept(const fs::path& base) {
    const fs::path dir = base / "rotate_corrupt" / kArchiveDirName;
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "must survive", x45_local_ms(2026, 11, 20))));
    const std::string nov_plain = x45_read(dir / "messages-2026-11.jsonl");

    const fs::path log_file = base / "x50_corrupt.log";
    int rotated = -1;
    {
        Diskerror::Logger log(log_file.string(), "info");
        MessageArchive::set_rotate_test_hook(
            [](const fs::path& gz) { x50_corrupt_gz(gz); });
        rotated = ar.rotate(x50_now_ms());
        MessageArchive::set_rotate_test_hook(nullptr);
    }

    CHECK(rotated == 0);
    CHECK(fs::exists(dir / "messages-2026-11.jsonl"));       // nothing deleted
    CHECK(fs::exists(dir / "messages-2026-11.jsonl.gz"));    // corrupt copy kept for review
    CHECK(x45_read(dir / "messages-2026-11.jsonl") == nov_plain);
    const std::string logged = x45_read(log_file);
    CHECK(logged.find("ERROR") != std::string::npos);
    CHECK(logged.find("message archive rotate:") != std::string::npos);
}

/// Run rotate twice: second run compresses nothing, changes nothing.
static void x50_rotate_twice(const fs::path& base) {
    const fs::path dir = base / "rotate_twice" / kArchiveDirName;
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "once", x45_local_ms(2026, 11, 1))));

    CHECK(ar.rotate(x50_now_ms()) == 1);
    const std::string gz_bytes = x45_read(dir / "messages-2026-11.jsonl.gz");

    CHECK(ar.rotate(x50_now_ms()) == 0);
    CHECK(x45_read(dir / "messages-2026-11.jsonl.gz") == gz_bytes);
    CHECK(!fs::exists(dir / "messages-2026-11.jsonl"));
}

/// Previous month with an existing .gz and a new plain file (the X45 case
/// where a late message reopened a compressed month): both sets of lines
/// present afterwards, in order, exactly once each.
static void x50_merge_existing_gz(const fs::path& base) {
    const fs::path dir = base / "rotate_merge" / kArchiveDirName;
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);

    // The already-rotated month: two old lines inside the .gz.
    const std::string old_content =
        "{\"p\":\"user\",\"t\":\"old one\"}\n{\"p\":\"agent\",\"t\":\"old two\"}\n";
    x50_gzip_write(dir / "messages-2026-11.jsonl.gz", old_content);

    // A late message reopens the plain file beside the .gz (X45 behaviour).
    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "late one", x45_local_ms(2026, 11, 28))));
    CHECK(ar.append(x45_msg("agent", "late two", x45_local_ms(2026, 11, 29))));
    const std::string plain = x45_read(dir / "messages-2026-11.jsonl");

    CHECK(ar.rotate(x50_now_ms()) == 1);

    CHECK(!fs::exists(dir / "messages-2026-11.jsonl"));
    // Old lines first, then the late ones — byte-exact concatenation.
    CHECK(x50_gunzip(dir / "messages-2026-11.jsonl.gz") == old_content + plain);
    const auto lines = [&] {
        std::vector<std::string> v;
        std::istringstream in(x50_gunzip(dir / "messages-2026-11.jsonl.gz"));
        std::string line;
        while (std::getline(in, line)) v.push_back(line);
        return v;
    }();
    CHECK(lines.size() == 4);
    CHECK(lines[0].find("old one") != std::string::npos);
    CHECK(lines[1].find("old two") != std::string::npos);
    CHECK(lines[2].find("late one") != std::string::npos);
    CHECK(lines[3].find("late two") != std::string::npos);
    // No temp file left behind.
    for (const auto& e : fs::directory_iterator(dir))
        CHECK(e.path().extension() != ".tmp");
}

/// Empty previous-month file: handled WITHOUT error. Chosen behaviour (stated
/// per the step): it is compressed like any other file — a valid empty .gz —
/// and counted. Asserted below.
static void x50_empty_previous_month(const fs::path& base) {
    const fs::path dir = base / "rotate_empty" / kArchiveDirName;
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);
    { std::ofstream f(dir / "messages-2026-11.jsonl", std::ios::binary); CHECK(f.is_open()); }

    MessageArchive ar(dir);
    CHECK(ar.rotate(x50_now_ms()) == 1);  // compressed, not skipped

    CHECK(!fs::exists(dir / "messages-2026-11.jsonl"));
    CHECK(fs::exists(dir / "messages-2026-11.jsonl.gz"));
    CHECK(x50_gunzip(dir / "messages-2026-11.jsonl.gz").empty());
}

// --- X53: archive path and file-name recognizer ----------------------------

/// A stray .jsonl in history/ that is not a `messages-YYYY-MM.jsonl` month
/// file (a future record type's name, an old-style bare-month name, a wrong
/// suffix) must be ignored by rotate(): never compressed, never deleted.
/// Only the real previous-month file is compressed.
static void x53_stray_files_untouched(const fs::path& base) {
    const fs::path dir = base / "rotate_stray" / kArchiveDirName;
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(!ec);

    MessageArchive ar(dir);
    CHECK(ar.append(x45_msg("user", "november line", x45_local_ms(2026, 11, 3))));

    // Three files that must survive untouched: the step's example, the
    // pre-X53 bare-month name, and a right-prefix/wrong-suffix name.
    const fs::path stray1 = dir / "something-else-2026-10.jsonl";
    const fs::path stray2 = dir / "2026-10.jsonl";
    const fs::path stray3 = dir / "messages-2026-10.txt";
    for (const fs::path& s : {stray1, stray2, stray3}) {
        std::ofstream f(s, std::ios::binary);
        CHECK(f.is_open());
        f << "keep me\n";
    }

    CHECK(ar.rotate(x50_now_ms()) == 1);  // only the real month compressed

    CHECK(fs::exists(stray1));
    CHECK(fs::exists(stray2));
    CHECK(fs::exists(stray3));
    CHECK(!fs::exists(dir / "something-else-2026-10.jsonl.gz"));
    CHECK(!fs::exists(dir / "2026-10.jsonl.gz"));
    CHECK(!fs::exists(dir / "messages-2026-10.txt.gz"));
    CHECK(fs::exists(dir / "messages-2026-11.jsonl.gz"));
    CHECK(!fs::exists(dir / "messages-2026-11.jsonl"));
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

    x50_rotate_previous_month(base);
    x50_current_month_untouched(base);
    x50_corrupt_gz_kept(base);
    x50_rotate_twice(base);
    x50_merge_existing_gz(base);
    x50_empty_previous_month(base);
    x53_stray_files_untouched(base);

    std::printf("test_message_archive: all X45/X50/X53 checks passed\n");
    return 0;
}
