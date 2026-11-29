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

#include <ctime>
#include <fstream>

namespace ragger {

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
        // YYYY-MM.jsonl, creating it beside the .gz if needed (X50 merges).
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
            dir_ / (std::string(month) + ".jsonl");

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

} // namespace ragger
