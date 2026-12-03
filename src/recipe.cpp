/**
 * Recipe loader. See include/ragger/recipe.h.
 */

#include "recipe.h"

#include "Logger.h"

#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_map>

namespace ragger {
namespace fs = std::filesystem;

namespace {

const std::unordered_map<std::string, LayerKind>& layer_kind_map() {
    // X35: the canonical JSON name of each kind is the core table name;
    // every older ad-hoc name stays as an alias pointing at the same
    // LayerKind so shipped recipes keep working unchanged.
    static const std::unordered_map<std::string, LayerKind> m = {
        {"turns",           LayerKind::RawTurn},
        {"raw_turn",        LayerKind::RawTurn},        // alias
        {"turn_summaries",  LayerKind::TurnSummary},
        {"turn_summary",    LayerKind::TurnSummary},    // alias
        {"episodes",        LayerKind::Episode},
        {"episode",         LayerKind::Episode},        // alias
        // "session_summary" is an accepted alias of "episode" (PHASE5 D.3):
        // user copies in ~/.ragger/recipes/ keep working unchanged.
        {"session_summary", LayerKind::Episode},        // alias
        // Parses but emits nothing at 0.17 (project rollups removed).
        {"project_summary", LayerKind::ProjectSummary},
        {"decisions",       LayerKind::Decisions},
        // X37: the generalized decisions kind — any knowledge row.
        {"knowledge",       LayerKind::Knowledge},
        {"search",          LayerKind::GeneralSearch},
        {"general_search",  LayerKind::GeneralSearch},  // alias
        // X38: the documents corpus as its own ingredient.
        {"documents",       LayerKind::Document},
        // X39: the sessions corpus as its own ingredient.
        {"sessions",        LayerKind::SessionTitle},
    };
    return m;
}

// X35: a negative value for one of the numeric layer fields is a warning +
// clamp to the default, never a throw.
int nonneg_or_default(const nlohmann::json& layer, const char* key,
                      int def, const std::string& source) {
    if (!layer.contains(key)) return def;
    const int v = layer.value(key, def);
    if (v < 0) {
        Diskerror::Logger::warn(
            "recipe '" + source + "': layer field \"" + key + "\" must be >= 0 (got " +
            std::to_string(v) + "); using default " + std::to_string(def));
        return def;
    }
    return v;
}

float nonneg_float_or_default(const nlohmann::json& layer, const char* key,
                              float def, const std::string& source) {
    if (!layer.contains(key)) return def;
    const float v = layer.value(key, def);
    if (v < 0.0f) {
        Diskerror::Logger::warn(
            "recipe '" + source + "': layer field \"" + key + "\" must be >= 0; using default");
        return def;
    }
    return v;
}

// X35: parse a layer field that names a LayerKind ("fallback", "degrade").
// An unknown kind warns and leaves the field unset.
std::optional<LayerKind> kind_ref_or_unset(const nlohmann::json& layer,
                                           const char* key,
                                           const std::string& source) {
    if (!layer.contains(key)) return std::nullopt;
    const std::string v = layer.value(key, "");
    const auto it = layer_kind_map().find(v);
    if (it == layer_kind_map().end()) {
        Diskerror::Logger::warn(
            "recipe '" + source + "': layer field \"" + key + "\" names unknown kind '" +
            v + "'; leaving it unset");
        return std::nullopt;
    }
    return it->second;
}

void parse_layers_into(Recipe& recipe, const nlohmann::json& layers,
                       const std::string& source) {
    const auto& kinds = layer_kind_map();
    for (const auto& layer : layers) {
        const std::string kind_str = layer.value("kind", "");
        auto it = kinds.find(kind_str);
        if (it == kinds.end()) {
            Diskerror::Logger::warn(
                "recipe '" + source + "': unknown layer kind '" + kind_str +
                "', skipping");
            continue;
        }
        RecipeLayer pl;
        pl.kind = it->second;
        // Kind-specific defaults: search is relevance-ranked across all
        // sessions by construction.
        if (pl.kind == LayerKind::GeneralSearch) {
            pl.match = LayerMatch::Relevance;
            pl.scope = LayerScope::All;
        }
        int limit = layer.value("limit", 0);
        // Accept legacy "count" field with a deprecation warning.
        if (limit == 0 && layer.contains("count")) {
            Diskerror::Logger::warn(
                "recipe '" + source + "': layer field \"count\" is deprecated; use \"limit\" instead");
            limit = layer.value("count", 0);
        }
        pl.limit = limit;

        pl.weight      = nonneg_float_or_default(layer, "weight", 1.0f, source);
        pl.min_tokens  = nonneg_or_default(layer, "min_tokens", 0, source);
        pl.max_tokens  = nonneg_or_default(layer, "max_tokens", 0, source);
        pl.priority    = nonneg_or_default(layer, "priority", 5, source);
        pl.skip        = nonneg_or_default(layer, "skip", 0, source);
        // X65: score-ranked rows have no "newest N" — `skip` is ignored on
        // the relevance kinds (X40's timestamp-drop invented a meaning).
        if (pl.skip != 0 &&
            (pl.kind == LayerKind::GeneralSearch || pl.kind == LayerKind::Document)) {
            Diskerror::Logger::warn(
                "recipe '" + source + "': layer field \"skip\" is ignored on kind '" +
                kind_str + "'");
        }
        pl.skip_oldest = layer.value("skip_oldest", 0);
        pl.since_episode_boundary = layer.value("since_episode_boundary", false);
        pl.of_kind = layer.value("of_kind", "");
        pl.status  = layer.value("status", "");

        // X65: coverage-rung fields. Read only by the coverage path (X67);
        // the walk path ignores them.
        pl.min = nonneg_or_default(layer, "min", 0, source);
        const std::string end_str = layer.value("end", "newest");
        if (end_str == "newest") {
            pl.end = LayerEnd::Newest;
        } else if (end_str == "oldest") {
            pl.end = LayerEnd::Oldest;
        } else {
            // Unknown string: warn once per recipe, keep the default.
            static std::set<std::string> warned_end;
            if (warned_end.insert(source).second) {
                Diskerror::Logger::warn(
                    "recipe '" + source + "': unknown layer end '" + end_str +
                    "'; using newest");
            }
        }

        if (layer.contains("match")) {
            const std::string m = layer.value("match", "");
            if (m == "recency") {
                pl.match = LayerMatch::Recency;
            } else if (m == "relevance") {
                // Stored as asked; assembly honours relevance only for
                // GeneralSearch and falls back to recency for the other
                // kinds (wiring them is not in this work).
                pl.match = LayerMatch::Relevance;
                if (pl.kind != LayerKind::GeneralSearch) {
                    static bool warned_relevance = false;
                    if (!warned_relevance) {
                        warned_relevance = true;
                        Diskerror::Logger::warn(
                            "recipe '" + source + "': layer field \"match\": \"relevance\" is not yet implemented for kind '" +
                            kind_str + "'; assembly will use recency");
                    }
                }
            } else {
                Diskerror::Logger::warn(
                    "recipe '" + source + "': unknown layer match '" + m +
                    "'; using recency");
                pl.match = LayerMatch::Recency;
            }
        }
        if (layer.contains("scope")) {
            const std::string s = layer.value("scope", "");
            if (s == "session")     pl.scope = LayerScope::Session;
            else if (s == "all")    pl.scope = LayerScope::All;
            else Diskerror::Logger::warn(
                "recipe '" + source + "': unknown layer scope '" + s +
                "'; keeping default");
        }
        if (layer.contains("render")) {
            const std::string s = layer.value("render", "");
            if (s == "handle")       pl.render = LayerRender::Handle;
            else if (s == "snippet") pl.render = LayerRender::Snippet;
            else if (s == "full")    pl.render = LayerRender::Full;
            else Diskerror::Logger::warn(
                "recipe '" + source + "': unknown layer render '" + s +
                "'; leaving it unset");
        }
        pl.fallback = kind_ref_or_unset(layer, "fallback", source);
        pl.degrade  = kind_ref_or_unset(layer, "degrade", source);

        recipe.layers.push_back(pl);
    }
}

} // namespace

Recipe parse_recipe(const nlohmann::json& j, const std::string& source) {
    Recipe r;
    r.name            = j.value("name", source);
    r.description     = j.value("description", "");
    r.max_tokens      = j.value("max_tokens", 8000);
    r.chars_per_token = j.value("chars_per_token", 4.0f);
    // X35: "role": "replace" | "add". An unrecognised role is a warning +
    // the default (Replace), never a throw.
    const std::string role_str = j.value("role", "");
    if (role_str.empty() || role_str == "replace") {
        r.role = RecipeRole::Replace;
    } else if (role_str == "add") {
        r.role = RecipeRole::Add;
    } else {
        Diskerror::Logger::warn(
            "recipe '" + (r.name.empty() ? source : r.name) + "': unknown role '" +
            role_str + "'; using replace");
        r.role = RecipeRole::Replace;
    }
    if (j.contains("layers") && j["layers"].is_array()) {
        parse_layers_into(r, j["layers"], r.name.empty() ? source : r.name);
    }
    return r;
}

std::vector<Recipe> load_recipes_from_dir(const std::string& dir) {
    std::vector<Recipe> out;
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        return out;
    }

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        const auto path = entry.path();
        if (path.extension() != ".json") continue;
        std::ifstream f(path);
        if (!f) continue;
        try {
            nlohmann::json doc = nlohmann::json::parse(f);
            const auto stem = path.stem().string();
            if (doc.is_array()) {
                for (const auto& item : doc) {
                    out.push_back(parse_recipe(item, stem));
                }
            } else {
                out.push_back(parse_recipe(doc, stem));
            }
        } catch (const std::exception& e) {
            Diskerror::Logger::warn(
                std::string("recipe load failed for ") + path.string() +
                ": " + e.what());
        }
    }
    return out;
}

std::vector<Recipe> builtin_recipes() {
    std::vector<Recipe> out;

    // natural_fading — the default. Mimics how memory decays:
    // freshly-spoken turns stay verbatim, older ones fade to turn summaries,
    // then to episodes, then to pertinent decisions.
    Recipe nf;
    nf.name        = "natural_fading";
    nf.description = "Recent raw → turn summaries → episodes → decisions";
    nf.layers      = {
        {LayerKind::RawTurn,        2},
        {LayerKind::TurnSummary,    5},
        {LayerKind::Episode,        1},
        {LayerKind::Decisions,      3},
        {LayerKind::GeneralSearch,  5},
    };
    nf.max_tokens = 8000;
    out.push_back(std::move(nf));

    // raw_only — preserves today's pre-recipe behavior under an explicit
    // name. Useful as a debugging baseline and for short sessions.
    Recipe ro;
    ro.name        = "raw_only";
    ro.description = "Raw turns of the active session, oldest first";
    ro.layers      = { {LayerKind::RawTurn, 0} };
    ro.max_tokens  = 16000;
    out.push_back(std::move(ro));

    return out;
}

Recipe builtin_compaction_recipe() {
    // X65: the coverage ladder shipped as recipes/compaction.json. Built
    // programmatically so it needs no file; the test pins it field by
    // field against the JSON. Counts are unmeasured defaults (Reid tunes).
    Recipe c;
    c.name        = "compaction";
    c.role        = RecipeRole::Replace;
    c.description =
        "Compaction ladder (band by coverage): this session's knowledge, "
        "then the conversation from oldest to newest — the opening turns "
        "raw, closed episodes in the middle, turn summaries approaching "
        "now, the newest turns raw. Counts are targets; under budget they "
        "shrink toward their minimums. The host's own kept turns count "
        "toward the raw rungs.";
    c.max_tokens      = 8000;
    c.chars_per_token = 4.0f;

    RecipeLayer knowledge;                    // this session's knowledge
    knowledge.kind  = LayerKind::Knowledge;
    knowledge.scope = LayerScope::Session;

    RecipeLayer newest_raw;                   // newest turns approaching now
    newest_raw.kind  = LayerKind::RawTurn;
    newest_raw.limit = 4;
    newest_raw.min   = 2;

    RecipeLayer summaries;                    // turn summaries approaching now
    summaries.kind  = LayerKind::TurnSummary;
    summaries.limit = 6;
    summaries.min   = 2;

    RecipeLayer episodes;                     // closed episodes in the middle
    episodes.kind = LayerKind::Episode;

    RecipeLayer opening_raw;                  // the opening turns
    opening_raw.kind  = LayerKind::RawTurn;
    opening_raw.limit = 2;
    opening_raw.min   = 1;
    opening_raw.end   = LayerEnd::Oldest;

    c.layers = {knowledge, newest_raw, summaries, episodes, opening_raw};
    return c;
}

const Recipe* find_recipe(const std::vector<Recipe>& recipes,
                          const std::string& name) {
    if (name.empty()) return nullptr;
    for (const auto& r : recipes) {
        if (r.name == name) return &r;
    }
    return nullptr;
}

} // namespace ragger
