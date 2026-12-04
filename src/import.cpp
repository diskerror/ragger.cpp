/**
 * Import utilities — heading-aware paragraph chunking and conversation /
 * summary ingest from external sources.
 */
#include "import.h"
#include "import_sources.h"
#include "nlohmann_json.hpp"
#include "config.h"
#include "lang.h"
#include "memory.h"
#include "storage_types.h"
#include "util/fs.h"
#include "util/time.h"
#include "Logger.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <format>
#include <print>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

namespace ragger {

using json = nlohmann::json;
namespace fs = std::filesystem;

int heading_level(const std::string& line) {
    int level = 0;
    while (level < 6 && level < (int)line.size() && line[level] == '#') ++level;
    if (level > 0 && level < (int)line.size() && line[level] == ' ') return level;
    return 0;
}

std::string heading_text(const std::string& line) {
    auto pos = line.find(' ');
    return (pos != std::string::npos) ? line.substr(pos + 1) : line;
}

std::vector<ImportChunk> chunk_markdown(const std::string& raw_text, int min_chunk_size) {
    // Clean the text
    std::string text = raw_text;

    // S29 (C m20): patterns hoisted to function-local statics (compiled
    // once); the pattern strings are copied verbatim — none "improved".
    static const std::regex base64_md_re(R"(!\[[^\]]*\]\(data:[^)]+\))");
    static const std::regex base64_raw_re(R"(data:image/[^;]+;base64,[A-Za-z0-9+/=]+)");
    static const std::regex multi_space_re(R"(  +)");
    static const std::regex blank_runs_re(R"(\n{3,})");

    // Strip base64 image data
    text = std::regex_replace(text, base64_md_re, "");
    text = std::regex_replace(text, base64_raw_re, "");

    // Collapse multi-space artifacts per line
    std::istringstream lines_stream(text);
    std::string line;
    std::string cleaned;
    while (std::getline(lines_stream, line)) {
        line = std::regex_replace(line, multi_space_re, " ");
        cleaned += line + "\n";
    }
    text = std::regex_replace(cleaned, blank_runs_re, "\n\n");

    // Split on paragraph boundaries
    std::vector<std::string> paragraphs;
    {
        std::istringstream ss(text);
        std::string buffer;
        while (std::getline(ss, line)) {
            if (line.empty() || (line.size() == 1 && line[0] == '\r')) {
                if (!buffer.empty()) {
                    while (!buffer.empty() && (buffer.back() == '\n' || buffer.back() == '\r' || buffer.back() == ' '))
                        buffer.pop_back();
                    paragraphs.push_back(buffer);
                    buffer.clear();
                }
            } else {
                if (!buffer.empty()) buffer += "\n";
                buffer += line;
            }
        }
        if (!buffer.empty()) {
            while (!buffer.empty() && (buffer.back() == '\n' || buffer.back() == '\r' || buffer.back() == ' '))
                buffer.pop_back();
            paragraphs.push_back(buffer);
        }
    }

    // Heading-aware chunking
    struct HeadingEntry { int level; std::string text; };
    std::vector<HeadingEntry> heading_stack;
    struct Annotated { std::string body; std::string heading_block; std::string section; };
    std::vector<Annotated> annotated;

    auto current_section = [&]() -> std::string {
        std::string s;
        for (auto& h : heading_stack) {
            if (!s.empty()) s += " \xC2\xBB ";  // UTF-8 »
            s += h.text;
        }
        return s;
    };

    auto current_heading_block = [&]() -> std::string {
        std::string s;
        for (auto& h : heading_stack) {
            if (!s.empty()) s += "\n\n";
            s += std::string(h.level, '#') + " " + h.text;
        }
        return s;
    };

    for (auto& para : paragraphs) {
        int level = heading_level(para);
        if (level > 0) {
            while (!heading_stack.empty() && heading_stack.back().level >= level)
                heading_stack.pop_back();
            heading_stack.push_back({level, ragger::heading_text(para)});
        } else {
            annotated.push_back({para, current_heading_block(), current_section()});
        }
    }

    // Merge short paragraphs into chunks
    std::vector<ImportChunk> chunks;
    std::string current;
    std::string current_sec;

    for (auto& a : annotated) {
        if (current.empty()) {
            current = a.heading_block.empty() ? a.body : (a.heading_block + "\n\n" + a.body);
            current_sec = a.section;
        } else if ((int)current.size() >= min_chunk_size) {
            chunks.push_back({current, current_sec});
            current = a.heading_block.empty() ? a.body : (a.heading_block + "\n\n" + a.body);
            current_sec = a.section;
        } else {
            if (a.section != current_sec && !a.heading_block.empty()) {
                current += "\n\n" + a.heading_block + "\n\n" + a.body;
            } else {
                current += "\n\n" + a.body;
            }
            current_sec = a.section;
        }
    }
    if (!current.empty()) {
        chunks.push_back({current, current_sec});
    }

    return chunks;
}

/// Replace runs of ASCII whitespace (spaces, tabs, newlines) with a single
/// space. NOTE: std::regex's default ECMAScript \s matches ASCII whitespace
/// only — a UTF-8 NBSP (U+00A0) and zero-width characters are NOT matched
/// and survive this pass (verified against the toolchain's std::regex).
static std::string normalize_whitespace(const std::string& s) {
    // ASCII-only: see above. NBSP/zero-width chars pass through untouched.
    static const std::regex hspace_re(R"(\s+)");

    return std::regex_replace(s.c_str(), hspace_re, " ");
}

/// Cap any run of dashes on a single line to at most 3 characters. This
/// prevents extremely long sequences (from formatted tables or separators)
/// from dominating chunks while still keeping valid Markdown table-separator
/// syntax (`---`).
static void cap_dashes(std::string& s) {
    static const std::regex many_dashes(R"(-----+)");  // 5+ dashes -> replace
    s = std::regex_replace(s.c_str(), many_dashes, "---");
}

std::string clean_document_text(const std::string& text) {
    // Phase 1: line-level cleanup.
    std::istringstream lines(text);
    std::string line;
    std::vector<std::string> cleaned_lines;
    while (std::getline(lines, line)) {
        // Normalize ASCII whitespace runs on the line (tabs, spaces).
        line = normalize_whitespace(line);

        // Cap long runs of dashes for MD table safety.
        cap_dashes(line);

        // Strip leading spaces and '#' characters, in any mix.
        size_t start = line.find_first_not_of(" #");
        line = (start == std::string::npos) ? std::string() : line.substr(start);
        // Strip trailing spaces.
        while (!line.empty() && line.back() == ' ') line.pop_back();

        cleaned_lines.push_back(line);
    }

    // Phase 2: join all lines with exactly one newline between them.
    // No blank lines — double newlines are collapsed to single.
    std::string out;
    bool first = true;
    for (const auto& l : cleaned_lines) {
        if (!first) {
            out += "\n";
        }
        out += l;
        first = false;
    }

    return out;
}

namespace {

// Structural/metadata keys we never want as prose — skip their string
// values entirely rather than dumping ids/timestamps/flags into the text.
bool is_noise_key(const std::string& key) {
    static const std::vector<std::string> noise = {
        "uuid", "id", "account_uuid", "session_id", "chat_id", "user_id",
        "type", "status", "sender", "role", "created_at", "updated_at",
        "timestamp", "start_timestamp", "stop_timestamp", "date",
        "is_private", "is_starter_project", "verified_phone_number",
        "email_address", "phone_number", "attachments", "files", "citations",
        "parent_message_uuid", "flags", "prompt_template"
    };
    std::string lower;
    lower.reserve(key.size());
    for (char c : key) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for (const auto& n : noise) if (lower == n) return true;
    return false;
}

// Recursively collect string leaves worth keeping. `key` is the parent
// object key this value was found under (empty at the array/root level).
void collect_json_text(const json& node, const std::string& key,
                       std::vector<std::string>& out) {
    if (node.is_string()) {
        if (!key.empty() && is_noise_key(key)) return;
        std::string s = node.get<std::string>();
        // Skip short/opaque strings (e.g. stray uuids under unlisted keys,
        // "human"/"assistant" sender labels that slipped through) — prose
        // worth chunking is generally more than a few words.
        if (s.size() < 3) return;
        out.push_back(std::move(s));
        return;
    }
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            collect_json_text(it.value(), it.key(), out);
        }
        return;
    }
    if (node.is_array()) {
        for (const auto& elem : node) collect_json_text(elem, key, out);
        return;
    }
    // numbers/bools/null: never prose, always skip.
}

} // namespace

std::string extract_text_from_json(const std::string& text) {
    json doc;
    try {
        doc = json::parse(text);
    } catch (...) {
        return "";  // not JSON — caller treats input as plain text/markdown
    }
    std::vector<std::string> pieces;
    collect_json_text(doc, "", pieces);
    std::string out;
    for (auto& p : pieces) {
        if (!out.empty()) out += "\n\n";
        out += p;
    }
    return out;
}

namespace {

// Local trim — the shared `trim()` helper lives further down in this file
// (used by the conversation parsers) and isn't visible yet at this point.
std::string trim_ws(std::string s) {
    auto issp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && issp((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && issp((unsigned char)s.back()))  s.pop_back();
    return s;
}

// True if `line` (trimmed) is entirely wrapped in **bold** or *italic*
// markers with nothing else — i.e. it's a bare section header line like
// "**Work context**" or "*Recent months*", not prose that merely
// contains bold/italic spans. Returns the marker length (2 for **, 1 for
// *) via `marker_len`, or 0 if the line isn't a bare header.
int bare_emphasis_marker_len(const std::string& line) {
    if (line.size() >= 4 && line.substr(0, 2) == "**" &&
        line.substr(line.size() - 2) == "**" &&
        line.find("**", 2) == line.size() - 2) {
        return 2;
    }
    if (line.size() >= 2 && line.front() == '*' && line.back() == '*' &&
        line.find('*', 1) == line.size() - 1) {
        return 1;
    }
    return 0;
}

std::string strip_emphasis(const std::string& line, int marker_len) {
    if ((int)line.size() < 2 * marker_len) return line;
    return line.substr(marker_len, line.size() - 2 * marker_len);
}

} // namespace

std::vector<MemoryChunk> split_memory_narrative(const std::string& text) {
    std::vector<MemoryChunk> out;
    std::string bold_heading;    // current **bold** section
    std::string italic_heading;  // current *italic* sub-section

    auto breadcrumb = [&]() -> std::string {
        if (bold_heading.empty()) return italic_heading;
        if (italic_heading.empty()) return bold_heading;
        return bold_heading + " \xC2\xBB " + italic_heading;  // UTF-8 »
    };

    std::istringstream in(text);
    std::string line;
    std::string current;
    auto flush = [&]() {
        std::string t = trim_ws(current);
        if (!t.empty()) out.push_back({t, breadcrumb()});
        current.clear();
    };
    while (std::getline(in, line)) {
        std::string t = trim_ws(line);
        if (t.empty()) { flush(); continue; }
        int mlen = bare_emphasis_marker_len(t);
        if (mlen > 0) {
            flush();
            std::string heading = trim_ws(strip_emphasis(t, mlen));
            if (mlen == 2) { bold_heading = heading; italic_heading.clear(); }
            else           { italic_heading = heading; }
            continue;
        }
        if (!current.empty()) current += " ";
        current += t;
    }
    flush();
    return out;
}

bool memory_chunk_is_decision_like(const std::string& heading_path,
                                   const std::string& text,
                                   bool default_decision_like) {
    std::string h = heading_path;
    for (char& c : h) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // Heading signal first.
    static const std::vector<std::string> session_headings = {
        "history", "recent", "earlier", "background", "timeline"
    };
    static const std::vector<std::string> decision_headings = {
        "context", "top of mind", "preference"
    };
    for (auto& k : session_headings)  if (h.find(k) != std::string::npos) return false;
    for (auto& k : decision_headings) if (h.find(k) != std::string::npos) return true;

    // Fall back to a keyword scan of the text itself.
    std::string t = text;
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const std::vector<std::string> session_verbs = {
        "worked on", "explored", "set up", "asked about", "troubleshot",
        "troubleshooting", "iterating", "iterated", "debugging", "investigated",
        "started with", "began", "set out"
    };
    static const std::vector<std::string> decision_verbs = {
        "prefers", "preferring", "favors", "favoring", "is a ", "is an ",
        "uses ", "runs a ", "works as", "has a strong interest"
    };
    int session_hits = 0, decision_hits = 0;
    for (auto& k : session_verbs)  if (t.find(k) != std::string::npos) ++session_hits;
    for (auto& k : decision_verbs) if (t.find(k) != std::string::npos) ++decision_hits;
    if (session_hits != decision_hits) return decision_hits > session_hits;
    // No signal either way: fall back to the caller's default. For
    // Claude's memories.json narrative this stays decision-like (a
    // curated memory blob skews toward stable facts). For flat daily-log
    // memory files this is false — a dated log entry with no other
    // signal is an episode that never got a session id, not a standing
    // fact, so it belongs with session summaries.
    return default_decision_like;
}

std::string extract_date_from_filename(const std::string& filename) {
    static const std::regex date_re(R"(^(\d{4}-\d{2}-\d{2}))");
    std::smatch m;
    if (std::regex_search(filename, m, date_re)) return m[1].str();
    return "";
}

bool is_agent_scaffolding_filename(const std::string& filename) {
    std::string lower = filename;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const std::vector<std::string> scaffolding = {
        "soul.md", "user.md", "agents.md", "tools.md",
        "identity.md", "heartbeat.md", "bootstrap.md"
    };
    for (auto& s : scaffolding) if (lower == s) return true;
    return false;
}

std::vector<FlatMemoryChunk> parse_flat_markdown_memory(const std::string& path,
                                                        int min_chunk_size,
                                                        int min_chunk_chars) {
    std::vector<FlatMemoryChunk> out;
    namespace fs = std::filesystem;
    fs::path p(path);
    std::string filename = p.filename().string();
    if (is_agent_scaffolding_filename(filename)) return out;

    std::ifstream in(path, std::ios::binary);
    if (!in) return out;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    if (text.empty()) return out;

    std::string date = extract_date_from_filename(filename);
    if (date.empty()) {
        // No date in the filename (e.g. a MEMORY.md snapshot) — fall back
        // to the file's mtime, truncated to a bare date. No time-of-day
        // component: we don't actually know one, so don't invent it.
        auto ftime = fs::last_write_time(path);
        auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        std::time_t tt = std::chrono::system_clock::to_time_t(sctp);
        char buf[16];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d", std::localtime(&tt));
        date = buf;
    }

    for (auto& chunk : chunk_markdown(text, min_chunk_size)) {
        if (chunk.text.empty()) continue;
        // chunk_markdown() bakes heading lines (e.g. "# Session: 2026-04-13
        // 21:43:46 UTC" / "## Conversation Summary") into the literal text
        // — not just a leading block, but also mid-chunk whenever its
        // merge pass stitches paragraphs from different sub-sections
        // together. Useful for chunk_markdown's own general-purpose
        // callers, but here it's pure duplication: the row's created_at
        // already carries the date, and the section breadcrumb is kept
        // separately below. Strip every '#'-prefixed heading line
        // (anywhere in the chunk) so none of this gets embedded/FTS-
        // indexed as content — repeated across every chunk in a file,
        // it would dilute search.
        std::string body;
        body.reserve(chunk.text.size());
        {
            std::istringstream ls(chunk.text);
            std::string line;
            bool first_line = true;
            while (std::getline(ls, line)) {
                if (heading_level(line) > 0) continue;
                if (!first_line) body += "\n";
                body += line;
                first_line = false;
            }
        }
        // Collapse any now-consecutive blank lines left behind by removed
        // headings, and trim. (S29: pattern hoisted, copied verbatim.)
        static const std::regex blank_runs_re(R"(\n{3,})");
        body = std::regex_replace(body, blank_runs_re, "\n\n");
        while (!body.empty() && (body.front() == '\n' || body.front() == ' '))
            body.erase(body.begin());
        while (!body.empty() && (body.back() == '\n' || body.back() == ' '))
            body.pop_back();
        if (body.empty()) continue;
        if ((int)body.size() < min_chunk_chars) continue;
        FlatMemoryChunk fc;
        fc.text = body;
        fc.heading_path = chunk.section;
        fc.date = date;
        fc.is_decision_like = memory_chunk_is_decision_like(chunk.section, body,
                                                            /*default_decision_like=*/false);
        out.push_back(std::move(fc));
    }
    return out;
}

// =========================================================================
// X72: shared ISO-8601 <-> epoch-ms helpers (used by the openclaw and
// gemini_cli readers; parse_claude_code never parsed timestamps — it
// passed the source string through — so there was no helper to reuse).
// =========================================================================

int64_t iso8601_to_epoch_ms(const std::string& iso) {
    // "YYYY-MM-DDTHH:MM:SS[.frac][Z|+hh:mm]" — every source format here
    // stores UTC; a zone suffix is accepted but not shifted (same
    // assumption main.cpp's to_db_ts already makes for Claude exports).
    if (iso.size() < 19) return -1;
    auto digits = [&](size_t pos, int len, int& out) {
        for (size_t i = pos; i < pos + static_cast<size_t>(len); ++i)
            if (iso[i] < '0' || iso[i] > '9') return false;
        out = std::stoi(iso.substr(pos, len));
        return true;
    };
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (!digits(0, 4, y) || (iso[4] != '-' && iso[4] != '/') ||
        !digits(5, 2, mo) || (iso[7] != '-' && iso[7] != '/') ||
        !digits(8, 2, d) || (iso[10] != 'T' && iso[10] != ' ') ||
        !digits(11, 2, h) || iso[13] != ':' || !digits(14, 2, mi) ||
        iso[16] != ':' || !digits(17, 2, s))
        return -1;
    int ms = 0;
    size_t p = 19;
    if (p < iso.size() && iso[p] == '.') {
        ++p;
        int frac = 0, n = 0;
        while (p < iso.size() && n < 3 && iso[p] >= '0' && iso[p] <= '9') {
            frac = frac * 10 + (iso[p] - '0');
            ++p; ++n;
        }
        while (n < 3) { frac *= 10; ++n; }
        ms = frac;
    }
    std::tm tmv{};
    tmv.tm_year = y - 1900;
    tmv.tm_mon = mo - 1;
    tmv.tm_mday = d;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_sec = s;
    tmv.tm_isdst = 0;
    const std::time_t t = timegm(&tmv);   // UTC (macOS/Linux)
    if (t == static_cast<std::time_t>(-1)) return -1;
    return static_cast<int64_t>(t) * 1000 + ms;
}

std::string epoch_ms_to_iso8601(int64_t ms) {
    int64_t sec = ms / 1000;
    int msec = static_cast<int>(ms % 1000);
    if (msec < 0) { msec += 1000; --sec; }
    const std::time_t t = static_cast<std::time_t>(sec);
    std::tm tmv{};
    gmtime_r(&t, &tmv);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec, msec);
    return buf;
}

namespace {

// --- X72 shape probes for detect_conversation_format (rules 1-6) ------

/// True if the file parses as JSON and its first object (the document
/// itself, or its first array element) has `key`.
bool first_json_object_has_key(const fs::path& file, const std::string& key) {
    std::ifstream in(file);
    if (!in) return false;
    json doc;
    try { in >> doc; } catch (...) { return false; }
    const json* first = nullptr;
    if (doc.is_array() && !doc.empty() && doc[0].is_object()) first = &doc[0];
    else if (doc.is_object()) first = &doc;
    return first && first->contains(key);
}

/// True if the file's first non-blank line parses standalone and is an
/// OpenClaw session header: {"type":"session", ..., "id": ...}.
bool jsonl_opens_session_header(const fs::path& file) {
    std::ifstream in(file);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        const size_t a = line.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) continue;   // blank, keep scanning
        try {
            json ev = json::parse(line.substr(a));
            return ev.is_object() && ev.value("type", "") == "session" &&
                   ev.contains("id");
        } catch (...) {
            return false;   // first non-blank line decides
        }
    }
    return false;
}

/// True if the file is a Gemini CLI chat JSON: top-level object with
/// BOTH `sessionId` AND `projectHash`.
bool gemini_chat_shape(const fs::path& file) {
    std::ifstream in(file);
    if (!in) return false;
    json doc;
    try { in >> doc; } catch (...) { return false; }
    return doc.is_object() && doc.contains("sessionId") &&
           doc.contains("projectHash");
}

/// True if `path` is a SQLite file whose `sessions` table has the
/// columns (id, source, started_at) — the Hermes state.db shape.
/// Opened strictly read-only; never writes, never creates a WAL.
bool hermes_db_shape(const std::string& path) {
    sqlite3* db = nullptr;
    const std::string uri = "file:" + path + "?mode=ro";
    if (sqlite3_open_v2(uri.c_str(), &db,
                        SQLITE_OPEN_READONLY | SQLITE_OPEN_URI,
                        nullptr) != SQLITE_OK) {
        if (db) sqlite3_close_v2(db);
        return false;
    }
    bool ok = false;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA table_info(sessions)", -1, &st,
                           nullptr) == SQLITE_OK) {
        std::set<std::string> cols;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const auto* c = sqlite3_column_text(st, 1);
            if (c) cols.insert(reinterpret_cast<const char*>(c));
        }
        ok = cols.count("id") > 0 && cols.count("source") > 0 &&
             cols.count("started_at") > 0;
    }
    if (st) sqlite3_finalize(st);
    sqlite3_close_v2(db);
    return ok;
}

} // anonymous

ConversationFormat detect_conversation_format(const std::string& path) {
    // X72 rules 1-6 run BEFORE the Claude Code / Claude web / Telegram
    // sniff below, and only where the new shape is unambiguous.
    {
        std::error_code ec;
        if (fs::is_directory(path, ec)) {
            // Rule 1: OpenClaw's session index — sessions.json whose first
            // object carries agentId; the siblings are session JSONL.
            const fs::path idx = fs::path(path) / "sessions.json";
            if (fs::exists(idx) && first_json_object_has_key(idx, "agentId"))
                return ConversationFormat::OpenClaw;
            // Rule 2: directory whose first *.jsonl opens with a session
            // header line.
            std::vector<fs::path> jsonls;
            for (auto& e : fs::directory_iterator(path))
                if (e.is_regular_file() && e.path().extension() == ".jsonl")
                    jsonls.push_back(e.path());
            std::sort(jsonls.begin(), jsonls.end());
            if (!jsonls.empty() && jsonl_opens_session_header(jsonls.front()))
                return ConversationFormat::OpenClaw;
            // Rule 6: directory whose chats/ subdir holds a Gemini CLI
            // session-*.json (the ~/.gemini/tmp/<hash>/ layout).
            const fs::path chats = fs::path(path) / "chats";
            if (fs::is_directory(chats)) {
                std::vector<fs::path> cands;
                for (auto& e : fs::directory_iterator(chats))
                    if (e.is_regular_file() &&
                        e.path().filename().string().rfind("session-", 0) == 0 &&
                        e.path().extension() == ".json")
                        cands.push_back(e.path());
                std::sort(cands.begin(), cands.end());
                for (const auto& c : cands)
                    if (gemini_chat_shape(c)) return ConversationFormat::GeminiCli;
            }
        } else {
            const fs::path p(path);
            const std::string ext = p.extension().string();
            // Rule 3: a single OpenClaw session JSONL.
            if (ext == ".jsonl" && jsonl_opens_session_header(p))
                return ConversationFormat::OpenClaw;
            // Rule 4: a Hermes state.db.
            if ((ext == ".db" || ext == ".sqlite" || ext == ".sqlite3") &&
                hermes_db_shape(path))
                return ConversationFormat::Hermes;
            // Rule 5: a single Gemini CLI chat JSON.
            if (ext == ".json" && gemini_chat_shape(p))
                return ConversationFormat::GeminiCli;
        }
    }

    std::ifstream in(path);
    if (!in) return ConversationFormat::Unknown;

    // JSONL check first: peek at the first non-blank line and see if it
    // parses standalone as a Claude Code event — a whole-file json::parse
    // would fail on real JSONL (multiple top-level values), so this has
    // to happen before attempting the full-document parse below.
    {
        std::string first_line;
        while (std::getline(in, first_line)) {
            auto t = first_line;
            size_t a = t.find_first_not_of(" \t\r\n");
            if (a == std::string::npos) continue;  // blank, keep scanning
            t = t.substr(a);
            try {
                json ev = json::parse(t);
                if (ev.is_object() && ev.contains("type") &&
                    (ev.value("type", "") == "user" || ev.value("type", "") == "assistant") &&
                    ev.contains("message")) {
                    return ConversationFormat::ClaudeCode;
                }
            } catch (...) {
                // not a standalone-parseable line; fall through to whole-
                // document JSON parse below.
            }
            break;
        }
    }

    in.clear();
    in.seekg(0);
    json doc;
    try {
        in >> doc;
    } catch (...) {
        return ConversationFormat::Unknown;
    }

    // Claude web export: array of conversation objects, or {"conversations":[...]}.
    json convs;
    if (doc.is_array()) convs = doc;
    else if (doc.is_object() && doc.contains("conversations") && doc["conversations"].is_array())
        convs = doc["conversations"];
    if (convs.is_array() && !convs.empty() && convs[0].is_object() &&
        (convs[0].contains("chat_messages") || convs[0].contains("messages")) &&
        convs[0].contains("uuid")) {
        return ConversationFormat::ClaudeWeb;
    }

    if (doc.is_object()) {
        // Telegram: single-chat export (top-level "messages") or full
        // multi-chat export ("chats":{"list":[...]}).
        if (doc.contains("messages") && doc["messages"].is_array()) {
            return ConversationFormat::Telegram;
        }
        if (doc.contains("chats") && doc["chats"].is_object() &&
            doc["chats"].contains("list")) {
            return ConversationFormat::Telegram;
        }
        // Claude memories.json: single object, no message/conversation
        // structure at all, just a narrative blob + account id.
        if (doc.contains("conversations_memory")) {
            return ConversationFormat::ClaudeMemories;
        }
    }
    if (doc.is_array() && !doc.empty() && doc[0].is_object() &&
        doc[0].contains("conversations_memory")) {
        return ConversationFormat::ClaudeMemories;
    }

    return ConversationFormat::Unknown;
}

// =========================================================================
// Conversation parsers
// =========================================================================

namespace fs = std::filesystem;

namespace {

/// Trim ASCII whitespace from both ends.
std::string trim(std::string s) {
    auto issp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && issp((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && issp((unsigned char)s.back()))  s.pop_back();
    return s;
}

/// Strip inline tool-call trace lines that some Claude clients/hooks render
/// as literal text inside an assistant text block — lines like
/// `⚙️ ragger_search: "..."` or `🔍 session_search: "..."`. These are
/// UI chrome for a tool invocation, not conversational content, and
/// duplicate what the actual tool_use/tool_result blocks already carry
/// (which extract_claude_text already excludes). Matched by the leading
/// glyph + "name: " shape rather than a fixed tool-name list, so it covers
/// any current or future tool without needing updates here.
std::string strip_tool_trace_lines(const std::string& text) {
    static const std::regex trace_line(
        R"(^[ \t]*(?:⚙️|🔍|🔧|🛠️)[ \t]*[A-Za-z0-9_]+:.*$\n?)",
        std::regex::multiline);
    return std::regex_replace(text, trace_line, "");
}

/// Extract text from a Claude message body. The body may be a raw string or
/// an array of content blocks; only type=="text" blocks contribute (tool
/// blocks / thinking blocks aren't conversational and would pollute search).
std::string extract_claude_text(const json& content) {
    if (content.is_string()) return trim(strip_tool_trace_lines(content.get<std::string>()));
    if (!content.is_array()) return "";
    std::vector<std::string> parts;
    for (const auto& block : content) {
        if (!block.is_object()) continue;
        if (block.value("type", "") == "text") {
            auto t = trim(strip_tool_trace_lines(block.value("text", "")));
            if (!t.empty()) parts.push_back(t);
        }
    }
    std::string joined;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) joined += "\n\n";
        joined += parts[i];
    }
    return joined;
}

/// "2024-10-15" → "2024-10-15 00:00:00" for lexical comparison against the
/// stored ts. The export timestamps are ISO-8601 (with "T" + zone); since we
/// only need <, ==, > we can compare the first 10 characters directly.
std::string date_only(const std::string& iso) {
    if (iso.size() >= 10) return iso.substr(0, 10);
    return iso;
}

} // anonymous

std::vector<ImportTurn> parse_claude_code(const std::string& path_str) {
    std::vector<ImportTurn> out;
    fs::path root(path_str);
    std::vector<fs::path> files;
    if (fs::is_directory(root)) {
        for (auto& e : fs::directory_iterator(root)) {
            if (e.is_regular_file() && e.path().extension() == ".jsonl") {
                files.push_back(e.path());
            }
        }
        std::sort(files.begin(), files.end());
    } else {
        files.push_back(root);
    }

    struct Pending { std::string ts, text, sid; };

    for (const auto& jf : files) {
        std::ifstream in(jf);
        if (!in) continue;
        std::string line;
        std::optional<Pending> pending;
        const std::string default_sid = jf.stem().string();

        while (std::getline(in, line)) {
            line = trim(line);
            if (line.empty()) continue;
            json ev;
            try { ev = json::parse(line); } catch (...) { continue; }

            auto etype = ev.value("type", "");
            if (etype != "user" && etype != "assistant") continue;

            json msg = ev.value("message", json::object());
            std::string text = extract_claude_text(msg.value("content", json()));
            if (text.empty()) continue;

            std::string ts  = ev.value("timestamp", "");
            std::string sid = ev.value("sessionId", default_sid);

            if (etype == "user") {
                if (pending) {
                    out.push_back({pending->ts, pending->text, "", pending->sid, "claude-code"});
                }
                pending = Pending{ts, text, sid};
            } else { // assistant
                if (pending) {
                    out.push_back({pending->ts, pending->text, text, pending->sid, "claude-code"});
                    pending.reset();
                }
            }
        }
        if (pending) {
            out.push_back({pending->ts, pending->text, "", pending->sid, "claude-code"});
        }
    }
    return out;
}

std::vector<ImportTurn> parse_claude_web(const std::string& path_str) {
    std::vector<ImportTurn> out;
    std::ifstream in(path_str);
    if (!in) return out;
    json doc;
    try { in >> doc; } catch (...) { return out; }

    // Some exports wrap the array in {"conversations": [...]}.
    json convs;
    if (doc.is_array()) convs = doc;
    else if (doc.is_object() && doc.contains("conversations")) convs = doc["conversations"];
    else return out;

    struct Pending { std::string ts, text; };

    for (const auto& conv : convs) {
        if (!conv.is_object()) continue;
        std::string sid = conv.value("uuid", "");
        json msgs = conv.contains("chat_messages") ? conv["chat_messages"]
                  : conv.contains("messages")      ? conv["messages"]
                                                   : json::array();

        std::optional<Pending> pending;
        for (const auto& m : msgs) {
            if (!m.is_object()) continue;
            std::string sender = m.value("sender", m.value("role", ""));
            std::string text;
            if (m.contains("text") && m["text"].is_string()) text = trim(m.value("text", ""));
            else text = extract_claude_text(m.value("content", json()));
            if (text.empty()) continue;
            std::string ts = m.value("created_at", m.value("timestamp", ""));

            if (sender == "human" || sender == "user") {
                if (pending) out.push_back({pending->ts, pending->text, "", sid, "claude-web"});
                pending = Pending{ts, text};
            } else if (sender == "assistant" || sender == "claude") {
                if (pending) {
                    out.push_back({pending->ts, pending->text, text, sid, "claude-web"});
                    pending.reset();
                }
            }
        }
        if (pending) out.push_back({pending->ts, pending->text, "", sid, "claude-web"});
    }
    return out;
}

namespace {

/// Flatten a Telegram "text" field back into Markdown. The field is either
/// a plain string or an array mixing plain strings with entity objects
/// (`{"type":"bold","text":".."}`). Telegram stores the *rendered* text plus
/// entity spans, so the Markdown the agent sent is only recoverable by
/// re-wrapping each entity — without this a reply's code spans, fences and
/// links come back as bare text and no longer match what was captured live.
/// Unknown entity types fall back to their plain text.
std::string extract_telegram_text(const json& text_field) {
    if (text_field.is_string()) return trim(text_field.get<std::string>());
    if (!text_field.is_array()) return "";
    std::string out;
    for (const auto& piece : text_field) {
        if (piece.is_string()) {
            out += piece.get<std::string>();
            continue;
        }
        if (!piece.is_object()) continue;
        const std::string type = piece.value("type", "");
        const std::string text = piece.value("text", "");
        if (type == "bold")                 out += "**" + text + "**";
        else if (type == "italic")          out += "*" + text + "*";
        else if (type == "strikethrough")   out += "~~" + text + "~~";
        else if (type == "spoiler")         out += "||" + text + "||";
        else if (type == "code")            out += "`" + text + "`";
        else if (type == "pre") {
            const std::string lang = piece.value("language", "");
            out += "```" + lang + "\n" + text;
            if (!text.empty() && text.back() != '\n') out += "\n";
            out += "```";
        }
        else if (type == "text_link")       out += "[" + text + "](" + piece.value("href", "") + ")";
        else if (type == "blockquote") {
            std::string q = text;
            std::string acc = "> ";
            for (const char c : q) { acc += c; if (c == '\n') acc += "> "; }
            out += acc;
        }
        else                                out += text;   // plain, link, mention, ...
    }
    return trim(out);
}

/// Pick the richest text representation a Telegram message offers.
///
/// Exports come in two shapes. Older ones put the formatting inline: "text"
/// is an array mixing plain strings with entity objects. Newer ones (and the
/// full-account export) put a RENDERED plain string in "text" and the spans in
/// a parallel "text_entities" array. Reading "text" alone in the second shape
/// silently drops every code span, fence and link target, so an imported reply
/// no longer matches what live capture stored — measured on a real export,
/// similarity fell to 0.90 and the two texts shared no common substring.
/// "text_entities" carries the same {type, text} objects the array form uses,
/// so it feeds the same flattener.
std::string telegram_message_text(const json& m) {
    const json& entities = m.contains("text_entities") ? m["text_entities"] : json();
    if (entities.is_array() && !entities.empty())
        return extract_telegram_text(entities);
    return extract_telegram_text(m.value("text", json("")));
}

/// Strip the Hermes status preamble from an assistant bubble.
///
/// The gateway EDITS one Telegram message while a turn runs, so the exported
/// bubble is the accumulated tool-progress lines ("\xF0\x9F\x93\x84 Reading https://...",
/// "\xF0\x9F\x92\xBB terminal", "\xF0\x9F\xA7\xA0 Updating memory...") and provider warnings, followed by
/// the actual reply. Importing the bubble whole is why imported assistant
/// text did not match what live capture stored.
///
/// Only the LEADING lines are removed, and only while they look like status:
/// a line opening with a pictograph (the tool icons — a shape test, so new
/// tools need no list), a blank line, or a short truncated continuation line
/// ("cd ~/.hermes/cache/we...") following one. The first line that looks
/// like prose ends the strip, so reply text is never touched.
bool starts_with_pictograph(const std::string& line) {
    if (line.empty()) return false;
    const auto b0 = static_cast<unsigned char>(line[0]);
    if (b0 < 0x80) return false;
    unsigned cp = 0;
    if ((b0 & 0xF8) == 0xF0 && line.size() >= 4)
        cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(line[1]) & 0x3Fu) << 12) |
             ((static_cast<unsigned char>(line[2]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(line[3]) & 0x3Fu);
    else if ((b0 & 0xF0) == 0xE0 && line.size() >= 3)
        cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(line[1]) & 0x3Fu) << 6) |
             (static_cast<unsigned char>(line[2]) & 0x3Fu);
    else return false;
    // Emoji and the dingbat/arrow/technical symbols the gateway uses for
    // status lines: â¹ (info), âª (redirected), â³, â , ð§  ...
    return (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF) ||
           (cp >= 0x2190 && cp <= 0x21FF) || (cp >= 0x2300 && cp <= 0x23FF) ||
           (cp >= 0x2B00 && cp <= 0x2BFF) || cp == 0x2139;
}

std::string strip_tool_preamble(const std::string& text) {
    std::vector<std::string> lines;
    std::string cur;
    for (const char c : text) {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else cur += c;
    }
    lines.push_back(cur);

    const auto ends_truncated = [](const std::string& l) {
        return l.size() >= 3 && (l.compare(l.size() - 3, 3, "...") == 0 ||
                                 l.compare(l.size() - 3, 3, "\xE2\x80\xA6") == 0);
    };

    // A fenced block belongs to the preamble too: the gateway renders the
    // command it is about to run as ```shell ...``` BEFORE the status line
    // ("💻 terminal"), so the bubble's first line is a fence, not a
    // pictograph, and a pictograph-only scan stops before it ever sees one.
    const auto fence_at = [&](size_t k) {
        return k < lines.size() && trim(lines[k]).starts_with("```");
    };
    // Index just past the fenced block opening at `k`; k itself if unclosed,
    // so an unterminated fence can never swallow the rest of the reply.
    const auto skip_fence = [&](size_t k) {
        for (size_t j = k + 1; j < lines.size(); ++j)
            if (trim(lines[j]).starts_with("```")) return j + 1;
        return k;
    };

    size_t i = 0;
    bool stripped = false;
    while (i < lines.size()) {
        const std::string line = trim(lines[i]);
        if (starts_with_pictograph(line))                { ++i; stripped = true; continue; }
        if (stripped && line.empty())                    { ++i; continue; }
        if (stripped && line.size() <= 200 && ends_truncated(line)) { ++i; continue; }
        if (fence_at(i)) {
            // Consume it only if it is really status scaffolding — that is,
            // if a status line has already been seen, or one follows this
            // block. A reply may legitimately OPEN with a code block, and
            // that must survive untouched.
            const size_t after = skip_fence(i);
            if (after == i) break;                       // unclosed fence: leave it
            size_t k = after;
            while (k < lines.size() && trim(lines[k]).empty()) ++k;
            if (stripped || starts_with_pictograph(trim(lines[k < lines.size() ? k : i]))) {
                i = after;
                stripped = true;
                continue;
            }
            break;
        }
        break;
    }
    if (!stripped) return text;

    std::string out;
    for (size_t j = i; j < lines.size(); ++j) {
        if (j > i) out += "\n";
        out += lines[j];
    }
    return trim(out);
}

/// True if `text` is a bare control command that should never be stored as
/// conversation content: a slash-command (e.g. "/stop", "/model", "/reset",
/// with or without trailing arguments) or one of the bare no-slash keywords
/// users type as an interrupt ("stop", "wait" — case-insensitive, exact
/// match only, so "please wait" or "stopwatch" are NOT treated as commands).
bool is_bare_command(const std::string& text) {
    if (text.empty()) return false;
    if (text[0] == '/') return true;
    std::string lower = text;
    for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower == "stop" || lower == "wait";
}

/// Parse one chat object (has "messages"; may or may not have "name")
/// into ImportTurns, appending onto `out`. Session identity: Telegram has
/// no session concept, but the user's `/new` command messages mark exact
/// boundaries where the live agent minted a fresh session. We mint
/// synthetic GUIDs (telegram-import-0001, -0002, ...) and roll to the
/// next on every `/new`. The `/new` message itself is a command, not
/// conversation — it is dropped. Other bare commands (/stop, /model, plain
/// "stop"/"wait", etc.) are dropped too but do NOT roll the session.
void parse_telegram_chat(const json& chat, const std::string& self_name,
                          std::vector<ImportTurn>& out) {
    if (!chat.is_object() || !chat.contains("messages")) return;

    int session_no = 1;
    auto session_guid = [&]() {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "telegram-import-%04d", session_no);
        return std::string(buf);
    };

    struct Block { bool is_self; std::string ts; std::string text; std::string sid; };
    std::vector<Block> blocks;
    // Set when a user bubble was dropped as a command: the agent's reply to
    // it must be dropped too (see below), until the next real user message.
    bool drop_bot_reply = false;

    for (const auto& m : chat["messages"]) {
        if (!m.is_object()) continue;
        if (m.value("type", "") != "message") continue;  // skip service events
        std::string text = telegram_message_text(m);
        if (text.empty()) continue;
        std::string from = m.value("from", "");
        bool is_self = (from == self_name);
        std::string ts = m.value("date", "");

        // Session boundary: a user message that is the /new command.
        if (is_self && (text == "/new" || text.rfind("/new ", 0) == 0)) {
            ++session_no;
            drop_bot_reply = true;   // "new session" confirmation isn't content
            continue;  // command, not conversation
        }

        // Other bare commands (/stop, /model, /reset, plain "stop"/"wait",
        // etc.) are control chatter, not conversation content — drop them
        // without touching session numbering.
        if (is_self && is_bare_command(text)) { drop_bot_reply = true; continue; }

        // The agent's answer to a dropped command (the /memory listing, the
        // /model confirmation, ...) is control chatter too, and it is NOT
        // part of the previous turn's reply — merging it there is what made
        // imported assistant text differ from what was captured live.
        if (!is_self && drop_bot_reply) continue;
        if (is_self) drop_bot_reply = false;

        // Status preamble (tool progress, provider warnings) is not reply
        // content — the gateway edits it into the same bubble as the reply.
        if (!is_self) {
            text = strip_tool_preamble(text);
            if (text.empty()) continue;
        }

        // Merge consecutive same-sender bubbles — but never across a
        // session boundary (sid mismatch breaks the merge naturally).
        // Consecutive bubbles from the same sender are one statement: the
        // user adding to a prompt the agent has not answered yet (steering),
        // or the agent continuing a long reply. Joined with a blank line so
        // the result reads as one message, matching what capture stores.
        if (!blocks.empty() && blocks.back().is_self == is_self &&
            blocks.back().sid == session_guid()) {
            blocks.back().text += "\n\n" + text;
        } else {
            blocks.push_back({is_self, ts, text, session_guid()});
        }
    }

    std::optional<Block> pending_user;
    for (const auto& b : blocks) {
        if (b.is_self) {
            if (pending_user) {
                // Two user blocks in a row shouldn't happen (merged above),
                // but guard anyway: flush the stale one with no reply.
                out.push_back({pending_user->ts, pending_user->text, "", pending_user->sid, "telegram"});
            }
            pending_user = b;
        } else {
            if (pending_user) {
                // A reply from a different session than its prompt means a
                // /new landed between them — don't pair across it.
                if (pending_user->sid == b.sid) {
                    out.push_back({pending_user->ts, pending_user->text, b.text, b.sid, "telegram"});
                } else {
                    out.push_back({pending_user->ts, pending_user->text, "", pending_user->sid, "telegram"});
                }
                pending_user.reset();
            }
            // Leading assistant-only blocks (no prior user turn) are dropped —
            // nothing to anchor them to.
        }
    }
    if (pending_user) {
        out.push_back({pending_user->ts, pending_user->text, "", pending_user->sid, "telegram"});
    }
}

} // anonymous

std::vector<ImportTurn> parse_telegram(const std::string& path_str, const std::string& self_name) {
    std::vector<ImportTurn> out;
    std::ifstream in(path_str);
    if (!in) return out;
    json doc;
    try { in >> doc; } catch (...) { return out; }
    if (!doc.is_object()) return out;

    if (doc.contains("messages")) {
        // Single-chat export: the document itself is the chat object.
        parse_telegram_chat(doc, self_name, out);
    } else if (doc.contains("chats") && doc["chats"].is_object() &&
               doc["chats"].contains("list")) {
        for (const auto& chat : doc["chats"]["list"]) {
            parse_telegram_chat(chat, self_name, out);
        }
    }
    // X72: the shared filter chain now lives in apply_import_filters. The
    // telegram chat loop above already applied it inline while scanning
    // (bare commands and their bot replies dropped before bubble-merge,
    // preamble stripped per bubble), so this pass is a no-op here — it is
    // called for the contract, not to change behaviour.
    apply_import_filters(out);
    return out;
}

// =========================================================================
// X72: the shared filter chain (design §1 step 5), lifted out of
// parse_telegram_chat's inline loop so every source runs the same rules.
// Operates on already-paired turns:
//   * a user turn whose text is a bare command is dropped, and the NEXT
//     turn's assistant reply is dropped with it (the drop_bot_reply flag);
//   * an assistant text is stripped of the Hermes status preamble
//     (strip_tool_preamble); empty after the strip leaves no assistant text;
//   * a turn with empty user text is dropped.
// =========================================================================

void apply_import_filters(std::vector<ImportTurn>& inout) {
    std::vector<ImportTurn> kept;
    kept.reserve(inout.size());
    bool drop_bot_reply = false;
    for (auto& t : inout) {
        if (drop_bot_reply) {
            // The agent's answer to a dropped command is control chatter
            // too — drop the reply, keep the (real) user side of its turn.
            t.assistant_text.clear();
            t.assistant_source_id.clear();
            drop_bot_reply = false;
        }
        if (is_bare_command(t.user_text)) {
            drop_bot_reply = true;
            continue;
        }
        if (!t.assistant_text.empty()) {
            t.assistant_text = strip_tool_preamble(t.assistant_text);
            if (t.assistant_text.empty()) t.assistant_source_id.clear();
        }
        if (t.user_text.empty()) continue;
        kept.push_back(std::move(t));
    }
    inout.swap(kept);
}

std::string normalize_date_arg(const std::string& s) {
    if (s.empty()) return s;
    std::string y, m, d;
    auto digits = [](const std::string& x) {
        return !x.empty() && std::all_of(x.begin(), x.end(),
            [](unsigned char c) { return std::isdigit(c) != 0; });
    };
    if (s.size() == 10 && s[4] == '-' && s[7] == '-') {
        y = s.substr(0, 4); m = s.substr(5, 2); d = s.substr(8, 2);
    } else if (s.size() == 8) {
        y = s.substr(0, 4); m = s.substr(4, 2); d = s.substr(6, 2);
    } else if (s.size() == 6) {
        // YYMMDD (the documented --date=[CC]YYMMDD short form): century 20.
        y = "20" + s.substr(0, 2); m = s.substr(2, 2); d = s.substr(4, 2);
    } else {
        throw std::invalid_argument("date must be YYYY-MM-DD, YYYYMMDD or YYMMDD: " + s);
    }
    if (!digits(y) || !digits(m) || !digits(d))
        throw std::invalid_argument("date must be YYYY-MM-DD, YYYYMMDD or YYMMDD: " + s);
    int mi = std::stoi(m), di = std::stoi(d), yi = std::stoi(y);
    static const int dim[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = (yi % 4 == 0 && yi % 100 != 0) || yi % 400 == 0;
    if (mi < 1 || mi > 12 || di < 1 || di > dim[mi-1] + ((mi == 2 && leap) ? 1 : 0))
        throw std::invalid_argument("not a calendar date: " + s);
    return y + "-" + m + "-" + d;
}

std::vector<ImportTurn> filter_turns(const std::vector<ImportTurn>& turns,
                                     const TurnFilter& f_in) {
    TurnFilter f = f_in;
    f.since = normalize_date_arg(f.since);
    f.until = normalize_date_arg(f.until);
    std::vector<ImportTurn> out;
    out.reserve(turns.size());
    for (const auto& t : turns) {
        if (!f.session.empty() && t.session_id != f.session) continue;
        if (!f.since.empty() || !f.until.empty()) {
            std::string d = date_only(t.timestamp);
            if (d.empty()) continue;
            if (!f.since.empty() && d <  f.since) continue;
            if (!f.until.empty() && d >= f.until) continue;
        }
        out.push_back(t);
    }
    return out;
}

bool is_synthetic_session_guid(const std::string& guid) {
    if (guid.empty()) return true;
    std::string lower;
    lower.reserve(guid.size());
    for (char c : guid) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lower == "telegram-import" || lower.rfind("telegram-import-", 0) == 0) return true;
    if (lower.find("test") != std::string::npos) return true;
    if (lower.find("debug") != std::string::npos) return true;
    if (lower.find("synthetic") != std::string::npos) return true;
    return false;
}

// =========================================================================
// X72: single dispatch point for the multi-source formats, and their
// default paths. main.cpp's `import-conversations` calls parse_import_source
// for OpenClaw / Hermes / Gemini CLI; claude code/web/telegram stay on
// their existing branches.
// =========================================================================

std::vector<ImportTurn> parse_import_source(ConversationFormat fmt,
                                            const std::string& path,
                                            bool include_deleted) {
    switch (fmt) {
        case ConversationFormat::OpenClaw:   return parse_openclaw(path, include_deleted);
        case ConversationFormat::Hermes:     return parse_hermes(path);
        case ConversationFormat::GeminiCli:  return parse_gemini_cli(path);
        default:                             return {};
    }
}

std::string default_import_path(const std::string& format) {
    if (format == "openclaw")   return expand_path("~/.openclaw/agents/main/sessions");
    if (format == "hermes")     return expand_path("~/.hermes/state.db");
    if (format == "gemini_cli") return expand_path("~/.gemini/tmp");
    return "";
}

// =========================================================================
// Hand-authored note import (knowledge kind='note')
// =========================================================================

std::vector<SummaryImport> load_summary_files(const std::vector<std::string>& paths) {
    std::vector<SummaryImport> out;
    for (const auto& p : paths) {
        std::ifstream in(p);
        if (!in) continue;
        std::stringstream ss;
        ss << in.rdbuf();
        std::string body = trim(ss.str());
        if (body.empty()) continue;
        SummaryImport s;
        s.text = body;
        s.tags = fs::path(p).stem().string();
        out.push_back(std::move(s));
    }
    return out;
}

std::vector<SummaryImport> load_summary_jsonl(const std::string& path) {
    std::vector<SummaryImport> out;
    std::ifstream in(path);
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty()) continue;
        json j;
        try { j = json::parse(t); } catch (...) { continue; }
        if (!j.is_object() || !j.contains("text")) continue;
        SummaryImport s;
        s.text      = trim(j.value("text", ""));
        s.tags      = j.value("tags", "");
        s.timestamp = j.value("timestamp", "");
        if (s.text.empty()) continue;
        out.push_back(std::move(s));
    }
    return out;
}

bool do_import(RaggerMemory &memory,
               const std::string &filepath,
               int min_chunk_size,
               const std::string &title,
               int year,
               const std::string &tags) {
    if (!fs::exists(filepath)) {
        throw std::runtime_error(std::format(ragger::lang::ERR_FILE_NOT_FOUND, filepath));
    }

    // A document is identified by its path: refuse the same file twice,
    // before reading or chunking anything. Re-importing means deleting the
    // old document first.
    const std::string doc_path = ragger::collapse_home(filepath);
    if (auto existing = memory.find_document_source(doc_path); !existing.is_null()) {
        std::println(ragger::lang::MSG_DOC_ALREADY_IMPORTED, doc_path,
                     existing["id"].get<long long>(),
                     existing["title"].get<std::string>(),
                     existing["imported_at"].get<std::string>());
        return false;
    }

    std::string text = ragger::read_file_to_string(filepath);

    auto chunks = ragger::chunk_markdown(text, min_chunk_size);

    auto filename = fs::path(filepath).filename().string();
    std::println(ragger::lang::MSG_IMPORTING_CHUNKS, chunks.size(), filename);

    // Single timestamp shared across every chunk of this import (issue #48).
    std::string import_ts = ragger::db_timestamp();

    const int total = static_cast<int>(chunks.size());

    // Title/year/tags group and prioritise documents (issue #23 search).
    // `--title` overrides the default (filename stem); `--year`/`--tags`
    // come from the caller. All chunks of one file share these.
    const std::string doc_title = title.empty()
                                      ? fs::path(filepath).stem().string()
                                      : title;

    // Store every chunk first WITHOUT embedding (fast), then embed the whole
    // set in-process below (PHASE9B step 8 — no more one-subprocess-per-chunk).
    for (int i = 0; i < total; ++i) {
        ragger::DocumentChunk doc;
        doc.text        = ragger::clean_document_text(chunks[i].text);
        doc.title       = doc_title;
        doc.tags        = tags;
        doc.year        = year;
        doc.path        = doc_path;
        doc.chunk_index = i + 1;
        doc.imported_at = import_ts;

        const int id = memory.store_document(doc, /*defer_embedding=*/true);
        std::println(ragger::lang::MSG_IMPORT_CHUNK, (i + 1), total, std::to_string(id));
    }

    // PHASE9B step 8: embed IN-PROCESS with the embedder this process already
    // holds. This used to hand the bodies to EmbedExecutor, which spawned one
    // `ragger embed` subprocess per chunk and re-loaded the ONNX model every
    // time — a large import spent more time loading the model than embedding.
    // backfill_embeddings() embeds every row whose embedding is NULL, so the
    // scope is this import's chunks PLUS anything else still pending (an
    // earlier import with the model down, a crashed re-embed). That wider
    // scope is accepted: it is the same work `ragger re-embed` would do, just
    // done opportunistically here, and it is idempotent.
    const bool no_embeddings = memory.embeddings_unavailable();
    if (!no_embeddings)
        memory.backfill_embeddings();

    std::println(ragger::lang::MSG_IMPORT_DONE, chunks.size());
    if (no_embeddings)
        Diskerror::Logger::warn(std::format(ragger::lang::WARN_IMPORT_EMBED_SKIPPED,
                                            total, total));
    return true;
}

} // namespace ragger
