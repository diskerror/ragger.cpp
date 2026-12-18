/**
 * openai_shim.cpp — bodies behind the OpenAI-compatible compaction endpoint
 * (see openai_shim.h).
 *
 * CX1: declares and wires both entry points so the routes register and link.
 * CX2: openai_chat_completion resolves the session id (`user` field /
 * X-Ragger-Session-Id header) and the recipe (`model` field), and validates
 * through agent_build_context(). CX3 renders the full OpenAI response from
 * the result (plus the 503-when-disabled path).
 */
#include "openai_shim.h"

#include "agent_api.h"
#include "recipe.h"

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

    // Validation runs through the shared verb body: an unknown recipe throws
    // there -> 400 via guarded(). The result is unused until CX3 renders the
    // OpenAI envelope from it; the placeholder body below stands in for now.
    agent_build_context(mem, {{"session_id", session_id},
                              {"trigger", "compaction_auto"},
                              {"recipe", recipe}});

    // CX1 placeholder envelope (CX3 replaces it with the rendered response).
    nlohmann::json out = {
        {"id", "ragger-placeholder"},
        {"object", "chat.completion"},
        {"created", 0},
        {"model", ""},
        {"choices", nlohmann::json::array()},
    };
    return ShimResponse{std::move(out), 200, 0};
}

} // namespace ragger
