#pragma once

#include "core/csr_graph.hpp"
#include "core/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

namespace wiki::core {

struct PathFilter {
    bool exclude_disambiguation = false;
    bool exclude_list_pages = false;
    // When non-empty, only vertices with custom_allowed_mask[id] != 0 may be traversed.
    std::span<const std::uint8_t> custom_allowed_mask{};
};

struct ShortestPathResult {
    bool found = false;
    std::uint32_t distance = 0;
    std::vector<DocId> path;
    std::string reason;
};

[[nodiscard]] ShortestPathResult findShortestPath(
    const CsrGraph& graph, DocId start, DocId target, const PathFilter& filter = {});

// Reference unidirectional BFS used by tests to verify Bidirectional BFS equivalence.
[[nodiscard]] ShortestPathResult findShortestPathUnidirectional(
    const CsrGraph& graph, DocId start, DocId target, const PathFilter& filter = {});

struct HopLevelSummary {
    std::uint8_t depth = 0;
    std::uint32_t total_count = 0;
    std::vector<DocId> top_ranked;
};

struct HopWavefrontResult {
    DocId source = kInvalidDocId;
    // 0 = source, 1..10 = exact hop distance, 255 = unreachable or > 10 hops.
    std::vector<std::uint8_t> distances;
    std::array<HopLevelSummary, 10> levels{};
};

[[nodiscard]] HopWavefrontResult computeHopWavefront(
    const CsrGraph& graph, DocId source, std::size_t top_k_per_level = 200);

// Computes exact shortest directed hop distance from every vertex u to `target`
// via reverse BFS over inNeighbors(v), respecting `filter`.
// Distance is 0 for target, 1..254 for exact hops, and 255 for unreachable or >= 255 hops.
[[nodiscard]] std::vector<std::uint8_t> computeReverseDistances(
    const CsrGraph& graph, DocId target, const PathFilter& filter = {});

[[nodiscard]] std::vector<float> computePageRank(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    float damping = 0.85f,
    std::uint32_t iterations = 30);

struct CommunityResult {
    std::vector<std::uint16_t> community_ids;
    std::uint32_t community_count = 0;
    double modularity = 0.0;
};

// Deterministic Louvain + Leiden connectivity refinement over symmetrized edges.
[[nodiscard]] CommunityResult detectCommunities(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::uint32_t seed = 42u);

struct LayoutParams {
    std::uint32_t iterations = 150;
    std::uint32_t seed = 42u;
    float gravity = 0.08f;
    float scaling = 1.0f;
    float theta = 1.2f;
};

// Places LCC nodes via Barnes-Hut ForceAtlas2 and places DeadEndOrphan / isolated
// OrphanGroup components on an outer ring gallery so islands never collapse the LCC.
[[nodiscard]] std::vector<Vec2f> computeGlobalLayout(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::span<const NodeMeta> meta,
    const LayoutParams& params = {});

struct RacePairConfig {
    std::uint64_t seed = 1u;
    std::uint32_t min_par = 3;
    std::uint32_t max_par = 7;
    std::uint32_t min_in_degree = 5;
    std::uint32_t min_out_degree = 3;
    std::uint32_t max_attempts = 256;
    // Optional recognizability/playability shaping (1.0f = uniform over all eligible nodes).
    // When < 1.0f, start and target pools are ranked by prominence and restricted to the
    // top fraction (with an adaptive minimum pool floor so small graphs still succeed).
    float start_top_fraction = 1.0f;
    float target_top_fraction = 1.0f;
    // Preferred higher degree floors applied only when enough candidates satisfy them.
    std::uint32_t preferred_start_out_degree = 0;
    std::uint32_t preferred_target_in_degree = 0;
    // Avoid pure numeric year/decade titles (e.g. "1994", "1990s") when alternatives exist.
    bool avoid_numeric_titles = false;
};

struct RacePairResult {
    DocId start = kInvalidDocId;
    DocId target = kInvalidDocId;
    ShortestPathResult optimal_path;
};

[[nodiscard]] std::expected<RacePairResult, std::string> generateRacePair(
    const CsrGraph& graph, const RacePairConfig& config = {});

}  // namespace wiki::core
