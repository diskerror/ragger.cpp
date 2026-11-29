/**
 * message_archive.cpp — see message_archive.h.
 *
 * Serialization goes through the project's vendored JSON library
 * (nlohmann, ordered variant so the eight keys keep the contract's order) —
 * never hand-built string concatenation: message text carries quotes,
 * newlines, backslashes and code fences, and one escaping bug would corrupt
 * the archive silently.
 */
#include "message_archive.h"

#include "Logger.h"
#include "nlohmann_json.hpp"
#include "util/fs.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <sstream>
#include <zlib.h>

namespace ragger {

namespace {

/// X53 file naming: month files are `messages-YYYY-MM.jsonl`, rotated to
/// `messages-YYYY-MM.jsonl.gz`. The prefix names the record type — the
/// history/ directory may hold other record types later. The rotate()
/// recognizer derives every length from these constants; no magic numbers.
constexpr const char* kFilePrefix = "messages-";
constexpr const char* kFileSuffix = ".jsonl";
constexpr size_t kMonthLen = 7;  // "YYYY-MM"
constexpr size_t kPrefixLen = std::char_traits<char>::length(kFilePrefix);
constexpr size_t kSuffixLen = std::char_traits<char>::length(kFileSuffix);

} // namespace

/// The one archive directory (see header): <base>/history.
std::filesystem::path message_archive_dir() {
    return std::filesystem::path(ragger_base_dir()) / kArchiveDirName;
}

// --- role/party mapping (the single home; see header) ----------------------

std::string party_for_role(const std::string& role) {
    return role == "assistant" ? "agent" : role;
}

std::string role_for_party(const std::string& party) {
    return party == "agent" ? "assistant" : party;
}

// --- second/millisecond conversion (the single pair; see header) -----------

int64_t epoch_ms_from_seconds(int64_t seconds) {
    return seconds * 1000;
}

int64_t epoch_seconds_from_ms(int64_t ms) {
    // C++ integer division truncates toward zero, which is the contract.
    return ms / 1000;
}

// --- MessageArchive ---------------------------------------------------------

MessageArchive::MessageArchive(std::filesystem::path dir)
    : dir_(std::move(dir)) {}

bool MessageArchive::append(const ArchiveMessage& m) noexcept {
    try {
        std::error_code ec;
        if (!std::filesystem::exists(dir_, ec) &&
            !std::filesystem::create_directories(dir_, ec)) {
            Diskerror::Logger::warn("message archive: cannot create dir " +
                                    dir_.string() + ": " + ec.message());
            return false;
        }

        // Month file from the message's own `d`, in LOCAL time — the same
        // zone the rest of Ragger renders dates in (util/time.h). A month
        // already rotated to .gz is never touched: we always open the plain
        // messages-YYYY-MM.jsonl, creating it beside the .gz if needed
        // (X50 merges).
        const std::time_t sec =
            static_cast<std::time_t>(epoch_seconds_from_ms(m.d_ms));
        std::tm tm_local{};
        if (!localtime_r(&sec, &tm_local)) {
            Diskerror::Logger::warn(
                "message archive: localtime_r failed for d_ms=" +
                std::to_string(m.d_ms));
            return false;
        }
        char month[16];
        if (std::strftime(month, sizeof(month), "%Y-%m", &tm_local) == 0) {
            Diskerror::Logger::warn(
                "message archive: strftime failed for d_ms=" +
                std::to_string(m.d_ms));
            return false;
        }
        const std::filesystem::path file =
            dir_ / (std::string(kFilePrefix) + month + kFileSuffix);

        // ordered_json keeps the contract's key order (p t m s d a r i);
        // plain nlohmann::json would sort them alphabetically.
        nlohmann::ordered_json j;
        j["p"] = m.party;
        j["t"] = m.text;
        j["m"] = m.model;
        j["s"] = m.session_guid;
        j["d"] = m.d_ms;
        j["a"] = m.agent;
        j["r"] = m.r;
        j["i"] = m.source_id;

        std::ofstream out(file, std::ios::app | std::ios::binary);
        if (!out) {
            Diskerror::Logger::warn("message archive: cannot open " +
                                    file.string());
            return false;
        }
        out << j.dump() << "\n";  // compact, one line, newline-terminated
        out.flush();              // durable per record (design §5)
        if (!out.good()) {
            Diskerror::Logger::warn("message archive: write failed for " +
                                    file.string());
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        Diskerror::Logger::warn(std::string("message archive: append failed: ") +
                                e.what());
        return false;
    } catch (...) {
        Diskerror::Logger::warn("message archive: append failed: unknown error");
        return false;
    }
}

// --- X50: monthly rotation (gzip -9, verified before delete) ----------------

namespace {

/// The corruption seam (see set_rotate_test_hook). File-local so rotate()
/// and the merge path share one call site; production leaves it empty.
std::function<void(const std::filesystem::path&)> g_rotate_hook;

/// FNV-1a 64-bit content hash — deterministic and dependency-free. It is
/// only ever compared against a hash taken in the same process from the
/// bytes we just decompressed, so it needs no cryptographic strength, just
/// a reliable difference when the bytes differ.
uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;  // FNV offset basis
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;            // FNV prime
    }
    return h;
}

bool read_all(const std::filesystem::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    if (f.bad()) return false;
    out = ss.str();
    return true;
}

/// Decompress a whole .gz. False on any failure, including a corrupt
/// deflate stream or CRC mismatch (gzread returns -1 at that point).
bool gunzip_file(const std::filesystem::path& p, std::string& out) {
    gzFile f = gzopen(p.c_str(), "rb");
    if (!f) return false;
    char buf[65536];
    int n = 0;
    while ((n = gzread(f, buf, sizeof(buf))) > 0) out.append(buf, size_t(n));
    const bool ok = (n == 0);
    gzclose(f);
    return ok;
}

/// Compress `data` to `p` as gzip at level 9 (design §5: speed is
/// irrelevant, correctness is everything). False on failure.
bool gzip_file_level9(const std::filesystem::path& p, const std::string& data) {
    gzFile f = gzopen(p.c_str(), "wb9");  // '9' = Z_BEST_COMPRESSION
    if (!f) return false;
    size_t off = 0;
    while (off < data.size()) {
        const size_t want = std::min<size_t>(data.size() - off, 1u << 20);
        const int w = gzwrite(f, data.data() + off, unsigned(want));
        if (w <= 0) {
            gzclose(f);
            return false;
        }
        off += size_t(w);
    }
    return gzclose(f) == Z_OK;
}

/// Shape check for the "YYYY-MM" stem of a month file name; anything else
/// in the directory is ignored by rotate().
bool is_month_key(const std::string& s) {
    if (s.size() != 7 || s[4] != '-') return false;
    for (int i : {0, 1, 2, 3, 5, 6}) {
        if (!std::isdigit(static_cast<unsigned char>(s[size_t(i)]))) return false;
    }
    return true;
}

/// Verify that `gz_path` decompresses to exactly `expected` — byte count
/// AND content hash (design §5: "compare byte count and hash").
bool gz_verified(const std::filesystem::path& gz_path, const std::string& expected) {
    std::string back;
    if (!gunzip_file(gz_path, back)) return false;
    return back.size() == expected.size() && fnv1a64(back) == fnv1a64(expected);
}

/// Rotate one finished month. Returns true only when the plain file was
/// replaced by a verified .gz and removed. On any mismatch or error: keep
/// both files, delete nothing, log at error level — a later tick retries.
bool rotate_month(const std::filesystem::path& dir, const std::string& month) {
    const std::filesystem::path plain =
        dir / (std::string(kFilePrefix) + month + kFileSuffix);
    const std::filesystem::path gz = plain.string() + ".gz";

    std::string original;
    if (!read_all(plain, original)) {
        Diskerror::Logger::error("message archive rotate: cannot read " +
                                 plain.string());
        return false;
    }

    std::error_code ec;
    if (std::filesystem::exists(gz, ec)) {
        // The X45 case: a late message reopened an already-compressed
        // month. Never overwrite the .gz — decompress it, append the plain
        // file's lines (old first: they are older), recompress to a temp
        // name, verify, then swap.
        std::string existing;
        if (!gunzip_file(gz, existing)) {
            Diskerror::Logger::error(
                "message archive rotate: cannot decompress " + gz.string() +
                " for merge; keeping both files");
            return false;
        }
        const std::string merged = existing + original;
        const std::filesystem::path tmp = gz.string() + ".tmp";
        std::filesystem::remove(tmp, ec);  // a leftover temp is ours, not data
        if (!gzip_file_level9(tmp, merged)) {
            Diskerror::Logger::error("message archive rotate: cannot write " +
                                     tmp.string());
            std::filesystem::remove(tmp, ec);
            return false;
        }
        if (g_rotate_hook) g_rotate_hook(tmp);
        if (!gz_verified(tmp, merged)) {
            Diskerror::Logger::error(
                "message archive rotate: verification failed for " +
                tmp.string() + "; keeping both files");
            std::filesystem::remove(tmp, ec);
            return false;
        }
        // Swap: rename the verified temp over the .gz (atomic within the
        // directory), then remove the plain file. A crash between the two
        // leaves the verified .gz holding every line and a duplicate plain
        // file — the safe direction, and the merge path is the retry.
        std::filesystem::rename(tmp, gz, ec);
        if (ec) {
            Diskerror::Logger::error("message archive rotate: cannot replace " +
                                     gz.string() + ": " + ec.message());
            std::filesystem::remove(tmp, ec);
            return false;
        }
        std::filesystem::remove(plain, ec);
        if (ec) {
            Diskerror::Logger::warn("message archive rotate: verified " +
                                    gz.string() + " but cannot remove " +
                                    plain.string() + ": " + ec.message());
        }
        return true;
    }

    // Simple case: write the .gz at its final name, verify, then delete.
    if (!gzip_file_level9(gz, original)) {
        Diskerror::Logger::error("message archive rotate: cannot write " +
                                 gz.string());
        // The partial .gz is our own failed artifact, not data — removing
        // it lets the next tick retry cleanly instead of tripping the
        // merge path over a truncated stream forever.
        std::filesystem::remove(gz, ec);
        return false;
    }
    if (g_rotate_hook) g_rotate_hook(gz);
    if (!gz_verified(gz, original)) {
        // Keep BOTH files: the plain original is the only trustworthy copy.
        Diskerror::Logger::error(
            "message archive rotate: verification failed for " + gz.string() +
            "; keeping both files");
        return false;
    }
    std::filesystem::remove(plain, ec);
    if (ec) {
        Diskerror::Logger::error("message archive rotate: verified " +
                                 gz.string() + " but cannot remove " +
                                 plain.string() + ": " + ec.message());
        return false;
    }
    return true;
}

} // namespace

void MessageArchive::set_rotate_test_hook(
    std::function<void(const std::filesystem::path&)> hook) {
    g_rotate_hook = std::move(hook);
}

int MessageArchive::rotate(int64_t now_ms) noexcept {
    int compressed = 0;
    try {
        std::error_code ec;
        if (!std::filesystem::is_directory(dir_, ec)) return 0;  // nothing yet

        // The current month comes from now_ms in LOCAL time — the same zone
        // append() uses to choose the month file, so the boundary agrees.
        const std::time_t sec =
            static_cast<std::time_t>(epoch_seconds_from_ms(now_ms));
        std::tm tm_local{};
        if (!localtime_r(&sec, &tm_local)) {
            Diskerror::Logger::error(
                "message archive rotate: localtime_r failed for now_ms=" +
                std::to_string(now_ms));
            return 0;
        }
        char cur[16];
        if (std::strftime(cur, sizeof(cur), "%Y-%m", &tm_local) == 0) {
            Diskerror::Logger::error(
                "message archive rotate: strftime failed for now_ms=" +
                std::to_string(now_ms));
            return 0;
        }
        const std::string current_month(cur);

        for (const auto& entry : std::filesystem::directory_iterator(dir_, ec)) {
            if (!entry.is_regular_file()) continue;
            const std::string name = entry.path().filename().string();
            // X53 recognizer: a month file is exactly `messages-YYYY-MM.jsonl`
            // — the prefix constant, a 7-char "YYYY-MM" month, the suffix
            // constant, nothing else. Every length derives from the naming
            // constants above. Anything else in the directory (a future
            // `something-else-2026-10.jsonl`, an old bare-month name, a
            // `.gz`) is ignored: never compressed, never deleted.
            if (name.size() != kPrefixLen + kMonthLen + kSuffixLen) continue;
            if (name.compare(0, kPrefixLen, kFilePrefix) != 0) continue;
            if (name.compare(kPrefixLen + kMonthLen, kSuffixLen, kFileSuffix) != 0)
                continue;
            const std::string month = name.substr(kPrefixLen, kMonthLen);
            if (!is_month_key(month)) continue;
            // Strictly earlier than the current month; ISO "YYYY-MM" strings
            // compare correctly lexicographically. The current (and any
            // future-dated) month is never touched.
            if (!(month < current_month)) continue;
            if (rotate_month(dir_, month)) ++compressed;
        }
    } catch (const std::exception& e) {
        Diskerror::Logger::error(std::string("message archive rotate: ") +
                                 e.what());
    } catch (...) {
        Diskerror::Logger::error("message archive rotate: unknown error");
    }
    return compressed;
}

} // namespace ragger
