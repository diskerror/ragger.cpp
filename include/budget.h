/**
 * Budget allocator — X36.
 *
 * Pure arithmetic that splits a token budget across recipe ingredients
 * using the per-ingredient parameters parsed in X35 (weight / min_tokens /
 * max_tokens / priority / can_degrade). No DB, no config, no globals — a
 * free function in its own translation unit so tests need no backend.
 *
 * NOT wired into build_context() yet; X43 does the wiring.
 */
#pragma once

#include <vector>

namespace ragger {

struct BudgetRequest {
    float weight      = 1.0f;
    int   min_tokens  = 0;
    int   max_tokens  = 0;   // 0 = no ceiling
    int   priority    = 5;
    bool  can_degrade = false;  // true if the layer has a `degrade` kind
};

struct BudgetShare {
    int  tokens  = 0;
    bool dropped = false;
    bool degraded = false;   // under its floor but has a degrade target
};

/// Allocate `budget` tokens across `requests`, preserving input order in
/// the returned vector (one entry per request, including dropped ones).
/// Deterministic: identical inputs always give identical output.
std::vector<BudgetShare> allocate_budget(int budget,
                                         const std::vector<BudgetRequest>& requests);

} // namespace ragger
