/**
 * openai_shim.h — OpenAI-compatible compaction endpoint surface.
 *
 * Phase B adds an inbound `/v1/chat/completions` endpoint that is purely a
 * session-context lookup: the request body's `messages` are ignored, the
 * `user` field (or the `X-Ragger-Session-Id` header) identifies the session,
 * the `model` field names the recipe, and the response wraps
 * `agent_build_context()`'s output as a chat-completion payload. No LLM
 * inference ever runs here — the whole value is a sub-100ms DB lookup.
 *
 * The two entry points below are transport-independent bodies; the HTTP
 * surface (server.cpp) maps them onto cpp-httplib routes wrapped in
 * `guarded()`, which turns a thrown std::invalid_argument into HTTP 400.
 */
#pragma once

#include "memory.h"
#include "nlohmann_json.hpp"

#include <string>

namespace ragger {

/// Carries the result of openai_chat_completion back to the HTTP route:
/// the JSON body, the HTTP status (200, or 503 when build_context is
/// disabled), and elapsed_ms (filled in by CX4; 0 until then).
struct ShimResponse {
    nlohmann::json body;
    int  status = 200;
    long elapsed_ms = 0;
};

/// The recipe registry as an OpenAI model list:
/// {object:"list", data:[{id, object:"model", owned_by:"ragger"}, ...]}.
/// Enumerates the built-in recipes; no DB touch.
nlohmann::json openai_models_json();

/// The `/v1/chat/completions` body. `body` is the parsed request JSON;
/// `header_session_id` is the `X-Ragger-Session-Id` header ("" when absent).
/// Throws std::invalid_argument on a missing session id or an unknown recipe;
/// `guarded()` maps that to a 400.
ShimResponse openai_chat_completion(RaggerMemory& mem, const nlohmann::json& body,
                                    const std::string& header_session_id);

} // namespace ragger
