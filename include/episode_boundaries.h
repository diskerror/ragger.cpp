/**
 * episode_boundaries.h — pure episode-cut decision (PHASE6 7).
 *
 * Extracted from SummarizerService::handle_episode_close so the algorithm
 * can be unit-tested without a DB or an inference server.
 */
#pragma once

#include "storage_types.h"

#include <cstddef>
#include <vector>

namespace ragger {

/// Boundary parameters (from config: episode_threshold,
/// episode_idle_minutes).
struct EpisodeBoundaryParams {
    float threshold;      ///< fixed similarity threshold; boundary when avg <= this
    float idle_minutes;   ///< idle gap that ends a sitting; <= 0 disables the gap rule
};

/// Indices at which a new episode starts. Empty input -> empty. Otherwise
/// index 0 is always present. For i >= 1 a boundary is recorded when EITHER
/// rule fires:
///   - the idle gap reaches idle_minutes (a new sitting), or
///   - the average of the turn-embedding and summary-embedding cosines vs
///     candidate i-1 is <= threshold (a change of subject, note `<=`).
/// idle_minutes <= 0 disables the gap rule, leaving similarity alone.
/// The gap (X32) is begin(curr) - prev.epoch, where begin(curr) is
/// curr.started_epoch when known (> 0) and curr.epoch otherwise; the result
/// is clamped at 0 (a started_on before the previous turn's end adds no idle
/// time).
///
/// 0.17.1.1 retired the sliding threshold (base/cap/step/step_minutes): idle
/// time now cuts outright instead of nudging the similarity bar. Measured
/// adjacent-pair similarity is unimodal, so there is no valley for a scaled
/// threshold to find, and the two signals are clearer kept independent.
std::vector<size_t> find_episode_boundaries(const std::vector<EpisodeCandidateTurn>& c,
                                            const EpisodeBoundaryParams& p);

} // namespace ragger
