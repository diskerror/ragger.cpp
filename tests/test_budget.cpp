/**
 * X36 — budget allocator tests (pure arithmetic; no DB, no backend).
 *
 * One test function per expected-value case from the step doc
 * (recipe-ingredients-2026-11-27-STEPS.md §X36). Helpers are prefixed
 * x36_ per the suite rule; assertions use CHECK(), never assert().
 */
#include "budget.h"
#include "check.h"

#include <cstddef>
#include <print>
#include <vector>

using ragger::BudgetRequest;
using ragger::BudgetShare;

// -----------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------

static BudgetRequest x36_req(float w, int mn, int mx, int pri,
                             bool can_degrade = false) {
    BudgetRequest r;
    r.weight      = w;
    r.min_tokens  = mn;
    r.max_tokens  = mx;
    r.priority    = pri;
    r.can_degrade = can_degrade;
    return r;
}

// The three Case-A ingredients from the step doc, in order A, B, C.
// A: weight 3, min 200, no ceiling, priority 3.
// B: weight 2, min 100, ceiling 200, priority 7.
// C: weight 1, min 100, no ceiling, priority 9.
static std::vector<BudgetRequest> x36_abc(bool c_can_degrade = false) {
    return { x36_req(3, 200, 0, 3),
             x36_req(2, 100, 200, 7),
             x36_req(1, 100, 0, 9, c_can_degrade) };
}

static void x36_expect_kept(const BudgetShare& s, int tokens) {
    CHECK(!s.dropped);
    CHECK(s.tokens == tokens);
}

static void x36_expect_dropped(const BudgetShare& s) {
    CHECK(s.dropped);
    CHECK(s.tokens == 0);
    CHECK(!s.degraded);
}

// -----------------------------------------------------------------------
// Case A — budget 1000: B clamps to its ceiling, freed share splits 3:1.
// -----------------------------------------------------------------------

static void x36_case_a() {
    const auto got = ragger::allocate_budget(1000, x36_abc());
    CHECK(got.size() == 3);
    x36_expect_kept(got[0], 600);   // A
    x36_expect_kept(got[1], 200);   // B (clamped at ceiling)
    x36_expect_kept(got[2], 200);   // C
    CHECK(!got[0].degraded && !got[1].degraded && !got[2].degraded);
    CHECK(got[0].tokens + got[1].tokens + got[2].tokens == 1000);
    std::println("x36_case_a OK (600/200/200)");
}

// -----------------------------------------------------------------------
// Case B — budget 500: C is under its floor and cannot degrade → dropped;
// A and B split the whole budget 3:2.
// -----------------------------------------------------------------------

static void x36_case_b() {
    const auto got = ragger::allocate_budget(500, x36_abc());
    CHECK(got.size() == 3);
    x36_expect_kept(got[0], 300);   // A
    x36_expect_kept(got[1], 200);   // B (exactly its ceiling, no further clamp)
    x36_expect_dropped(got[2]);     // C
    CHECK(got[0].tokens + got[1].tokens == 500);
    std::println("x36_case_b OK (300/200/dropped)");
}

// -----------------------------------------------------------------------
// Case C — budget 500, C can degrade: C is fixed at its floor (100,
// degraded), the remaining 400 splits 3:2 → A 240, B 160.
// -----------------------------------------------------------------------

static void x36_case_c() {
    const auto got = ragger::allocate_budget(500, x36_abc(/*c_can_degrade=*/true));
    CHECK(got.size() == 3);
    x36_expect_kept(got[0], 240);   // A
    x36_expect_kept(got[1], 160);   // B
    x36_expect_kept(got[2], 100);   // C fixed at its floor
    CHECK(got[2].degraded);
    CHECK(!got[0].degraded && !got[1].degraded);
    CHECK(got[0].tokens + got[1].tokens + got[2].tokens == 500);
    std::println("x36_case_c OK (240/160/100-degraded)");
}

// -----------------------------------------------------------------------
// Case D — budget 300: floors total 400 > budget, so the lowest-priority
// survivor (A, priority 3) is dropped; B and C split 300 by weights 2:1.
// -----------------------------------------------------------------------

static void x36_case_d() {
    const auto got = ragger::allocate_budget(300, x36_abc());
    CHECK(got.size() == 3);
    x36_expect_dropped(got[0]);     // A (lowest priority)
    x36_expect_kept(got[1], 200);   // B (exactly its ceiling)
    x36_expect_kept(got[2], 100);   // C
    CHECK(got[1].tokens + got[2].tokens == 300);
    std::println("x36_case_d OK (dropped/200/100)");
}

// -----------------------------------------------------------------------
// Case E — degenerate inputs.
// -----------------------------------------------------------------------

static void x36_case_e() {
    // budget 0 with one request → dropped.
    const auto zero = ragger::allocate_budget(0, { x36_req(1, 0, 0, 5) });
    CHECK(zero.size() == 1);
    x36_expect_dropped(zero[0]);

    // empty request list → empty vector.
    const auto none = ragger::allocate_budget(1000, {});
    CHECK(none.empty());

    // a single request with weight 0 and no siblings gets the whole budget
    // (step 3's all-weights-zero rule).
    const auto solo = ragger::allocate_budget(1000, { x36_req(0, 0, 0, 5) });
    CHECK(solo.size() == 1);
    x36_expect_kept(solo[0], 1000);

    // three requests all weight 0 → 333/333/333 truncated, remainder of 1
    // to the greatest weight — all tie, so the lowest index → 334/333/333.
    const auto trio = ragger::allocate_budget(1000,
        { x36_req(0, 0, 0, 5), x36_req(0, 0, 0, 5), x36_req(0, 0, 0, 5) });
    CHECK(trio.size() == 3);
    x36_expect_kept(trio[0], 334);
    x36_expect_kept(trio[1], 333);
    x36_expect_kept(trio[2], 333);
    std::println("x36_case_e OK (degenerate inputs)");
}

// -----------------------------------------------------------------------
// Case F — determinism: same inputs twice give element-wise equal output;
// a permuted input order gives each ingredient its own number.
// -----------------------------------------------------------------------

static void x36_case_f() {
    const auto run1 = ragger::allocate_budget(1000, x36_abc());
    const auto run2 = ragger::allocate_budget(1000, x36_abc());
    CHECK(run1.size() == run2.size());
    for (std::size_t i = 0; i < run1.size(); ++i) {
        CHECK(run1[i].tokens == run2[i].tokens);
        CHECK(run1[i].dropped == run2[i].dropped);
        CHECK(run1[i].degraded == run2[i].degraded);
    }
    // Same ingredients, order C, A, B: each still gets its own number.
    const std::vector<BudgetRequest> perm = { x36_req(1, 100, 0, 9),
                                              x36_req(3, 200, 0, 3),
                                              x36_req(2, 100, 200, 7) };
    const auto got = ragger::allocate_budget(1000, perm);
    CHECK(got.size() == 3);
    x36_expect_kept(got[0], 200);   // C
    x36_expect_kept(got[1], 600);   // A
    x36_expect_kept(got[2], 200);   // B
    std::println("x36_case_f OK (deterministic, order-independent)");
}

int main() {
    std::println("test_budget:");
    x36_case_a();
    x36_case_b();
    x36_case_c();
    x36_case_d();
    x36_case_e();
    x36_case_f();
    std::println("test_budget: all OK");
    return 0;
}
