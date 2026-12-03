/**
 * Coverage planner — X66.
 *
 * Pure arithmetic; no DB, no config, no globals, no logging. See
 * include/coverage.h for the contract. The algorithm is implemented EXACTLY
 * in the step order from compaction-coverage-2026-12-02-STEPS.md §X66:
 * host spans, newest-end rungs, oldest-end rungs, middle (whole episodes),
 * summary→raw fallback, then the budget shrink (pin unlimited rungs, round
 * down furthest-from-now first, drop episodes oldest-first, truncate oldest).
 */
#include "coverage.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <vector>

namespace ragger {
namespace {

enum Label { Unlabelled, Host, Raw, Summary, EpisodeMember };

// Stand-in for ∞ when a rung's working target is 0 (unlimited). Large enough
// that `tgt - credit` never underflows and the labelling loop is bounded only
// by the position range.
constexpr int kInf = std::numeric_limits<int>::max() / 4;

struct PlanResult {
    std::vector<CovUnit> units;
    int cost = 0;
    std::vector<int> claimed;   // per rung index (parallel to in.rungs)
};

// Chronological sort key: first_pos, then Episode < Summary < Raw on a tie.
int kind_rank(CovKind k) {
    switch (k) {
        case CovKind::Episode: return 0;
        case CovKind::Summary: return 1;
        case CovKind::Raw:     return 2;
    }
    return 3;
}

// Step 3 — label every position for the working targets `tgt` (parallel to
// in.rungs; tgt[i] == 0 means unlimited) and emit the units + cost.
PlanResult plan_once(const CovInput& in, const std::vector<int>& tgt) {
    const int N = static_cast<int>(in.turns.size());
    std::vector<Label> lab(N + 1, Unlabelled);   // 1-based

    // 3.1 — host spans emit nothing.
    for (int p = 1; p <= in.keep_first; ++p) lab[p] = Host;
    for (int p = N - in.keep_last + 1; p <= N; ++p) lab[p] = Host;

    std::vector<int> claimed(in.rungs.size(), 0);

    // 3.2 — newest end, rungs in recipe order, labelling downward.
    int cursor = N - in.keep_last;
    int credit = in.keep_last;
    for (std::size_t i = 0; i < in.rungs.size(); ++i) {
        const CovRung& r = in.rungs[i];
        if (r.oldest_end || r.kind == CovKind::Episode) continue;
        const int t = (tgt[i] == 0) ? kInf : tgt[i];
        int used, n;
        if (r.kind == CovKind::Raw) {
            used   = std::min(t, credit);
            n      = std::max(0, t - credit);
            credit = std::max(0, credit - t);
        } else {  // Summary
            used = 0; n = t; credit = 0;
        }
        int labelled = 0;
        while (labelled < n && cursor >= 1) {
            if (lab[cursor] != Unlabelled) break;   // stop at an already-labelled position
            lab[cursor] = (r.kind == CovKind::Raw) ? Raw : Summary;
            --cursor;
            ++labelled;
        }
        claimed[i] = used + labelled;
    }

    // 3.3 — oldest end, rungs in REVERSE recipe order, labelling upward.
    // Newest-end claims were made first, so they win an overlap.
    cursor = in.keep_first + 1;
    credit = in.keep_first;
    for (int i = static_cast<int>(in.rungs.size()) - 1; i >= 0; --i) {
        const CovRung& r = in.rungs[i];
        if (!r.oldest_end || r.kind == CovKind::Episode) continue;
        const int t = (tgt[i] == 0) ? kInf : tgt[i];
        int used, n;
        if (r.kind == CovKind::Raw) {
            used   = std::min(t, credit);
            n      = std::max(0, t - credit);
            credit = std::max(0, credit - t);
        } else {  // Summary
            used = 0; n = t; credit = 0;
        }
        int labelled = 0;
        while (labelled < n && cursor <= N) {
            if (lab[cursor] != Unlabelled) break;   // stop at an already-labelled position
            lab[cursor] = (r.kind == CovKind::Raw) ? Raw : Summary;
            ++cursor;
            ++labelled;
        }
        claimed[i] = used + labelled;
    }

    // 3.4 — middle = unlabelled positions. With an Episode rung, an episode
    // is whole iff every one of its member positions is in the middle.
    bool has_episode_rung = false;
    for (const auto& r : in.rungs)
        if (r.kind == CovKind::Episode) { has_episode_rung = true; break; }

    std::map<int, std::vector<int>> members;   // episode_id -> member positions
    for (int p = 1; p <= N; ++p) {
        const int eid = in.turns[p - 1].episode_id;
        if (eid != 0) members[eid].push_back(p);
    }

    std::vector<CovUnit> episode_units;
    if (has_episode_rung) {
        for (const auto& [eid, pos] : members) {
            bool whole = true;
            for (int p : pos)
                if (lab[p] != Unlabelled) { whole = false; break; }
            if (!whole) continue;
            int lo = pos.front(), hi = pos.back();
            for (int p : pos) {
                lo = std::min(lo, p);
                hi = std::max(hi, p);
                lab[p] = EpisodeMember;
            }
            episode_units.push_back({CovKind::Episode, lo, hi, eid});
        }
    }
    // Every other middle position is labelled Summary.
    for (int p = 1; p <= N; ++p)
        if (lab[p] == Unlabelled) lab[p] = Summary;

    // 3.5 — fallback: a Summary-labelled position with no summary becomes Raw.
    for (int p = 1; p <= N; ++p)
        if (lab[p] == Summary && !in.turns[p - 1].has_summary) lab[p] = Raw;

    // 3.6 — units: one per Raw/Summary position, plus the Episode units.
    std::vector<CovUnit> units = episode_units;
    for (int p = 1; p <= N; ++p) {
        if (lab[p] == Raw)         units.push_back({CovKind::Raw, p, p, 0});
        else if (lab[p] == Summary) units.push_back({CovKind::Summary, p, p, 0});
    }
    std::sort(units.begin(), units.end(), [](const CovUnit& a, const CovUnit& b) {
        if (a.first_pos != b.first_pos) return a.first_pos < b.first_pos;
        return kind_rank(a.kind) < kind_rank(b.kind);
    });

    // 3.7 — cost.
    int cost = 0;
    for (const auto& u : units) {
        if (u.kind == CovKind::Raw)          cost += in.turns[u.first_pos - 1].raw_tokens;
        else if (u.kind == CovKind::Summary) cost += in.turns[u.first_pos - 1].summary_tokens;
        else {
            auto it = in.episode_tokens.find(u.episode_id);
            cost += (it != in.episode_tokens.end()) ? it->second : 0;
        }
    }
    return {std::move(units), cost, std::move(claimed)};
}

// Cost of one emitted unit (used by the post-plan removal steps 5.4/5.5).
int unit_cost(const CovInput& in, const CovUnit& u) {
    if (u.kind == CovKind::Raw)          return in.turns[u.first_pos - 1].raw_tokens;
    if (u.kind == CovKind::Summary)      return in.turns[u.first_pos - 1].summary_tokens;
    auto it = in.episode_tokens.find(u.episode_id);
    return (it != in.episode_tokens.end()) ? it->second : 0;
}

} // namespace

CovResult plan_coverage(const CovInput& in) {
    const int N = static_cast<int>(in.turns.size());
    CovResult empty;

    // Step 1 — the host keeps everything (or there are no turns).
    if (in.keep_first + in.keep_last >= N) return empty;

    const std::size_t R = in.rungs.size();
    std::vector<int> tgt(R, 0);
    std::vector<int> mn(R, 0);
    for (std::size_t i = 0; i < R; ++i) {
        const CovRung& r = in.rungs[i];
        tgt[i] = r.target;
        // Step 2 — clamp min to target when target > 0.
        mn[i] = (r.target > 0 && r.min > r.target) ? r.target : r.min;
    }

    // Step 4 — first plan; done if it already fits.
    PlanResult plan = plan_once(in, tgt);
    if (!in.budget || plan.cost <= *in.budget) {
        CovResult out;
        out.units  = std::move(plan.units);
        out.tokens = plan.cost;
        return out;
    }
    const int budget = *in.budget;

    // Step 5.1 — pin unlimited rungs to what the first plan claimed.
    for (std::size_t i = 0; i < R; ++i)
        if (in.rungs[i].kind != CovKind::Episode && in.rungs[i].target == 0)
            tgt[i] = plan.claimed[i];

    // Step 5.2 — shrink order: oldest-end rungs from the oldest (last listed)
    // inward, then newest-end rungs from the innermost (last listed) to the
    // newest (first listed). Furthest from now first.
    std::vector<std::size_t> order;
    for (int i = static_cast<int>(R) - 1; i >= 0; --i) {
        const CovRung& r = in.rungs[i];
        if (r.kind != CovKind::Episode && r.oldest_end) order.push_back(static_cast<std::size_t>(i));
    }
    for (int i = static_cast<int>(R) - 1; i >= 0; --i) {
        const CovRung& r = in.rungs[i];
        if (r.kind != CovKind::Episode && !r.oldest_end) order.push_back(static_cast<std::size_t>(i));
    }

    // Step 5.3 — rounds: in shrink order, decrement any rung still above its
    // min, re-plan, stop as soon as it fits; stop when a whole round changes
    // nothing.
    for (;;) {
        bool changed = false;
        for (std::size_t i : order) {
            if (tgt[i] <= mn[i]) continue;
            --tgt[i];
            changed = true;
            plan = plan_once(in, tgt);
            if (plan.cost <= budget) break;
        }
        if (plan.cost <= budget || !changed) break;
    }

    CovResult out;
    out.units  = std::move(plan.units);
    out.tokens = plan.cost;

    // Step 5.4 — still over: drop Episode units oldest first.
    if (out.tokens > budget) {
        for (;;) {
            int oldest = -1;
            for (std::size_t j = 0; j < out.units.size(); ++j) {
                if (out.units[j].kind != CovKind::Episode) continue;
                if (oldest < 0 || out.units[j].first_pos < out.units[oldest].first_pos)
                    oldest = static_cast<int>(j);
            }
            if (oldest < 0) break;
            out.tokens -= unit_cost(in, out.units[oldest]);
            out.units.erase(out.units.begin() + oldest);
            ++out.dropped_episodes;
            if (out.tokens <= budget) break;
        }
    }

    // Step 5.5 — still over: remove units from the oldest end (any kind).
    if (out.tokens > budget) {
        out.truncated = true;
        while (out.tokens > budget && !out.units.empty()) {
            std::size_t oldest = 0;
            for (std::size_t j = 1; j < out.units.size(); ++j)
                if (out.units[j].first_pos < out.units[oldest].first_pos)
                    oldest = j;
            out.tokens -= unit_cost(in, out.units[oldest]);
            out.units.erase(out.units.begin() + oldest);
        }
    }

    return out;
}

} // namespace ragger
