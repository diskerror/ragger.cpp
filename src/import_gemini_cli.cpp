/**
 * X72: Gemini CLI chat JSON reader.
 *
 * File shape (one session per file, ~/.gemini/tmp/<project-hash>/chats/
 * session-<timestamp>-<uuid>.json):
 *   {"sessionId":"<guid>", "projectHash":"...", "startTime":..., "messages":[...]}
 * Each message:
 *   {"id":"<uuid>", "timestamp":"ISO-8601", "type":"user"|"gemini"|"info"|"tool",
 *    "content":"...", "toolCalls":[...]?}
 *
 * Only type user/gemini are conversation ("gemini" is the assistant side);
 * info, tool and any unknown type are dropped. Content is a plain string —
 * empty content (a turn that was only a tool call) drops the row.
 * Timestamps are ISO-8601 UTC; they are normalised to epoch-ms and back to
 * the canonical ISO string so filter_turns and to_db_ts keep working.
 *
 * `path` may be a single session JSON or a root scanned for
 * `session-*.json` directly inside it and under `<child>/chats/` (the
 * ~/.gemini/tmp layout, where both <hash> and <ts>-<uuid> vary).
 */
#include "import_sources.h"
#include "nlohmann_json.hpp"
#include "Logger.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace ragger {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

void parse_gemini_file(const fs::path& file, std::vector<ImportTurn>& out) {
    std::ifstream in(file);
    if (!in) return;
    json doc;
    try { in >> doc; }
    catch (...) {
        // Rule 11: a broken file logs once and the run continues.
        Diskerror::Logger::warn(std::format(
            "import gemini_cli: {} is not valid JSON — skipped", file.string()));
        return;
    }
    if (!doc.is_object()) return;
    const std::string guid = doc.value("sessionId", "");

    struct Pending { std::string ts, text, id; };
    std::optional<Pending> pending;
    auto flush_pending = [&](const std::string& assistant_text,
                             const std::string& assistant_id) {
        if (!pending) return;
        out.push_back({pending->ts, pending->text, assistant_text, guid,
                       "gemini-cli", pending->id, assistant_id, "gemini-cli", ""});
        pending.reset();
    };

    const json messages = doc.contains("messages") && doc["messages"].is_array()
                              ? doc["messages"] : json::array();
    for (const auto& m : messages) {
        if (!m.is_object()) continue;
        const std::string type = m.value("type", "");
        if (type != "user" && type != "gemini") continue;   // info, tool, unknown
        std::string text = m.value("content", "");
        if (text.empty()) continue;                          // tool-only turn

        const std::string iso = m.value("timestamp", "");
        std::string ts;
        if (!iso.empty()) {
            const int64_t ms = iso8601_to_epoch_ms(iso);
            ts = ms >= 0 ? epoch_ms_to_iso8601(ms) : iso;
        }
        const std::string id = m.value("id", "");

        if (type == "user") {
            if (pending) flush_pending("", "");              // unanswered prompt
            pending = Pending{ts, std::move(text), id};
        } else {
            if (pending) flush_pending(std::move(text), id);
            // A leading assistant with no user prompt is dropped.
        }
    }
    if (pending) out.push_back({pending->ts, pending->text, "", guid,
                                "gemini-cli", pending->id, "", "gemini-cli", ""});
}

} // anonymous

std::vector<ImportTurn> parse_gemini_cli(const std::string& path) {
    std::vector<ImportTurn> out;
    const fs::path root(path);
    std::vector<fs::path> files;
    std::error_code ec;
    if (fs::is_directory(root, ec)) {
        const auto is_session = [](const fs::path& p) {
            const std::string name = p.filename().string();
            return name.rfind("session-", 0) == 0 && p.extension() == ".json";
        };
        for (const auto& e : fs::directory_iterator(root)) {
            if (e.is_regular_file() && is_session(e.path())) files.push_back(e.path());
        }
        // The ~/.gemini/tmp/<project-hash>/chats/ layout: one level down.
        for (const auto& e : fs::directory_iterator(root)) {
            if (!e.is_directory()) continue;
            const fs::path chats = e.path() / "chats";
            if (!fs::is_directory(chats, ec)) continue;
            for (const auto& c : fs::directory_iterator(chats))
                if (c.is_regular_file() && is_session(c.path())) files.push_back(c.path());
        }
        std::sort(files.begin(), files.end());
    } else {
        files.push_back(root);
    }
    for (const auto& f : files) parse_gemini_file(f, out);

    apply_import_filters(out);
    return out;
}

} // namespace ragger
