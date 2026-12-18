/**
 * openai_shim.cpp — bodies behind the OpenAI-compatible compaction endpoint
 * (see openai_shim.h).
 *
 * CX1: declares and wires both entry points so the routes register and link.
 * CX2: openai_chat_completion resolves the session id (`user` field /
 * X-Ragger-Session-Id header) and the recipe (`model` field), and validates
 * through agent_build_context(). CX3 renders the full OpenAI response from
 * the result (plus the 503-when-disabled path). CX4 times the verb call into
 * ShimResponse::elapsed_ms and logs a WARNING above the 100ms budget.
 */
#include "openai_shim.h"

#include "agent_api.h"
#include "recipe.h"
#include "Logger.h"

#include <chrono>
#include <ctime>
#include <format>
#include <random>
#include <stdexcept>

namespace ragger {

nlohmann::json openai_models_json() {
    nlohmann::json data = nlohmann::json::array();
    auto add = [&data](const Recipe& r) {
        data.push_back({{"id", r.name}, {"object", "model"}, {"owned_by", "ragger"}});
    };
    for (const auto& r : builtin_recipes()) add(r);
    add(builtin_compaction_recipe());
    return nlohmann::json{{"object", "list"}, {"data", data}};
}

namespace {

/// "ragger-<uuid>" response id. The project has no uuid helper; a random
/// hex string in uuid shape is all the OpenAI contract asks of `id`.
std::string new_completion_id() {
    static thread_local std::mt19937 rng{std::random_device{}()};
    static const char* kHex = "0123456789abcdef";
    std::uniform_int_distribution<int> nibble(0, 15);
    std::string s = "ragger-";
    for (int i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23)
            s += '-';
        else
            s += kHex[nibble(rng)];
    }
    return s;
}

/// ctx["chunks"] rendered as Markdown, oldest first (the array order): one
/// `## <kind>` heading per RUN of same-kind chunks (not one per chunk),
/// each chunk's text under it, and its timestamp as a trailing italic line
/// when non-empty. An empty chunks array yields an empty string.
std::string render_chunks(const nlohmann::json& chunks) {
    std::string md;
    std::string run;
    bool have_run = false;
    for (const auto& c : chunks) {
        const std::string kind = c.value("kind", std::string());
        if (!have_run || kind != run) {
            if (!md.empty()) md += "\n";
            md += "## " + kind + "\n\n";
            run = kind;
            have_run = true;
        }
        md += c.value("text", std::string());
        const std::string ts = c.value("timestamp", std::string());
        if (!ts.empty()) md += "\n\n*" + ts + "*";
        md += "\n\n";
    }
    while (!md.empty() && md.back() == '\n') md.pop_back();
    return md;
}

/// Count of chunks[].kind -> {"raw_turn": 2, ...}; {} for no chunks.
nlohmann::json count_chunk_kinds(const nlohmann::json& chunks) {
    nlohmann::json counts = nlohmann::json::object();
    for (const auto& c : chunks) {
        const std::string kind = c.value("kind", std::string());
        counts[kind] = counts.value(kind, 0) + 1;
    }
    return counts;
}

} // namespace

ShimResponse openai_chat_completion(RaggerMemory& mem, const nlohmann::json& body,
                                    const std::string& header_session_id) {
    // --- CX2: session id resolution (protocol contract order) ---
    // 1. body["user"] when present and non-empty (the standard OpenAI field).
    // 2. Otherwise the X-Ragger-Session-Id header (clients that don't
    //    populate `user`).
    // 3. Otherwise throw naming BOTH accepted inputs, so a misconfigured
    //    host sees how to fix it; guarded() renders it as 400.
    std::string session_id;
    if (body.contains("user") && body["user"].is_string())
        session_id = body["user"].get<std::string>();
    if (session_id.empty())
        session_id = header_session_id;
    if (session_id.empty())
        throw std::invalid_argument(
            "session id required: provide the 'user' field or the X-Ragger-Session-Id header");

    // --- CX2: recipe resolution ---
    // body["model"], defaulting to the empty string. Empty is a legal,
    // meaningful value: build_context resolves it to the compaction ladder
    // (cached recipe `compaction`, else builtin_compaction_recipe()). Do NOT
    // substitute config().default_recipe — that is natural_fading, the
    // per-turn inject ladder, and the endpoint would silently return the
    // wrong band mix. No allow-list here either: agent_build_context throws
    // std::invalid_argument on an unknown recipe and guarded() renders the
    // 400 — a second list would drift from the registry.
    std::string recipe;
    if (body.contains("model") && body["model"].is_string())
        recipe = body["model"].get<std::string>();

    // --- CX3: the shared verb body ---
    // Exactly three keys; keep_first/keep_last/budget are optional and
    // unused here. An unknown recipe throws std::invalid_argument — let it
    // propagate; guarded() makes it a 400.
    //
    // --- CX4: wall-clock budget ---
    // The endpoint's whole value is a sub-100ms DB lookup, so time the verb
    // call. Over budget is the canary for recipe over-fetch or index drift:
    // log WARNING with the session id, elapsed ms and chunk count, but never
    // fail the request — a slow answer still beats an error for the host.
    const auto t0 = std::chrono::steady_clock::now();
    const auto ctx = agent_build_context(mem, {{"session_id", session_id},
                                               {"trigger", "compaction_auto"},
                                               {"recipe", recipe}});
    const long elapsed_ms = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count());
    if (elapsed_ms > 100) {
        const size_t n_chunks =
            (ctx.contains("chunks") && ctx["chunks"].is_array()) ? ctx["chunks"].size() : 0;
        Diskerror::Logger::warn(std::format(
            "openai_shim: build_context took {}ms for session '{}' (budget 100ms, {} chunks)",
            elapsed_ms, session_id, n_chunks));
    }

    // --- CX3: disabled path ---
    // [server] build_context (or capture_turns) is off: nothing else in the
    // result is meaningful. 503 is deliberate — OpenAI-client hosts treat it
    // as "upstream temporarily unavailable" and fall back to their chain.
    if (ctx.value("status", std::string()) == "disabled") {
        nlohmann::json err{
            {"error", {{"code", "context_disabled"},
                       {"message", "Ragger's build_context is disabled; enable "
                                   "Build Context (and Capture Turns) on the Server tab."}}}};
        return ShimResponse{std::move(err), 503, elapsed_ms};
    }

    // --- CX3: the OpenAI envelope (protocol contract) ---
    const auto& chunks = ctx["chunks"];
    const std::string content = render_chunks(chunks);
    // No inference ran, so prompt_tokens is 0 and the completion estimate is
    // a plain chars/4 of the rendered content (approx_tokens in memory.cpp
    // is file-local; this endpoint's usage is informational only).
    const long est = static_cast<long>(content.size() / 4);

    nlohmann::json ragger_meta{{"session_id", ctx["session_id"]},
                               {"recipe", ctx["recipe"]},
                               {"chunk_kinds", count_chunk_kinds(chunks)}};
    // Pass the planner's fallback signals straight through from ctx (present
    // on compaction triggers, which is all this endpoint ever sends).
    for (const char* k : {"trigger", "dropped_episodes", "truncated"})
        if (ctx.contains(k)) ragger_meta[k] = ctx[k];

    nlohmann::json out{
        {"id", new_completion_id()},
        {"object", "chat.completion"},
        {"created", static_cast<long long>(std::time(nullptr))},
        // The recipe ACTUALLY used, from ctx — not the request's `model`
        // field: they differ whenever the request sent an empty one.
        {"model", ctx["recipe"]},
        {"choices", nlohmann::json::array({{
            {"index", 0},
            {"message", {{"role", "assistant"}, {"content", content}}},
            {"finish_reason", "stop"},
        }})},
        {"usage", {{"prompt_tokens", 0},
                   {"completion_tokens", est},
                   {"total_tokens", est}}},
        {"ragger", std::move(ragger_meta)},
    };
    // An empty chunks array is legal (new session, or a recipe that emitted
    // nothing): 200 with empty content and chunk_kinds {} — the session
    // simply has nothing yet, so never 404.
    return ShimResponse{std::move(out), 200, elapsed_ms};
}

} // namespace ragger
