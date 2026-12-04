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
#include <sqlite3.h>

#include <ctime>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <print>
#include <iterator>
#include <string>
#include <thread>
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
        {"sessions",        LayerKind::SessionTitle},   // X39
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

// -----------------------------------------------------------------------
// X40 — `skip` and `since_episode_boundary` in assembly.
//
// Fixture conventions: turns are stored at hourly slots on 2026-10-01
// (hours 1..7, so the rendered timestamp is "2026-10-01 HH:00:00"); every
// assertion about WHICH row a chunk came from is by timestamp, not text.
// -----------------------------------------------------------------------

// Local epoch for "%Y-%m-%d %H:%M:%S" — the same local-time convention
// resolve_epoch() and datetime(...,'localtime') use.
static long long x40_epoch(const char* ts) {
    std::tm tm{};
    strptime(ts, "%Y-%m-%d %H:%M:%S", &tm);
    tm.tm_isdst = -1;
    return static_cast<long long>(mktime(&tm));
}

// Seed n turns at hours first_hour..first_hour+n-1 on 2026-10-01; with
// `summarize`, give each a turn summary. Returns turn ids chronological.
static std::vector<int> x40_seed(ragger::RaggerMemory& mem, const std::string& guid,
                                 int first_hour, int n, bool summarize) {
    std::vector<int> ids;
    for (int i = 0; i < n; ++i) {
        const int h = first_hour + i;
        const std::string ts = "2026-10-01 0" + std::to_string(h) + ":00:00";
        const std::string tag = guid + " t" + std::to_string(h);
        const int t = mem.store_turn(tag, "ans " + tag, "test-model",
                                     true, guid, ts);
        CHECK(t > 0);
        if (summarize)
            CHECK(mem.backend()->finalize_turn_summary(t, "summary " + tag,
                                                       "summarizer-model"));
        ids.push_back(t);
    }
    return ids;
}

static int x40_summary_id(const std::string& db_path, int turn_id) {
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    const std::string sql = "SELECT turn_summary_id FROM turn_summaries WHERE turn_id = " +
                            std::to_string(turn_id);
    CHECK(sqlite3_prepare_v2(raw, sql.c_str(), -1, &st, nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    const int id = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return id;
}

static void x40_close_episode(ragger::RaggerMemory& mem, const std::string& db_path,
                              const std::string& guid, const std::string& text,
                              const std::vector<int>& turn_ids,
                              const char* span_start, const char* span_end) {
    ragger::EpisodeClose ec;
    ec.text = text;
    ec.model_name = "summarizer-model";
    ec.session_guid = guid;
    ec.span_start = x40_epoch(span_start);
    ec.span_end = x40_epoch(span_end);
    for (const int t : turn_ids) ec.member_turn_summary_ids.push_back(x40_summary_id(db_path, t));
    CHECK(mem.backend()->store_episode_close(ec) > 0);
}

// Write every x40 recipe file. MUST run before the first build_context()
// call in this process (the recipe cache loads once per recipes dir).
static void x40_write_recipes() {
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    std::filesystem::create_directories(rdir, ec);
    auto w = [&](const char* file, const char* body) {
        std::ofstream f(std::string(rdir) + "/" + file);
        f << body;
    };
    w("x40_skip_turns.json",
      R"({"name":"x40_skip_turns","layers":[{"kind":"turns","skip":1,"limit":2}]})");
    w("x40_skip_beyond.json",
      R"({"name":"x40_skip_beyond","layers":[{"kind":"turns","skip":10,"limit":2}]})");
    w("x40_skip_consumed.json",
      R"({"name":"x40_skip_consumed","layers":[{"kind":"turns","skip":1,"limit":1},)"
      R"({"kind":"turn_summaries","limit":0}]})");
    w("x40_boundary.json",
      R"({"name":"x40_boundary","layers":[{"kind":"turn_summaries","limit":0,)"
      R"("since_episode_boundary":true}]})");
    // Layer order note: `rev` is reversed at the end, so the LAST-listed
    // layer reads FIRST in the payload. To get "the stored episode, then
    // the turn summaries", episodes must be listed after turn_summaries.
    w("x40_ladder.json",
      R"({"name":"x40_ladder","layers":[{"kind":"turn_summaries","limit":0,)"
      R"("since_episode_boundary":true},{"kind":"episodes","limit":2}]})");
    w("x40_started_on.json",
      R"({"name":"x40_started_on","layers":[{"kind":"turns","skip":1,"limit":2}]})");
}

// X40 test 1: {"kind":"turns","skip":1,"limit":2} over a session of 5
// turns emits turns 4 and 3 counting back from the newest (newest = 5),
// not 5 and 4.
void x40_skip_drops_newest(const std::string& db_path) {
    std::print("  x40_skip_drops_newest...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s1";
    x40_seed(mem, g, 1, 5, false);
    const auto ctx = ragger::build_context(mem, g, "x40_skip_turns");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 2);
    // Chronological output: turn 3 (03:00) then turn 4 (04:00). The newest
    // (05:00) is skipped. Assert by timestamp, not text.
    CHECK(ctx.chunks.size() == 2 && ctx.chunks[0].timestamp == "2026-10-01 03:00:00");
    CHECK(ctx.chunks.size() < 2 || ctx.chunks[1].timestamp == "2026-10-01 04:00:00");
    std::println(" OK");
}

// X40 test 2: [{turns, skip:1, limit:1}, {turn_summaries, limit:0}] never
// emits a turn summary for the skipped newest turn (05:00) nor for the
// emitted raw turn (04:00) — the skipped row must still be marked consumed.
void x40_skip_marks_consumed(const std::string& db_path) {
    std::print("  x40_skip_marks_consumed...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s2";
    x40_seed(mem, g, 1, 5, true);
    const auto ctx = ragger::build_context(mem, g, "x40_skip_consumed");
    CHECK(ctx.enabled);
    int raw = 0, sums = 0;
    for (const auto& c : ctx.chunks) {
        if (c.kind == "raw_turn") {
            ++raw;
            CHECK(c.timestamp == "2026-10-01 04:00:00");  // skipped 05:00
        }
        if (c.kind == "turn_summary") {
            ++sums;
            // Neither the skipped newest turn nor the emitted raw turn may
            // re-appear as a summary (assert by timestamp).
            CHECK(c.timestamp != "2026-10-01 04:00:00");
            CHECK(c.timestamp != "2026-10-01 05:00:00");
        }
    }
    CHECK(raw == 1);
    CHECK(sums == 3);  // turns 1, 2, 5
    std::println(" OK");
}

// X40 test 3: since_episode_boundary with one closed episode covering the
// three oldest of five turns: only the summaries of the two newest turns
// are emitted.
void x40_since_episode_boundary(const std::string& db_path) {
    std::print("  x40_since_episode_boundary...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s3";
    const auto turns = x40_seed(mem, g, 1, 5, true);
    // One closed episode over the three oldest turns: its span_end is the
    // third turn's time (the shape handle_episode_close writes).
    x40_close_episode(mem, db_path, g, "x40s3 episode",
                      {turns[0], turns[1], turns[2]},
                      "2026-10-01 01:00:00", "2026-10-01 03:00:00");
    const auto ctx = ragger::build_context(mem, g, "x40_boundary");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 2);
    for (const auto& c : ctx.chunks) CHECK(c.kind == "turn_summary");
    CHECK(ctx.chunks.size() == 2 && ctx.chunks[0].timestamp == "2026-10-01 04:00:00");
    CHECK(ctx.chunks.size() < 2 || ctx.chunks[1].timestamp == "2026-10-01 05:00:00");
    std::println(" OK");
}

// X40 test 4: since_episode_boundary on a session with no closed episode:
// all summaries emitted (no-op — an empty last_episode_end means "no
// boundary", never "boundary at zero").
void x40_boundary_no_episode(const std::string& db_path) {
    std::print("  x40_boundary_no_episode...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s4";
    x40_seed(mem, g, 1, 5, true);
    const auto ctx = ragger::build_context(mem, g, "x40_boundary");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 5);
    for (const auto& c : ctx.chunks) CHECK(c.kind == "turn_summary");
    std::println(" OK");
}

// X40 test 5: skip larger than the number of rows: no chunks, no throw.
void x40_skip_beyond_rows(const std::string& db_path) {
    std::print("  x40_skip_beyond_rows...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s5";
    x40_seed(mem, g, 1, 5, false);
    const auto ctx = ragger::build_context(mem, g, "x40_skip_beyond");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.empty());
    std::println(" OK");
}

// §1b-1 pin: order and `skip` count from the newest turns.started_on, never
// created_at. A late reply rebuild moves turn A's created_at to the newest
// slot; its started_on stays put, so B is still the newest turn and A is
// what skip:1/limit:1 emits.
void x40_skip_counts_from_started_on(const std::string& db_path) {
    std::print("  x40_skip_counts_from_started_on...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s6";
    const int ta = mem.store_turn("x40so A q", "a", "test-model", true, g,
                                  "2026-10-01 11:00:00", "", "",
                                  x40_epoch("2026-10-01 10:30:00"));
    const int tb = mem.store_turn("x40so B q", "b", "test-model", true, g,
                                  "2026-10-01 12:00:00", "", "",
                                  x40_epoch("2026-10-01 11:30:00"));
    CHECK(ta > 0 && tb > 0);
    // Late reply rebuilds A: created_at moves to 13:00; started_on never moves.
    CHECK(mem.update_turn_meta(ta, "2026-10-01 13:00:00"));
    const auto ctx = ragger::build_context(mem, g, "x40_started_on");
    CHECK(ctx.enabled);
    // Newest by started_on is B (11:30) — skip:1 drops B, so only A is
    // emitted even though A's created_at (13:00) is the newest row.
    CHECK(ctx.chunks.size() == 1);
    CHECK(ctx.chunks.size() == 1 &&
          ctx.chunks[0].text.find("x40so A q") != std::string::npos);
    std::println(" OK");
}

// §1b-3b test: one stored episode, then 4 turns whose close is queued but
// not run -> payload = the stored episode, then all 4 turn summaries; no
// gap, no duplicate. After the episode row lands, the next build shows the
// episodes and not those 4 summaries.
void x40_boundary_ladder_queued_close(const std::string& db_path) {
    std::print("  x40_boundary_ladder_queued_close...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x40-s7";
    const auto closed = x40_seed(mem, g, 1, 3, true);
    x40_close_episode(mem, db_path, g, "x40s7 episode one",
                      {closed[0], closed[1], closed[2]},
                      "2026-10-01 01:00:00", "2026-10-01 03:00:00");
    // The open tail: 4 more turns + summaries; their EpisodeClose is
    // queued but NOT run — no second episodes row exists yet.
    const auto tail = x40_seed(mem, g, 4, 4, true);
    const auto ctx = ragger::build_context(mem, g, "x40_ladder");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 5);
    // Episode first (chronological output), then exactly the 4 tail
    // summaries — no gap, no duplicate of the closed span.
    CHECK(ctx.chunks.size() == 5 && ctx.chunks[0].kind == "episode");
    static const char* kTailTs[] = {"2026-10-01 04:00:00", "2026-10-01 05:00:00",
                                    "2026-10-01 06:00:00", "2026-10-01 07:00:00"};
    for (size_t i = 0; i + 1 < ctx.chunks.size() && i < 4; ++i) {
        CHECK(ctx.chunks[i + 1].kind == "turn_summary");
        CHECK(ctx.chunks[i + 1].timestamp == kTailTs[i]);
    }
    // The queued close lands: the episode row is written.
    x40_close_episode(mem, db_path, g, "x40s7 episode two", tail,
                      "2026-10-01 04:00:00", "2026-10-01 07:00:00");
    const auto ctx2 = ragger::build_context(mem, g, "x40_ladder");
    CHECK(ctx2.enabled);
    CHECK(ctx2.chunks.size() == 2);
    int episodes = 0, sums = 0;
    for (const auto& c : ctx2.chunks) {
        if (c.kind == "episode") ++episodes;
        if (c.kind == "turn_summary") ++sums;
    }
    CHECK(episodes == 2);
    CHECK(sums == 0);  // the boundary moved past all four tail summaries
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X65 — recipe re-read on file change, and `skip` ignored on the
// score-ranked kinds (search/documents). Written FIRST: RED against the
// pre-X65 code, GREEN after it.
// -----------------------------------------------------------------------

// Write the x65 recipe files alongside the x40 ones, so the RED run fails
// on behaviour and not on recipe lookup.
static void x65_write_recipes() {
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    std::filesystem::create_directories(rdir, ec);
    auto w = [&](const char* file, const char* body) {
        std::ofstream f(std::string(rdir) + "/" + file);
        f << body;
    };
    w("x65_search.json",
      R"({"name":"x65_search","layers":[{"kind":"search","limit":3}]})");
    w("x65_search_skip.json",
      R"({"name":"x65_search_skip","layers":[{"kind":"search","limit":3,"skip":2}]})");
    w("x65_reread.json",
      R"({"name":"x65_reread","layers":[{"kind":"turns","limit":1}]})");
}

// X65 test: `skip` on a `search` layer is ignored (X40's drop_n_newest
// invented a meaning for score-ranked rows). skip:2 returns the same
// chunks as skip:0. The asking session is excluded from the relevance
// pass (X52), so the corpus rows live in a second session.
void x65_search_skip_ignored(const std::string& db_path) {
    std::print("  x65_search_skip_ignored...");
    ragger::RaggerMemory mem(db_path);
    const std::string A = "x65-ask";
    const std::string B = "x65-corpus";
    CHECK(mem.store_turn("How do sea otters build dams", "answer",
                         "test-model", false, A, "2026-10-01 08:00:00") > 0);
    static const char* kSummaries[] = {
        "Sea otters build dams from branches and mud one.",
        "Sea otters build dams from branches and mud two.",
        "Sea otters build dams from branches and mud three.",
        "Sea otters build dams from branches and mud four.",
    };
    for (int i = 0; i < 4; ++i) {
        const int h = 1 + i;
        const std::string ts = "2026-10-01 0" + std::to_string(h) + ":00:00";
        const int t = mem.store_turn("x65 filler q" + std::to_string(h),
                                     "x65 filler a", "test-model", true, B, ts);
        CHECK(t > 0);
        CHECK(mem.backend()->finalize_turn_summary(t, kSummaries[i], "summarizer-model"));
    }
    const auto plain = ragger::build_context(mem, A, "x65_search");
    const auto skipped = ragger::build_context(mem, A, "x65_search_skip");
    CHECK(plain.enabled && skipped.enabled);
    std::vector<std::string> a, b;
    for (const auto& c : plain.chunks)   if (c.kind == "general_search") a.push_back(c.text);
    for (const auto& c : skipped.chunks) if (c.kind == "general_search") b.push_back(c.text);
    CHECK(a.size() == 3);
    CHECK(a == b);  // X65: `skip` is ignored on search — same chunks
    std::println(" OK");
}

// X65 test: a recipe file rewritten mid-process is picked up by the next
// build_context() call without a restart (design: "Re-compaction with an
// edited recipe").
void x65_recipe_reread(const std::string& db_path) {
    std::print("  x65_recipe_reread...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x65-reread";
    x40_seed(mem, g, 1, 5, false);
    const std::string file =
        ragger::config().resolved_recipes_dir() + "/x65_reread.json";
    const auto ctx = ragger::build_context(mem, g, "x65_reread");
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 1);
    // Rewrite with a different limit AND a different file size, then bump
    // last_write_time one second forward explicitly (so the test does not
    // depend on mtime granularity).
    {
        std::ofstream f(file);
        f << R"({"name":"x65_reread","description":"rewritten","layers":[{"kind":"turns","limit":3}]})";
    }
    std::error_code ec;
    const auto ft = std::filesystem::last_write_time(file, ec);
    CHECK(!ec);
    std::filesystem::last_write_time(file, ft + std::chrono::seconds(1), ec);
    CHECK(!ec);
    const auto ctx2 = ragger::build_context(mem, g, "x65_reread");
    CHECK(ctx2.enabled);
    CHECK(ctx2.chunks.size() == 3);  // X65: the edit is used, no restart
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X65 — `min` and `end` layer fields parse; built-ins parse unchanged
// (all fields); builtin_compaction_recipe() equals the shipped JSON.
// -----------------------------------------------------------------------

void x65_min_end_parse() {
    std::print("  x65_min_end_parse...");
    const Recipe r = ragger::parse_recipe(nlohmann::json::parse(R"({
        "name": "x",
        "layers": [
            {"kind": "turns", "limit": 4, "min": 2, "end": "oldest"},
            {"kind": "turn_summaries", "min": 1, "end": "newest"},
            {"kind": "episodes", "min": -3, "end": "sideways"},
            {"kind": "decisions"}
        ]
    })"), "x");
    CHECK(r.layers.size() == 4);
    CHECK(r.layers[0].min == 2);
    CHECK(r.layers[0].end == ragger::LayerEnd::Oldest);
    CHECK(r.layers[1].min == 1);
    CHECK(r.layers[1].end == ragger::LayerEnd::Newest);
    // Negative min: warning + default. Unknown end string: warning + Newest.
    CHECK(r.layers[2].min == 0);
    CHECK(r.layers[2].end == ragger::LayerEnd::Newest);
    // Absent fields keep the defaults.
    CHECK(r.layers[3].min == 0);
    CHECK(r.layers[3].end == ragger::LayerEnd::Newest);
    std::println(" OK");
}

// Full-field layer comparison (the X35 pin only checked kind/limit).
// Exception: for GeneralSearch the parser applies kind-specific defaults
// (match=Relevance, scope=All) that builtin_recipes() does not spell out
// in its aggregate initializers — a pre-existing representation difference
// (assembly treats the relevance pass as relevance by construction). Those
// two fields are asserted against the parser's documented defaults there.
static void x65_check_layer_full(const RecipeLayer& parsed, const RecipeLayer& built,
                                 size_t i) {
    CHECK(parsed.kind == built.kind);
    CHECK(parsed.limit == built.limit);
    CHECK(parsed.weight == built.weight);
    CHECK(parsed.min_tokens == built.min_tokens);
    CHECK(parsed.max_tokens == built.max_tokens);
    CHECK(parsed.priority == built.priority);
    if (parsed.kind == LayerKind::GeneralSearch) {
        CHECK(parsed.match == ragger::LayerMatch::Relevance);
        CHECK(parsed.scope == ragger::LayerScope::All);
    } else {
        CHECK(parsed.match == built.match);
        CHECK(parsed.scope == built.scope);
    }
    CHECK(parsed.skip == built.skip);
    CHECK(parsed.skip_oldest == built.skip_oldest);
    CHECK(parsed.since_episode_boundary == built.since_episode_boundary);
    CHECK(parsed.of_kind == built.of_kind);
    CHECK(parsed.status == built.status);
    CHECK(parsed.render == built.render);
    CHECK(parsed.fallback == built.fallback);
    CHECK(parsed.degrade == built.degrade);
    CHECK(parsed.min == built.min);
    CHECK(parsed.end == built.end);
    (void)i;
}

static void x65_check_recipe_full(const Recipe& parsed, const Recipe& built) {
    CHECK(parsed.name == built.name);
    CHECK(parsed.description == built.description);
    CHECK(parsed.max_tokens == built.max_tokens);
    CHECK(parsed.chars_per_token == built.chars_per_token);
    CHECK(parsed.role == built.role);
    CHECK(parsed.layers.size() == built.layers.size());
    for (size_t i = 0; i < built.layers.size() && i < parsed.layers.size(); ++i)
        x65_check_layer_full(parsed.layers[i], built.layers[i], i);
}

// Pin (GREEN before and after X65): every built-in parses from its JSON
// form to the same values in EVERY field, including the new min/end
// defaults — existing recipes parse byte-identically.
void x65_builtins_parse_all_fields() {
    std::print("  x65_builtins_parse_all_fields...");
    const auto built = ragger::builtin_recipes();
    CHECK(built.size() == 2);
    const Recipe nf = ragger::parse_recipe(
        nlohmann::json::parse(kNaturalFadingJson), "natural_fading");
    x65_check_recipe_full(nf, built[0]);
    const Recipe ro = ragger::parse_recipe(
        nlohmann::json::parse(kRawOnlyJson), "raw_only");
    x65_check_recipe_full(ro, built[1]);
    std::println(" OK");
}

// builtin_compaction_recipe() equals parse_recipe of the shipped
// recipes/compaction.json, field by field. The repo file is read through
// the source-dir path test_rebuild_check.cpp uses for fixtures.
void x65_compaction_builtin_matches_file() {
    std::print("  x65_compaction_builtin_matches_file...");
    const std::filesystem::path repo =
        std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream f(repo / "recipes" / "compaction.json");
    CHECK(f.is_open());
    const Recipe from_file = ragger::parse_recipe(nlohmann::json::parse(f), "compaction");
    const Recipe builtin = ragger::builtin_compaction_recipe();
    x65_check_recipe_full(from_file, builtin);
    // The ladder shape itself (order and per-layer values).
    CHECK(builtin.layers.size() == 5);
    CHECK(builtin.layers[0].kind == LayerKind::Knowledge);
    CHECK(builtin.layers[0].scope == ragger::LayerScope::Session);
    CHECK(builtin.layers[1].kind == LayerKind::RawTurn);
    CHECK(builtin.layers[1].limit == 4 && builtin.layers[1].min == 2);
    CHECK(builtin.layers[1].end == ragger::LayerEnd::Newest);
    CHECK(builtin.layers[2].kind == LayerKind::TurnSummary);
    CHECK(builtin.layers[2].limit == 6 && builtin.layers[2].min == 2);
    CHECK(builtin.layers[3].kind == LayerKind::Episode);
    CHECK(builtin.layers[4].kind == LayerKind::RawTurn);
    CHECK(builtin.layers[4].limit == 2 && builtin.layers[4].min == 1);
    CHECK(builtin.layers[4].end == ragger::LayerEnd::Oldest);
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X67 — build_context triggers + the coverage path.
//
// Shared fixture: session "x67-sess" with 8 turns at hours 1..8 on
// 2026-10-01 (so the rendered timestamps are "2026-10-01 0N:00:00"),
// turn summaries for turns 1..6 ("x67 sN"), ONE stored episode over
// turns 1..4 (episode_id recorded on those summaries), one knowledge
// note in this session and one in another session.
// -----------------------------------------------------------------------

static const char* kX67Guid = "x67-sess";

static std::vector<int> x67_seed(ragger::RaggerMemory& mem, const std::string& db_path,
                                 const std::string& guid = kX67Guid) {
    const auto ids = x40_seed(mem, guid, 1, 8, false);
    for (int i = 0; i < 6; ++i)
        CHECK(mem.backend()->finalize_turn_summary(
            ids[i], "x67 s" + std::to_string(i + 1), "summarizer-model"));
    x40_close_episode(mem, db_path, guid, "x67 episode one",
                      {ids[0], ids[1], ids[2], ids[3]},
                      "2026-10-01 01:00:00", "2026-10-01 04:00:00");
    CHECK(mem.store_note("x67 note this session", "", "2026-10-01 00:30:00", "", guid) > 0);
    CHECK(mem.store_note("x67 note other session", "", "2026-10-01 00:30:00", "", "x67-other") > 0);
    return ids;
}

// Write the x67 recipe files alongside the x40/x65 ones, BEFORE the
// first build_context() call in this process. natural_fading.json makes
// the default-recipe resolution deterministic (the recipes dir is
// non-empty, so builtin_recipes() is not the fallback and
// directory-iteration order would decide `recipes.front()`).
static void x67_write_recipes() {
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    std::filesystem::create_directories(rdir, ec);
    auto w = [&](const char* file, const char* body) {
        std::ofstream f(std::string(rdir) + "/" + file);
        f << body;
    };
    w("natural_fading.json", kNaturalFadingJson);
    w("x67_rungs.json",
      R"({"name":"x67_rungs","layers":[{"kind":"turns","limit":2},)"
      R"({"kind":"turn_summaries","limit":2},{"kind":"episodes"}]})");
    w("x67_addrole.json",
      R"({"name":"x67_addrole","role":"add","layers":[{"kind":"turns","limit":1}]})");
    w("x67_race.json",
      R"({"name":"x67_race","layers":[{"kind":"turns","limit":1}]})");
}

// Raw COUNT(*) probe on the scratch DB (test-local; the binary already
// links sqlite3 for x40_summary_id).
static long long x67_count(const std::string& db_path, const char* sql) {
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    CHECK(sqlite3_prepare_v2(raw, sql, -1, &st, nullptr) == SQLITE_OK);
    long long v = -1;
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(raw);
    return v;
}

// X67: compaction_auto over the fixture with the built-in compaction
// recipe and keep 0/0.
//
// Derivation (X66 rules; N=8, keep_first=keep_last=0, budget = recipe
// max_tokens 8000 — the fixture texts are tiny, no shrink):
//   rungs (recipe order): Raw target 4 min 2 (newest), Summary target 6
//   min 2 (newest), Episode, Raw target 2 min 1 (oldest).
//   1. Host: none.
//   2. Newest end: cursor=8, credit=0. Raw(4): used=0, n=4 -> positions
//      8,7,6,5 labelled Raw. Summary(6): n=6, labelled downward from
//      cursor=4 -> 4,3,2,1 Summary (stops at position 0).
//   3. Oldest end: Raw(2): cursor=1 is already labelled -> 0 claimed.
//   4. Middle = empty -> the stored episode {1..4} is NOT whole (its
//      members are Summary-labelled), so no Episode unit here; the
//      episode chunk (text = the episode's text) is pinned instead by
//      x67_rung_order_reread, whose ladder leaves {1..4} in the middle.
//   5. Fallback: Summary-labelled 1..4 all have summaries -> stay.
//   Units: s1 s2 s3 s4 r5 r6 r7 r8. Knowledge first: only THIS session's
//   note (scope forced to the session; the other session's note is out).
void x67_compaction_auto_coverage(const std::string& db_path) {
    std::print("  x67_compaction_auto_coverage...");
    ragger::RaggerMemory mem(db_path);
    x67_seed(mem, db_path);
    ragger::ContextOptions opt;
    opt.trigger = ragger::ContextTrigger::CompactionAuto;
    const auto ctx = ragger::build_context(mem, kX67Guid, "", opt);
    CHECK(ctx.enabled);
    CHECK(ctx.recipe_name == "compaction");   // built-in fallback
    struct Exp { const char* kind; const char* text; const char* ts; };
    static const Exp exp[] = {
        {"knowledge",     "x67 note this session", "2026-10-01 00:30:00"},
        {"turn_summary",  "x67 s1", "2026-10-01 01:00:00"},
        {"turn_summary",  "x67 s2", "2026-10-01 02:00:00"},
        {"turn_summary",  "x67 s3", "2026-10-01 03:00:00"},
        {"turn_summary",  "x67 s4", "2026-10-01 04:00:00"},
        {"raw_turn",      "User: x67-sess t5\n\nAssistant: ans x67-sess t5",
                          "2026-10-01 05:00:00"},
        {"raw_turn",      "User: x67-sess t6\n\nAssistant: ans x67-sess t6",
                          "2026-10-01 06:00:00"},
        {"raw_turn",      "User: x67-sess t7\n\nAssistant: ans x67-sess t7",
                          "2026-10-01 07:00:00"},
        {"raw_turn",      "User: x67-sess t8\n\nAssistant: ans x67-sess t8",
                          "2026-10-01 08:00:00"},
    };
    CHECK(ctx.chunks.size() == std::size(exp));
    for (size_t i = 0; i < ctx.chunks.size() && i < std::size(exp); ++i) {
        CHECK(ctx.chunks[i].kind == exp[i].kind);
        CHECK(ctx.chunks[i].text == exp[i].text);
        CHECK(ctx.chunks[i].timestamp == exp[i].ts);
    }
    CHECK(ctx.dropped_episodes == 0);
    CHECK(!ctx.truncated);
    std::println(" OK");
}

// X67: the same with keep_last = 4 -> the newest 4 turns are Host
// positions: emitted nothing for them (the host keeps them verbatim;
// they count toward the raw rung). Units: s1 s2 s3 s4 only.
void x67_compaction_keep_last(const std::string& db_path) {
    std::print("  x67_compaction_keep_last...");
    ragger::RaggerMemory mem(db_path);
    x67_seed(mem, db_path);
    ragger::ContextOptions opt;
    opt.trigger = ragger::ContextTrigger::CompactionAuto;
    opt.keep_last = 4;
    const auto ctx = ragger::build_context(mem, kX67Guid, "", opt);
    CHECK(ctx.enabled);
    CHECK(ctx.chunks.size() == 5);   // knowledge + s1..s4
    static const char* kWant[] = {"2026-10-01 00:30:00", "2026-10-01 01:00:00",
                                  "2026-10-01 02:00:00", "2026-10-01 03:00:00",
                                  "2026-10-01 04:00:00"};
    for (size_t i = 0; i < ctx.chunks.size() && i < 5; ++i)
        CHECK(ctx.chunks[i].timestamp == kWant[i]);
    // The newest 4 turns are absent entirely.
    for (const auto& c : ctx.chunks) {
        CHECK(c.timestamp != "2026-10-01 05:00:00");
        CHECK(c.timestamp != "2026-10-01 06:00:00");
        CHECK(c.timestamp != "2026-10-01 07:00:00");
        CHECK(c.timestamp != "2026-10-01 08:00:00");
    }
    std::println(" OK");
}

// X67: a recipe file whose RUNG ORDER changed is picked up without a
// restart (X65 cache) and changes the result.
//   vA [turns 2, turn_summaries 2, episodes]: Raw labels 8,7; Summary
//      labels 6,5; middle 1..4 -> episode {1..4} whole -> units
//      e1-4 s5 s6 r7 r8 (the episode chunk carries the episode's text).
//   vB [turn_summaries 2, turns 2, episodes]: Summary labels 8,7 (no
//      summaries there -> fallback Raw); Raw labels 6,5; middle 1..4 ->
//      units e1-4 r5 r6 r7 r8. The result differs at positions 5,6.
void x67_rung_order_reread(const std::string& db_path) {
    std::print("  x67_rung_order_reread...");
    ragger::RaggerMemory mem(db_path);
    x67_seed(mem, db_path);
    ragger::ContextOptions opt;
    opt.trigger = ragger::ContextTrigger::CompactionAuto;
    const std::string file =
        ragger::config().resolved_recipes_dir() + "/x67_rungs.json";

    const auto a = ragger::build_context(mem, kX67Guid, "x67_rungs", opt);
    CHECK(a.enabled);
    CHECK(a.chunks.size() == 5);
    CHECK(a.chunks.size() == 5 && a.chunks[0].kind == "episode");
    CHECK(a.chunks.size() == 5 && a.chunks[0].text == "x67 episode one");
    CHECK(a.chunks.size() == 5 && a.chunks[0].timestamp == "2026-10-01 04:00:00");
    CHECK(a.chunks.size() == 5 && a.chunks[1].kind == "turn_summary" &&
          a.chunks[1].timestamp == "2026-10-01 05:00:00");
    CHECK(a.chunks.size() == 5 && a.chunks[2].kind == "turn_summary" &&
          a.chunks[2].timestamp == "2026-10-01 06:00:00");
    CHECK(a.chunks.size() == 5 && a.chunks[3].kind == "raw_turn" &&
          a.chunks[4].kind == "raw_turn");

    // Rewrite with the rung order swapped; bump last_write_time
    // explicitly (no mtime-granularity dependence, as in x65_recipe_reread).
    {
        std::ofstream f(file);
        f << R"({"name":"x67_rungs","description":"swapped","layers":[)"
          R"({"kind":"turn_summaries","limit":2},{"kind":"turns","limit":2},)"
          R"({"kind":"episodes"}]})";
    }
    std::error_code ec;
    const auto ft = std::filesystem::last_write_time(file, ec);
    CHECK(!ec);
    std::filesystem::last_write_time(file, ft + std::chrono::seconds(1), ec);
    CHECK(!ec);

    const auto b = ragger::build_context(mem, kX67Guid, "x67_rungs", opt);
    CHECK(b.enabled);
    CHECK(b.chunks.size() == 5);
    CHECK(b.chunks.size() == 5 && b.chunks[0].kind == "episode" &&
          b.chunks[0].text == "x67 episode one");
    // Positions 5,6 are raw now (the swapped Summary rung landed on the
    // summary-less newest turns and fell back).
    CHECK(b.chunks.size() == 5 && b.chunks[1].kind == "raw_turn" &&
          b.chunks[1].timestamp == "2026-10-01 05:00:00");
    CHECK(b.chunks.size() == 5 && b.chunks[2].kind == "raw_turn" &&
          b.chunks[2].timestamp == "2026-10-01 06:00:00");
    std::println(" OK");
}

// X67 closing: a staged group (no turn yet) survives `inject` and
// `compaction_auto` untouched; `compaction_manual` runs the X55 boundary
// close — the group is assembled into a turn and its staged rows deleted.
void x67_staged_messages_triggers(const std::string& db_path) {
    std::print("  x67_staged_messages_triggers...");
    ragger::RaggerMemory mem(db_path);
    const std::string g = "x67-staged";
    mem.store_message("user", "x67 staged q", g);
    mem.store_message("assistant", "x67 staged a", g);

    ragger::ContextOptions inj;   // default = Inject
    (void)ragger::build_context(mem, g, "x40_skip_turns", inj);
    CHECK(x67_count(db_path, "SELECT COUNT(*) FROM messages") == 2);
    CHECK(x67_count(db_path, "SELECT COUNT(*) FROM turns") == 0);

    ragger::ContextOptions autopt;
    autopt.trigger = ragger::ContextTrigger::CompactionAuto;
    (void)ragger::build_context(mem, g, "", autopt);
    CHECK(x67_count(db_path, "SELECT COUNT(*) FROM messages") == 2);
    CHECK(x67_count(db_path, "SELECT COUNT(*) FROM turns") == 0);

    ragger::ContextOptions man;
    man.trigger = ragger::ContextTrigger::CompactionManual;
    const auto ctx = ragger::build_context(mem, g, "", man);
    CHECK(ctx.enabled);
    CHECK(x67_count(db_path, "SELECT COUNT(*) FROM turns") == 1);
    CHECK(x67_count(db_path, "SELECT COUNT(*) FROM messages") == 0);
    std::println(" OK");
}

// X67: a `role: add` recipe with a compaction trigger is rejected, and so
// is an unknown explicit recipe name (std::invalid_argument -> HTTP 400 /
// MCP isError at both surfaces; see test_http x67_build_context_validation).
void x67_role_add_and_unknown_recipe(const std::string& db_path) {
    std::print("  x67_role_add_and_unknown_recipe...");
    ragger::RaggerMemory mem(db_path);
    x67_seed(mem, db_path);
    ragger::ContextOptions opt;
    opt.trigger = ragger::ContextTrigger::CompactionAuto;
    bool threw = false;
    try {
        (void)ragger::build_context(mem, kX67Guid, "x67_addrole", opt);
    } catch (const std::invalid_argument& e) {
        threw = true;
        CHECK(std::string(e.what()) ==
              "recipe 'x67_addrole' has role add; compaction needs a replace recipe");
    }
    CHECK(threw);
    threw = false;
    try {
        (void)ragger::build_context(mem, kX67Guid, "x67_no_such_recipe", opt);
    } catch (const std::invalid_argument& e) {
        threw = true;
        CHECK(std::string(e.what()) == "unknown recipe 'x67_no_such_recipe'");
    }
    CHECK(threw);
    // The same recipe name is fine on the inject path (role is a
    // compaction-path rule only).
    const auto inj = ragger::build_context(mem, kX67Guid, "x67_addrole");
    CHECK(inj.enabled);
    std::println(" OK");
}

// X67 (4b smoke test): one thread builds contexts in a loop while another
// rewrites a recipe file (bumping its last_write_time) 50 times, forcing
// cache reloads. No crash, every call returns. A race test cannot prove
// absence (the suite runs without a sanitizer — see step report); it is a
// smoke test for the shared_ptr snapshot.
void x67_cache_race(const std::string& db_path) {
    std::print("  x67_cache_race...");
    ragger::RaggerMemory mem(db_path);
    x67_seed(mem, db_path);
    const std::string file =
        ragger::config().resolved_recipes_dir() + "/x67_race.json";
    std::atomic<bool> done{false};
    std::thread writer([&file, &done] {
        for (int i = 0; i < 50; ++i) {
            {
                std::ofstream f(file);
                f << R"({"name":"x67_race","layers":[{"kind":"turns","limit":)"
                  << (1 + i % 3) << R"(},{"kind":"turns","limit":)"
                  << (i % 2) << "}]}";
            }
            std::error_code ec;
            const auto ft = std::filesystem::last_write_time(file, ec);
            if (!ec) std::filesystem::last_write_time(file, ft + std::chrono::seconds(1), ec);
        }
        done = true;
    });
    int calls = 0;
    for (; calls < 200; ++calls) {
        const auto ctx = ragger::build_context(mem, kX67Guid, "x67_race");
        CHECK(ctx.enabled);
    }
    writer.join();
    CHECK(done.load());
    CHECK(calls == 200);
    std::println(" OK");
}

// X67 pin (rule 12 — "build_context() closing on every call" is
// superseded; the inject path must stay byte-identical): inject with
// today's default recipe over the x67 fixture. The expected sequence
// below was captured from the PRE-X67 code (run of
// x67_inject_output_unchanged at base 2d685a6, see step report) and is
// asserted verbatim — kinds, texts and timestamps, in order.
void x67_inject_output_unchanged(const std::string& db_path) {
    std::print("  x67_inject_output_unchanged...");
    CHECK(ragger::set_config_persisted("capture_turns", "true").has_value());
    CHECK(ragger::set_config_persisted("build_context", "true").has_value());
    ragger::RaggerMemory mem(db_path);
    x67_seed(mem, db_path);
    const auto ctx = ragger::build_context(mem, kX67Guid, "");
    CHECK(ctx.enabled);
    struct Exp { const char* kind; const char* text; const char* ts; };
    static const Exp exp[] = {
        // general_search block first (best-first block lands at the head
        // of the reversed output — today's behaviour, pinned as-is). The
        // asking session's own note is excluded from the relevance pass.
        {"general_search",  "x67 note other session", "2026-10-01 00:30:00"},
        {"episode",         "x67 episode one",        "2026-10-01 04:00:00"},
        {"turn_summary",    "x67 s2",                 "2026-10-01 02:00:00"},
        {"turn_summary",    "x67 s3",                 "2026-10-01 03:00:00"},
        {"turn_summary",    "x67 s4",                 "2026-10-01 04:00:00"},
        {"turn_summary",    "x67 s5",                 "2026-10-01 05:00:00"},
        {"turn_summary",    "x67 s6",                 "2026-10-01 06:00:00"},
        {"raw_turn",        "User: x67-sess t7\n\nAssistant: ans x67-sess t7",
                            "2026-10-01 07:00:00"},
        {"raw_turn",        "User: x67-sess t8\n\nAssistant: ans x67-sess t8",
                            "2026-10-01 08:00:00"},
    };
    CHECK(ctx.chunks.size() == std::size(exp));
    for (size_t i = 0; i < ctx.chunks.size() && i < std::size(exp); ++i) {
        CHECK(ctx.chunks[i].kind == exp[i].kind);
        CHECK(ctx.chunks[i].text == exp[i].text);
        CHECK(ctx.chunks[i].timestamp == exp[i].ts);
    }
    std::println(" OK");
}

// -----------------------------------------------------------------------
// X70 — the `sessions` ingredient emits its block NEWEST-first in the
// final output (Reid 2026-12-01; it used to read oldest-first).
// -----------------------------------------------------------------------
static void x70_write_recipes() {
    std::error_code ec;
    const std::string rdir = ragger::config().resolved_recipes_dir();
    std::filesystem::create_directories(rdir, ec);
    std::ofstream f(std::string(rdir) + "/x70_sessions.json");
    f << R"({"name":"x70_sessions","layers":[{"kind":"sessions","limit":3}]})";
}

void x70_sessions_chunk_newest_first(const std::string& db_path) {
    std::print("  x70_sessions_chunk_newest_first...");
    ragger::RaggerMemory mem(db_path);
    const std::string CUR = "x70-cur";
    CHECK(mem.store_turn("x70 old q", "a", "test-model", true, "x70-old",
                         "2026-10-01 09:00:00", "Old session", "user") > 0);
    CHECK(mem.store_turn("x70 mid q", "a", "test-model", true, "x70-mid",
                         "2026-10-02 09:00:00", "Mid session", "user") > 0);
    CHECK(mem.store_turn("x70 new q", "a", "test-model", true, "x70-new",
                         "2026-10-03 09:00:00", "New session", "user") > 0);
    CHECK(mem.store_turn("x70 current q", "a", "test-model", true, CUR,
                         "2026-10-04 09:00:00", "Current session", "user") > 0);
    const auto ctx = ragger::build_context(mem, CUR, "x70_sessions");
    CHECK(ctx.enabled);
    std::vector<std::string> titles, stamps;
    for (const auto& c : ctx.chunks)
        if (c.kind == "session_title") { titles.push_back(c.text); stamps.push_back(c.timestamp); }
    CHECK(titles.size() == 3);   // the current session is always excluded
    if (titles.size() == 3) {
        CHECK(titles[0] == "New session");
        CHECK(titles[1] == "Mid session");
        CHECK(titles[2] == "Old session");
        CHECK(stamps[0] == "2026-10-03 09:00:00");
        CHECK(stamps[1] == "2026-10-02 09:00:00");
        CHECK(stamps[2] == "2026-10-01 09:00:00");
    }
    std::println(" OK");
}

int main() {
    TestEnv env("x35_recipe");
    std::println("test_recipe:");
    // Recipe files are written before the first build_context() call so
    // the tests do not depend on the cache load timing (since X65 the
    // cache also re-reads when the directory contents change).
    x40_write_recipes();
    x65_write_recipes();
    x67_write_recipes();
    x70_write_recipes();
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
    x65_min_end_parse();
    x65_builtins_parse_all_fields();
    x65_compaction_builtin_matches_file();
    // The e2e tests need the embedding model (store_turn/store_document
    // embed); skip them the same way test_sqlite_backend does without it.
    if (std::filesystem::exists(env.model_dir() + "/model.onnx") ||
        std::filesystem::exists(env.model_dir() + "/onnx/model.onnx")) {
        x38_documents_layer_e2e(env.base() + "/x38_doc.db");
        x38_documents_layer_empty_db(env.base() + "/x38_doc_empty.db");
        x40_skip_drops_newest(env.base() + "/x40_skip.db");
        x40_skip_marks_consumed(env.base() + "/x40_consumed.db");
        x40_since_episode_boundary(env.base() + "/x40_boundary.db");
        x40_boundary_no_episode(env.base() + "/x40_no_ep.db");
        x40_skip_beyond_rows(env.base() + "/x40_beyond.db");
        x40_skip_counts_from_started_on(env.base() + "/x40_started.db");
        x40_boundary_ladder_queued_close(env.base() + "/x40_ladder.db");
        x65_search_skip_ignored(env.base() + "/x65_search.db");
        x65_recipe_reread(env.base() + "/x65_reread.db");
        x67_inject_output_unchanged(env.base() + "/x67_inject_pin.db");
        x67_compaction_auto_coverage(env.base() + "/x67_cov.db");
        x67_compaction_keep_last(env.base() + "/x67_keep_last.db");
        x67_rung_order_reread(env.base() + "/x67_rungs.db");
        x67_staged_messages_triggers(env.base() + "/x67_staged.db");
        x67_role_add_and_unknown_recipe(env.base() + "/x67_roleadd.db");
        x67_cache_race(env.base() + "/x67_race.db");
        x70_sessions_chunk_newest_first(env.base() + "/x70_sessions.db");
    } else {
        std::println("  x38_documents_layer_e2e: SKIPPED (no model)");
    }
    std::println("test_recipe: all OK");
    return 0;
}
