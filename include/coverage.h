/**
 * Coverage planner — X66.
 *
 * Pure arithmetic that turns a session's turns (positions 1..N, oldest to
 * newest) plus a compaction recipe's rungs into the set of context units to
 * emit for a band-by-coverage compaction. No DB, no config, no globals, no
 * logging — a free function in its own translation unit (same shape as
 * budget.h/budget.cpp) so tests need no backend.
 *
 * Design source: recipe-ingredients.md → "Band by coverage".
 *
 * NOT wired into build_context() yet; X67 does the wiring.
 */
#pragma once

#include <map>
#include <optional>
#include <vector>

namespace ragger {

enum class CovKind { Raw, Summary, Episode };

/// One per position; input order == position 1..N (1-based, oldest first).
struct CovTurn {
    bool has_summary    = false;
    int  episode_id     = 0;   // 0 = not in an episode (always 0 when !has_summary)
    int  raw_tokens     = 0;
    int  summary_tokens = 0;
};

/// One recipe rung, in recipe order.
struct CovRung {
    CovKind kind;             // Raw = `turns`, Summary = `turn_summaries`, Episode = `episodes`
    int  target     = 0;      // `limit`; 0 = unlimited. Ignored for Episode.
    int  min        = 0;      // clamped to target when target > 0. Ignored for Episode.
    bool oldest_end = false;  // `end: "oldest"`. Ignored for Episode.
};

struct CovInput {
    std::vector<CovTurn> turns;
    std::map<int, int>   episode_tokens;   // episode_id -> tokens
    std::vector<CovRung> rungs;
    int keep_first = 0, keep_last = 0;     // host-kept turns, >= 0
    std::optional<int> budget;             // tokens; nullopt = no ceiling
};

/// An emitted unit. Positions are 1-based and inclusive.
struct CovUnit {
    CovKind kind;
    int first_pos;
    int last_pos;
    int episode_id;
};

struct CovResult {
    std::vector<CovUnit> units;   // chronological: by first_pos, Episode before Summary before Raw on a tie
    int  tokens = 0;              // sum of the emitted units' tokens
    int  dropped_episodes = 0;
    bool truncated = false;
};

/// Plan the coverage units for `in`. Deterministic: identical inputs always
/// give identical output.
CovResult plan_coverage(const CovInput& in);

} // namespace ragger
