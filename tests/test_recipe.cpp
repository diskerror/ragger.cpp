/**
 * X35 — recipe schema v2 parse tests (X35 itself is parsing only), plus
 * the X37/X38 ingredient additions: parse pins and, for X38, the
 * `documents` layer exercised end to end through build_context().
 */
#include "recipe.h"
#include "config_access.h"
#include "memory.h"
#include "test_env.h"
#include "check.h"

#include "nlohmann_json.hpp"

#include <filesystem>
#include <fstream>
#include <print>
#include <string>
#include <vector>

using ragger::LayerKind;
using ragger::Recipe;
using ragger::RecipeLayer;

// -----------------------------------------------------------------------
// 1. Compatibility pin (written FIRST, GREEN before and after the step):
//    the JSON form of each built-in parses to the same kinds, limits,
//    max_tokens and chars_per_token as builtin_recipes() produces.
// -----------------------------------------------------------------------

static const char* kNaturalFadingJson = R"({
    "name": "natural_fading",
    "description": "Recent raw → turn summaries → episodes → decisions",
    "layers": [
        {"kind": "raw_turn",       "limit": 2},
        {"kind": "turn_summary",   "limit": 5},
        {"kind": "episode",        "limit": 1},
        {"kind": "decisions",      "limit": 3},
        {"kind": "general_search", "limit": 5}
    ],
    "max_tokens": 8000
})";

static const char* kRawOnlyJson = R"({
    "name": "raw_only",
    "description": "Raw turns of the active session, oldest first",
    "layers": [
        {"kind": "raw_turn", "limit": 0}
    ],
    "max_tokens": 16000
})";

static void x35_check_builtin_shape(const Recipe& parsed, const Recipe& built) {
    CHECK(parsed.name == built.name);
    CHECK(parsed.max_tokens == built.max_tokens);
    CHECK(parsed.chars_per_token == built.chars_per_token);
    CHECK(parsed.layers.size() == built.layers.size());
    for (size_t i = 0; i < built.layers.size(); ++i) {
        CHECK(parsed.layers[i].kind == built.layers[i].kind);
        CHECK(parsed.layers[i].limit == built.layers[i].limit);
    }
}

void x35_builtins_parse_unchanged() {
    std::print("  x35_builtins_parse_unchanged...");
    const auto built = ragger::builtin_recipes();
    CHECK(built.size() == 2);

    const Recipe nf = ragger::parse_recipe(
        nlohmann::json::parse(kNaturalFadingJson), "natural_fading");
    x35_check_builtin_shape(nf, built[0]);

    const Recipe ro = ragger::parse_recipe(
        nlohmann::json::parse(kRawOnlyJson), "raw_only");
    x35_check_builtin_shape(ro, built[1]);

    std::println(" OK");
}

// -----------------------------------------------------------------------
// 2. Legacy file: "count" still maps to limit (deprecation path).
// -----------------------------------------------------------------------

void x35_legacy_count_alias() {
    std::print("  x35_legacy_count_alias...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [{"kind": "raw_turn", "count": 3}]
    })"), "x");
    CHECK(r.layers.size() == 1);
    CHECK(r.layers[0].kind == LayerKind::RawTurn);
    CHECK(r.layers[0].limit == 3);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 10. Unknown layer kind warns and skips the layer, leaving the others.
// -----------------------------------------------------------------------

void x35_unknown_kind_skips_layer() {
    std::print("  x35_unknown_kind_skips_layer...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [
            {"kind": "raw_turn", "limit": 2},
            {"kind": "not_a_kind", "limit": 7},
            {"kind": "episode", "limit": 1}
        ]
    })"), "x");
    CHECK(r.layers.size() == 2);
    CHECK(r.layers[0].kind == LayerKind::RawTurn);
    CHECK(r.layers[1].kind == LayerKind::Episode);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 3. Defaults: a layer with only `kind` has the v1-reproducing defaults.
// -----------------------------------------------------------------------

void x35_layer_defaults() {
    std::print("  x35_layer_defaults...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [{"kind": "turn_summaries"}]
    })"), "x");
    CHECK(r.layers.size() == 1);
    const RecipeLayer& L = r.layers[0];
    CHECK(L.weight == 1.0f);
    CHECK(L.min_tokens == 0);
    CHECK(L.max_tokens == 0);
    CHECK(L.priority == 5);
    CHECK(L.skip == 0);
    CHECK(L.skip_oldest == 0);
    CHECK(L.since_episode_boundary == false);
    CHECK(!L.fallback.has_value());
    CHECK(!L.degrade.has_value());
    CHECK(!L.render.has_value());
    CHECK(L.match == ragger::LayerMatch::Recency);
    CHECK(L.scope == ragger::LayerScope::Session);
    CHECK(L.of_kind.empty());
    CHECK(L.status.empty());
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 4. Every new field round-trips from JSON at a non-default value.
// -----------------------------------------------------------------------

void x35_fields_round_trip() {
    std::print("  x35_fields_round_trip...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "role": "add",
        "layers": [
            {"kind": "turn_summaries", "limit": 4,
             "weight": 2.5, "min_tokens": 100, "max_tokens": 500,
             "priority": 1, "skip": 2, "skip_oldest": 1,
             "since_episode_boundary": true, "scope": "all",
             "of_kind": "decision", "status": "open",
             "render": "snippet", "fallback": "turns", "degrade": "episodes"},
            {"kind": "general_search", "match": "recency",
             "scope": "session", "render": "full"},
            {"kind": "turns", "match": "relevance", "render": "handle"}
        ]
    })"), "x");
    CHECK(r.layers.size() == 3);
    const RecipeLayer& a = r.layers[0];
    CHECK(a.weight == 2.5f);
    CHECK(a.min_tokens == 100);
    CHECK(a.max_tokens == 500);
    CHECK(a.priority == 1);
    CHECK(a.skip == 2);
    CHECK(a.skip_oldest == 1);
    CHECK(a.since_episode_boundary == true);
    CHECK(a.scope == ragger::LayerScope::All);
    CHECK(a.of_kind == "decision");
    CHECK(a.status == "open");
    CHECK(a.render == ragger::LayerRender::Snippet);
    CHECK(a.fallback == LayerKind::RawTurn);
    CHECK(a.degrade == LayerKind::Episode);
    // search defaults overridden explicitly:
    CHECK(r.layers[1].match == ragger::LayerMatch::Recency);
    CHECK(r.layers[1].scope == ragger::LayerScope::Session);
    CHECK(r.layers[1].render == ragger::LayerRender::Full);
    CHECK(r.layers[2].match == ragger::LayerMatch::Relevance);
    CHECK(r.layers[2].render == ragger::LayerRender::Handle);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 5. Recipe role.
// -----------------------------------------------------------------------

void x35_role() {
    std::print("  x35_role...");
    CHECK(ragger::parse_recipe(nlohmann::json::parse(
              R"({"name":"x","role":"add"})"), "x").role == ragger::RecipeRole::Add);
    CHECK(ragger::parse_recipe(nlohmann::json::parse(
              R"({"name":"x","role":"replace"})"), "x").role == ragger::RecipeRole::Replace);
    CHECK(ragger::parse_recipe(nlohmann::json::parse(
              R"({"name":"x","role":"nonsense"})"), "x").role == ragger::RecipeRole::Replace);
    CHECK(ragger::parse_recipe(nlohmann::json::parse(
              R"({"name":"x"})"), "x").role == ragger::RecipeRole::Replace);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 6. scope parsing.
// -----------------------------------------------------------------------

void x35_scope_parsing() {
    std::print("  x35_scope_parsing...");
    const Recipe ok = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x", "layers": [{"kind": "turn_summaries", "scope": "all"}]
    })"), "x");
    CHECK(ok.layers[0].scope == ragger::LayerScope::All);
    const Recipe bad = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x", "layers": [{"kind": "turn_summaries", "scope": "sideways"}]
    })"), "x");
    CHECK(bad.layers[0].scope == ragger::LayerScope::Session);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 7. Negative numeric fields: warning + clamp to default, no throw.
// -----------------------------------------------------------------------

void x35_negative_fields_clamp() {
    std::print("  x35_negative_fields_clamp...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [{"kind": "turns", "weight": -2, "min_tokens": -5,
                    "max_tokens": -1, "priority": -1, "skip": -3}]
    })"), "x");
    CHECK(r.layers.size() == 1);
    const RecipeLayer& L = r.layers[0];
    CHECK(L.weight == 1.0f);
    CHECK(L.min_tokens == 0);
    CHECK(L.max_tokens == 0);
    CHECK(L.priority == 5);
    CHECK(L.skip == 0);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 8. fallback / degrade.
// -----------------------------------------------------------------------

void x35_fallback_degrade() {
    std::print("  x35_fallback_degrade...");
    const Recipe ok = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [{"kind": "turn_summaries", "fallback": "turns",
                    "degrade": "episodes"}]
    })"), "x");
    CHECK(ok.layers[0].fallback == LayerKind::RawTurn);
    CHECK(ok.layers[0].degrade == LayerKind::Episode);
    const Recipe bad = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x", "layers": [{"kind": "turns", "fallback": "nope"}]
    })"), "x");
    CHECK(!bad.layers[0].fallback.has_value());
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 9. Unknown top-level and layer keys are ignored, never fatal.
// -----------------------------------------------------------------------

void x35_unknown_keys_ignored() {
    std::print("  x35_unknown_keys_ignored...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "future_field": 1,
        "layers": [{"kind": "turns", "limit": 2, "quantum_flux": "yes"}]
    })"), "x");
    CHECK(r.layers.size() == 1);
    CHECK(r.layers[0].kind == LayerKind::RawTurn);
    CHECK(r.layers[0].limit == 2);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 11. Alias table, data-driven: each JSON name parses to the stated
//     LayerKind. A future kind cannot be added without a line here.
// -----------------------------------------------------------------------

void x35_kind_alias_table() {
    std::print("  x35_kind_alias_table...");
    struct Pair { const char* json_name; LayerKind expected; };
    static const Pair pairs[] = {
        {"turns",           LayerKind::RawTurn},
        {"raw_turn",        LayerKind::RawTurn},
        {"turn_summaries",  LayerKind::TurnSummary},
        {"turn_summary",    LayerKind::TurnSummary},
        {"episodes",        LayerKind::Episode},
        {"episode",         LayerKind::Episode},
        {"session_summary", LayerKind::Episode},
        {"decisions",       LayerKind::Decisions},
        {"search",          LayerKind::GeneralSearch},
        {"general_search",  LayerKind::GeneralSearch},
        {"project_summary", LayerKind::ProjectSummary},
        {"knowledge",       LayerKind::Knowledge},
        {"documents",       LayerKind::Document},
        // "sessions" gets its line when X39 introduces its LayerKind
        // enumerator.
    };
    for (const auto& p : pairs) {
        const std::string doc =
            std::string("{\"name\":\"x\",\"layers\":[{\"kind\":\"") +
            p.json_name + "\"}]}";
        const Recipe r = ragger::parse_recipe(nlohmann::json::parse(doc), "x");
        CHECK(r.layers.size() == 1);
        CHECK(r.layers[0].kind == p.expected);
    }
    std::println(" OK");
}

// -----------------------------------------------------------------------
// 12. match parsing.
// -----------------------------------------------------------------------

void x35_match_parsing() {
    std::print("  x35_match_parsing...");
    const Recipe rel = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x", "layers": [{"kind": "turns", "match": "relevance"}]
    })"), "x");
    CHECK(rel.layers.size() == 1);
    CHECK(rel.layers[0].match == ragger::LayerMatch::Relevance);
    const Recipe bad = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x", "layers": [{"kind": "turns", "match": "sideways"}]
    })"), "x");
    CHECK(bad.layers[0].match == ragger::LayerMatch::Recency);
    // search defaults to relevance without any field.
    const Recipe def = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x", "layers": [{"kind": "search"}]
    })"), "x");
    CHECK(def.layers[0].match == ragger::LayerMatch::Relevance);
    CHECK(def.layers[0].scope == ragger::LayerScope::All);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X37: the `knowledge` kind and its filter fields parse.
// -----------------------------------------------------------------------

void x37_knowledge_layer_parses() {
    std::print("  x37_knowledge_layer_parses...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [
            {"kind": "knowledge", "of_kind": "insight", "scope": "all", "limit": 4},
            {"kind": "knowledge"}
        ]
    })"), "x");
    CHECK(r.layers.size() == 2);
    const RecipeLayer& k = r.layers[0];
    CHECK(k.kind == LayerKind::Knowledge);
    CHECK(k.of_kind == "insight");
    CHECK(k.status.empty());
    CHECK(k.scope == ragger::LayerScope::All);
    CHECK(k.limit == 4);
    // Default scope is the current session (X37 contract).
    const RecipeLayer& d = r.layers[1];
    CHECK(d.kind == LayerKind::Knowledge);
    CHECK(d.scope == ragger::LayerScope::Session);
    CHECK(d.of_kind.empty());
    CHECK(d.status.empty());
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X38: the `documents` layer end to end. A recipe whose only layer is
// `documents`, over a scratch DB holding two document chunks and one
// turn, emits ONLY document chunks — best-first, with `limit` respected.
// On a DB with no documents the layer emits nothing and does not throw.
// -----------------------------------------------------------------------

void x38_documents_layer_e2e(const std::string& db_path) {
    std::print("  x38_documents_layer_e2e...");
    // build_context() is gated off by default (rule §2.5 of the step doc).
    CHECK(ragger::set_config_persisted("capture_turns", "true").has_value());
    CHECK(ragger::set_config_persisted("build_context", "true").has_value());
    // The recipe cache loads once per recipes dir per process, so the
    // custom files must exist BEFORE the first build_context() call in
    // this binary (no other test here calls build_context).
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    std::filesystem::create_directories(rdir, ec);
    {
        std::ofstream f(rdir + "/x38_docs.json");
        f << R"({"name":"x38_docs","layers":[{"kind":"documents","limit":5}]})";
    }
    {
        std::ofstream f(rdir + "/x38_docs_one.json");
        f << R"({"name":"x38_docs_one","layers":[{"kind":"documents","limit":1}]})";
    }

    const std::string strong = "Otters build dams from branches and mud.";
    const std::string weak   = "Sea otters float on their backs.";

    ragger::RaggerMemory mem(db_path);
    const std::string A = "x38-doc-sess";
    CHECK(mem.store_turn("how do otters build dams", "answer",
                         "test-model", false, A, "2026-09-01 09:00:00") > 0);
    ragger::DocumentChunk d;
    d.path  = "/docs/x38-otters.md";
    d.title = "Otter engineering";
    d.chunk_index = 1;
    d.text  = strong;   // matches otters + build + dams — the stronger hit
    CHECK(mem.store_document(d) > 0);
    d.path  = "/docs/x38-otter-float.md";
    d.title = "Resting";
    d.text  = weak;     // matches otters only — the weaker hit
    CHECK(mem.store_document(d) > 0);

    const auto ctx = ragger::build_context(mem, A, "x38_docs");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 2);
    // Only document chunks — no conversational rows dilute the layer.
    for (const auto& c : ctx.chunks) CHECK(c.kind == "document");
    // Best-first: the stronger match leads in the final output.
    CHECK(!ctx.chunks.empty() && ctx.chunks[0].text == strong);
    CHECK(ctx.chunks.size() < 2 || ctx.chunks[1].text == weak);

    // `limit` respected: exactly 1 chunk, and it is the best one.
    const auto one = ragger::build_context(mem, A, "x38_docs_one");
    CHECK(one.enabled);
    CHECK(one.chunks.size() == 1);
    CHECK(!one.chunks.empty() && one.chunks[0].text == strong);
    std::println(" OK");
}

void x38_documents_layer_empty_db(const std::string& db_path) {
    std::print("  x38_documents_layer_empty_db...");
    ragger::RaggerMemory mem(db_path);
    const std::string A = "x38-doc-empty";
    CHECK(mem.store_turn("how do otters build dams", "answer",
                         "test-model", false, A, "2026-09-01 09:00:00") > 0);
    // Same recipe, DB with no documents at all: no chunks, no throw.
    const auto ctx = ragger::build_context(mem, A, "x38_docs");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.empty());
    std::println(" OK");
}

int main() {
    TestEnv env("x35_recipe");
    std::println("test_recipe:");
    x35_builtins_parse_unchanged();
    x35_legacy_count_alias();
    x35_layer_defaults();
    x35_fields_round_trip();
    x35_role();
    x35_scope_parsing();
    x35_negative_fields_clamp();
    x35_fallback_degrade();
    x35_unknown_keys_ignored();
    x35_unknown_kind_skips_layer();
    x35_kind_alias_table();
    x35_match_parsing();
    x37_knowledge_layer_parses();
    // The e2e tests need the embedding model (store_turn/store_document
    // embed); skip them the same way test_sqlite_backend does without it.
    if (std::filesystem::exists(env.model_dir() + "/model.onnx") ||
        std::filesystem::exists(env.model_dir() + "/onnx/model.onnx")) {
        x38_documents_layer_e2e(env.base() + "/x38_doc.db");
        x38_documents_layer_empty_db(env.base() + "/x38_doc_empty.db");
    } else {
        std::println("  x38_documents_layer_e2e: SKIPPED (no model)");
    }
    std::println("test_recipe: all OK");
    return 0;
}
