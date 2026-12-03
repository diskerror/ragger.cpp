/**
 * X66 — coverage planner tests (pure arithmetic; no DB, no backend).
 *
 * One test function per expected-value case from the step doc
 * (compaction-coverage-2026-12-02-STEPS.md §X66). Helpers are prefixed
 * x66_ per the suite rule; assertions use CHECK(), never assert().
 *
 * Notation: rN = raw at position N, sN = summary at N, eA-B = episode
 * spanning positions A..B.
 */
#include "check.h"
#include "coverage.h"

#include <print>
#include <string>
#include <vector>

using ragger::CovInput;
using ragger::CovKind;
using ragger::CovResult;
using ragger::CovRung;
using ragger::CovTurn;
using ragger::CovUnit;

// -----------------------------------------------------------------------
// Fixtures and helpers
// -----------------------------------------------------------------------

static CovTurn x66_turn(bool has_summary, int episode_id,
                        int raw_tokens, int summary_tokens) {
    CovTurn t;
    t.has_summary    = has_summary;
    t.episode_id     = episode_id;
    t.raw_tokens     = raw_tokens;
    t.summary_tokens = summary_tokens;
    return t;
}

static CovRung x66_rung(CovKind kind, int target, int min, bool oldest_end = false) {
    CovRung r;
    r.kind      = kind;
    r.target    = target;
    r.min       = min;
    r.oldest_end = oldest_end;
    return r;
}

// Six: N=6, every turn has a summary, episodes {1,2}=1 {3,4}=2 {5,6}=3,
// each 50 tokens; rungs = [Episode]. raw 100, summary 20 per turn.
static CovInput x66_six() {
    CovInput in;
    const int ep[7] = {0, 1, 1, 2, 2, 3, 3};   // index 1..6
    for (int p = 1; p <= 6; ++p)
        in.turns.push_back(x66_turn(true, ep[p], 100, 20));
    in.episode_tokens = {{1, 50}, {2, 50}, {3, 50}};
    in.rungs = { x66_rung(CovKind::Episode, 0, 0) };
    return in;
}

// Twenty: N=20, every turn has a summary, episodes {1-4}=1 {5-8}=2
// {9-12}=3 {13-16}=4 (50 tokens each), turns 17-20 summarized but in no
// episode; raw 100, summary 20 per turn.
static CovInput x66_twenty() {
    CovInput in;
    for (int p = 1; p <= 20; ++p) {
        int eid = 0;
        if (p <= 4) eid = 1;
        else if (p <= 8) eid = 2;
        else if (p <= 12) eid = 3;
        else if (p <= 16) eid = 4;
        in.turns.push_back(x66_turn(true, eid, 100, 20));
    }
    in.episode_tokens = {{1, 50}, {2, 50}, {3, 50}, {4, 50}};
    return in;
}

// Ladder = [Raw 4 min 2, Summary 3 min 1, Episode, Raw 2 min 1 oldest].
static std::vector<CovRung> x66_ladder() {
    return { x66_rung(CovKind::Raw, 4, 2),
             x66_rung(CovKind::Summary, 3, 1),
             x66_rung(CovKind::Episode, 0, 0),
             x66_rung(CovKind::Raw, 2, 1, /*oldest_end=*/true) };
}

// Render units in the doc's notation.
static std::string x66_fmt(const std::vector<CovUnit>& units) {
    std::string s;
    for (const auto& u : units) {
        if (!s.empty()) s += ' ';
        switch (u.kind) {
            case CovKind::Raw:     s += "r" + std::to_string(u.first_pos); break;
            case CovKind::Summary: s += "s" + std::to_string(u.first_pos); break;
            case CovKind::Episode:
                s += "e" + std::to_string(u.first_pos) + "-" + std::to_string(u.last_pos);
                break;
        }
    }
    return s;
}

static void x66_expect(const CovResult& got, const std::string& units,
                       int tokens, int dropped, bool truncated) {
    CHECK(x66_fmt(got.units) == units);
    CHECK(got.tokens == tokens);
    CHECK(got.dropped_episodes == dropped);
    CHECK(got.truncated == truncated);
}

// -----------------------------------------------------------------------
// C1..C5 — Six fixture, Episode-only rung.
// -----------------------------------------------------------------------

static void x66_c1() {   // keep 2/2 → e3-4
    CovInput in = x66_six();
    in.keep_first = 2; in.keep_last = 2;
    x66_expect(ragger::plan_coverage(in), "e3-4", 50, 0, false);
    std::println("x66_c1 OK");
}

static void x66_c2() {   // keep 1/1 → s2 e3-4 s5 (host 1,6; {1,2},{5,6} cut)
    CovInput in = x66_six();
    in.keep_first = 1; in.keep_last = 1;
    x66_expect(ragger::plan_coverage(in), "s2 e3-4 s5", 90, 0, false);
    std::println("x66_c2 OK");
}

static void x66_c3() {   // keep 1/3 → s2 s3 ({3,4} cut by 4)
    CovInput in = x66_six();
    in.keep_first = 1; in.keep_last = 3;
    x66_expect(ragger::plan_coverage(in), "s2 s3", 40, 0, false);
    std::println("x66_c3 OK");
}

static void x66_c4() {   // keep 3/3 → empty (3+3 >= 6)
    CovInput in = x66_six();
    in.keep_first = 3; in.keep_last = 3;
    x66_expect(ragger::plan_coverage(in), "", 0, 0, false);
    std::println("x66_c4 OK");
}

static void x66_c5() {   // keep 0/0 → all three episodes whole
    CovInput in = x66_six();
    x66_expect(ragger::plan_coverage(in), "e1-2 e3-4 e5-6", 150, 0, false);
    std::println("x66_c5 OK");
}

// -----------------------------------------------------------------------
// C6..C9 — Twenty fixture, Ladder rungs.
// -----------------------------------------------------------------------

static void x66_c6() {   // keep 0/0
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    x66_expect(ragger::plan_coverage(in),
               "r1 r2 s3 s4 e5-8 e9-12 s13 s14 s15 s16 r17 r18 r19 r20",
               820, 0, false);
    std::println("x66_c6 OK");
}

static void x66_c7() {   // keep 2/4 — host satisfies both raw rungs
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.keep_first = 2; in.keep_last = 4;
    x66_expect(ragger::plan_coverage(in),
               "s3 s4 e5-8 e9-12 s13 s14 s15 s16", 220, 0, false);
    std::println("x66_c7 OK");
}

static void x66_c8() {   // keep 0/6 — host 6 exceed raw rung by 2
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.keep_last = 6;
    x66_expect(ragger::plan_coverage(in),
               "r1 r2 s3 s4 e5-8 s9 s10 s11 s12 s13 s14", 410, 0, false);
    std::println("x66_c8 OK");
}

static void x66_c9() {   // keep 0/2
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.keep_last = 2;
    x66_expect(ragger::plan_coverage(in),
               "r1 r2 s3 s4 e5-8 e9-12 s13 s14 s15 s16 r17 r18", 620, 0, false);
    std::println("x66_c9 OK");
}

// -----------------------------------------------------------------------
// C10 — turns 6 and 15 have NO summary (so no episode id).
// -----------------------------------------------------------------------

static void x66_c10() {
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.turns[5]  = x66_turn(false, 0, 100, 20);   // position 6
    in.turns[14] = x66_turn(false, 0, 100, 20);   // position 15
    x66_expect(ragger::plan_coverage(in),
               "r1 r2 s3 s4 e5-8 r6 e9-12 s13 s14 r15 s16 r17 r18 r19 r20",
               1000, 0, false);
    std::println("x66_c10 OK");
}

// -----------------------------------------------------------------------
// C11a..C11i — C6 + budgets (shrink / drop episodes / truncate).
// -----------------------------------------------------------------------

static void x66_c11() {
    auto base = [] {
        CovInput in = x66_twenty();
        in.rungs = x66_ladder();
        return in;
    };
    { CovInput in = base(); in.budget = 820;
      x66_expect(ragger::plan_coverage(in),
                 "r1 r2 s3 s4 e5-8 e9-12 s13 s14 s15 s16 r17 r18 r19 r20",
                 820, 0, false); }
    { CovInput in = base(); in.budget = 819;
      x66_expect(ragger::plan_coverage(in),
                 "r1 s2 s3 s4 e5-8 e9-12 s13 s14 s15 s16 r17 r18 r19 r20",
                 740, 0, false); }
    { CovInput in = base(); in.budget = 700;
      x66_expect(ragger::plan_coverage(in),
                 "r1 s2 s3 s4 e5-8 e9-12 s13 s14 s15 s16 s17 r18 r19 r20",
                 660, 0, false); }
    { CovInput in = base(); in.budget = 600;
      x66_expect(ragger::plan_coverage(in),
                 "r1 s2 s3 s4 e5-8 e9-12 e13-16 s17 s18 r19 r20",
                 550, 0, false); }
    { CovInput in = base(); in.budget = 500;
      x66_expect(ragger::plan_coverage(in),
                 "r1 s2 s3 s4 e9-12 e13-16 s17 s18 r19 r20",
                 500, 1, false); }
    { CovInput in = base(); in.budget = 400;
      x66_expect(ragger::plan_coverage(in),
                 "r1 s2 s3 s4 s17 s18 r19 r20", 400, 3, false); }
    { CovInput in = base(); in.budget = 300;
      x66_expect(ragger::plan_coverage(in),
                 "s2 s3 s4 s17 s18 r19 r20", 300, 3, true); }
    { CovInput in = base(); in.budget = 150;
      x66_expect(ragger::plan_coverage(in), "r20", 100, 3, true); }
    { CovInput in = base(); in.budget = 0;
      x66_expect(ragger::plan_coverage(in), "", 0, 3, true); }
    std::println("x66_c11 OK (a..i)");
}

// -----------------------------------------------------------------------
// C12/C13 — unlimited rungs.
// -----------------------------------------------------------------------

static void x66_c12() {   // [Raw 0] keep 0/0 → 20 raw
    CovInput in = x66_twenty();
    in.rungs = { x66_rung(CovKind::Raw, 0, 0) };
    std::string expect;
    for (int p = 1; p <= 20; ++p) { if (p > 1) expect += ' '; expect += "r" + std::to_string(p); }
    x66_expect(ragger::plan_coverage(in), expect, 2000, 0, false);
    std::println("x66_c12 OK");
}

static void x66_c13() {   // [Raw 2, Summary 0] keep 0/0 → s1..s18 r19 r20
    CovInput in = x66_twenty();
    in.rungs = { x66_rung(CovKind::Raw, 2, 0), x66_rung(CovKind::Summary, 0, 0) };
    std::string expect;
    for (int p = 1; p <= 18; ++p) expect += "s" + std::to_string(p) + ' ';
    expect += "r19 r20";
    x66_expect(ragger::plan_coverage(in), expect, 560, 0, false);
    std::println("x66_c13 OK");
}

// -----------------------------------------------------------------------
// C14/C15 — host covers everything.
// -----------------------------------------------------------------------

static void x66_c14() {
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.keep_first = 10; in.keep_last = 10;
    x66_expect(ragger::plan_coverage(in), "", 0, 0, false);
    std::println("x66_c14 OK");
}

static void x66_c15() {
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.keep_first = 12; in.keep_last = 9;
    x66_expect(ragger::plan_coverage(in), "", 0, 0, false);
    std::println("x66_c15 OK");
}

// -----------------------------------------------------------------------
// C16 — [Raw 0, Episode] keep 0/3 → r1..r17.
// -----------------------------------------------------------------------

static void x66_c16() {
    CovInput in = x66_twenty();
    in.rungs = { x66_rung(CovKind::Raw, 0, 0), x66_rung(CovKind::Episode, 0, 0) };
    in.keep_last = 3;
    std::string expect;
    for (int p = 1; p <= 17; ++p) { if (p > 1) expect += ' '; expect += "r" + std::to_string(p); }
    x66_expect(ragger::plan_coverage(in), expect, 1700, 0, false);
    std::println("x66_c16 OK");
}

// -----------------------------------------------------------------------
// C17 — Ladder keep 1/1 budget 500.
// -----------------------------------------------------------------------

static void x66_c17() {
    CovInput in = x66_twenty();
    in.rungs = x66_ladder();
    in.keep_first = 1; in.keep_last = 1;
    in.budget = 500;
    x66_expect(ragger::plan_coverage(in),
               "s2 s3 s4 e5-8 e9-12 s13 s14 s15 s16 s17 r18 r19", 460, 0, false);
    std::println("x66_c17 OK");
}

// -----------------------------------------------------------------------
// C18 — [Raw 0 min 2, Episode] keep 0/3 budget 1000.
// -----------------------------------------------------------------------

static void x66_c18() {
    CovInput in = x66_twenty();
    in.rungs = { x66_rung(CovKind::Raw, 0, 2), x66_rung(CovKind::Episode, 0, 0) };
    in.keep_last = 3;
    in.budget = 1000;
    std::string expect = "e1-4 e5-8";
    for (int p = 9; p <= 17; ++p) expect += " r" + std::to_string(p);
    x66_expect(ragger::plan_coverage(in), expect, 1000, 0, false);
    std::println("x66_c18 OK");
}

// -----------------------------------------------------------------------
// C19 — [Raw 5 min 9, Episode] keep 0/0 (min clamps to 5).
// -----------------------------------------------------------------------

static void x66_c19() {
    CovInput in = x66_twenty();
    in.rungs = { x66_rung(CovKind::Raw, 5, 9), x66_rung(CovKind::Episode, 0, 0) };
    x66_expect(ragger::plan_coverage(in),
               "e1-4 e5-8 e9-12 s13 s14 s15 r16 r17 r18 r19 r20", 710, 0, false);
    std::println("x66_c19 OK");
}

// -----------------------------------------------------------------------
// C20 — N=0.
// -----------------------------------------------------------------------

static void x66_c20() {
    CovInput in;
    in.rungs = x66_ladder();
    x66_expect(ragger::plan_coverage(in), "", 0, 0, false);
    std::println("x66_c20 OK");
}

// -----------------------------------------------------------------------
// C21 — determinism: C17 twice gives identical results.
// -----------------------------------------------------------------------

static void x66_c21() {
    auto make = [] {
        CovInput in = x66_twenty();
        in.rungs = x66_ladder();
        in.keep_first = 1; in.keep_last = 1;
        in.budget = 500;
        return in;
    };
    const CovResult a = ragger::plan_coverage(make());
    const CovResult b = ragger::plan_coverage(make());
    CHECK(a.units.size() == b.units.size());
    for (std::size_t i = 0; i < a.units.size(); ++i) {
        CHECK(a.units[i].kind == b.units[i].kind);
        CHECK(a.units[i].first_pos == b.units[i].first_pos);
        CHECK(a.units[i].last_pos == b.units[i].last_pos);
        CHECK(a.units[i].episode_id == b.units[i].episode_id);
    }
    CHECK(a.tokens == b.tokens);
    CHECK(a.dropped_episodes == b.dropped_episodes);
    CHECK(a.truncated == b.truncated);
    std::println("x66_c21 OK (deterministic)");
}

int main() {
    std::println("test_coverage:");
    x66_c1();
    x66_c2();
    x66_c3();
    x66_c4();
    x66_c5();
    x66_c6();
    x66_c7();
    x66_c8();
    x66_c9();
    x66_c10();
    x66_c11();
    x66_c12();
    x66_c13();
    x66_c14();
    x66_c15();
    x66_c16();
    x66_c17();
    x66_c18();
    x66_c19();
    x66_c20();
    x66_c21();
    std::println("test_coverage: all OK");
    return 0;
}
