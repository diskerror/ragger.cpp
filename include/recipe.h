/**
 * Recipe — deterministic, layered context assembly.
 *
 * A recipe walks back from the latest prompt in a session, consuming
 * turns/summaries layer by layer to balance recency-of-detail against
 * token cost. The default `natural_fading` recipe gives the agent the
 * last few raw turns verbatim, then earlier turns as turn summaries, then
 * episode digests, then pertinent decisions — mimicking how a person
 * remembers a conversation.
 *
 * Recipes are JSON files in `~/.ragger/recipes/<name>.json`. The loader
 * scans the directory at server startup; built-in defaults are returned
 * when the directory is missing or empty. Layer kinds — the canonical JSON
 * name is the core table name; older ad-hoc names stay as aliases so
 * shipped recipes keep loading:
 *
 *   turns (alias: raw_turn)   — N raw turns, newest-first (consumes the walk)
 *   turn_summaries (alias: turn_summary)
 *                               — N turn summaries, newest-first (consumes
 *                      the walk)
 *   episodes (aliases: episode, session_summary)
 *                               — current session's episodes (newest-first),
 *                      up to `limit`. The JSON kind "session_summary" is
 *                      accepted as an alias of "episode" so user copies of
 *                      old recipes keep working.
 *   project_summary  — still parses (user recipes keep loading) but emits
 *                      nothing: the project rollup layer is gone at 0.17.
 *   decisions        — current knowledge rows (kind='decision'), up to
 *                      `limit`
 *   knowledge        — X37: any knowledge row (decision | insight | note),
 *                      narrowed by `of_kind` and `status` and by `scope`
 *                      (session = this session only, all = corpus-wide),
 *                      up to `limit`, emitted oldest-first. `decisions`
 *                      keeps its own behaviour and is NOT a special case
 *                      of this kind.
 *   documents        — X38: relevance-ranked chunks from the documents
 *                      corpus ONLY (never diluted by conversational rows
 *                      the way `search` is), up to `limit`, emitted
 *                      best-first. Query = the same string `search` builds:
 *                      current session's latest user turn + up to 2 most
 *                      recent turn summaries.
 *   sessions         — X39: the N most recently active NAMED sessions as a
 *                      scannable list (chunk label "session_title", text =
 *                      the title), for the session-start recipe. "Most
 *                      recently active" = the session's newest turn
 *                      (MAX(turns.created_at)), falling back to the
 *                      sessions row's created_at when it has no turns
 *                      (X70: the started_on/ended_on columns are ignored).
 *                      The current session is always excluded (the agent
 *                      is in it). Emitted newest-first (X70).
 *   search (alias: general_search)
 *                      — up to `limit` relevance-ranked results from across
 *                      ALL turn summaries, episodes, knowledge and documents
 *                      (session-agnostic),
 *                      excluding anything earlier layers already emitted.
 *                      Query = current session's latest user turn + up to 2
 *                      most recent turn summaries.
 *
 * `limit` is per-layer. `max_tokens` is a
 * hard ceiling; assembly truncates from the oldest end once exceeded.
 *
 * Rows versus tokens (X35): `limit` and `skip` count ROWS and are absolute —
 * a `limit` of 5 never becomes 6 because the budget was generous. `weight`,
 * `min_tokens`, `max_tokens` and the global `max_tokens` budget count TOKENS.
 * An ingredient stops at whichever currency runs out first. The existing
 * `limit` semantics do not change in any step of this work.
 */
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "nlohmann_json.hpp"

namespace ragger {

enum class LayerKind {
    RawTurn,
    TurnSummary,
    Episode,         // db 0.17: replaces SessionSummary (episodes table)
    ProjectSummary,  // parses only; emits nothing (layer removed at 0.17)
    Decisions,
    GeneralSearch,
    Knowledge,       // X37: generalized decisions — any knowledge row
    Document,        // X38: document chunks only (documents table)
    SessionTitle,    // X39: session titles (sessions table)
};

/// How a layer chooses its rows. Default Recency, except GeneralSearch →
/// Relevance (relevance by construction). Parsed at X35; honoured only for
/// kinds that already support it — other kinds fall back to recency at
/// assembly time.
enum class LayerMatch { Recency, Relevance };

/// Which sessions a layer may draw rows from. Default Session, except
/// GeneralSearch → All.
enum class LayerScope { Session, All };

/// How much of each row to emit. Unset → resolved by role (X41).
enum class LayerRender { Handle, Snippet, Full };

/// Which end of a session's positions a coverage rung (X65/X67) counts
/// from. Newest = the turns approaching now; Oldest = the opening turns.
/// Read only by the coverage path; the walk path ignores it.
enum class LayerEnd { Newest, Oldest };

struct RecipeLayer {
    LayerKind kind;
    int       limit = 0;  // 0 = unlimited for that layer

    // X35 schema-v2 fields. Parsed and stored here; wired by later steps
    // (X36 budget, X40 skip/boundary, X41 render, X42 fallback/degrade).
    // The defaults reproduce pre-v2 behaviour exactly.
    float       weight      = 1.0f;  // share of budget relative to siblings (X36)
    int         min_tokens  = 0;     // floor; below it the ingredient degrades or is dropped (X36)
    int         max_tokens  = 0;     // per-ingredient ceiling; 0 = none (X36)
    int         priority    = 5;     // shed order, lowest first (X36)
    LayerMatch  match       = LayerMatch::Recency;
    int         skip        = 0;     // drop the N newest qualifying rows (X40);
                                     // ignored on the score-ranked kinds
                                     // search/general_search/documents (X65)
    int         skip_oldest = 0;     // drop the N oldest qualifying rows (X43)
    bool        since_episode_boundary = false;  // start at last_episode_end (X40)
    LayerScope  scope       = LayerScope::Session;
    std::string of_kind;             // knowledge.kind filter (X37); "" = any
    std::string status;              // knowledge.status filter (X37); "" = any
    std::optional<LayerRender> render;    // unset → resolved by role (X41)
    std::optional<LayerKind>   fallback;  // kind to use for a MISSING row (X42)
    std::optional<LayerKind>   degrade;   // coarser kind when it does not FIT (X42)

    // X65 coverage-rung fields. Read only by the coverage path (X67);
    // the walk path ignores them.
    int      min  = 0;               // shrink floor in rows; >= 0
    LayerEnd end  = LayerEnd::Newest;  // JSON "end": "newest" | "oldest"
};

/// What a recipe does to the host's context: Replace overwrites it, Add
/// appends to it.
enum class RecipeRole { Replace, Add };

struct Recipe {
    std::string              name;
    std::string              description;
    std::vector<RecipeLayer> layers;
    int                      max_tokens = 8000;
    // chars-per-token approximation used for max_tokens enforcement.
    // 4.0 is a reasonable default for English-language LLM tokenizers.
    float                    chars_per_token = 4.0f;
    // JSON "role": "replace" | "add". Default Replace.
    // Rationale: all five shipped recipes are replace-shaped, so the default
    // preserves their meaning.
    RecipeRole               role = RecipeRole::Replace;
};

/// Parse a recipe from JSON. Throws on malformed input; unknown layer
/// kinds are skipped with a logged warning. `source` is purely for
/// error messages.
Recipe parse_recipe(const nlohmann::json& j, const std::string& source = "");

/// Load every recipe from `dir` (`*.json`, non-recursive). Missing dir
/// returns empty. Each file may contain a single recipe object or an
/// array of recipes. Names are taken from the JSON `name` field; the
/// filename is used as a fallback when `name` is absent.
std::vector<Recipe> load_recipes_from_dir(const std::string& dir);

/// Built-in recipes returned when the user has no custom files. Always
/// contains at least `natural_fading` (the default) and `raw_only`.
std::vector<Recipe> builtin_recipes();

/// X65: the built-in `compaction` recipe (the coverage ladder of
/// recipes/compaction.json). NOT part of builtin_recipes() — that list is
/// the fallback for an empty recipes dir and its contents must not change.
/// Used by the compaction path (X67) when no recipe is named and no cached
/// recipe is named `compaction`.
Recipe builtin_compaction_recipe();

/// Convenience: find a recipe by name. Returns nullptr if absent.
const Recipe* find_recipe(const std::vector<Recipe>& recipes,
                          const std::string& name);

} // namespace ragger
