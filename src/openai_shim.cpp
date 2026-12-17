/**
 * openai_shim.cpp — bodies behind the OpenAI-compatible compaction endpoint
 * (see openai_shim.h).
 *
 * CX1: declares and wires both entry points so the routes register and link.
 * `openai_models_json()` enumerates the built-in recipes. The chat-completion
 * body is a placeholder envelope; CX2 resolves the session id and recipe, and
 * CX3 calls agent_build_context() and renders the full OpenAI response (plus
 * the 503-when-disabled path).
 */
#include "openai_shim.h"

#include "recipe.h"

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

ShimResponse openai_chat_completion(RaggerMemory& /*mem*/, const nlohmann::json& /*body*/,
                                    const std::string& /*header_session_id*/) {
    // CX1 placeholder. CX2 resolves the session id (user field / header) and
    // the recipe (model field); CX3 calls agent_build_context() and renders
    // the OpenAI envelope, returning 503 when build_context is disabled.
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
