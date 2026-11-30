/**
 * Budget allocator — X36.
 *
 * Pure arithmetic; no DB, no config, no globals. See include/budget.h for
 * the contract. The algorithm is implemented EXACTLY in the step order:
 * floors-first drops, proportional shares, ceiling clamps, floor fixes,
 * truncation with a single remainder recipient.
 */
#include "budget.h"

#include <cstddef>
#include <vector>

namespace ragger {
namespace {

struct Entry {
    const BudgetRequest* req = nullptr;
    double share   = 0.0;
    bool   alive   = true;   // false once dropped; a drop is final
    bool   fixed   = false;  // clamped at ceiling or fixed at floor; no longer re-proportioned
    bool   degraded = false;
};

// Re-proportion every unfixed survivor over the budget left after the fixed
// shares: share_i = (budget - sum_fixed) * weight_i / sum_unfixed_weights.
// If the unfixed weights sum to 0, treat every weight as 1.0 (the step-3
// rule, applied to every redistribution as well).
void reprop(std::vector<Entry>& entries, int budget) {
    double fixed_sum = 0.0;
    double wsum      = 0.0;
    std::size_t unfixed = 0;
    for (const auto& e : entries) {
        if (!e.alive) continue;
        if (e.fixed) { fixed_sum += e.share; continue; }
        wsum += e.req->weight;
        ++unfixed;
    }
    if (unfixed == 0) return;
    double remaining = static_cast<double>(budget) - fixed_sum;
    if (remaining < 0.0) remaining = 0.0;
    const bool all_zero = !(wsum > 0.0);
    const double wtot = all_zero ? static_cast<double>(unfixed) : wsum;
    for (auto& e : entries) {
        if (!e.alive || e.fixed) continue;
        const double w = all_zero ? 1.0 : e.req->weight;
        e.share = remaining * w / wtot;
    }
}

} // namespace

std::vector<BudgetShare> allocate_budget(int budget,
                                         const std::vector<BudgetRequest>& requests) {
    std::vector<BudgetShare> out(requests.size());  // each {0, false, false}
    if (requests.empty()) return out;

    // Step 1 — no budget: everything dropped.
    if (budget <= 0) {
        for (auto& s : out) s.dropped = true;
        return out;
    }

    std::vector<Entry> entries(requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) entries[i].req = &requests[i];

    // Step 2 — floors first: while the survivors' floors do not fit, drop
    // the survivor with the lowest priority; ties drop the LATER index, so
    // the earlier-listed ingredient wins a tie. A drop is final.
    for (;;) {
        long long floor_sum = 0;
        for (const auto& e : entries)
            if (e.alive) floor_sum += e.req->min_tokens;
        if (floor_sum <= budget) break;
        std::size_t victim = SIZE_MAX;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].alive) continue;
            // `<=` keeps the LAST index among equal-lowest priorities.
            if (victim == SIZE_MAX ||
                entries[i].req->priority <= entries[victim].req->priority)
                victim = i;
        }
        entries[victim].alive = false;  // stays {0, true, false} — final
    }

    // Step 3 — proportional share over the survivors.
    reprop(entries, budget);

    // Steps 4–5 — clamp/floor loop, at most requests.size() outer
    // iterations; if the cap is hit, stop and keep the current shares.
    const std::size_t cap = requests.size();
    for (std::size_t outer = 0; outer < cap; ++outer) {
        // Step 4 — clamp to ceilings: fix every unfixed survivor over its
        // ceiling, re-proportion the rest, repeat until a pass clamps
        // nothing (at most `cap` passes).
        for (std::size_t pass = 0; pass < cap; ++pass) {
            bool clamped = false;
            for (auto& e : entries) {
                if (!e.alive || e.fixed) continue;
                if (e.req->max_tokens > 0 && e.share > e.req->max_tokens) {
                    e.share = e.req->max_tokens;
                    e.fixed = true;
                    clamped = true;
                }
            }
            if (!clamped) break;
            reprop(entries, budget);
        }
        // Step 5 — apply floors: an unfixed survivor under its floor either
        // degrades (fixed at exactly min_tokens) or is dropped.
        bool acted = false;
        for (auto& e : entries) {
            if (!e.alive || e.fixed) continue;
            if (e.share >= e.req->min_tokens) continue;
            if (e.req->can_degrade) {
                // Fixing a degraded ingredient at exactly min_tokens is
                // deliberate: a degraded ingredient re-emits the same span
                // at a coarser resolution, so its floor is also its expected
                // size. Do NOT "simplify" this to share-as-is.
                e.degraded = true;
                e.share = e.req->min_tokens;
                e.fixed = true;
            } else {
                e.alive = false;  // {0, true, false} — final
            }
            acted = true;
        }
        if (!acted) break;
        reprop(entries, budget);  // freed amount / shortfall over the rest
    }

    // Step 6 — round: truncate each survivor to int; the remainder (budget
    // minus the sum) goes to the surviving entry with the greatest weight,
    // ties to the lowest index — but only when every survivor was
    // share-based (nothing was clamped or floor-fixed). Truncation alone
    // can never exceed `budget`.
    bool   any_fixed = false;
    long long sum    = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        if (!e.alive) { out[i].dropped = true; continue; }  // {0, true, false}
        if (e.fixed) any_fixed = true;
        out[i].tokens   = static_cast<int>(e.share);
        out[i].degraded = e.degraded;
        sum += out[i].tokens;
    }
    if (!any_fixed && sum < budget) {
        std::size_t best = SIZE_MAX;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].alive) continue;
            // strict `>` → ties keep the lowest index.
            if (best == SIZE_MAX ||
                entries[i].req->weight > entries[best].req->weight)
                best = i;
        }
        if (best != SIZE_MAX)
            out[best].tokens += static_cast<int>(budget - sum);
    }
    return out;
}

} // namespace ragger
