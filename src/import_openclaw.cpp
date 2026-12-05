/**
 * X72: OpenClaw session JSONL reader.
 *
 * File shape: one session per file. The first non-blank line is a session
 * header ({"type":"session","version":3,"id":"<guid>",...}); subsequent
 * non-blank lines are events. Only {"type":"message"} lines are
 * conversation — everything else (custom, model_change,
 * thinking_level_change, label, session_info, compaction, reset) is
 * skipped. The role lives inside the message object.
 *
 * Content is EITHER a string OR a list of parts; only {"type":"text"}
 * parts are kept, joined with "\n\n" (X73: one reply, two paragraphs;
 * toolCall, thinking and every other part type are dropped — they are
 * agent plumbing, not reply text).
 *
 * Timestamp: prefer message.timestamp (milliseconds since epoch); fall
 * back to the outer ISO-8601 timestamp converted to ms. The canonical
 * ImportTurn.timestamp is the UTC ISO string of that value, so
 * filter_turns and main.cpp's to_db_ts keep working.
 */
#include "import_sources.h"
#include "nlohmann_json.hpp"
#include "Logger.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <print>
#include <string>
#include <vector>

namespace ragger {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string oc_trim(std::string s) {
    const auto issp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && issp(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && issp(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

/// Keep only {"type":"text"} parts, joined with "\n\n" (X73: one agent
/// reply split across text parts is two logical paragraphs — the blank line
/// is the standard paragraph separator); a raw string content passes through
/// trimmed. Empty result -> the row drops.
std::string openclaw_content_text(const json& content) {
    if (content.is_string()) return oc_trim(content.get<std::string>());
    if (!content.is_array()) return "";
    std::vector<std::string> parts;
    for (const auto& part : content) {
        if (!part.is_object()) continue;
        if (part.value("type", "") != "text") continue;   // toolCall, thinking, ...
        auto t = oc_trim(part.value("text", ""));
        if (!t.empty()) parts.push_back(std::move(t));
    }
    std::string joined;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) joined += "\n\n";
        joined += parts[i];
    }
    return joined;
}

/// Subagent completion mirrors: OpenClaw writes a bookkeeping assistant
/// row when a subagent finishes, which is not this chat's own reply.
/// Field paths per openclaw's
/// src/shared/transcript-only-openclaw-assistant.ts
/// (isOpenClawSubagentCompletionMirrorAssistantMessage):
///   message.openclawAutomation.kind   == "subagent-completion"
///   message.openclawDeliveryMirror.kind == "subagent-completion-direct"
/// The design doc's defensive guesses (message.metadata.subagent truthy,
/// outer-line "subagent": true) are kept alongside in case the shape
/// varies.
// TODO: confirm field path when OpenClaw publishes a schema
bool openclaw_is_subagent_mirror(const json& line, const json& msg) {
    if (msg.is_object()) {
        if (msg.contains("openclawAutomation") && msg["openclawAutomation"].is_object() &&
            msg["openclawAutomation"].value("kind", "") == "subagent-completion")
            return true;
        if (msg.contains("openclawDeliveryMirror") && msg["openclawDeliveryMirror"].is_object() &&
            msg["openclawDeliveryMirror"].value("kind", "") == "subagent-completion-direct")
            return true;
        if (msg.contains("metadata") && msg["metadata"].is_object() &&
            msg["metadata"].value("subagent", false))
            return true;
    }
    return line.value("subagent", false);
}

/// Epoch ms: message.timestamp (number) wins; else the outer ISO-8601
/// timestamp; 0 when neither is usable.
int64_t openclaw_line_ms(const json& line, const json& msg) {
    if (msg.is_object() && msg.contains("timestamp") && msg["timestamp"].is_number())
        return msg["timestamp"].get<int64_t>();
    const std::string outer = line.value("timestamp", "");
    if (!outer.empty()) {
        const int64_t ms = iso8601_to_epoch_ms(outer);
        if (ms >= 0) return ms;
    }
    return 0;
}

/// Name policy for a folder listing (rule: never transcripts).
bool openclaw_always_skipped_name(const std::string& name) {
    const auto ends = [&](const char* suf) {
        const std::string s(suf);
        return name.size() >= s.size() && name.compare(name.size() - s.size(), s.size(), s) == 0;
    };
    const auto contains = [&](const char* mid) { return name.find(mid) != std::string::npos; };
    if (name == "sessions.json") return true;
    if (ends(".trajectory.jsonl")) return true;
    if (ends(".trajectory-path.json")) return true;
    if (ends(".bak")) return true;
    if (contains(".jsonl.reset.")) return true;
    return false;
}

bool openclaw_accepted_name(const std::string& name, bool include_deleted) {
    if (openclaw_always_skipped_name(name)) return false;
    const std::string jsonl = ".jsonl";
    if (name.size() >= jsonl.size() &&
        name.compare(name.size() - jsonl.size(), jsonl.size(), jsonl) == 0)
        return true;                                   // *.jsonl — always
    if (include_deleted && name.find(".jsonl.deleted.") != std::string::npos)
        return true;                                   // *.jsonl.deleted.* — opt-in
    return false;
}

/// Parse one session JSONL file, appending its turns onto `out`.
void parse_openclaw_file(const fs::path& file, std::vector<ImportTurn>& out) {
    std::ifstream in(file);
    if (!in) return;

    std::string guid = file.stem().string();
    std::string line;
    bool header_done = false;
    struct Pending { std::string ts, text, id; };
    std::optional<Pending> pending;

    while (std::getline(in, line)) {
        line = oc_trim(line);
        if (line.empty()) continue;
        json ev;
        try { ev = json::parse(line); }
        catch (...) {
            if (!header_done) {
                // Rule 11: a broken file logs once and the run continues.
                Diskerror::Logger::warn(std::format(
                    "import openclaw: {} is not JSONL (first line failed to parse) — skipped",
                    file.string()));
                return;
            }
            continue;
        }
        if (!header_done) {
            header_done = true;
            if (ev.is_object() && ev.value("type", "") == "session") {
                const std::string id = ev.value("id", "");
                if (!id.empty()) guid = id;
                continue;   // header read; not an event
            }
            // No header line — fall through and treat this as an event.
        }
        if (!ev.is_object() || ev.value("type", "") != "message") continue;

        const json msg = ev.contains("message") ? ev["message"] : json::object();
        const std::string role = msg.is_object() ? msg.value("role", "") : "";
        // Anything not user/assistant (toolResult seen in the wild, ...)
        // is a non-conversation event — skip defensively.
        if (role != "user" && role != "assistant") continue;
        if (openclaw_is_subagent_mirror(ev, msg)) continue;

        const std::string text = openclaw_content_text(
            msg.is_object() ? msg.value("content", json()) : json());
        if (text.empty()) continue;

        const int64_t ms = openclaw_line_ms(ev, msg);
        const std::string ts = ms > 0 ? epoch_ms_to_iso8601(ms) : std::string();
        const std::string src_id = ev.value("id", "");

        if (role == "user") {
            if (pending)
                out.push_back({pending->ts, pending->text, "", guid, "openclaw",
                               pending->id, "", "openclaw", ""});
            pending = Pending{ts, text, src_id};
        } else {
            if (pending) {
                out.push_back({pending->ts, pending->text, text, guid, "openclaw",
                               pending->id, src_id, "openclaw", ""});
                pending.reset();
            }
            // A leading assistant with no user prompt is dropped.
        }
    }
    if (pending)
        out.push_back({pending->ts, pending->text, "", guid, "openclaw",
                       pending->id, "", "openclaw", ""});
}

} // anonymous

std::vector<ImportTurn> parse_openclaw(const std::string& path, bool include_deleted) {
    std::vector<ImportTurn> out;
    const fs::path root(path);
    std::vector<fs::path> files;
    std::error_code ec;
    if (fs::is_directory(root, ec)) {
        // Non-recursive listing; the name policy decides what is a transcript.
        for (const auto& e : fs::directory_iterator(root)) {
            if (!e.is_regular_file()) continue;
            if (openclaw_accepted_name(e.path().filename().string(), include_deleted))
                files.push_back(e.path());
        }
        std::sort(files.begin(), files.end());
    } else {
        files.push_back(root);
    }
    for (const auto& f : files) parse_openclaw_file(f, out);

    apply_import_filters(out);
    return out;
}

} // namespace ragger
