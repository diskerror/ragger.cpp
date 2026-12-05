#include "episode_boundaries.h"
#include "backoff.h"
#include "summarizer.h"
#include "summarizer_service.h"
#include "config_access.h"
#include "inference.h"
#include "api_formats.h"
#include "embedder.h"
#include "memory.h"
#include "sqlite/backend.h"
#include "test_env.h"

#include "check.h"
#include "util/utf8.h"
#include "nlohmann_json.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <print>
#include <string>
#include <thread>
#include <sqlite3.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using ragger::is_system_injected_turn;
using ragger::summarize_transcript;
using ragger::strip_thinking;

// System-injected user turns: should be detected (summarizer skips them).
void test_detects_system_markers() {
    std::print("  test_detects_system_markers...");

    CHECK(is_system_injected_turn(
        "[System note: Your previous turn was interrupted before you could "
        "process the last tool result(s)."));
    CHECK(is_system_injected_turn(
        "[Note: model was just switched from claude-sonnet-4-6 to "
        "claude-opus-4-8 via Anthropic. Adjust your self-identification.]"));
    CHECK(is_system_injected_turn(
        "[CONTEXT COMPACTION — REFERENCE ONLY] Earlier turns were compacted."));
    CHECK(is_system_injected_turn(
        "[IMPORTANT: Background process proc_b623911a9a5d completed (exit code 1)."));

    // Leading whitespace must not defeat detection.
    CHECK(is_system_injected_turn("   \n[System note: foo"));

    std::println(" ok");
}

// Genuine human messages: must NOT be treated as system-injected.
void test_ignores_human_turns() {
    std::print("  test_ignores_human_turns...");

    CHECK(!is_system_injected_turn("Next item: storing system messages."));
    CHECK(!is_system_injected_turn("stop. leaving it blank is appropriate."));
    CHECK(!is_system_injected_turn(""));
    // A bracketed but non-system opener is left alone.
    CHECK(!is_system_injected_turn("[note] check this out"));
    // OUT-OF-BAND wraps a real human message — intentionally NOT a marker.
    CHECK(!is_system_injected_turn(
        "[OUT-OF-BAND USER MESSAGE] actually, do it the other way"));

    std::println(" ok");
}

// Assistant-only turns (system-injected user side blanked upstream): the
// trivial-turn shortcut must return the assistant text cleanly, never a
// degenerate "User: " prefix or empty-prompt artifact. This path returns
// before any inference call, so an empty-endpoint client is safe.
void test_assistant_only_trivial() {
    std::print("  test_assistant_only_trivial...");

    ragger::InferenceClient inf({}, "", 4096);  // no endpoints — never called

    // Short assistant-only turn (<120 chars) → verbatim assistant text.
    auto s = summarize_transcript(inf, {{ std::string{}, "Stopped." }});
    CHECK(s == "Stopped.");

    // Empty user + empty assistant → empty (nothing to summarize).
    auto e = summarize_transcript(inf, {{ std::string{}, std::string{} }});
    CHECK(e.empty());

    // Normal short pair still joins user | assistant.
    auto p = summarize_transcript(inf, {{ "hi", "hello there" }});
    CHECK(p == "hi | hello there");

    std::println(" ok");
}

// Stripping: capture-time removal of leading system annotations.
void test_strip_system_prefix() {
    std::print("  test_strip_system_prefix...");
    using ragger::strip_system_injected_prefix;

    // The reported case: system note + the real one-word message.
    CHECK(strip_system_injected_prefix(
        "[System note: Your previous turn was interrupted before you could "
        "process the last tool result(s). The conversation history contains "
        "tool outputs you haven't responded to yet.]\n\nstop") == "stop");

    // Note with nothing after it → empty.
    CHECK(strip_system_injected_prefix(
        "[System note: interrupted, please continue.]\n\n").empty());

    // Model-switch note + real message.
    CHECK(strip_system_injected_prefix(
        "[Note: model was just switched from a to b via X.]\n\nturn 154")
        == "turn 154");

    // Stacked notes strip in sequence.
    CHECK(strip_system_injected_prefix(
        "[Note: model was just switched from a to b via X.]\n"
        "[System note: interrupted.]\n\ngo") == "go");

    // Leading whitespace before the marker is tolerated.
    CHECK(strip_system_injected_prefix("  \n[System note: x]\n\nhi") == "hi");

    // A normal human message is returned untouched (trimmed).
    CHECK(strip_system_injected_prefix("just a normal message")
        == "just a normal message");

    // Brackets inside the real message are preserved (only a LEADING marker
    // block is stripped).
    CHECK(strip_system_injected_prefix("use arr[0] not arr[1]")
        == "use arr[0] not arr[1]");

    // Unterminated note → nothing trustworthy follows → empty.
    CHECK(strip_system_injected_prefix(
        "[System note: truncated with no close").empty());

    std::println(" ok");
}

void test_strip_thinking() {
    std::print("  test_strip_thinking...");

    // Basic <think>…</think> block stripped
    CHECK(strip_thinking("<think>some reasoning</think>The actual answer.")
        == "The actual answer.");

    // Unterminated <think> — drop to end
    CHECK(strip_thinking("<think>reasoning never closed").empty());

    // Multiple blocks
    CHECK(strip_thinking("<think>a</think>Answer<think>b</think> here.")
        == "Answer here.");

    // Bare "Thinking Process:\n…\n\n" preamble
    CHECK(strip_thinking("Thinking Process:\n\n1. Do X\n2. Do Y\n\nThe real summary.")
        == "The real summary.");

    // Leading whitespace before preamble
    CHECK(strip_thinking("\n\nThinking Process:\nstuff\n\nActual answer here.")
        == "Actual answer here.");

    // Normal summary untouched
    CHECK(strip_thinking("Reid deployed the daemon successfully.")
        == "Reid deployed the daemon successfully.");

    // Empty input
    CHECK(strip_thinking("").empty());

    std::println(" ok");
}

// S14 (C m15): Endpoint::is_local() parses the host instead of matching
// substrings anywhere in the URL. Empty or schemeless URLs return false and
// must never throw.
void p10_endpoint_is_local() {
    std::println("  p10_endpoint_is_local...");
    auto local = [](const char* url) {
        return ragger::Endpoint("t", url).is_local();
    };
    CHECK(local("http://localhost:1234/v1"));
    CHECK(local("http://127.0.0.1:8080"));
    CHECK(local("http://192.168.1.5:1234/v1"));
    CHECK(local("http://10.0.0.7/v1"));
    CHECK(local("http://0.0.0.0:1234"));
    CHECK(local("http://[::1]:1234/v1"));
    CHECK(!local("https://api.openai.com/v1"));
    CHECK(!local("https://host110.example.com/v1"));
    CHECK(!local("https://10.example.com/v1"));
    CHECK(!local("https://api.example.com:8010/v1"));
    CHECK(!local("http://beelink:1234/v1"));
    CHECK(!local("http://user@api.example.com/v1"));
    CHECK(!local(""));
    std::println(" ok");
}

namespace {

// Minimal OpenAI-style stub: counts chat calls, replies with fixed content.
struct StubChat {
    int ls = -1;
    int port = 0;
    std::atomic<bool> running{true};
    std::atomic<int> calls{0};
    std::string reply;
    std::string finish;       // non-empty: sent as choices[0].finish_reason (set before use)
    // X69: sleep this long before answering each request (set before use) —
    // lets a test make the model path outlast run_session_now's timeout.
    std::chrono::milliseconds delay{0};
    mutable std::mutex bmu;   // read from system_of() on a const stub
    std::vector<std::string> bodies;
    std::thread srv;
    explicit StubChat(std::string reply_text) : reply(std::move(reply_text)) {
        ls = ::socket(AF_INET, SOCK_STREAM, 0);
        CHECK(ls >= 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        CHECK(::listen(ls, 8) == 0);
        socklen_t len = sizeof a;
        ::getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        srv = std::thread([this] {
            while (running.load()) {
                int c = ::accept(ls, nullptr, nullptr);
                if (c < 0) break;
                std::string req;
                char buf[8192];
                size_t hdr_end = std::string::npos;
                long long cl = -1;
                while (true) {
                    ssize_t n = ::recv(c, buf, sizeof buf, 0);
                    if (n <= 0) break;
                    req.append(buf, static_cast<size_t>(n));
                    if (hdr_end == std::string::npos) {
                        hdr_end = req.find("\r\n\r\n");
                        if (hdr_end != std::string::npos) {
                            std::string head = req.substr(0, hdr_end);
                            for (auto& ch : head) ch = static_cast<char>(::tolower(ch));
                            auto p = head.find("content-length:");
                            if (p != std::string::npos)
                                cl = std::stoll(head.substr(p + 15));
                            else
                                cl = 0;   // a GET (e.g. /v1/models) has no body
                        }
                    }
                    if (cl >= 0 && req.size() >= hdr_end + 4 + static_cast<size_t>(cl))
                        break;
                }
                if (cl >= 0) {
                    std::string body = req.substr(hdr_end + 4, static_cast<size_t>(cl));
                    if (body.find("\"messages\"") != std::string::npos) {
                        ++calls;
                        std::lock_guard<std::mutex> lk(bmu);
                        bodies.push_back(std::move(body));
                    }
                }
                if (delay.count() > 0)
                    std::this_thread::sleep_for(delay);   // X69
                const std::string body =
                    R"({"choices":[{"message":{"content":")" + reply + R"("})" +
                    (finish.empty() ? std::string() : R"(,"finish_reason":")" + finish + R"(")") +
                    R"(}]})";
                const std::string resp =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                    "Content-Length: " + std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body;
                ::send(c, resp.data(), resp.size(), 0);
                ::close(c);
            }
        });
    }
    ~StubChat() {
        running.store(false);
        ::close(ls);
        if (srv.joinable()) srv.join();
    }
    std::shared_ptr<ragger::InferenceClient> client() const {
        auto c = std::make_shared<ragger::InferenceClient>(
            std::vector<ragger::Endpoint>{ragger::Endpoint(
                "stub", "http://127.0.0.1:" + std::to_string(port) + "/v1")},
            "stub-model", 64);
        c->memory_model = "stub-model";
        c->timeout_sec = 5;
        return c;
    }
    // System-message content of the Nth captured chat request.
    std::string system_of(size_t idx) const {
        std::lock_guard<std::mutex> lk(bmu);
        if (idx >= bodies.size()) return {};
        nlohmann::json j = nlohmann::json::parse(bodies[idx]);
        for (auto& m : j["messages"])
            if (m.value("role", "") == "system")
                return m["content"].get<std::string>();
        return {};
    }
};

} // namespace


// PHASE1 Step 6: the summarizer resolves the inference client through a
// provider ONCE PER JOB — a job enqueued after the provider starts handing
// out a different client must observe the new one (C §1.3). LR S63: the
// turns used to be trivial and rode the "(skipped)" marker path; that skip
// is gone, so the turns are now long enough to reach the model path (a stub
// endpoint answers) and each row records its job's client memory_model.
void test_summarizer_provider_per_job(const std::string& base) {
    std::println("  test_summarizer_provider_per_job...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/sumprov";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;  // default: disabled — no embedding needed here
    ragger::sqlite::Backend backend(emb, db_path);

    StubChat stub("SUMMARY");
    int calls = 0;
    auto provider = [&calls, &stub]() -> std::shared_ptr<ragger::InferenceClient> {
        ++calls;
        auto c = stub.client();
        c->memory_model = "prov-model-" + std::to_string(calls);
        return c;
    };

    ragger::SummarizerService svc(backend, provider);
    svc.start();

    // Store turns AFTER start so the startup catch-up scan (empty DB)
    // cannot race them; enqueue explicitly. 20+20 words and >120 combined
    // chars: above the S62 floor AND past summarize_transcript's verbatim
    // shortcut, so the model path actually runs.
    std::string u, a;
    for (int i = 0; i < 20; ++i) u += "ques" + std::to_string(i) + " ";
    for (int i = 0; i < 20; ++i) a += "resp" + std::to_string(i) + " ";
    int t1 = backend.store_turn(u, a);
    int t2 = backend.store_turn(u + "x", a);
    CHECK(t1 > 0 && t2 > 0);
    svc.enqueue_turn(t1, u, a, "", "", "");
    svc.enqueue_turn(t2, u + "x", a, "", "", "");

    auto wait_for = [&](int turn_id) {
        for (int i = 0; i < 200 && !backend.turn_summary_exists(turn_id); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(backend.turn_summary_exists(turn_id));
    };
    wait_for(t1);
    wait_for(t2);
    svc.stop();

    // Read back the summary model names recorded per turn.
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto model_for = [&](int turn_id) -> std::string {
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db,
            "SELECT m.name FROM turn_summaries ts "
            "JOIN models m ON m.model_id = ts.summary_model_id "
            "WHERE ts.turn_id = ?", -1, &st, nullptr);
        sqlite3_bind_int(st, 1, turn_id);
        std::string name;
        if (sqlite3_step(st) == SQLITE_ROW)
            name = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
        return name;
    };
    const std::string m1 = model_for(t1);
    const std::string m2 = model_for(t2);
    sqlite3_close(db);

    // Both jobs got a provider-issued client, and each job saw its own
    // (distinct) client — a cached raw pointer could not do that.
    CHECK(m1.rfind("prov-model-", 0) == 0);
    CHECK(m2.rfind("prov-model-", 0) == 0);
    CHECK(m1 != m2);
    std::println(" OK (jobs saw {} and {})", m1, m2);
}

// LR S63 (replaces p6_test_live_enqueue_skipped): the trivial-turn skip is
// gone. A one-word exchange with NO inference server (provider -> nullptr)
// now goes through the S62 floor and lands a REAL turn_summaries row:
// text = the source, embedding/terms like any turn summary, summary_model_id = the
// turn's model (never the "(skipped)" pseudo-model, never text=''). The turn
// still leaves the unsummarized queue (the PHASE6 3 invariant, now carried
// by the floor), and the row is a normal row: an episode candidate.
void lr63_test_pleasantries_real_rows(const std::string& base, const std::string& model_dir) {
    std::println("  lr63_test_pleasantries_real_rows...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/lr63pleasant";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    // Real embedder when the model is present (the episode-candidate
    // predicate requires non-NULL embeddings); disabled otherwise and that
    // one assertion is skipped (never silently).
    const bool have_model = fs::exists(model_dir + "/model.onnx") ||
                            fs::exists(model_dir + "/onnx/model.onnx");
    std::unique_ptr<ragger::Embedder> emb = have_model
        ? std::make_unique<ragger::Embedder>(model_dir)
        : std::make_unique<ragger::Embedder>();
    ragger::sqlite::Backend backend(*emb, db_path);

    ragger::SummarizerService svc(backend, [] { return std::shared_ptr<ragger::InferenceClient>(nullptr); });
    svc.start();

    const std::string guid = "lr63-session";
    int t = backend.store_turn("hi", "ok", "", false, guid);
    CHECK(t > 0);
    svc.enqueue_turn(t, "hi", "ok", "turn-model-z", guid, "");

    bool marked = false;
    for (int i = 0; i < 100 && !backend.turn_summary_exists(t); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    marked = backend.turn_summary_exists(t);
    CHECK(marked);   // consumed WITHOUT inference (floor needs no endpoint)

    svc.enqueue_turn(t, "hi", "ok", "turn-model-z", guid, "");   // dup: no-op
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    svc.stop();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr);
        long long v = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int64(st, 0) : -1;
        sqlite3_finalize(st);
        return v;
    };
    // A REAL row, not a marker: text is the source, model is the turn's.
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries WHERE turn_id = " +
                 std::to_string(t) + " AND text = 'hi | ok'") == 1);
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries WHERE turn_id = " +
                 std::to_string(t) + " AND text = ''") == 0);
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries ts JOIN models m "
                 "ON m.model_id = ts.summary_model_id WHERE m.name = '(skipped)'") == 0);
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries ts JOIN models m "
                 "ON m.model_id = ts.summary_model_id WHERE ts.turn_id = " +
                 std::to_string(t) + " AND m.name = 'turn-model-z'") == 1);
    sqlite3_close(db);

    // Leaves the unsummarized queue (PHASE6 3 invariant).
    auto un = backend.unsummarized_turns(0);
    for (const auto& u : un) CHECK(u.turn_id != t);

    // A normal row: episode candidate (the candidate query excludes '' rows
    // and requires embeddings — needs the real model, see have_model above).
    if (have_model) {
        auto cands = backend.episode_candidate_turns(guid, "");
        CHECK(cands.size() == 1);
        CHECK(cands[0].summary_text == "hi | ok");
    } else {
        std::println("    (episode-candidate check skipped: no model)");
    }
    backend.close();
    std::println(" OK");
}

// S25 (C M10): "not configured" is not "unreachable". With no inference
// endpoint, non-trivial turns must NOT count toward max_turn_failures and
// must never be stamped 'bad' — they stay unsummarized until an endpoint
// exists. Pre-fix, repeating the job max_turn_failures times wrote 'bad'
// rows (then the back-off reset deleted them, forever).
void p10_summarizer_no_endpoint(const std::string& base) {
    std::println("  p10_summarizer_no_endpoint...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/p10noep";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;  // disabled — no embedding needed here
    ragger::sqlite::Backend backend(emb, db_path);

    ragger::SummarizerService svc(
        backend, [] { return std::shared_ptr<ragger::InferenceClient>(nullptr); });
    svc.start();

    // Non-trivial turns (combined >= 80 chars, assistant >= 20).
    const std::string u = "a user question that is definitely long enough to be real content";
    const std::string a = "and an assistant reply also long enough to survive the trivial filter";
    int t1 = backend.store_turn(u, a);
    int t2 = backend.store_turn(u + " two", a);
    int t3 = backend.store_turn(u + " three", a);
    CHECK(t1 > 0 && t2 > 0 && t3 > 0);
    // 4 rounds > max_turn_failures (3): the old path stamped 'bad' here.
    for (int round = 0; round < 4; ++round) {
        svc.enqueue_turn(t1, u, a, "", "", "");
        svc.enqueue_turn(t2, u + " two", a, "", "", "");
        svc.enqueue_turn(t3, u + " three", a, "", "", "");
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    svc.stop();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM turn_summaries", -1, &st, nullptr);
    long long rows = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int64(st, 0) : -1;
    sqlite3_finalize(st);
    sqlite3_close(db);
    CHECK(rows == 0);   // no 'bad' stamps, no markers — nothing written

    // All three turns are still unsummarized (failure counter untouched).
    auto un = backend.unsummarized_turns(0);
    CHECK(un.size() == 3);
    backend.close();
    std::println(" ok");
}

// S26 (C m12): pin the EXACT system-prompt text produced by the shared
// budget formula for both public summarize entry points. The transcript
// expectation was captured pre-refactor; the TEXTS expectation is the
// LR S64 episode template (its own prompt, {N} substituted, same budget
// fill). Extraction of SummaryBudget/make_budget must keep the arithmetic.
void p10_summarizer_budget_prompt() {
    std::println("  p10_summarizer_budget_prompt...");

    // --- canned expectations ------------------------------------------------
    static const std::string EXPECTED_TRANSCRIPT_PROMPT =
        "Summarize this exchange into a concise memory entry, in third person "
        "past tense. Keep who said what: record the user's questions, "
        "requests, decisions and corrections as the user's; record the "
        "assistant's proposals, findings and actions as the assistant's. A "
        "proposal is not a decision unless the user accepted it in this "
        "exchange. Keep concrete names, numbers, file names and conclusions; "
        "drop pleasantries and narration. Target about 44 characters; never "
        "exceed 89. If the exchange is trivial (a single command like /exit, "
        "a one-line greeting), reply with a short phrase.";
    static const std::string EXPECTED_TEXTS_PROMPT =
        "You are given 2 consecutive summaries of one conversation span. "
        "Write a single standalone summary of the whole span that keeps every "
        "decision, configuration choice, technical fact, name, and date. Do "
        "not invent anything that is not present in the input. Do not use "
        "headers, do not wrap the text in quotation marks, and refer to the "
        "parties by role (the user, the assistant), never by pronoun. The "
        "summary must never be longer than the input. Target about 40 "
        "characters; never exceed 58.";

    // --- fake OpenAI endpoint: captures request bodies, replies SUMMARY ---
    int ls = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(ls >= 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    CHECK(::listen(ls, 8) == 0);
    socklen_t len = sizeof a;
    ::getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
    const int port = ntohs(a.sin_port);

    std::atomic<bool> running{true};
    std::mutex cmu;
    std::vector<std::string> bodies;
    std::thread srv([&] {
        const std::string resp_body =
            R"({"choices":[{"message":{"content":"SUMMARY"}}]})";
        const std::string resp =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
            "Content-Length: " + std::to_string(resp_body.size()) +
            "\r\nConnection: close\r\n\r\n" + resp_body;
        while (running.load()) {
            int c = ::accept(ls, nullptr, nullptr);
            if (c < 0) break;
            std::string req;
            char buf[8192];
            size_t hdr_end = std::string::npos;
            long long cl = -1;
            while (true) {
                ssize_t n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                if (hdr_end == std::string::npos) {
                    hdr_end = req.find("\r\n\r\n");
                    if (hdr_end != std::string::npos) {
                        std::string head = req.substr(0, hdr_end);
                        // lowercase scan for content-length
                        for (auto& ch : head) ch = static_cast<char>(::tolower(ch));
                        auto p = head.find("content-length:");
                        if (p != std::string::npos)
                            cl = std::stoll(head.substr(p + 15));
                    }
                }
                if (cl >= 0 && req.size() >= hdr_end + 4 + static_cast<size_t>(cl))
                    break;
            }
            if (cl >= 0) {
                std::string body = req.substr(hdr_end + 4, static_cast<size_t>(cl));
                if (body.find("\"messages\"") != std::string::npos) {
                    std::lock_guard<std::mutex> lk(cmu);
                    bodies.push_back(std::move(body));
                }
            }
            ::send(c, resp.data(), resp.size(), 0);
            ::close(c);
        }
    });

    // Deterministic config: built-in default prompt, default percentages.
    CHECK(ragger::update_config([](ragger::Config& c) {
        c.summarizer_prompt = "";
        c.summarizer_target_pct = 30;
        c.summarizer_max_pct = 60;
        return true; }));

    ragger::InferenceClient inf(
        {ragger::Endpoint("fake", "http://127.0.0.1:" + std::to_string(port) + "/v1")},
        "m", 64);
    inf.memory_model = "m";
    inf.timeout_sec = 5;

    const std::string u = "What changed in the schema migration?";
    const std::string as =
        "The migration adds the terms table, drops FTS5 shadows, and "
        "rebuilds the text index from scratch on first start.";
    const auto out1 = summarize_transcript(inf, {{u, as}});
    CHECK(out1 == "SUMMARY");

    const std::vector<std::string> texts = {
        "First turn summary about the Beelink deployment.",
        "Second turn summary about llama.cpp Vulkan builds."};
    const auto out2 = ragger::summarize_texts(inf, texts);
    CHECK(out2 == "SUMMARY");

    running.store(false);
    ::close(ls);
    srv.join();

    // Extract the system message content of the last request per call.
    auto system_of = [&](size_t idx) -> std::string {
        std::lock_guard<std::mutex> lk(cmu);
        CHECK(bodies.size() >= 2);
        nlohmann::json j = nlohmann::json::parse(bodies[idx]);
        for (auto& m : j["messages"])
            if (m.value("role", "") == "system")
                return m["content"].get<std::string>();
        return {};
    };
    const std::string p1 = system_of(0);
    const std::string p2 = system_of(1);
    CHECK(p1 == EXPECTED_TRANSCRIPT_PROMPT);
    CHECK(p2 == EXPECTED_TEXTS_PROMPT);
    std::println(" ok");
}

// PHASE6 4: Backoff contract (pure, injected time).
void p6_test_backoff() {
    std::println("  p6_test_backoff...");
    using namespace std::chrono;
    const auto t0 = steady_clock::time_point(seconds(1000));

    ragger::Backoff b(seconds(300), seconds(21600));
    CHECK(b.due(t0));                       // initially due
    b.failed(t0);
    CHECK(!b.due(t0 + seconds(299)));
    CHECK(!b.due(t0 + seconds(299) + milliseconds(999)));
    CHECK(b.due(t0 + seconds(300)));        // base delay
    b.failed(t0 + seconds(300));            // second failure doubles (10 min)
    CHECK(!b.due(t0 + seconds(899)));
    CHECK(b.due(t0 + seconds(900)));        // next retry = t0+300 + 600
    for (int i = 0; i < 20; ++i)           // many failures cap at 6 h
        b.failed(t0 + seconds(600));
    CHECK(!b.due(t0 + hours(5)));
    CHECK(b.due(t0 + hours(6) + seconds(600)));
    b.succeeded();
    CHECK(b.due(t0));                       // always due again
    std::println(" OK");
}

// PHASE6 5: concurrent enqueue_catch_up calls cannot double-queue.
void p6_test_single_scan(const std::string& base) {
    std::println("  p6_test_single_scan...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/p6scan";
    fs::remove_all(dir);
    fs::create_directories(dir);

    ragger::Embedder emb;
    ragger::sqlite::Backend backend(emb, dir + "/memories.db");

    for (int i = 0; i < 3; ++i)
        CHECK(backend.store_turn("scan q" + std::to_string(i),
                                 "scan answer " + std::string(60, 's') + std::to_string(i)) > 0);

    // No start(): the worker would drain the queue and race the assertion.
    ragger::SummarizerService svc(backend, [] { return std::shared_ptr<ragger::InferenceClient>(nullptr); });

    auto hammer = [&] { for (int i = 0; i < 50; ++i) svc.enqueue_catch_up(); };
    std::thread a(hammer), b(hammer);
    a.join(); b.join();

    // 3 unsummarized turns -> at most 3 turn-summary jobs, never 6+.
    CHECK(svc.queue_size() <= 3);
    CHECK(svc.queue_size() == 3);
    backend.close();
    std::println(" OK");
}

// PHASE6 7: find_episode_boundaries — table from the spec. v(c) = (c,
// sqrt(1-c^2)) against (1,0) gives cosine c; both embeddings equal -> avg = c.
void p6_test_episode_boundaries() {
    std::println("  p6_test_episode_boundaries...");
    using ragger::EpisodeBoundaryParams;
    using ragger::EpisodeCandidateTurn;

    auto cand = [](float cos_val, long long epoch) {
        EpisodeCandidateTurn c;
        const float s = std::sqrt(1.0f - cos_val * cos_val);
        c.turn_embedding    = {cos_val, s};
        c.summary_embedding = {cos_val, s};
        c.epoch             = epoch;
        return c;
    };
    const EpisodeBoundaryParams p{0.5f, 0.8f, 0.1f, 15.0f};
    auto cut = [&](float c, long long gap_min) {
        auto v = ragger::find_episode_boundaries(
            {cand(1.0f, 0), cand(c, gap_min * 60)}, p);
        return v.size() == 2;   // boundary at index 1?
    };

    CHECK(!cut(0.95f, 0));
    CHECK(!cut(0.95f, 600));    // capped threshold 0.8
    CHECK(!cut(0.65f, 0));
    CHECK(!cut(0.65f, 14));     // int(14/15) = 0 -> threshold stays 0.5
    CHECK( cut(0.65f, 30));     // 0.5 + 0.1*2 = 0.7 >= 0.65
    CHECK( cut(0.65f, 600));    // capped 0.8 >= 0.65
    CHECK( cut(0.10f, 0));

    // Degenerate inputs.
    CHECK(ragger::find_episode_boundaries({}, p).empty());
    auto one = ragger::find_episode_boundaries({cand(0.9f, 0)}, p);
    CHECK(one.size() == 1 && one[0] == 0);

    // step_minutes = 0 disables time scaling.
    EpisodeBoundaryParams no_scale{0.5f, 0.8f, 0.1f, 0.0f};
    auto v = ragger::find_episode_boundaries({cand(1.0f, 0), cand(0.65f, 600 * 60)}, no_scale);
    CHECK(v.size() == 1);

    // Three candidates -> ascending index list starting at 0. (Consecutive
    // pairs must actually be dissimilar: v(c) vs v(c) is cosine 1, so use
    // alternating unit vectors pointing opposite ways, cos = -1.)
    auto flip = [](long long epoch, bool pos) {
        EpisodeCandidateTurn c;
        c.turn_embedding    = {pos ? 1.0f : -1.0f, 0.0f};
        c.summary_embedding = {pos ? 1.0f : -1.0f, 0.0f};
        c.epoch             = epoch;
        return c;
    };
    auto three = ragger::find_episode_boundaries(
        {flip(0, true), flip(60, false), flip(120, true)}, p);
    CHECK(three.size() == 3);
    CHECK(three[0] == 0 && three[1] == 1 && three[2] == 2);
    std::println(" OK");
}

// X32 pin (GREEN before AND after): with no started_epoch set the gap rule is
// exactly the old one — row 1 of the X32 expected-value table (prev 1000,
// curr 1600, started unknown -> gap 600 s = 10 min -> threshold 0.30 >=
// avg_sim 0.295 -> boundary).
void x32_pin_boundary_no_started_matches_old() {
    std::println("  x32_pin_boundary_no_started_matches_old...");
    using ragger::EpisodeBoundaryParams;
    using ragger::EpisodeCandidateTurn;
    auto cand = [](float cos_val, long long epoch) {
        EpisodeCandidateTurn c;
        const float s = std::sqrt(1.0f - cos_val * cos_val);
        c.turn_embedding    = {cos_val, s};
        c.summary_embedding = {cos_val, s};
        c.epoch             = epoch;
        return c;
    };
    const EpisodeBoundaryParams p{0.2f, 0.5f, 0.01f, 1.0f};
    auto v = ragger::find_episode_boundaries({cand(1.0f, 1000), cand(0.295f, 1600)}, p);
    CHECK(v.size() == 2 && v[0] == 0 && v[1] == 1);
    std::println(" OK");
}

// X32: the five-row expected-value table from the spec. gap =
// begin(curr) - prev.epoch with begin = started_epoch > 0 ? started_epoch :
// epoch, clamped at 0; threshold = min(cap 0.5, 0.2 + 0.01 * int(gap_min/1.0)).
// Both embeddings of the pair are v(0.295) against the previous candidate's
// (1,0), so avg_sim = 0.295 exactly (not 0.30 — no float-equality cliff).
void x32_test_episode_boundaries_started_on() {
    std::println("  x32_test_episode_boundaries_started_on...");
    using ragger::EpisodeBoundaryParams;
    using ragger::EpisodeCandidateTurn;
    const EpisodeBoundaryParams p{0.2f, 0.5f, 0.01f, 1.0f};
    auto pair_cut = [&](long long prev_epoch, long long curr_epoch, long long started) {
        EpisodeCandidateTurn a;
        a.turn_embedding    = {1.0f, 0.0f};
        a.summary_embedding = {1.0f, 0.0f};
        a.epoch             = prev_epoch;
        EpisodeCandidateTurn b;
        const float c = 0.295f;
        const float s = std::sqrt(1.0f - c * c);
        b.turn_embedding    = {c, s};
        b.summary_embedding = {c, s};
        b.epoch             = curr_epoch;
        b.started_epoch     = started;
        auto v = ragger::find_episode_boundaries({a, b}, p);
        return v.size() == 2;   // boundary at index 1?
    };
    CHECK( pair_cut(1000,  1600,     0));  // unknown -> gap 600 s = 10 min -> 0.30 >= 0.295
    CHECK(!pair_cut(1000,  1600,  1580));  // gap 580 s = 9 min (int) -> 0.29 < 0.295
    CHECK(!pair_cut(1000,  1600,  1000));  // gap 0 -> 0.20 < 0.295
    CHECK(!pair_cut(1000,  1600,   900));  // negative clamped to 0 -> 0.20
    CHECK( pair_cut(1000, 20000, 19990));  // gap 18990 s = 316 min -> cap 0.50 >= 0.295
    std::println(" OK");
}


// PHASE9A: chat() must give up on an endpoint that accepts and never answers.
void p9a_test_chat_times_out() {
    std::println("  p9a_test_chat_times_out...");
    int ls = ::socket(AF_INET, SOCK_STREAM, 0);
    CHECK(ls >= 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;                                   // kernel picks a free port
    CHECK(::bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    CHECK(::listen(ls, 1) == 0);
    socklen_t len = sizeof a;
    ::getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
    const int port = ntohs(a.sin_port);

    // Accept, then hold the connection open without a byte of reply.
    std::thread srv([&] {
        int c = ::accept(ls, nullptr, nullptr);
        if (c >= 0) { std::this_thread::sleep_for(std::chrono::seconds(4)); ::close(c); }
    });

    ragger::InferenceClient inf(
        {ragger::Endpoint("stall", "http://127.0.0.1:" + std::to_string(port) + "/v1")}, "m", 64);
    inf.timeout_sec = 1;

    const auto t0 = std::chrono::steady_clock::now();
    bool threw = false;
    std::string what;
    try { inf.chat({{"user", "hi"}}); }
    catch (const std::exception& e) { threw = true; what = e.what(); }
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - t0).count();

    CHECK(threw);
    CHECK(secs < 4);                                  // our timeout fired, not the server's hang-up
    CHECK(what.find("imeout") != std::string::npos);  // curl: "Timeout was reached"
    srv.join();
    ::close(ls);
    std::println(" ok");
}

// X27: a reply cut off at the token limit is reported, per format. The paths
// and values come from the format (OpenAI: choices[0].finish_reason == length;
// Anthropic: stop_reason == max_tokens); no path, a missing field, a normal
// stop, or a non-string value are never "truncated".
void x27_test_response_truncated() {
    std::print("  x27_test_response_truncated...\n");
    using nlohmann::json;
    ragger::ApiFormat oa;
    oa.response_finish_reason = "choices[0].finish_reason";
    oa.finish_truncated_values = {"length"};
    ragger::ApiFormat an;
    an.response_finish_reason = "stop_reason";
    an.finish_truncated_values = {"max_tokens"};
    ragger::ApiFormat none;   // no path configured

    std::string why;
    CHECK(ragger::response_truncated(oa, json::parse(R"({"choices":[{"finish_reason":"length"}]})"), &why));
    CHECK(why == "length");
    CHECK(!ragger::response_truncated(oa, json::parse(R"({"choices":[{"finish_reason":"stop"}]})"), &why));
    CHECK(why == "stop");
    CHECK(!ragger::response_truncated(oa, json::parse(R"({"choices":[{}]})"), &why));
    CHECK(why.empty());
    CHECK(!ragger::response_truncated(oa, json::parse(R"({"choices":[{"finish_reason":null}]})")));
    CHECK(ragger::response_truncated(an, json::parse(R"({"stop_reason":"max_tokens"})")));
    CHECK(!ragger::response_truncated(an, json::parse(R"({"stop_reason":"end_turn"})")));
    CHECK(!ragger::response_truncated(none, json::parse(R"({"choices":[{"finish_reason":"length"}]})")));

    // End to end: chat() throws on a truncated reply, returns a complete one.
    StubChat stub("whole answer");
    auto client = stub.client();
    CHECK(client->chat_memory({{"user", "hi"}}) == "whole answer");
    StubChat cut("half an ans");
    cut.finish = "length";
    auto client2 = cut.client();
    bool threw = false;
    std::string what;
    try { client2->chat_memory({{"user", "hi"}}); }
    catch (const std::exception& e) { threw = true; what = e.what(); }
    CHECK(threw);
    CHECK(what.find("token limit") != std::string::npos);
    CHECK(what.find("length") != std::string::npos);
    StubChat stopped("whole answer");
    stopped.finish = "stop";
    CHECK(stopped.client()->chat_memory({{"user", "hi"}}) == "whole answer");
    std::println(" ok");
}

// PHASE9B step 3c: utf8_safe_prefix never cuts mid-sequence.
void p9b_test_utf8_safe_prefix() {
    std::print("  p9b_test_utf8_safe_prefix...\n");
    using ragger::utf8_safe_prefix;
    CHECK(utf8_safe_prefix("abc", 10) == "abc");
    CHECK(utf8_safe_prefix("abc", 0) == "");
    CHECK(utf8_safe_prefix("h\xc3\xa9llo", 2) == "h");
    CHECK(utf8_safe_prefix("h\xc3\xa9llo", 3) == "h\xc3\xa9");
    CHECK(utf8_safe_prefix("\xe2\x82\xacx", 2) == "");
    CHECK(utf8_safe_prefix("\xe2\x82\xacx", 3) == "\xe2\x82\xac");
    CHECK(utf8_safe_prefix("\xe2\x82\xacx", 4) == "\xe2\x82\xacx");
    CHECK(utf8_safe_prefix("\xf0\x9f\x98\x80", 3) == "");
    CHECK(utf8_safe_prefix("\xf0\x9f\x98\x80", 4) == "\xf0\x9f\x98\x80");
    // Invalid input: still a prefix, no crash, no underflow.
    const std::string bad = "\x80\x80\x80";
    const auto r = utf8_safe_prefix(bad, 1);
    CHECK(r.size() <= 1);
    CHECK(bad.rfind(r, 0) == 0);

    // Property: every cut of a mixed string is valid UTF-8 (or empty).
    const std::string mixed = "a" "\xc3\xa9" "\xe2\x82\xac" "\xf0\x9f\x98\x80" "b" "\xc3\xa9" "c";
    auto valid_utf8 = [](const std::string& s) {
        size_t i = 0;
        while (i < s.size()) {
            const unsigned char c = s[i];
            size_t need;
            if (c < 0x80) need = 1;
            else if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else return false;
            if (i + need > s.size()) return false;
            for (size_t k = 1; k < need; ++k)
                if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
            i += need;
        }
        return true;
    };
    for (size_t m = 0; m <= mixed.size() + 1; ++m) {
        const auto cut = utf8_safe_prefix(mixed, m);
        CHECK(cut.size() <= m);
        CHECK(mixed.rfind(cut, 0) == 0);
        CHECK(valid_utf8(cut));
    }
    std::println(" OK");
}

// PHASE9B step 3a: a prompt that vformat rejects must behave like an
// inference failure (warn + return ""), never escape the function.
void p9b_test_bad_prompt_no_escape(const std::string& base) {
    std::print("  p9b_test_bad_prompt_no_escape...\n");
    // A malformed prompt is published straight into the live Config: the
    // sanctioned doors (validate_config_value, step 3b) now reject it, which
    // is the point — but a row that predates that guard can still be live,
    // and the summarizer must survive it regardless.
    (void)base;
    ragger::Embedder emb;  // disabled; embedding not needed on this path
    {
        CHECK(ragger::update_config([](ragger::Config& c) { c.summarizer_prompt = "{"; return true; }));
        ragger::InferenceClient inf({}, "", 4096);  // no endpoints
        const std::vector<std::pair<std::string, std::string>> turns = {
            {"question about harpsichord concertos",
             std::string(120, 'x') + " answer about baroque music"},
        };
        bool threw = false;
        try {
            const auto out = summarize_transcript(inf, turns);
            CHECK(out.empty());
        } catch (...) { threw = true; }
        CHECK(!threw);
        threw = false;
        try {
            const auto out = ragger::summarize_texts(inf, {"some long text ", std::string(120, 'y')});
            CHECK(out.empty());
        } catch (...) { threw = true; }
        CHECK(!threw);

        // A valid prompt still reaches the (failing) inference path.
        CHECK(ragger::update_config([](ragger::Config& c) {
            c.summarizer_prompt = "summarize in {} chars, max {}"; return true; }));
        threw = false;
        try {
            const auto out = summarize_transcript(inf, turns);
            CHECK(out.empty());   // inference failure -> ""
        } catch (...) { threw = true; }
        CHECK(!threw);
    }
    std::println(" OK");
}

// X10 (M13): a malformed `summarizer_prompt` must behave EXACTLY like an
// inference failure, which is what build_system_prompt's comment promises.
// That means BOTH halves: the failure value AND no request at all — at HEAD
// the empty prompt was dropped from the message list and the request went out
// with no system message, so a result was accepted (and stored) instead of the
// caller's failure bookkeeping running.
void x10_test_bad_prompt_sends_no_request() {
    std::println("  x10_test_bad_prompt_sends_no_request...");
    StubChat stub("SUMMARY");
    auto inf = stub.client();

    // Long enough to clear summarize_transcript's 120-char trivial shortcut
    // (that path returns before any prompt is built, by design).
    const std::string u = "question about the schema migration and its terms table";
    const std::string a = std::string(120, 'x') + " answer about baroque music";
    const std::vector<std::pair<std::string, std::string>> turns = {{u, a}};

    auto set_prompt = [](const std::string& p) {
        CHECK(ragger::update_config([&](ragger::Config& c) {
            c.summarizer_prompt = p; return true; }));
    };

    // Unbalanced brace, and an out-of-range argument index: both make
    // std::vformat throw, so the prompt cannot be built.
    for (const std::string& bad : {std::string("{"), std::string("{9}")}) {
        set_prompt(bad);
        const int before = stub.calls.load();
        bool threw = false;
        std::string out;
        try { out = summarize_transcript(*inf, turns); }
        catch (...) { threw = true; }
        CHECK(!threw);                            // must not escape (PHASE9B 3a)
        CHECK(out.empty());                       // the inference-failure value
        CHECK(stub.calls.load() == before);       // ...and NO request issued
    }

    // Control with a valid prompt: exactly one request, system message present.
    set_prompt("summarize in {} chars, max {}");
    const int t_before = stub.calls.load();
    const auto ok = summarize_transcript(*inf, turns);
    CHECK(ok == "SUMMARY");
    CHECK(stub.calls.load() == t_before + 1);
    CHECK(!stub.system_of(static_cast<size_t>(t_before)).empty());

    // summarize_texts carries its OWN built-in episode prompt (LR S64), which
    // config cannot malform: pin that the valid prompt still sends exactly one
    // request with a system message (the empty-prompt guard is the same two
    // lines in that function; proven by the negative control in the step
    // report, since no config value can reach it).
    const int e_before = stub.calls.load();
    const auto ok2 = ragger::summarize_texts(*inf, {
        "First summary about the Beelink deployment and its Vulkan builds.",
        "Second summary about llama.cpp server flags and ctx sizes."});
    CHECK(ok2 == "SUMMARY");
    CHECK(stub.calls.load() == e_before + 1);
    CHECK(!stub.system_of(static_cast<size_t>(e_before)).empty());

    set_prompt("");   // built-in default for whatever runs after this
    std::println(" ok");
}

// ---------------------------------------------------------------------------
// LR S62: shorter-text rule.
// ---------------------------------------------------------------------------


// LR S62: the pure shorter-text rule (step's expected-value table).
void lr62_test_choose_summary() {
    std::println("  lr62_test_choose_summary...");
    using ragger::choose_summary;
    using ragger::count_words;

    const std::string src5 = "one two three four five";
    CHECK(count_words("  padded   words \n") == 2);
    CHECK(count_words("") == 0);

    auto c = choose_summary(src5, "a b c d e f");     // 5 / 6 -> source
    CHECK(c.copied && c.text == src5);
    c = choose_summary(src5, "a b c d e");            // 5 / 5 tie -> source
    CHECK(c.copied && c.text == src5);

    std::string big, small;
    for (int i = 0; i < 100; ++i) big += "w" + std::to_string(i) + " ";
    for (int i = 0; i < 40; ++i)  small += "s" + std::to_string(i) + " ";
    c = choose_summary(big, small);                   // 100 / 40 -> summary
    CHECK(!c.copied && c.text == small);

    // One-token source: compare Unicode code points, not words.
    const std::string jp = "日本語のテキスト";          // 8 code points, no whitespace
    CHECK(count_words(jp) == 1);
    c = choose_summary(jp, "日本語");                  // 3 < 8 -> summary
    CHECK(!c.copied && c.text == "日本語");
    c = choose_summary(jp, "日本語のテキストです");      // 9 >= 8 -> source
    CHECK(c.copied && c.text == jp);

    // Empty summary: not a valid summary — caller treats it as failure.
    c = choose_summary(src5, "");
    CHECK(!c.copied && c.text.empty());
    std::println(" ok");
}

// LR S62: the floor. A source at/below summarizer_min_words (default 20)
// is copied with NO model call; one word over calls the model once. The
// copy records the TURN's model (addendum 3), the model summary records the
// summarizer's model.
void lr62_test_floor_copies_without_model(const std::string& base) {
    std::println("  lr62_test_floor_copies_without_model...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/lr62floor";
    fs::remove_all(dir);
    fs::create_directories(dir);
    ragger::Embedder emb;   // disabled: rows land with NULL embeddings
    ragger::sqlite::Backend backend(emb, dir + "/memories.db");

    StubChat stub("SUMMARY");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    // 9 + 10 words + the join's "|" token = exactly 20 -> floor.
    const std::string u = "one two three four five six seven eight nine";
    const std::string a20 = "ten eleven twelve thirteen fourteen fifteen sixteen seventeen eighteen nineteen";
    const std::string a21 = a20 + " twenty";
    int t20 = backend.store_turn(u, a20);
    int t21 = backend.store_turn(u, a21);
    CHECK(t20 > 0 && t21 > 0);
    svc.enqueue_turn(t20, u, a20, "turn-model-x", "", "");
    for (int i = 0; i < 100 && !backend.turn_summary_exists(t20); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(backend.turn_summary_exists(t20));
    CHECK(stub.calls.load() == 0);   // floor: NO model call

    svc.enqueue_turn(t21, u, a21, "turn-model-x", "", "");
    for (int i = 0; i < 100 && !backend.turn_summary_exists(t21); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(backend.turn_summary_exists(t21));
    CHECK(stub.calls.load() == 1);   // 21 words: the model IS called
    svc.stop();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open((dir + "/memories.db").c_str(), &db) == SQLITE_OK);
    auto row = [&](int turn_id) -> std::pair<std::string, std::string> {
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db,
            "SELECT ts.text, COALESCE(m.name,'') FROM turn_summaries ts "
            "LEFT JOIN models m ON m.model_id = ts.summary_model_id "
            "WHERE ts.turn_id = ?", -1, &st, nullptr);
        sqlite3_bind_int(st, 1, turn_id);
        std::pair<std::string, std::string> r;
        if (sqlite3_step(st) == SQLITE_ROW) {
            r.first  = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            r.second = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
        }
        sqlite3_finalize(st);
        return r;
    };
    const auto r20 = row(t20);
    CHECK(r20.first == u + " | " + a20);       // the source, verbatim
    CHECK(r20.second == "turn-model-x");       // copy provenance: the TURN's model
    const auto r21 = row(t21);
    CHECK(r21.first == "SUMMARY");             // model's shorter summary won
    CHECK(r21.second == "stub-model");         // model provenance: the summarizer
    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// LR S62 (addendum 3): when the model's summary measures LONGER than the
// source, the source is copied and the row records the turn's model.
void lr62_test_copy_provenance(const std::string& base) {
    std::println("  lr62_test_copy_provenance...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/lr62prov";
    fs::remove_all(dir);
    fs::create_directories(dir);
    ragger::Embedder emb;
    ragger::sqlite::Backend backend(emb, dir + "/memories.db");

    // Stub replies with 30 words — longer than the 25-word source.
    std::string long_reply;
    for (int i = 0; i < 30; ++i) long_reply += "r" + std::to_string(i) + " ";
    StubChat stub(long_reply);
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    // 12 + 12 + "|" = 25 words: above the floor, so the model runs once.
    // Tokens are long enough that the (still present, removed in S63)
    // trivial-turn filter does not fire.
    std::string u, a;
    for (int i = 0; i < 12; ++i) u += "user" + std::to_string(i) + " ";
    for (int i = 0; i < 12; ++i) a += "asst" + std::to_string(i) + " ";
    int t = backend.store_turn(u, a);
    CHECK(t > 0);
    svc.enqueue_turn(t, u, a, "turn-model-y", "", "");
    for (int i = 0; i < 100 && !backend.turn_summary_exists(t); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(backend.turn_summary_exists(t));
    CHECK(stub.calls.load() == 1);
    svc.stop();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open((dir + "/memories.db").c_str(), &db) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    sqlite3_prepare_v2(db,
        "SELECT ts.text, COALESCE(m.name,'') FROM turn_summaries ts "
        "LEFT JOIN models m ON m.model_id = ts.summary_model_id "
        "WHERE ts.turn_id = ?", -1, &st, nullptr);
    sqlite3_bind_int(st, 1, t);
    std::string text, model;
    if (sqlite3_step(st) == SQLITE_ROW) {
        text  = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        model = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    CHECK(text == u + " | " + a);       // bloated summary rejected: source kept
    CHECK(model == "turn-model-y");     // copy provenance: the TURN's model
    backend.close();
    std::println(" ok");
}

// LR S64: summarize_texts gets its OWN episode prompt (the turn-summary prompt
// reused verbatim over concatenated summaries produced narrative junk).
// The prompt must: name the input as N consecutive summaries of one span
// (N substituted), demand a standalone summary keeping decisions /
// configuration / technical facts / names / dates, forbid invention,
// headers, wrapping quotes, demand role references, forbid longer-than-
// input, and carry the two filled size slots. summarize_transcript keeps
// the turn-summary prompt (pinned by p10_summarizer_budget_prompt).
void lr64_test_episode_prompt() {
    std::println("  lr64_test_episode_prompt...");
    StubChat stub("SUMMARY");
    auto inf = stub.client();

    const std::vector<std::string> texts = {
        "First summary about the Beelink deployment and its Vulkan builds.",
        "Second summary about llama.cpp server flags and ctx sizes.",
        "Third summary about the release checklist for version nudge."};
    const auto out = ragger::summarize_texts(*inf, texts);
    CHECK(out == "SUMMARY");
    CHECK(stub.calls.load() == 1);

    const std::string p = stub.system_of(0);
    // Not the turn-summary prompt anymore.
    CHECK(p.find("Summarize this exchange into a concise memory entry") ==
          std::string::npos);
    // N substituted: three inputs -> "3 consecutive summaries".
    CHECK(p.find("3 consecutive summaries") != std::string::npos);
    // The required clauses.
    CHECK(p.find("standalone") != std::string::npos);
    CHECK(p.find("decision") != std::string::npos);
    CHECK(p.find("configuration") != std::string::npos);
    CHECK(p.find("technical fact") != std::string::npos);
    CHECK(p.find("name") != std::string::npos);
    CHECK(p.find("date") != std::string::npos);
    CHECK(p.find("invent") != std::string::npos);
    CHECK(p.find("header") != std::string::npos);
    CHECK(p.find("quotation mark") != std::string::npos);
    CHECK(p.find("role") != std::string::npos);
    CHECK(p.find("longer than the input") != std::string::npos);
    // The two size slots are filled (budget: 183 chars -> target 54, cap 109).
    CHECK(p.find("Target about 54 characters") != std::string::npos);
    CHECK(p.find("never exceed 109") != std::string::npos);
    // No unfilled placeholder survived.
    CHECK(p.find('{') == std::string::npos);
    CHECK(p.find('}') == std::string::npos);
    std::println(" ok");
}

// summarizer_episode_prompt overrides the built-in episode prompt: {N} is the
// member count, the two {} are the size slots; empty goes back to the default.
void x28_test_episode_prompt_override() {
    std::println("  x28_test_episode_prompt_override...");
    const std::vector<std::string> texts = {
        "First summary about the Beelink deployment and its Vulkan builds.",
        "Second summary about llama.cpp server flags and ctx sizes."};
    CHECK(ragger::update_config([](ragger::Config& c) {
        c.summarizer_episode_prompt = "X28EPISODE of {N} items, aim {} cap {}"; return true; }));
    {
        StubChat stub("SUMMARY");
        auto inf = stub.client();
        CHECK(ragger::summarize_texts(*inf, texts) == "SUMMARY");
        const std::string p = stub.system_of(0);
        CHECK(p.find("X28EPISODE of 2 items, aim ") == 0);
        CHECK(p.find("consecutive summaries") == std::string::npos);
        CHECK(p.find('{') == std::string::npos);
    }
    // A malformed value behaves like an inference failure (nothing sent).
    CHECK(ragger::update_config([](ragger::Config& c) {
        c.summarizer_episode_prompt = "{"; return true; }));
    {
        StubChat stub("SUMMARY");
        auto inf = stub.client();
        (void)ragger::summarize_texts(*inf, texts);
        CHECK(stub.calls.load() == 0);
    }
    CHECK(ragger::update_config([](ragger::Config& c) {
        c.summarizer_episode_prompt = ""; return true; }));
    {
        StubChat stub("SUMMARY");
        auto inf = stub.client();
        (void)ragger::summarize_texts(*inf, texts);
        CHECK(stub.system_of(0).find("2 consecutive summaries") != std::string::npos);
    }
    std::println(" ok");
}

// LR S65 (D-5 check): the poison-abandon path stays. With an endpoint that
// is configured but UNREACHABLE (connection refused — "unreachable", not
// "not configured"), a long turn failing max_turn_failures (3) times gets
// EXACTLY ONE turn_summaries row: text = '' and model = 'bad'. It leaves
// the unsummarized queue; reset_abandoned_turn_summaries removes it and
// re-queues the turn.
void lr65_test_abandon_marker(const std::string& base) {
    std::println("  lr65_test_abandon_marker...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/lr65abandon";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;  // disabled — no row with text is written here
    ragger::sqlite::Backend backend(emb, db_path);

    // A port that was bound and closed: connections are refused.
    int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    CHECK(::bind(probe, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    socklen_t len = sizeof a;
    ::getsockname(probe, reinterpret_cast<sockaddr*>(&a), &len);
    const int dead_port = ntohs(a.sin_port);
    ::close(probe);

    ragger::SummarizerService svc(backend, [dead_port] {
        auto c = std::make_shared<ragger::InferenceClient>(
            std::vector<ragger::Endpoint>{ragger::Endpoint(
                "dead", "http://127.0.0.1:" + std::to_string(dead_port) + "/v1")},
            "dead-model", 64);
        c->memory_model = "dead-model";
        c->timeout_sec = 2;
        return c;
    });
    svc.start();

    // Long turn: above the S62 floor and the trivial thresholds (the old
    // filter would have skipped it before the failure counter existed).
    std::string u, a2;
    for (int i = 0; i < 20; ++i) u += "ques" + std::to_string(i) + " ";
    for (int i = 0; i < 20; ++i) a2 += "resp" + std::to_string(i) + " ";
    int t = backend.store_turn(u, a2);
    CHECK(t > 0);

    // max_turn_failures default is 3: the 3rd failure abandons.
    for (int round = 0; round < 4; ++round) {
        svc.enqueue_turn(t, u, a2, "", "", "");
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    svc.stop();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr);
        long long v = (sqlite3_step(st) == SQLITE_ROW) ? sqlite3_column_int64(st, 0) : -1;
        sqlite3_finalize(st);
        return v;
    };
    // EXACTLY one row, empty text, model 'bad'.
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries WHERE turn_id = " +
                 std::to_string(t)) == 1);
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries ts JOIN models m "
                 "ON m.model_id = ts.summary_model_id WHERE ts.turn_id = " +
                 std::to_string(t) + " AND ts.text = '' AND m.name = 'bad'") == 1);
    sqlite3_close(db);

    // Gone after reset, and back in the unsummarized candidate set.
    CHECK(backend.reset_abandoned_turn_summaries(0) == 1);
    CHECK(!backend.turn_summary_exists(t));
    bool found = false;
    for (auto& p : backend.unsummarized_turns(0))
        if (p.turn_id == t) found = true;
    CHECK(found);
    backend.close();
    std::println(" ok");
}

// X22: a merged turn's OPEN turn summary (episode_id NULL) is refreshed in
// place by the catch-up tick. Pin first (RED at HEAD: no `stale` column, no
// TurnSummaryRefresh job kind, no refresh path in enqueue_catch_up).
//
// Shape: short first exchange -> LR S62 floor copy (no model call, so the
// old text carries a word the refreshed text will not). A long continuation
// merges (stale = 1, text unchanged); enqueue_catch_up + the worker drain
// must rewrite the turn summary from a source containing BOTH reply parts, clear the
// counter, re-embed, and rewrite the text index — while turn_summary_id,
// turn_datetime and summarized_on stay exactly as they were.
void x22_test_turn_summary_refresh_after_merge(const std::string& base, const std::string& model_dir) {
    std::println("  x22_test_turn_summary_refresh_after_merge...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x22refresh";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    // Real embedder when the model is present (the embedding-differs check
    // needs one); disabled otherwise and that ONE assertion is skipped
    // loudly, never silently.
    const bool have_model = fs::exists(model_dir + "/model.onnx") ||
                            fs::exists(model_dir + "/onnx/model.onnx");
    std::unique_ptr<ragger::Embedder> emb = have_model
        ? std::make_unique<ragger::Embedder>(model_dir)
        : std::make_unique<ragger::Embedder>();
    ragger::sqlite::Backend backend(*emb, db_path);

    StubChat stub("X22STUBSUMMARY");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };

    const std::string guid = "x22-refresh";
    const std::string u  = "x22 refresh question alphaonly";
    const std::string a1 = "x22 answer one betaonly";
    const int t = backend.store_turn(u, a1, "turn-model-x", false, guid);
    CHECK(t > 0);
    svc.enqueue_turn(t, u, a1, "turn-model-x", guid, "");
    for (int i = 0; i < 100 && !backend.turn_summary_exists(t); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(backend.turn_summary_exists(t));
    CHECK(stub.calls.load() == 0);   // floor: NO model call

    const std::string w = " FROM turn_summaries WHERE turn_summary_id = " + std::to_string(
        scalar("SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t)));
    const int ts_id = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t)));
    const long long dt0  = scalar("SELECT turn_datetime" + w);
    const long long sum0 = scalar("SELECT summarized_on" + w);
    CHECK(text("SELECT text" + w) == u + " | " + a1);
    CHECK(scalar("SELECT stale" + w) == 0);
    std::vector<char> emb0;
    {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, ("SELECT embedding" + w).c_str(), -1, &st, nullptr) == SQLITE_OK);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const void* b = sqlite3_column_blob(st, 0);
            const int n = sqlite3_column_bytes(st, 0);
            if (b && n > 0) emb0.assign(static_cast<const char*>(b),
                                static_cast<const char*>(b) + n);
        }
        sqlite3_finalize(st);
    }

    // Merge a long continuation: stale -> 1, the turn summary text stays as it was.
    std::string a2;
    for (int i = 0; i < 25; ++i) a2 += "cont" + std::to_string(i) + " ";
    backend.store_turn(u, a2, "turn-model-x", false, guid);
    CHECK(scalar("SELECT stale" + w) == 1);
    CHECK(text("SELECT text" + w) == u + " | " + a1);

    // Two merges accumulate before one refresh clears them (spec test 2).
    backend.store_turn(u, "cont25 tailword zulu", "turn-model-x", false, guid);
    CHECK(scalar("SELECT stale" + w) == 2);

    // Tick + drain.
    svc.enqueue_catch_up();
    for (int i = 0; i < 200 && scalar("SELECT stale" + w) != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(scalar("SELECT stale" + w) == 0);
    svc.stop();

    // The refresh called the model exactly once, on a source holding BOTH
    // reply parts, and the fake summary replaced the floor copy.
    CHECK(stub.calls.load() == 1);
    {
        std::lock_guard<std::mutex> lk(stub.bmu);
        CHECK(stub.bodies.size() == 1);
        CHECK(stub.bodies[0].find("betaonly") != std::string::npos);   // part 1
        CHECK(stub.bodies[0].find("cont0") != std::string::npos);      // part 2
        CHECK(stub.bodies[0].find("tailword") != std::string::npos);   // part 3
    }
    CHECK(text("SELECT text" + w) == "X22STUBSUMMARY");
    CHECK(text("SELECT m.name FROM turn_summaries ts "
               "JOIN models m ON m.model_id = ts.summary_model_id"
               " WHERE turn_summary_id = " + std::to_string(ts_id)) == "stub-model");
    CHECK(scalar("SELECT turn_datetime" + w) == dt0);
    CHECK(scalar("SELECT summarized_on" + w) == sum0);
    CHECK(scalar("SELECT episode_id IS NULL" + w) == 1);

    // Embedding re-computed (differs from the floor copy's blob).
    if (have_model) {
        std::vector<char> emb1;
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, ("SELECT embedding" + w).c_str(), -1, &st, nullptr) == SQLITE_OK);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const void* b = sqlite3_column_blob(st, 0);
            const int n = sqlite3_column_bytes(st, 0);
            if (b && n > 0) emb1.assign(static_cast<const char*>(b),
                                static_cast<const char*>(b) + n);
        }
        sqlite3_finalize(st);
        CHECK(!emb1.empty());
        CHECK(emb1 != emb0);
    } else {
        std::println("    (embedding-differs check skipped: no embedding model)");
    }
    sqlite3_close(db);

    // Text index rewritten: a word only the NEW text has is found on the
    // turn_summary corpus; a word only the OLD text has is not.
    bool new_hit = false, old_hit = false;
    for (const auto& r : backend.search_text_only("X22STUBSUMMARY", 20).results)
        if (r.metadata.value("source", "") == "turn_summary" && r.id == ts_id) new_hit = true;
    for (const auto& r : backend.search_text_only("alphaonly", 20).results)
        if (r.metadata.value("source", "") == "turn_summary" && r.id == ts_id) old_hit = true;
    CHECK(new_hit);
    CHECK(!old_hit);
    backend.close();
    std::println(" ok");
}

// X22: a turn summary row that already belongs to an episode is flagged by a
// merge but NOT refreshed by the X22 tick — refreshing it means rebuilding
// the episode summary, which is X23's job. X23 added that job, so
// below the same tick the row IS refreshed, through the episode-regeneration
// path: the member text and the episode text are rewritten together.
void x22_test_turn_summary_refresh_skips_in_episode(const std::string& base) {
    std::println("  x22_test_turn_summary_refresh_skips_in_episode...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x22episode";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled: no embedding needed here
    ragger::sqlite::Backend backend(emb, db_path);

    StubChat stub("X22SHOULDRUN");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    const std::string guid = "x22-episode";
    const std::string u  = "x22 episode question";
    const std::string a1 = "x22 episode answer one";
    const int t = backend.store_turn(u, a1, "turn-model-x", false, guid);
    CHECK(t > 0);
    CHECK(backend.finalize_turn_summary(t, "Episode member summary", "summarizer-model"));

    // Close an episode over the member (span = the turn's own minute).
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };
    const int ts_id = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t)));
    const long long when = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                  + std::to_string(ts_id));
    sqlite3_close(db);

    ragger::EpisodeClose ec;
    ec.text = "Episode over x22";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = when - 30;
    ec.span_end   = when + 30;
    ec.member_turn_summary_ids = {ts_id};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    // Merge: the in-episode row is flagged, and the X22 pass must not touch it.
    backend.store_turn(u, "x22 episode answer two continuation tail", "turn-model-x", false, guid);
    db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    const std::string w = " FROM turn_summaries WHERE turn_summary_id = " + std::to_string(ts_id);
    CHECK(scalar("SELECT stale" + w) == 1);
    CHECK(scalar("SELECT episode_id IS NOT NULL" + w) == 1);

    // X23 supersedes this test's old "the tick leaves it stale": the
    // TurnSummaryRefresh pass still SKIPS an in-episode row (refreshing one has to
    // rebuild its episode), but the same tick now runs the episode-regeneration
    // job, which refreshes the member and rebuilds the episode with it. The
    // episode-text assertion is what proves the row went through the regen
    // path — a bare TurnSummaryRefresh would have left the episode text alone. The
    // merged source is 14 words, at/below the summarizer_min_words floor (20),
    // so both writes are floor copies: still NO model call.
    svc.enqueue_catch_up();
    for (int i = 0; i < 200 && scalar("SELECT stale" + w) != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string refreshed =
        u + " | " + a1 + "\n\n" + "x22 episode answer two continuation tail";
    CHECK(scalar("SELECT stale" + w) == 0);
    CHECK(text("SELECT text" + w) == refreshed);
    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
          == refreshed);
    CHECK(stub.calls.load() == 0);                                 // floor: no model call
    sqlite3_close(db);
    svc.stop();
    backend.close();
    std::println(" ok");
}

// X22: with inference down the refresh writes nothing — the row
// stays stale (retried next tick), the text is untouched, and nothing is
// counted toward poison-abandon (no 'bad' marker appears).
void x22_test_turn_summary_refresh_inference_down(const std::string& base) {
    std::println("  x22_test_turn_summary_refresh_inference_down...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x22down";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);

    ragger::SummarizerService svc(backend, [] { return std::shared_ptr<ragger::InferenceClient>(nullptr); });
    svc.start();

    const std::string guid = "x22-down";
    const std::string u  = "x22 down question";
    const std::string a1 = "x22 down answer one";
    const int t = backend.store_turn(u, a1, "turn-model-x", false, guid);
    CHECK(t > 0);
    CHECK(backend.finalize_turn_summary(t, "Down member summary", "summarizer-model"));

    backend.store_turn(u, "x22 down answer two continuation", "turn-model-x", false, guid);

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };
    const std::string w = " FROM turn_summaries WHERE turn_summary_id = " + std::to_string(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t)));
    CHECK(scalar("SELECT stale" + w) == 1);

    // Several ticks: still stale, text unchanged, no poison marker anywhere.
    for (int i = 0; i < 4; ++i) {
        svc.enqueue_catch_up();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    CHECK(scalar("SELECT stale" + w) == 1);
    CHECK(text("SELECT text" + w) == "Down member summary");
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries ts JOIN models m "
                 "ON m.model_id = ts.summary_model_id WHERE m.name = 'bad'") == 0);
    sqlite3_close(db);
    svc.stop();
    backend.close();
    std::println(" ok");
}

// ---------------------------------------------------------------------------
// X23: episode regeneration — an in-episode stale turn-summary refreshes its
// episode; a late (stranded) turn summary attaches and rebuilds it. Pinned RED at HEAD:
// the EpisodeRegen job kind, its enqueue triggers and the handler do not
// exist yet, so after a merge/tick the member stays stale and the episode
// text never changes.
// ---------------------------------------------------------------------------

namespace {

// One long turn summary text (n distinct tokens > summarizer_min_words default 20).
std::string x23_long_text(const std::string& tag, int n = 25) {
    std::string s;
    for (int i = 0; i < n; ++i) s += tag + std::to_string(i) + " ";
    return s;
}

} // namespace

// (1) Episode of 2 turn summaries; merge the FIRST member's turn -> its turn summary stale == 1;
// tick + drain -> the member text is refreshed AND the episode text equals
// the fake summary of the member texts in order (the request body carries
// the refreshed member 1 text before member 2's), the episode embedding is
// re-computed, stale == 0, span_* unchanged, modified_on >= its value before
// the regen (X30: the replace stamps it; both can fall in the same second),
// and the text index
// finds a word only the new summary has (not one only the old had).
void x23_test_episode_regen_stale_member(const std::string& base, const std::string& model_dir) {
    std::println("  x23_test_episode_regen_stale_member...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x23regen1";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    const bool have_model = fs::exists(model_dir + "/model.onnx") ||
                            fs::exists(model_dir + "/onnx/model.onnx");
    std::unique_ptr<ragger::Embedder> emb = have_model
        ? std::make_unique<ragger::Embedder>(model_dir)
        : std::make_unique<ragger::Embedder>();
    ragger::sqlite::Backend backend(*emb, db_path);

    StubChat stub("X23STUBSUMMARY");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };
    auto blob = [&](const std::string& sql) -> std::vector<char> {
        std::vector<char> out;
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        if (sqlite3_step(st) == SQLITE_ROW) {
            const void* b = sqlite3_column_blob(st, 0);
            const int n = sqlite3_column_bytes(st, 0);
            if (b && n > 0) out.assign(static_cast<const char*>(b),
                                       static_cast<const char*>(b) + n);
        }
        sqlite3_finalize(st);
        return out;
    };

    const std::string guid = "x23-regen-a";
    const std::string u1 = "x23 regen question one";
    const std::string a1 = "x23 regen answer one oldmemberword";
    const int t1 = backend.store_turn(u1, a1, "turn-model-x", false, guid);
    CHECK(t1 > 0);
    CHECK(backend.finalize_turn_summary(t1, "x23 member one summary", "summarizer-model"));

    // Merge a long continuation while t1 is still the newest turn: the turn summary
    // row gets stale == 1 (X22), the episode does not exist yet.
    std::string cont;
    for (int i = 0; i < 25; ++i) cont += "x23cont" + std::to_string(i) + " ";
    backend.store_turn(u1, cont, "turn-model-x", false, guid);
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));
    CHECK(scalar("SELECT stale FROM turn_summaries WHERE turn_summary_id = " +
                 std::to_string(ts1)) == 1);

    // Second member + the episode over both.
    const int t2 = backend.store_turn("x23 regen question two", "x23 regen answer two",
                                      "turn-model-x", false, guid);
    const std::string m2 = x23_long_text("x23m2tok");
    CHECK(backend.finalize_turn_summary(t2, m2, "summarizer-model"));
    const int ts2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t2)));
    const long long dt1 = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                 + std::to_string(ts1));
    const long long dt2 = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                 + std::to_string(ts2));
    ragger::EpisodeClose ec;
    ec.text = "x23 epoldword episode over two members";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = dt1 - 30;
    ec.span_end   = dt2 + 30;
    ec.member_turn_summary_ids = {ts1, ts2};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    const long long span_s0 = scalar("SELECT span_start FROM episodes WHERE episode_id = " + std::to_string(ep));
    const long long span_e0 = scalar("SELECT span_end FROM episodes WHERE episode_id = " + std::to_string(ep));
    const long long modified0 = scalar("SELECT modified_on FROM episodes WHERE episode_id = " + std::to_string(ep));
    const long long sess0 = scalar("SELECT session_id FROM episodes WHERE episode_id = " + std::to_string(ep));
    const std::vector<char> ep_emb0 = blob("SELECT embedding FROM episodes WHERE episode_id = " + std::to_string(ep));

    // Tick + drain: the in-episode stale member must be refreshed AND the
    // episode rebuilt with it (RED at HEAD: nothing happens).
    svc.enqueue_catch_up();
    for (int i = 0; i < 200 &&
         scalar("SELECT stale FROM turn_summaries WHERE turn_summary_id = " +
                std::to_string(ts1)) != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::string w1 = " FROM turn_summaries WHERE turn_summary_id = " + std::to_string(ts1);
    CHECK(scalar("SELECT stale" + w1) == 0);
    CHECK(text("SELECT text" + w1) == "X23STUBSUMMARY");   // model summary of BOTH reply parts
    svc.stop();

    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
          == "X23STUBSUMMARY");
    // Two model calls: the member refresh, then the episode summary. The
    // episode request carries the refreshed member text BEFORE member 2's
    // text (order).
    CHECK(stub.calls.load() == 2);
    {
        std::lock_guard<std::mutex> lk(stub.bmu);
        CHECK(stub.bodies.size() == 2);
        CHECK(stub.bodies[0].find("oldmemberword") != std::string::npos);  // refresh source: part 1
        CHECK(stub.bodies[0].find("x23cont0") != std::string::npos);       // ... and part 2
        const std::string& ep_body = stub.bodies[1];
        const auto p_new = ep_body.find("X23STUBSUMMARY");
        const auto p_m2  = ep_body.find("x23m2tok0");
        CHECK(p_new != std::string::npos && p_m2 != std::string::npos && p_new < p_m2);
    }

    // Identity columns untouched; embedding re-computed.
    CHECK(scalar("SELECT span_start FROM episodes WHERE episode_id = " + std::to_string(ep)) == span_s0);
    CHECK(scalar("SELECT span_end FROM episodes WHERE episode_id = " + std::to_string(ep)) == span_e0);
    CHECK(scalar("SELECT modified_on FROM episodes WHERE episode_id = " + std::to_string(ep))
          >= modified0);
    CHECK(scalar("SELECT session_id FROM episodes WHERE episode_id = " + std::to_string(ep)) == sess0);
    if (have_model) {
        const std::vector<char> ep_emb1 =
            blob("SELECT embedding FROM episodes WHERE episode_id = " + std::to_string(ep));
        CHECK(!ep_emb1.empty());
        CHECK(ep_emb1 != ep_emb0);
    } else {
        std::println("    (episode-embedding-differs check skipped: no embedding model)");
    }
    sqlite3_close(db);

    // Text index rewritten: a word only the NEW summary has is found on the
    // episode corpus; a word only the OLD text had is not.
    bool new_hit = false, old_hit = false;
    for (const auto& r : backend.search_text_only("X23STUBSUMMARY", 20).results)
        if (r.metadata.value("source", "") == "episode" && r.id == ep) new_hit = true;
    for (const auto& r : backend.search_text_only("epoldword", 20).results)
        if (r.metadata.value("source", "") == "episode" && r.id == ep) old_hit = true;
    CHECK(new_hit);
    CHECK(!old_hit);
    backend.close();
    std::println(" ok");
}

// (2) Episode of 2 turn summaries closed; a 3rd turn summary inserted late INSIDE the span ->
// tick + drain -> attached, and the episode text summarizes all three in
// turn_datetime order (the request body carries m1 before late before m2).
void x23_test_episode_regen_late_turn_summary(const std::string& base) {
    std::println("  x23_test_episode_regen_late_turn_summary...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x23late";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled: no embedding needed here
    ragger::sqlite::Backend backend(emb, db_path);

    StubChat stub("X23LATESTUB");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };

    const std::string guid = "x23-late-a";
    const int t1 = backend.store_turn("x23 late q one", "x23 late a one", "test-model",
                                      false, guid, "2026-05-01 10:00:00");
    const int t2 = backend.store_turn("x23 late q two", "x23 late a two", "test-model",
                                      false, guid, "2026-05-01 10:10:00");
    CHECK(t1 > 0 && t2 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x23l1tok"), "summarizer-model"));
    CHECK(backend.finalize_turn_summary(t2, x23_long_text("x23l2tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));
    const int ts2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t2)));

    ragger::EpisodeClose ec;
    ec.text = "x23 latep1old episode";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts1)) - 60;
    ec.span_end   = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts2)) + 60;
    ec.member_turn_summary_ids = {ts1, ts2};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    // A late turn summary inside the closed span.
    const int t3 = backend.store_turn("x23 late q three", "x23 late a three", "test-model",
                                      false, guid, "2026-05-01 10:05:00");
    CHECK(t3 > 0);
    CHECK(backend.finalize_turn_summary(t3, x23_long_text("x23l3tok"), "summarizer-model"));
    const int ts3 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t3)));
    CHECK(scalar("SELECT episode_id IS NULL FROM turn_summaries WHERE turn_summary_id = "
                 + std::to_string(ts3)) == 1);

    // Tick + drain: attach + rebuild (RED at HEAD: nothing happens).
    svc.enqueue_catch_up();
    for (int i = 0; i < 200 &&
         scalar("SELECT episode_id FROM turn_summaries WHERE turn_summary_id = "
                + std::to_string(ts3)) != ep; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(scalar("SELECT episode_id FROM turn_summaries WHERE turn_summary_id = "
                 + std::to_string(ts3)) == ep);
    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
          == "X23LATESTUB");
    svc.stop();

    // One model call (the episode summary over all three texts), carrying
    // them in turn_datetime order: m1 (10:00) before late (10:05) before
    // m2 (10:10).
    CHECK(stub.calls.load() == 1);
    {
        std::lock_guard<std::mutex> lk(stub.bmu);
        CHECK(stub.bodies.size() == 1);
        const std::string& b = stub.bodies[0];
        const auto p1 = b.find("x23l1tok0");
        const auto p3 = b.find("x23l3tok0");
        const auto p2 = b.find("x23l2tok0");
        CHECK(p1 != std::string::npos && p3 != std::string::npos && p2 != std::string::npos);
        CHECK(p1 < p3 && p3 < p2);
    }
    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// (3) One-member episode + one late member: after the attach the episode
// has TWO members, so this exercises the MULTI-MEMBER path (summarize_texts
// is called — a single-member episode would copy the one text with NO model
// call).
void x23_test_episode_regen_single_to_multi(const std::string& base) {
    std::println("  x23_test_episode_regen_single_to_multi...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x23s2m";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);

    StubChat stub("X23S2MSTUB");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };

    const std::string guid = "x23-s2m";
    const int t1 = backend.store_turn("x23 s2m q one", "x23 s2m a one", "test-model",
                                      false, guid, "2026-05-01 11:00:00");
    CHECK(t1 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x23s1tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));

    ragger::EpisodeClose ec;
    ec.text = "x23 s2mold single-member episode";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts1)) - 60;
    ec.span_end   = ec.span_start + 600;
    ec.member_turn_summary_ids = {ts1};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    const int t2 = backend.store_turn("x23 s2m q late", "x23 s2m a late", "test-model",
                                      false, guid, "2026-05-01 11:02:00");
    CHECK(t2 > 0);
    CHECK(backend.finalize_turn_summary(t2, x23_long_text("x23s2tok"), "summarizer-model"));
    const int ts2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t2)));

    svc.enqueue_catch_up();
    for (int i = 0; i < 200 &&
         scalar("SELECT episode_id FROM turn_summaries WHERE turn_summary_id = "
                + std::to_string(ts2)) != ep; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(scalar("SELECT episode_id FROM turn_summaries WHERE turn_summary_id = "
                 + std::to_string(ts2)) == ep);
    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
          == "X23S2MSTUB");
    svc.stop();
    // MULTI-MEMBER path proven: exactly one model call (a single-member
    // episode would copy with zero calls).
    CHECK(stub.calls.load() == 1);
    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// Failure path: inference down -> NOTHING written anywhere (episode text,
// member stale and the late row's episode_id all unchanged; no poison
// markers).
void x23_test_episode_regen_inference_down(const std::string& base) {
    std::println("  x23_test_episode_regen_inference_down...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x23down23";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);

    ragger::SummarizerService svc(
        backend, [] { return std::shared_ptr<ragger::InferenceClient>(nullptr); });
    svc.start();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };

    const std::string guid = "x23-down23";
    const std::string u1 = "x23 down23 q one";
    const int t1 = backend.store_turn(u1, "x23 down23 a one", "test-model",
                                      false, guid, "2026-05-01 12:00:00");
    CHECK(t1 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x23d1tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));
    ragger::EpisodeClose ec;
    ec.text = "x23 down23 episode";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts1)) - 60;
    ec.span_end   = ec.span_start + 600;
    ec.member_turn_summary_ids = {ts1};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    // A late row inside the span (stranded candidate).
    const int t2 = backend.store_turn("x23 down23 q late", "x23 down23 a late", "test-model",
                                      false, guid, "2026-05-01 12:02:00");
    CHECK(backend.finalize_turn_summary(t2, x23_long_text("x23d2tok"), "summarizer-model"));
    const int ts2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t2)));

    // Stale the member directly (the merge window has passed for a
    // historical turn): the regen trigger must fire but write nothing.
    CHECK(sqlite3_exec(db, (
        "UPDATE turn_summaries SET stale = 1 WHERE turn_summary_id = " +
        std::to_string(ts1)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);

    for (int i = 0; i < 4; ++i) {
        svc.enqueue_catch_up();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    CHECK(scalar("SELECT stale FROM turn_summaries WHERE turn_summary_id = "
                 + std::to_string(ts1)) == 1);
    CHECK(scalar("SELECT episode_id IS NULL FROM turn_summaries WHERE turn_summary_id = "
                 + std::to_string(ts2)) == 1);
    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
          == "x23 down23 episode");
    CHECK(scalar("SELECT COUNT(*) FROM turn_summaries ts JOIN models m "
                 "ON m.model_id = ts.summary_model_id WHERE m.name = 'bad'") == 0);
    sqlite3_close(db);
    svc.stop();
    backend.close();
    std::println(" ok");
}

// X30: the in-place text replace stamps modified_on. The episode's
// modified_on is pushed into the past with SQL (1000), a member is staled,
// the catch-up regen replaces the text in place — modified_on must come back
// above 1000 (it is stamped with unixepoch() by the replace).
void x30_test_episode_regen_stamps_modified_on(const std::string& base) {
    std::println("  x30_test_episode_regen_stamps_modified_on...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x30stamp";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);

    StubChat stub("X30STUBSUMMARY");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };

    const std::string guid = "x30-stamp-a";
    // Long assistant side: above the summarizer_min_words floor, so the
    // stale-member refresh really calls the stub model.
    const int t1 = backend.store_turn("x30 stamp q one",
                                      "x30 stamp a one " + x23_long_text("x30ans"),
                                      "test-model", false, guid, "2026-05-01 09:00:00");
    CHECK(t1 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x30t1tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));
    ragger::EpisodeClose ec;
    ec.text = "x30 stamp old episode text";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts1)) - 60;
    ec.span_end   = ec.span_start + 600;
    ec.member_turn_summary_ids = {ts1};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    // Push modified_on into the past; the replace must stamp it again.
    CHECK(sqlite3_exec(db, ("UPDATE episodes SET modified_on = 1000 WHERE episode_id = " +
                            std::to_string(ep)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);

    // Stale the member: the catch-up regen replaces the text in place.
    CHECK(sqlite3_exec(db, ("UPDATE turn_summaries SET stale = 1 WHERE turn_summary_id = " +
                            std::to_string(ts1)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);

    svc.enqueue_catch_up();
    for (int i = 0; i < 200 &&
         text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
             != "X30STUBSUMMARY"; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep))
          == "X30STUBSUMMARY");
    CHECK(scalar("SELECT modified_on FROM episodes WHERE episode_id = " + std::to_string(ep))
          > 1000);
    svc.stop();
    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// ---------------------------------------------------------------------------
// X31: locked episodes. A locked episode is never re-summarized and never
// receives late rows. `locked` is set with raw SQL (nothing sets it in code
// yet). Pinned RED at HEAD: the column does not exist, so every lock
// statement fails; with the column present but unenforced, the locked cases
// behave like the unlocked controls and the CHECKs below fail.
// ---------------------------------------------------------------------------

// (1) The catch-up scan never queues an EpisodeRegen job for a locked episode
// (stale-member trigger). The service is never started, so the queue holds
// exactly what the scan selected. The same episode UNLOCKED is queued — the
// control proves the test can fail.
void x31_test_locked_episode_not_queued(const std::string& base) {
    std::println("  x31_test_locked_episode_not_queued...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x31lockqueue";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);
    ragger::SummarizerService svc(backend,
                                  [] { return std::shared_ptr<ragger::InferenceClient>{}; });
    // Deliberately NOT started: enqueue_catch_up() fills the queue and
    // nothing drains it, so queue_size() is the scan's selection count.

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto exec = [&](const std::string& sql) {
        CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };

    const std::string guid = "x31-lockq-a";
    const int t1 = backend.store_turn("x31 lockq q one", "x31 lockq a one", "test-model",
                                      false, guid, "2026-05-01 09:00:00");
    const int t2 = backend.store_turn("x31 lockq q two", "x31 lockq a two", "test-model",
                                      false, guid, "2026-05-01 09:10:00");
    CHECK(t1 > 0 && t2 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x31q1tok"), "summarizer-model"));
    CHECK(backend.finalize_turn_summary(t2, x23_long_text("x31q2tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));
    const int ts2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t2)));

    ragger::EpisodeClose ec;
    ec.text = "x31 lockq episode";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts1)) - 60;
    ec.span_end   = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts2)) + 60;
    ec.member_turn_summary_ids = {ts1, ts2};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    // Stale member of the episode: the scan's trigger (a).
    exec("UPDATE turn_summaries SET stale = 1 WHERE turn_summary_id = " + std::to_string(ts1));

    // Locked: the scan selects nothing.
    exec("UPDATE episodes SET locked = 1 WHERE episode_id = " + std::to_string(ep));
    svc.enqueue_catch_up();
    CHECK(svc.queue_size() == 0);

    // Control: unlocked, the same scan queues exactly one regen job.
    exec("UPDATE episodes SET locked = 0 WHERE episode_id = " + std::to_string(ep));
    svc.enqueue_catch_up();
    CHECK(svc.queue_size() == 1);

    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// (2) handle_episode_regen on a locked episode returns without a write:
// episodes.text and modified_on unchanged, the summarizer stub never called,
// the member's stale counter untouched. The regen job is queued while the
// episode is still unlocked (the scan would hide it once locked) and the
// worker only starts after the lock lands — deterministic, no race.
void x31_test_locked_episode_regen_handler_skips(const std::string& base) {
    std::println("  x31_test_locked_episode_regen_handler_skips...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x31lockregen";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);

    StubChat stub("X31REGENSTUB");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto text = [&](const std::string& sql) -> std::string {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        std::string v;
        if (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* c = sqlite3_column_text(st, 0);
            v = c ? reinterpret_cast<const char*>(c) : "";
        }
        sqlite3_finalize(st);
        return v;
    };
    auto exec = [&](const std::string& sql) {
        CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };

    const std::string guid = "x31-lockregen-a";
    const int t1 = backend.store_turn("x31 lockregen q one",
                                      "x31 lockregen a one " + x23_long_text("x31rans"),
                                      "test-model", false, guid, "2026-05-01 09:00:00");
    CHECK(t1 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x31rt1tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));

    ragger::EpisodeClose ec;
    ec.text = "x31 lockregen old episode text";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                           + std::to_string(ts1)) - 60;
    ec.span_end   = ec.span_start + 600;
    ec.member_turn_summary_ids = {ts1};
    const int ep = backend.store_episode_close(ec);
    CHECK(ep > 0);

    exec("UPDATE turn_summaries SET stale = 1 WHERE turn_summary_id = " + std::to_string(ts1));
    svc.enqueue_catch_up();
    CHECK(svc.queue_size() == 1);   // the regen job is queued while unlocked

    // Lock the episode and push modified_on into the past: any write by the
    // handler is then visible.
    exec("UPDATE episodes SET locked = 1, modified_on = 1000 WHERE episode_id = " +
         std::to_string(ep));
    const std::string text0 =
        text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep));

    // The worker starts with the job already in the queue (start()'s own
    // catch-up sees a non-empty queue and skips), so handle_episode_regen
    // runs on an episode that is locked before it starts.
    svc.start();
    for (int i = 0; i < 200 && svc.queue_size() != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(svc.queue_size() == 0);

    CHECK(text("SELECT text FROM episodes WHERE episode_id = " + std::to_string(ep)) == text0);
    CHECK(scalar("SELECT modified_on FROM episodes WHERE episode_id = " + std::to_string(ep))
          == 1000);
    CHECK(stub.calls.load() == 0);
    CHECK(scalar("SELECT stale FROM turn_summaries WHERE turn_summary_id = " +
                 std::to_string(ts1)) == 1);

    svc.stop();
    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// (3) stranded_turn_summary_candidates never chooses a locked episode as the
// best covering episode: a row covered ONLY by a locked episode is not a
// candidate at all; a row covered by a locked episode with the greater
// span_start AND an unlocked one gets the unlocked one. The unlocked control
// first proves the old selection (greatest span_start wins) — the locked
// episode would otherwise be chosen.
void x31_test_stranded_locked_episode_selection(const std::string& base) {
    std::println("  x31_test_stranded_locked_episode_selection...");

    namespace fs = std::filesystem;
    const std::string dir = base + "/x31lockstr";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    ragger::Embedder emb;   // disabled
    ragger::sqlite::Backend backend(emb, db_path);

    sqlite3* db = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    auto exec = [&](const std::string& sql) {
        CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    auto best_of = [&](int ts_id) -> long long {
        int ties = 0;
        for (const auto& c : backend.stranded_turn_summary_candidates(ties))
            if (c.turn_summary_id == ts_id) return c.episode_id;
        return -1;   // not a candidate
    };

    const std::string guid = "x31-lockstr-a";
    const int t1 = backend.store_turn("x31 lockstr q one", "x31 lockstr a one", "test-model",
                                      false, guid, "2026-05-01 10:00:00");
    const int t2 = backend.store_turn("x31 lockstr q two", "x31 lockstr a two", "test-model",
                                      false, guid, "2026-05-01 10:10:00");
    CHECK(t1 > 0 && t2 > 0);
    CHECK(backend.finalize_turn_summary(t1, x23_long_text("x31s1tok"), "summarizer-model"));
    CHECK(backend.finalize_turn_summary(t2, x23_long_text("x31s2tok"), "summarizer-model"));
    const int ts1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t1)));
    const int ts2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t2)));

    // The unlocked episode over both members.
    const long long dt1 = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                 + std::to_string(ts1));
    const long long dt2 = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                 + std::to_string(ts2));
    ragger::EpisodeClose ec;
    ec.text = "x31 lockstr unlocked episode";
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = dt1 - 60;
    ec.span_end   = dt2 + 60;
    ec.member_turn_summary_ids = {ts1, ts2};
    const int ep_open = backend.store_episode_close(ec);
    CHECK(ep_open > 0);
    const long long sid = scalar("SELECT session_id FROM episodes WHERE episode_id = "
                                 + std::to_string(ep_open));

    // Two late rows: r1 (10:05) inside the unlocked span, r2 (10:15) past it.
    const int t3 = backend.store_turn("x31 lockstr q three", "x31 lockstr a three", "test-model",
                                      false, guid, "2026-05-01 10:05:00");
    const int t4 = backend.store_turn("x31 lockstr q four", "x31 lockstr a four", "test-model",
                                      false, guid, "2026-05-01 10:15:00");
    CHECK(t3 > 0 && t4 > 0);
    CHECK(backend.finalize_turn_summary(t3, x23_long_text("x31s3tok"), "summarizer-model"));
    CHECK(backend.finalize_turn_summary(t4, x23_long_text("x31s4tok"), "summarizer-model"));
    const int r1 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t3)));
    const int r2 = static_cast<int>(scalar(
        "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " + std::to_string(t4)));

    // X74 retarget (rule 12): same-session spans may no longer overlap —
    // episodes_guard_insert aborts such writes — so the old "B covers r1
    // with a GREATER span_start" overlap fixture is impossible. A (covering
    // only r2, disjoint from ep_open) stays; the B insert becomes the
    // assertion that an overlapping insert is rejected at the DB layer, and
    // the locked-selection property is asserted through A alone.
    const long long dt3 = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                 + std::to_string(r1));
    const long long dt4 = scalar("SELECT turn_datetime FROM turn_summaries WHERE turn_summary_id = "
                                 + std::to_string(r2));
    exec("INSERT INTO episodes (text, session_id, span_start, span_end, modified_on) VALUES "
         "('x31 lockstr A', " + std::to_string(sid) + ", " + std::to_string(dt4 - 180) + ", " +
         std::to_string(dt4 + 300) + ", unixepoch())");
    const int epA = static_cast<int>(scalar(
        "SELECT episode_id FROM episodes WHERE text = 'x31 lockstr A'"));
    CHECK(sqlite3_exec(db, ("INSERT INTO episodes (text, session_id, span_start, span_end, modified_on) VALUES "
         "('x31 lockstr B', " + std::to_string(sid) + ", " + std::to_string(dt3 - 120) + ", " +
         std::to_string(dt3 + 180) + ", unixepoch())").c_str(),
         nullptr, nullptr, nullptr) != SQLITE_OK);   // X74: overlaps the unlocked episode
    CHECK(epA > 0);

    // Control (nothing locked): each late row resolves to its covering episode.
    CHECK(best_of(r1) == ep_open);
    CHECK(best_of(r2) == epA);

    // Locked: r2 (covered only by A) is no longer a candidate at all; r1
    // keeps its unlocked episode.
    exec("UPDATE episodes SET locked = 1 WHERE episode_id = " + std::to_string(epA));
    CHECK(best_of(r2) == -1);
    CHECK(best_of(r1) == ep_open);

    sqlite3_close(db);
    backend.close();
    std::println(" ok");
}

// describe_summarizer: what status reports. No network; strings are empty
// when nothing is configured, and engine alone is empty when no endpoint
// serves the named model.
void test_describe_summarizer() {
    std::println("  test_describe_summarizer...");
    {   // nothing configured
        ragger::InferenceClient c({}, "", 4096);
        const auto d = ragger::describe_summarizer(c);
        CHECK(d.model.empty());
        CHECK(d.engine.empty());
    }
    {   // one endpoint serving everything; memory model falls back to model
        std::vector<ragger::Endpoint> eps{ragger::Endpoint("lm", "http://127.0.0.1:1/v1", "", "*")};
        ragger::InferenceClient c(eps, "qwen-x", 4096);
        c.memory_model = "qwen-x";
        const auto d = ragger::describe_summarizer(c);
        CHECK(d.model == "qwen-x");
        CHECK(d.engine == "lm");
    }
    {   // dedicated summarizer endpoint ("memory") wins when its glob matches
        std::vector<ragger::Endpoint> eps{
            ragger::Endpoint("memory", "http://127.0.0.1:2/v1", "", "sum-*"),
            ragger::Endpoint("lm", "http://127.0.0.1:1/v1", "", "*")};
        ragger::InferenceClient c(eps, "big", 4096);
        c.memory_model = "sum-small";
        const auto d = ragger::describe_summarizer(c);
        CHECK(d.model == "sum-small");
        CHECK(d.engine == "memory");
    }
    {   // model named, but no endpoint serves it: model set, engine empty
        std::vector<ragger::Endpoint> eps{ragger::Endpoint("lm", "http://127.0.0.1:1/v1", "", "other-*")};
        ragger::InferenceClient c(eps, "big", 4096);
        c.memory_model = "sum-small";
        const auto d = ragger::describe_summarizer(c);
        CHECK(d.model == "sum-small");
        CHECK(d.engine.empty());
    }
    std::println(" OK");
}

// summarizer_reachable: GET /v1/models against the endpoint serving the
// summarizer model; false when unconfigured / dead / unserved; cached per TTL.
void test_summarizer_reachable() {
    std::println("  test_summarizer_reachable...");
    {   // unconfigured
        ragger::InferenceClient c({}, "", 4096);
        CHECK(!ragger::summarizer_reachable(c));
    }
    {   // dead port (connection refused)
        std::vector<ragger::Endpoint> eps{ragger::Endpoint("dead", "http://127.0.0.1:1/v1", "", "*")};
        ragger::InferenceClient c(eps, "m", 4096);
        c.memory_model = "m";
        CHECK(!ragger::summarizer_reachable(c));
    }
    {   // named model, no endpoint serves it: false without any probe
        std::vector<ragger::Endpoint> eps{ragger::Endpoint("lm", "http://127.0.0.1:1/v1", "", "other-*")};
        ragger::InferenceClient c(eps, "m", 4096);
        c.memory_model = "sum-small";
        CHECK(!ragger::summarizer_reachable(c));
    }
    {   // live stub: true; then the stub goes away: the cached answer holds
        // within the TTL and flips once the TTL is 0.
        std::shared_ptr<ragger::InferenceClient> client;
        {
            StubChat stub("ok");
            client = stub.client();
            CHECK(ragger::summarizer_reachable(*client));
        }
        CHECK(ragger::summarizer_reachable(*client));                 // cached true
        CHECK(!ragger::summarizer_reachable(*client, 1, /*ttl*/ 0));  // re-probed: refused
    }
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X69 — manual compaction runs the summary chain first.
// -----------------------------------------------------------------------

// X69: the full chain on a live service — 3 assembled, unsummarized turns
// -> run_session_now returns true; 3 summaries exist; one episode row
// covers them. Embeddings come from the real model exactly as the existing
// episode tests provide them (episode_candidate_turns requires both the
// turn and the summary embedding non-NULL); without the model the episode
// assertion is skipped loudly, like lr63/x23 do.
void x69_run_session_now_full_chain(const std::string& base,
                                    const std::string& model_dir) {
    std::println("  x69_run_session_now_full_chain...");
    namespace fs = std::filesystem;
    const std::string dir = base + "/x69chain";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    const bool have_model = fs::exists(model_dir + "/model.onnx") ||
                            fs::exists(model_dir + "/onnx/model.onnx");
    std::unique_ptr<ragger::Embedder> emb = have_model
        ? std::make_unique<ragger::Embedder>(model_dir)
        : std::make_unique<ragger::Embedder>();
    ragger::sqlite::Backend backend(*emb, db_path);

    StubChat stub("X69SUMMARY");
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();   // catch-up sees an empty DB; the turns land after start

    const std::string guid = "x69-chain";
    std::vector<int> ids;
    for (int i = 1; i <= 3; ++i) {
        const int t = backend.store_turn(
            "x69 chain question " + std::to_string(i),
            "x69 chain answer " + std::to_string(i),
            "turn-model", false, guid);
        CHECK(t > 0);
        ids.push_back(t);
    }

    CHECK(svc.run_session_now(guid, std::chrono::seconds(30)));

    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
    auto scalar = [&](const std::string& sql) -> long long {
        sqlite3_stmt* st = nullptr;
        CHECK(sqlite3_prepare_v2(raw, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
        long long v = -999;
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    };
    for (const int t : ids)
        CHECK(scalar("SELECT COUNT(*) FROM turn_summaries WHERE turn_id = " +
                     std::to_string(t) + " AND text <> ''") == 1);
    if (have_model) {
        CHECK(scalar("SELECT COUNT(*) FROM episodes") == 1);
        CHECK(scalar("SELECT COUNT(*) FROM turn_summaries "
                     "WHERE episode_id IS NOT NULL") == 3);
    } else {
        std::println("    (episode-close check skipped: no embedding model)");
    }
    sqlite3_close(raw);
    svc.stop();
    std::println(" OK");
}

// X69: service not started -> run_session_now returns false immediately
// (measured < 100 ms — it must not wait out the timeout).
void x69_run_session_now_not_started(const std::string& base) {
    std::println("  x69_run_session_now_not_started...");
    namespace fs = std::filesystem;
    const std::string dir = base + "/x69notstarted";
    fs::remove_all(dir);
    fs::create_directories(dir);

    ragger::Embedder emb;   // disabled — never used
    ragger::sqlite::Backend backend(emb, dir + "/memories.db");
    ragger::SummarizerService svc(backend, [] {
        return std::shared_ptr<ragger::InferenceClient>(nullptr);
    });

    const auto t0 = std::chrono::steady_clock::now();
    const bool ran = svc.run_session_now("x69-nope", std::chrono::seconds(5));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
    CHECK(!ran);
    CHECK(elapsed < 100);
    backend.close();
    std::println(" OK ({} ms)", elapsed);
}

// X69: a stub that delays longer than the timeout -> run_session_now
// returns false within timeout + 500 ms; the jobs stay queued and the
// summary still lands afterwards. The turn is long enough (20+20 words,
// >120 chars) to reach the model path — a floor copy would finish without
// the endpoint and defeat the timeout.
void x69_run_session_now_timeout(const std::string& base) {
    std::println("  x69_run_session_now_timeout...");
    namespace fs = std::filesystem;
    const std::string dir = base + "/x69timeout";
    fs::remove_all(dir);
    fs::create_directories(dir);

    ragger::Embedder emb;   // disabled: no embedding needed here
    ragger::sqlite::Backend backend(emb, dir + "/memories.db");

    StubChat stub("X69LATE");
    stub.delay = std::chrono::milliseconds(1000);
    ragger::SummarizerService svc(backend, [&stub] { return stub.client(); });
    svc.start();

    std::string u, a;
    for (int i = 0; i < 20; ++i) u += "ques" + std::to_string(i) + " ";
    for (int i = 0; i < 20; ++i) a += "resp" + std::to_string(i) + " ";
    const std::string guid = "x69-timeout";
    const int t = backend.store_turn(u, a, "", false, guid);
    CHECK(t > 0);

    const auto t0 = std::chrono::steady_clock::now();
    const bool ran = svc.run_session_now(guid, std::chrono::milliseconds(200));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
    CHECK(!ran);
    CHECK(elapsed < 700);   // timeout 200 ms + 500 ms slack

    // The queued job ran later: the summary lands once the stub answers.
    bool summarized = false;
    for (int i = 0; i < 100 && !(summarized = backend.turn_summary_exists(t)); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(summarized);
    svc.stop();
    std::println(" OK (returned after {} ms)", elapsed);
}

// X69 wiring: build_context calls run_session_chain exactly once for
// compaction_manual and never for inject or compaction_auto; a runner
// returning false still builds the payload.
void x69_build_context_chain_runner(const std::string& base) {
    std::println("  x69_build_context_chain_runner...");
    namespace fs = std::filesystem;
    const std::string dir = base + "/x69runner";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    CHECK(ragger::set_config_persisted("capture_turns", "true").has_value());
    CHECK(ragger::set_config_persisted("build_context", "true").has_value());

    ragger::RaggerMemory mem(db_path);
    const std::string guid = "x69-runner";
    for (int i = 1; i <= 2; ++i)
        CHECK(mem.store_turn("x69 run q" + std::to_string(i),
                             "x69 run a" + std::to_string(i),
                             "", false, guid) > 0);

    std::mutex mu;
    std::vector<std::string> calls;
    mem.set_session_chain_runner([&](const std::string& g) {
        std::lock_guard<std::mutex> lk(mu);
        calls.push_back(g);
        return true;
    });

    ragger::ContextOptions manual;
    manual.trigger = ragger::ContextTrigger::CompactionManual;
    ragger::ContextOptions inject;   // default trigger
    ragger::ContextOptions autopt;
    autopt.trigger = ragger::ContextTrigger::CompactionAuto;

    const auto ctx_manual = ragger::build_context(mem, guid, "", manual);
    CHECK(ctx_manual.enabled);
    {
        std::lock_guard<std::mutex> lk(mu);
        CHECK(calls.size() == 1);
        CHECK(calls[0] == guid);
    }
    (void)ragger::build_context(mem, guid, "", inject);
    (void)ragger::build_context(mem, guid, "", autopt);
    {
        std::lock_guard<std::mutex> lk(mu);
        CHECK(calls.size() == 1);   // never for inject / compaction_auto
    }

    // Runner returning false -> the payload is still built.
    mem.set_session_chain_runner([](const std::string&) { return false; });
    const auto ctx_false = ragger::build_context(mem, guid, "", manual);
    CHECK(ctx_false.enabled);
    CHECK(!ctx_false.chunks.empty());
    std::println(" OK");
}

// X69 item 6: coverage path — an episodes row with empty text is skipped
// by coverage_episodes(), but its member turn summaries still carry that
// episode_id, so the planner emitted a whole Episode unit that mapped to
// no row and the chunk loop dropped those turns entirely. After the fix
// CovInput gets episode_id = 0 for any id absent from the episode rows,
// and the positions fall back to summary/raw.
//
// Derivation (X66 rules; N=4, keep 0/0, rungs = [Episode] only, recipe
// max_tokens 0 = no ceiling): no Raw/Summary rungs -> middle = 1..4.
// The ''-text episode is NOT in coverage_episodes(), so after the fix
// its members carry episode_id 0 -> no whole episode exists -> every
// middle position is labelled Summary; all four turns have summaries ->
// 4 turn_summary chunks "x69 s1".."x69 s4". (Before the fix the planner
// emits one Episode unit e1-4 that maps to no row -> 0 chunks.)
void x69_coverage_empty_episode_text_fallback(const std::string& base) {
    std::println("  x69_coverage_empty_episode_text_fallback...");
    namespace fs = std::filesystem;
    const std::string dir = base + "/x69ep0";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string db_path = dir + "/memories.db";

    CHECK(ragger::set_config_persisted("capture_turns", "true").has_value());
    CHECK(ragger::set_config_persisted("build_context", "true").has_value());

    // A single episodes rung: the whole session is the middle. Written
    // before the first build_context() call in this process.
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    fs::create_directories(rdir, ec);
    { std::ofstream f(rdir + "/x69_ep0.json");
      f << R"({"name":"x69_ep0","layers":[{"kind":"episodes"}]})"; }

    ragger::RaggerMemory mem(db_path);
    const std::string guid = "x69-ep0";
    std::vector<int> ids;
    for (int i = 1; i <= 4; ++i) {
        const int t = mem.store_turn("x69 q" + std::to_string(i),
                                     "x69 a" + std::to_string(i), "", false, guid,
                                     "2026-10-01 0" + std::to_string(i) + ":00:00");
        CHECK(t > 0);
        CHECK(mem.backend()->finalize_turn_summary(
            t, "x69 s" + std::to_string(i), "summarizer-model"));
        ids.push_back(t);
    }

    // An episodes row with text = '' over turns 1..4, and the episode_id
    // recorded on those summaries (store_episode_close rejects empty text
    // — raw SQL, mirroring a legacy/poisoned row).
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
    auto exec = [&](const char* sql) {
        CHECK(sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    exec("INSERT INTO episodes (text, tags, session_id, span_start, span_end) "
         "SELECT '', '', s.session_id, "
         "  (SELECT MIN(COALESCE(t.started_on, t.created_at)) FROM turns t "
         "    WHERE t.session_id = s.session_id), "
         "  (SELECT MAX(t.created_at) FROM turns t WHERE t.session_id = s.session_id) "
         "FROM sessions s WHERE s.guid = 'x69-ep0'");
    exec("UPDATE turn_summaries SET episode_id = "
         "  (SELECT e.episode_id FROM episodes e "
         "   JOIN sessions s ON e.session_id = s.session_id WHERE s.guid = 'x69-ep0') "
         "WHERE turn_id IN (SELECT turn_id FROM turns t "
         "  JOIN sessions s ON t.session_id = s.session_id WHERE s.guid = 'x69-ep0')");
    sqlite3_close(raw);

    ragger::ContextOptions opt;
    opt.trigger = ragger::ContextTrigger::CompactionAuto;
    const auto ctx = ragger::build_context(mem, guid, "x69_ep0", opt);
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 4);
    for (size_t i = 0; i < ctx.chunks.size() && i < 4; ++i) {
        CHECK(ctx.chunks[i].kind == "turn_summary");
        CHECK(ctx.chunks[i].text == "x69 s" + std::to_string(i + 1));
    }
    std::println(" OK");
}

int main() {
    TestEnv env("summarizer");
    std::println("test_summarizer:");
    test_detects_system_markers();
    test_describe_summarizer();
    test_summarizer_reachable();
    test_ignores_human_turns();
    test_assistant_only_trivial();
    test_strip_system_prefix();
    test_strip_thinking();
    p10_endpoint_is_local();
    test_summarizer_provider_per_job(env.base());
    p6_test_backoff();
    p6_test_episode_boundaries();
    x32_pin_boundary_no_started_matches_old();
    x32_test_episode_boundaries_started_on();
    lr63_test_pleasantries_real_rows(env.base(), env.model_dir());
    p10_summarizer_no_endpoint(env.base());
    p10_summarizer_budget_prompt();
    lr62_test_choose_summary();
    lr62_test_floor_copies_without_model(env.base());
    lr62_test_copy_provenance(env.base());
    lr64_test_episode_prompt();
    x28_test_episode_prompt_override();
    lr65_test_abandon_marker(env.base());
    p6_test_single_scan(env.base());
    x22_test_turn_summary_refresh_after_merge(env.base(), env.model_dir());
    x22_test_turn_summary_refresh_skips_in_episode(env.base());
    x22_test_turn_summary_refresh_inference_down(env.base());
    x23_test_episode_regen_stale_member(env.base(), env.model_dir());
    x23_test_episode_regen_late_turn_summary(env.base());
    x23_test_episode_regen_single_to_multi(env.base());
    x23_test_episode_regen_inference_down(env.base());
    x30_test_episode_regen_stamps_modified_on(env.base());
    x31_test_locked_episode_not_queued(env.base());
    x31_test_locked_episode_regen_handler_skips(env.base());
    x31_test_stranded_locked_episode_selection(env.base());
    x27_test_response_truncated();
    p9b_test_utf8_safe_prefix();
    p9b_test_bad_prompt_no_escape(env.base());
    x10_test_bad_prompt_sends_no_request();
    p9a_test_chat_times_out();
    x69_run_session_now_full_chain(env.base(), env.model_dir());
    x69_run_session_now_not_started(env.base());
    x69_run_session_now_timeout(env.base());
    x69_build_context_chain_runner(env.base());
    x69_coverage_empty_episode_text_fallback(env.base());
    std::println("All summarizer tests passed.");
    return 0;
}