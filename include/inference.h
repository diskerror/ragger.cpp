/**
 * Inference client for OpenAI-compatible APIs
 *
 * Supports multi-endpoint routing via glob patterns.
 * Uses libcurl for HTTP (blocking + streaming SSE).
 */
#pragma once

#include <string>
#include <vector>
#include <map>
#include <functional>

namespace ragger {

/// Chat message
/// Thrown when the endpoint stopped at the token limit (finish_reason
/// "length" / "max_tokens"). Its OWN type because the caller retries this and
/// only this: a connect failure or a 400 must still fail the row immediately.
struct truncated_response_error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Message {
    std::string role;     // "system", "user", "assistant"
    std::string content;
};

/// One inference endpoint with its URL, key, and model glob patterns
struct Endpoint {
    std::string name;
    std::string api_url;
    std::string api_key;
    std::string models;  // comma-separated glob patterns
    std::string format_name;  // API format name (openai, anthropic, etc.)
    int max_tokens = 0;  // 0 = use client default

    Endpoint(const std::string& name_,
             const std::string& api_url_,
             const std::string& api_key_ = "",
             const std::string& models_ = "*",
             const std::string& format_ = "",
             int max_tokens_ = 0);

    /// Check if this endpoint handles the given model name (fnmatch-style glob)
    bool matches(const std::string& model) const;

    /// Check if endpoint is reachable (GET /models or /health, 3s timeout)
    bool is_reachable(int timeout_sec = 3) const;

    /// True if endpoint appears to be a local/non-commercial engine
    bool is_local() const;

    /// Query available models from endpoint (GET /v1/models)
    std::vector<std::string> list_models() const;

    /// One model entry from LM Studio's authoritative type-tagged listing.
    struct TypedModel {
        std::string id;
        std::string type;  // "llm", "embeddings", "vlm", etc. (LM Studio's own classification)
    };

    /// Query LM Studio's native REST API (GET {base}/api/v0/models), which
    /// tags each model with an authoritative "type" field ("llm" /
    /// "embeddings" / "vlm") — unlike the OpenAI-compatible /v1/models,
    /// which LM Studio (like llama.cpp/Ollama/vLLM) does not annotate.
    /// Returns empty on any failure (wrong port, not LM Studio, old LM
    /// Studio version, network error) — callers must treat that as "unknown,
    /// fall back to name-based heuristics" and NOT as "no models available".
    /// Scoped to LM Studio only; other backends should keep using
    /// list_models() + keyword heuristics.
    std::vector<TypedModel> list_models_lmstudio_typed() const;
};

/// Multi-endpoint inference client
class InferenceClient {
public:
    std::string model;
    std::string memory_model;   // [inference.memory] model, or = model
    int max_tokens;
    /// Whole-request limit for chat(), in seconds. The summarizer runs on ONE
    /// worker thread that Server::stop() joins; with no limit a stalled
    /// endpoint hung that thread and `ragger stop` with it. Public so tests
    /// can shorten it.
    long timeout_sec = 600;
    std::vector<Endpoint> endpoints;

    InferenceClient(const std::vector<Endpoint>& endpoints,
                    const std::string& model = "",
                    int max_tokens = 4096);

    /// Build from config
    static InferenceClient from_config(const struct Config& cfg);

    /// Blocking chat (returns full response text)
    std::string chat(const std::vector<Message>& messages,
                     const std::string& model = "");

    /// Blocking chat using the memory model (summarization / routing).
    /// `max_tokens` is an optional per-call override (0 = keep the endpoint /
    /// client default). The summarizer passes a value derived from its length
    /// budget so a summary at the hard cap is never cut off by the token limit.
    std::string chat_memory(const std::vector<Message>& messages, int max_tokens = 0);

    /// Ensure model is loaded in local inference engine (e.g. LM Studio).
    /// Returns empty string if loaded/not applicable, error message otherwise.
    std::string ensure_model_loaded(const std::string& model = "");

    /// Force a specific endpoint by name (empty = auto-route)
    void set_forced_endpoint(const std::string& name);

    /// Set directory for raw payload dumps (empty = disabled)
    void set_payload_dump_dir(const std::string& dir) { payload_dump_dir_ = dir; }

    /// Get the currently forced endpoint name (empty = auto)
    const std::string& forced_endpoint() const { return forced_endpoint_; }

    /// Resolve which endpoint handles a given model name
    Endpoint& resolve_endpoint(const std::string& model);

private:
    std::string forced_endpoint_;
    std::string payload_dump_dir_;  // if set, write raw request JSON here

    /// Shared implementation behind chat() and chat_memory(). `per_call_max_tokens`
    /// overrides the endpoint/client default when > 0 (0 = today's behaviour).
    /// chat() always passes 0, so its signature and behaviour are unchanged.
    std::string chat_impl(const std::vector<Message>& messages,
                          const std::string& model_override,
                          int per_call_max_tokens);
};

/// What the summarizer would use, for status reporting (no network I/O).
/// `model` = the memory model; `engine` = NAME of the first endpoint whose
/// model globs match it ("memory" for a dedicated [summarizer] api_url).
/// Both are empty strings when nothing is configured; `engine` alone is empty
/// when a model is named but no endpoint serves it. Never carries a URL or key.
struct SummarizerInfo {
    std::string model;
    std::string engine;
};
SummarizerInfo describe_summarizer(const InferenceClient& client);

/// Is the endpoint that serves the summarizer model answering GET /v1/models?
/// False when no summarizer is configured or no endpoint serves the model.
/// The answer is cached per endpoint for `ttl_sec` (so a polled /health costs
/// one probe per TTL, not one per request); a probe waits at most `timeout_sec`.
bool summarizer_reachable(const InferenceClient& client, int timeout_sec = 1, int ttl_sec = 15);

} // namespace ragger
