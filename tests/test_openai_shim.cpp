/**
 * CX5 — in-process coverage for the OpenAI-compatible compaction shim
 * (openai_shim.h): the model list, session/recipe resolution, the
 * OpenAI envelope, the empty-session and disabled paths, and `stream`.
 *
 * No daemon and no port: every case calls the shim's entry points
 * directly against a scratch DB (base dir from test_env.h — RULES.md #17:
 * TestEnv is the FIRST thing in main()). Turns are seeded through
 * agent_capture_turn(), the same verb body behind HTTP POST /turn; the
 * read-side toggles flip in-process through set_config_persisted (the
 * scratch base's settings table — never over HTTP, never ~/.ragger).
 */
#include "openai_shim.h"
#include "agent_api.h"
#include "config_access.h"
#include "memory.h"
#include "test_env.h"
#include "check.h"

#include "nlohmann_json.hpp"

#include <filesystem>
#include <fstream>
#include <print>
#include <stdexcept>
#include <string>

using ragger::ShimResponse;

namespace {

/// Turn on the read side in-process (build_context defaults to false;
/// capture_turns defaults to true but is pinned anyway so the test does
/// not depend on that default).
void enable_read_side() {
    CHECK(ragger::set_config_persisted("capture_turns", "true").has_value());
    CHECK(ragger::set_config_persisted("build_context", "true").has_value());
}

/// Seed the scratch base's recipes dir with the shipped compaction.json,
/// so an explicit `model: "compaction"` (the canonical Hermes setting)
/// resolves exactly as it does on a real install. MUST run before the
/// first build_context() call in this process (the recipe cache loads
/// once per recipes dir signature — same convention as test_recipe's
/// x40_write_recipes).
void seed_compaction_recipe() {
    const std::filesystem::path repo =
        std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream src(repo / "recipes" / "compaction.json");
    CHECK(src.is_open());
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    std::filesystem::create_directories(rdir, ec);
    CHECK(!ec);
    std::ofstream dst(rdir + "/compaction.json");
    CHECK(dst.is_open());
    dst << src.rdbuf();
    CHECK(dst.good() || src.eof());
}

// -----------------------------------------------------------------------
// 1. openai_models_json() lists the built-in recipes.
// -----------------------------------------------------------------------
void shim_models_lists_builtins() {
    std::print("  shim_models_lists_builtins...");
    const auto j = ragger::openai_models_json();
    CHECK(j.value("object", std::string()) == "list");
    CHECK(j.contains("data") && j["data"].is_array());
    bool natural_fading = false, raw_only = false, compaction = false;
    for (const auto& m : j["data"]) {
        CHECK(m.value("object", std::string()) == "model");
        CHECK(m.value("owned_by", std::string()) == "ragger");
        const std::string id = m.value("id", std::string());
        if (id == "natural_fading") natural_fading = true;
        if (id == "raw_only") raw_only = true;
        if (id == "compaction") compaction = true;
    }
    CHECK(natural_fading);
    CHECK(raw_only);
    CHECK(compaction);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 2. Missing session id (no `user`, empty header) -> invalid_argument
//    naming BOTH accepted inputs (guarded() renders it as 400).
// -----------------------------------------------------------------------
void shim_missing_session_throws(ragger::RaggerMemory& mem) {
    std::print("  shim_missing_session_throws...");
    bool threw = false;
    try {
        (void)ragger::openai_chat_completion(mem, nlohmann::json::parse(
            R"({"model":"compaction","messages":[]})"), "");
    } catch (const std::invalid_argument& e) {
        threw = true;
        const std::string what = e.what();
        CHECK(what.find("user") != std::string::npos);
        CHECK(what.find("X-Ragger-Session-Id") != std::string::npos);
    }
    CHECK(threw);
    // An empty `user` string counts as missing: the header is tried, and
    // with an empty header too it still throws.
    threw = false;
    try {
        (void)ragger::openai_chat_completion(mem, nlohmann::json::parse(
            R"({"user":"","messages":[]})"), "");
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 3. The `user` field supplies the session -> ragger.session_id echoes it.
// -----------------------------------------------------------------------
void shim_user_field_supplies_session(ragger::RaggerMemory& mem) {
    std::print("  shim_user_field_supplies_session...");
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"model":"compaction","messages":[],"user":"shim-user-sess"})"), "");
    CHECK(resp.status == 200);
    CHECK(resp.body["ragger"]["session_id"] == "shim-user-sess");
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 4. Empty `user` + non-empty header -> the header supplies the session.
// -----------------------------------------------------------------------
void shim_header_supplies_session(ragger::RaggerMemory& mem) {
    std::print("  shim_header_supplies_session...");
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"model":"compaction","messages":[],"user":""})"), "shim-header-sess");
    CHECK(resp.status == 200);
    CHECK(resp.body["ragger"]["session_id"] == "shim-header-sess");
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 5. Unknown recipe -> invalid_argument (from the shared verb body; no
//    second allow-list in the shim).
// -----------------------------------------------------------------------
void shim_unknown_recipe_throws(ragger::RaggerMemory& mem) {
    std::print("  shim_unknown_recipe_throws...");
    bool threw = false;
    try {
        (void)ragger::openai_chat_completion(mem, nlohmann::json::parse(
            R"({"model":"no_such_recipe","messages":[],"user":"shim-recipe"})"), "");
    } catch (const std::invalid_argument& e) {
        threw = true;
        CHECK(std::string(e.what()) == "unknown recipe 'no_such_recipe'");
    }
    CHECK(threw);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 6. Empty `model` -> ragger.recipe resolves to the compaction ladder,
//    NOT config().default_recipe (natural_fading).
// -----------------------------------------------------------------------
void shim_empty_model_resolves_compaction(ragger::RaggerMemory& mem) {
    std::print("  shim_empty_model_resolves_compaction...");
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"messages":[],"user":"shim-empty-model"})"), "");
    CHECK(resp.status == 200);
    const std::string recipe = resp.body["ragger"]["recipe"];
    CHECK(recipe != "natural_fading");
    CHECK(recipe == "compaction");
    // The top-level `model` is the recipe ACTUALLY used, not the request's.
    CHECK(resp.body["model"] == "compaction");
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 7. Seeded session -> non-empty content, non-empty chunk_kinds.
// -----------------------------------------------------------------------
void shim_seeded_session_has_content(ragger::RaggerMemory& mem) {
    std::print("  shim_seeded_session_has_content...");
    for (int i = 1; i <= 2; ++i) {
        const auto r = ragger::agent_capture_turn(mem, {
            {"session_id", "shim-seed"},
            {"user", "shim question " + std::to_string(i)},
            {"assistant", "shim answer " + std::to_string(i)}});
        CHECK(r.captured);
        CHECK(r.turn_id > 0);
    }
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"model":"compaction","messages":[],"user":"shim-seed"})"), "");
    CHECK(resp.status == 200);
    const std::string content =
        resp.body["choices"][0]["message"]["content"].get<std::string>();
    CHECK(!content.empty());
    CHECK(content.find("shim question 1") != std::string::npos);
    CHECK(content.find("shim answer 2") != std::string::npos);
    const auto& kinds = resp.body["ragger"]["chunk_kinds"];
    CHECK(kinds.is_object());
    CHECK(!kinds.empty());
    CHECK(kinds.value("raw_turn", 0) >= 1);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 8. Empty session -> 200 with empty content and empty chunk_kinds
//    (the session simply has nothing yet — never 404).
// -----------------------------------------------------------------------
void shim_empty_session_ok(ragger::RaggerMemory& mem) {
    std::print("  shim_empty_session_ok...");
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"model":"compaction","messages":[],"user":"shim-no-such-session"})"), "");
    CHECK(resp.status == 200);
    CHECK(resp.body["choices"][0]["message"]["content"] == "");
    CHECK(resp.body["ragger"]["chunk_kinds"].is_object());
    CHECK(resp.body["ragger"]["chunk_kinds"].empty());
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 9. build_context disabled -> 503 with error.code context_disabled.
// -----------------------------------------------------------------------
void shim_disabled_returns_503(ragger::RaggerMemory& mem) {
    std::print("  shim_disabled_returns_503...");
    CHECK(ragger::set_config_persisted("build_context", "false").has_value());
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"model":"compaction","messages":[],"user":"shim-seed"})"), "");
    CHECK(resp.status == 503);
    CHECK(resp.body["error"]["code"] == "context_disabled");
    CHECK(resp.body["error"]["message"].get<std::string>().find("Build Context")
          != std::string::npos);
    // Restore for any later case.
    CHECK(ragger::set_config_persisted("build_context", "true").has_value());
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 10. "stream": true -> the same non-streaming payload (no SSE framing):
//     a plain chat.completion object, identical in shape to case 7.
// -----------------------------------------------------------------------
void shim_stream_true_same_payload(ragger::RaggerMemory& mem) {
    std::print("  shim_stream_true_same_payload...");
    const auto resp = ragger::openai_chat_completion(mem, nlohmann::json::parse(
        R"({"model":"compaction","messages":[],"user":"shim-seed","stream":true})"), "");
    CHECK(resp.status == 200);
    CHECK(resp.body["object"] == "chat.completion");
    CHECK(resp.body["choices"].is_array());
    CHECK(resp.body["choices"].size() == 1);
    CHECK(resp.body["choices"][0]["finish_reason"] == "stop");
    const std::string content =
        resp.body["choices"][0]["message"]["content"].get<std::string>();
    CHECK(!content.empty());
    CHECK(resp.body["ragger"]["session_id"] == "shim-seed");
    std::println(" OK");
}

} // namespace

int main() {
    TestEnv env("openai_shim");
    std::println("test_openai_shim:");
    seed_compaction_recipe();
    enable_read_side();
    ragger::RaggerMemory mem(env.base() + "/shim.db");
    shim_models_lists_builtins();
    shim_missing_session_throws(mem);
    shim_user_field_supplies_session(mem);
    shim_header_supplies_session(mem);
    shim_unknown_recipe_throws(mem);
    shim_empty_model_resolves_compaction(mem);
    shim_seeded_session_has_content(mem);
    shim_empty_session_ok(mem);
    shim_disabled_returns_503(mem);
    shim_stream_true_same_payload(mem);
    std::println("test_openai_shim: all OK");
    return 0;
}
