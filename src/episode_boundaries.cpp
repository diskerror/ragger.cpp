/**
 * episode_boundaries.cpp — see episode_boundaries.h. Two independent cut
 * signals: the idle gap that ends a sitting, and the similarity drop that
 * marks a change of subject.
 */
#include "episode_boundaries.h"

#include <algorithm>
#include <cmath>

namespace ragger {

namespace {

/// Cosine similarity between two float vectors of equal length.
/// Returns 0 if either vector has zero magnitude.
float cosine_similarity(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) return 0.0f;
    float dot = 0.0f, ma = 0.0f, mb = 0.0f;
    for (size_t i = 0; i < a.size(); ++i) {
        dot += a[i] * b[i];
        ma  += a[i] * a[i];
        mb  += b[i] * b[i];
    }
    float denom = std::sqrt(ma) * std::sqrt(mb);
    return (denom > 0.0f) ? dot / denom : 0.0f;
}

} // namespace

std::vector<size_t> find_episode_boundaries(const std::vector<EpisodeCandidateTurn>& candidates,
                                            const EpisodeBoundaryParams& p) {
    std::vector<size_t> boundary_indices;
    if (candidates.empty()) return boundary_indices;
    boundary_indices.push_back(0);

    for (size_t i = 1; i < candidates.size(); ++i) {
        const auto& prev = candidates[i - 1];
        const auto& curr = candidates[i];

        float turn_sim = cosine_similarity(curr.turn_embedding, prev.turn_embedding);
        float summ_sim = cosine_similarity(curr.summary_embedding, prev.summary_embedding);
        float avg_sim  = (turn_sim + summ_sim) / 2.0f;

        // X32: the gap runs from the END of the previous turn to the START
        // of the current one (an assistant reply can take a long time; the
        // idle time between exchanges is what matters). begin(curr) falls
        // back to curr.epoch when started_epoch is unknown (0), and the gap
        // is clamped at 0.
        const int64_t begin_curr = curr.started_epoch > 0 ? curr.started_epoch : curr.epoch;
        int64_t gap_seconds = begin_curr - prev.epoch;
        if (gap_seconds < 0) gap_seconds = 0;
        float gap_minutes = static_cast<float>(gap_seconds) / 60.0f;

        // Two independent signals: a long enough idle gap ends the sitting,
        // and low enough similarity marks a change of subject. Either cuts.
        const bool new_sitting  = p.idle_minutes > 0.0f && gap_minutes >= p.idle_minutes;
        const bool new_subject  = avg_sim <= p.threshold;

        if (new_sitting || new_subject)
            boundary_indices.push_back(i);
    }
    return boundary_indices;
}

} // namespace ragger
