#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/structural_classifier.hpp"
#include "core/title_index.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

[[nodiscard]] std::uint64_t nextRng(std::uint64_t& state) noexcept {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30u)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27u)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31u);
}

struct OwnedGraph {
    wiki::core::CsrBuildResult csr;
    std::vector<wiki::core::NodeMeta> meta;
    std::vector<std::uint32_t> title_offsets;
    std::vector<char> title_blob;
    std::vector<wiki::core::DocId> sorted_order;
    std::vector<std::byte> serialized;
    wiki::core::GraphView view{};
    wiki::core::CsrGraph graph{};
};

OwnedGraph finalizeGraph(
    wiki::core::CsrBuilder& builder,
    std::vector<wiki::core::NodeMeta> custom_meta = {}) {
    OwnedGraph out{};
    out.csr = builder.build();
    const std::uint32_t n = out.csr.node_count;

    const auto cls = wiki::core::classifyGraphStructure(
        n, out.csr.out_row_ptr, out.csr.out_col_idx,
        out.csr.in_row_ptr, out.csr.in_col_idx, out.csr.had_raw_links);
    const auto pr = wiki::core::computePageRank(
        n, out.csr.out_row_ptr, out.csr.out_col_idx);

    out.meta = std::move(custom_meta);
    out.meta.resize(n);
    for (wiki::core::DocId i = 0; i < n; ++i) {
        out.meta[i].out_degree = out.csr.out_row_ptr[i + 1u] - out.csr.out_row_ptr[i];
        out.meta[i].in_degree = out.csr.in_row_ptr[i + 1u] - out.csr.in_row_ptr[i];
        out.meta[i].pagerank_score = pr[i];
        out.meta[i].structural_class = static_cast<std::uint8_t>(cls.classes[i]);
        if (cls.in_lcc[i] != 0u) {
            out.meta[i].flags |= wiki::core::NodeFlags::kInLargestComponent;
        }
        if (out.csr.had_raw_links[i] != 0u) {
            out.meta[i].flags |= wiki::core::NodeFlags::kHadRawLinks;
        }
    }

    out.title_offsets.push_back(0u);
    for (wiki::core::DocId i = 0; i < n; ++i) {
        const std::string t = "Article_" + std::to_string(i);
        out.title_blob.insert(out.title_blob.end(), t.begin(), t.end());
        out.title_offsets.push_back(static_cast<std::uint32_t>(out.title_blob.size()));
    }
    out.sorted_order = wiki::core::buildSortedTitleOrder(n, out.title_offsets, out.title_blob);

    const wiki::core::GraphWriteInput input{
        .node_count = out.csr.node_count,
        .edge_count = out.csr.edge_count,
        .out_row_ptr = out.csr.out_row_ptr,
        .out_col_idx = out.csr.out_col_idx,
        .in_row_ptr = out.csr.in_row_ptr,
        .in_col_idx = out.csr.in_col_idx,
        .node_meta = out.meta,
        .title_offsets = out.title_offsets,
        .title_blob = out.title_blob,
        .sorted_title_order = out.sorted_order,
    };
    auto bytes = wiki::core::serializeGraph(input);
    REQUIRE(bytes.has_value());
    out.serialized = std::move(*bytes);
    auto v = wiki::core::validateAndBindGraph(out.serialized);
    REQUIRE(v.has_value());
    out.view = *v;
    out.graph = wiki::core::CsrGraph(out.view);
    return out;
}

}  // namespace

TEST_CASE("Bidirectional BFS matches Unidirectional BFS across 50 seeded random graphs",
          "[core][algorithms][bfs]") {
    std::uint64_t rng = 987654321ULL;

    for (int trial = 0; trial < 50; ++trial) {
        const std::uint32_t n = 18u + static_cast<std::uint32_t>(nextRng(rng) % 70u);
        const std::uint32_t avg_deg = 1u + static_cast<std::uint32_t>(nextRng(rng) % 5u);
        wiki::core::CsrBuilder builder(n);

        for (std::uint32_t e = 0; e < n * avg_deg; ++e) {
            const auto u = static_cast<wiki::core::DocId>(nextRng(rng) % n);
            const auto v = static_cast<wiki::core::DocId>(nextRng(rng) % n);
            builder.addRawEdge(u, v);
        }

        std::vector<wiki::core::NodeMeta> flags_meta(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::uint64_t r = nextRng(rng) % 10u;
            if (r == 0u) {
                flags_meta[i].flags |= wiki::core::NodeFlags::kDisambiguation;
            } else if (r == 1u) {
                flags_meta[i].flags |= wiki::core::NodeFlags::kListPage;
            }
        }
        const OwnedGraph og = finalizeGraph(builder, std::move(flags_meta));

        std::vector<std::uint8_t> custom_mask(n, 1u);
        custom_mask[n / 2u] = 0u;

        for (int q = 0; q < 10; ++q) {
            const auto s = static_cast<wiki::core::DocId>(nextRng(rng) % n);
            const auto t = static_cast<wiki::core::DocId>(nextRng(rng) % n);

            wiki::core::PathFilter filter{};
            if (q % 3 == 1) {
                filter.exclude_disambiguation = true;
            } else if (q % 3 == 2) {
                filter.exclude_list_pages = true;
                filter.custom_allowed_mask = custom_mask;
            }

            const auto bi = wiki::core::findShortestPath(og.graph, s, t, filter);
            const auto uni = wiki::core::findShortestPathUnidirectional(og.graph, s, t, filter);

            REQUIRE(bi.found == uni.found);
            REQUIRE(bi.distance == uni.distance);
            if (bi.found) {
                REQUIRE(bi.path.size() == bi.distance + 1u);
                REQUIRE(bi.path.front() == s);
                REQUIRE(bi.path.back() == t);
                for (std::size_t i = 0; i + 1u < bi.path.size(); ++i) {
                    CHECK(og.graph.hasEdge(bi.path[i], bi.path[i + 1u]));
                }
                for (const auto node : bi.path) {
                    if (filter.exclude_disambiguation) {
                        CHECK_FALSE(og.graph.meta(node).isDisambiguation());
                    }
                    if (filter.exclude_list_pages) {
                        CHECK_FALSE(og.graph.meta(node).isListPage());
                    }
                    if (!filter.custom_allowed_mask.empty()) {
                        CHECK(filter.custom_allowed_mask[node] != 0u);
                    }
                }
            } else {
                CHECK_FALSE(bi.reason.empty());
            }
        }
    }
}

TEST_CASE("findShortestPath explains structural reasons for unreachable targets",
          "[core][algorithms][bfs]") {
    // 0 -> 1 (DeadEnd), 2 -> 3 (Orphan 2), 4 <-> 5 (OrphanGroup)
    wiki::core::CsrBuilder builder(6u);
    builder.addRawEdge(0, 1);
    builder.addRawEdge(2, 3);
    builder.addRawEdge(4, 5);
    builder.addRawEdge(5, 4);
    const OwnedGraph og = finalizeGraph(builder);

    const auto dead_start = wiki::core::findShortestPath(og.graph, 1, 0);
    CHECK_FALSE(dead_start.found);
    CHECK(dead_start.reason.find("0 outgoing links") != std::string::npos);

    const auto orphan_target = wiki::core::findShortestPath(og.graph, 0, 2);
    CHECK_FALSE(orphan_target.found);
    CHECK(orphan_target.reason.find("0 incoming links") != std::string::npos);

    const auto group_target = wiki::core::findShortestPath(og.graph, 0, 4);
    CHECK_FALSE(group_target.found);
    CHECK(group_target.reason.find("OrphanGroup") != std::string::npos);
}

TEST_CASE("computeHopWavefront tracks 1..10 hops, 255 beyond 10, and top-K ranking",
          "[core][algorithms][wavefront]") {
    // Chain 0 -> 1 -> ... -> 12 (13 nodes) + extra hop-1 neighbors 13, 14 from 0
    // Node 15 is isolated (unreachable = 255).
    wiki::core::CsrBuilder builder(16u);
    for (wiki::core::DocId i = 0; i < 12u; ++i) {
        builder.addRawEdge(i, i + 1u);
    }
    builder.addRawEdge(0, 13);
    builder.addRawEdge(0, 14);
    // Give node 14 higher in-degree by adding incoming link from 13 -> 14 and 2 -> 14
    builder.addRawEdge(13, 14);
    builder.addRawEdge(2, 14);
    // Give node 13 higher in-degree than node 1 via 3 -> 13
    builder.addRawEdge(3, 13);

    const OwnedGraph og = finalizeGraph(builder);
    const auto wf = wiki::core::computeHopWavefront(og.graph, 0u, 2u);

    REQUIRE(wf.source == 0u);
    REQUIRE(wf.distances.size() == 16u);
    CHECK(wf.distances[0] == 0u);
    CHECK(wf.distances[1] == 1u);
    CHECK(wf.distances[13] == 1u);
    CHECK(wf.distances[14] == 1u);
    CHECK(wf.distances[10] == 10u);
    CHECK(wf.distances[11] == 255u);
    CHECK(wf.distances[12] == 255u);
    CHECK(wf.distances[15] == 255u);

    CHECK(wf.levels[0].depth == 1u);
    CHECK(wf.levels[0].total_count == 3u);
    REQUIRE(wf.levels[0].top_ranked.size() == 2u);
    // Node 14 has in_degree 3, Node 13 has in_degree 2, Node 1 has in_degree 1
    CHECK(wf.levels[0].top_ranked[0] == 14u);
    CHECK(wf.levels[0].top_ranked[1] == 13u);

    CHECK(wf.levels[9].depth == 10u);
    CHECK(wf.levels[9].total_count == 1u);
    CHECK(wf.levels[9].top_ranked == std::vector<wiki::core::DocId>{10u});
}

TEST_CASE("computePageRank conserves probability mass and ranks authority nodes highest",
          "[core][algorithms][pagerank]") {
    // Star-into-hub: 1,2,3,4 -> 0 (dangling hub 0) and 4 -> 1
    wiki::core::CsrBuilder builder(5u);
    builder.addRawEdge(1, 0);
    builder.addRawEdge(2, 0);
    builder.addRawEdge(3, 0);
    builder.addRawEdge(4, 0);
    builder.addRawEdge(4, 1);
    const auto csr = builder.build();

    const auto pr = wiki::core::computePageRank(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx, 0.85f, 30u);
    REQUIRE(pr.size() == 5u);

    double sum = 0.0;
    for (const float v : pr) {
        CHECK(std::isfinite(v));
        CHECK(v > 0.0f);
        sum += static_cast<double>(v);
    }
    CHECK(std::abs(sum - 1.0) < 1e-4);
    CHECK(pr[0] > pr[1]);
    CHECK(pr[1] > pr[2]);

    CHECK(wiki::core::computePageRank(0u, {}, {}).empty());
}

TEST_CASE("detectCommunities runs deterministic Louvain+Leiden with connected communities",
          "[core][algorithms][communities]") {
    // 3 cliques of 8 nodes each, connected by 2 single bridges (0-8 and 8-16).
    wiki::core::CsrBuilder builder(24u);
    for (wiki::core::DocId c = 0u; c < 3u; ++c) {
        const wiki::core::DocId base = c * 8u;
        for (wiki::core::DocId i = 0u; i < 8u; ++i) {
            for (wiki::core::DocId j = 0u; j < 8u; ++j) {
                if (i != j) {
                    builder.addRawEdge(base + i, base + j);
                }
            }
        }
    }
    builder.addRawEdge(0, 8);
    builder.addRawEdge(8, 16);
    const auto csr = builder.build();

    const auto res1 = wiki::core::detectCommunities(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx, 42u);
    const auto res2 = wiki::core::detectCommunities(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx, 42u);

    REQUIRE(res1.community_ids.size() == 24u);
    CHECK(res1.community_ids == res2.community_ids);
    CHECK(res1.community_count == 3u);
    CHECK(res1.modularity > 0.50);

    // Every clique should share a single community ID.
    for (wiki::core::DocId c = 0u; c < 3u; ++c) {
        const std::uint16_t cid = res1.community_ids[c * 8u];
        for (wiki::core::DocId i = 1u; i < 8u; ++i) {
            CHECK(res1.community_ids[c * 8u + i] == cid);
        }
    }

    // Verify descending size ordering of community IDs on an asymmetric graph (clique 10 + clique 5).
    wiki::core::CsrBuilder asym(15u);
    for (wiki::core::DocId i = 0u; i < 10u; ++i) {
        for (wiki::core::DocId j = 0u; j < 10u; ++j) {
            if (i != j) asym.addRawEdge(i, j);
        }
    }
    for (wiki::core::DocId i = 10u; i < 15u; ++i) {
        for (wiki::core::DocId j = 10u; j < 15u; ++j) {
            if (i != j) asym.addRawEdge(i, j);
        }
    }
    asym.addRawEdge(0, 10);
    const auto asym_csr = asym.build();
    const auto asym_res = wiki::core::detectCommunities(
        asym_csr.node_count, asym_csr.out_row_ptr, asym_csr.out_col_idx, 42u);
    REQUIRE(asym_res.community_count == 2u);
    CHECK(asym_res.community_ids[0] == 0u);   // Larger 10-node clique must get ID 0
    CHECK(asym_res.community_ids[10] == 1u);  // Smaller 5-node clique must get ID 1
}

TEST_CASE("computeGlobalLayout normalizes LCC to radius 1.0 and isolates outer gallery bands",
          "[core][algorithms][layout]") {
    // Nodes 0..11: LCC ring+crosslinks
    // Nodes 12..14: DeadEndOrphan
    // Node 15: DisguisedDeadEndOrphan (self-loop)
    // Nodes 16..18: isolated OrphanGroup (3-cycle)
    // Nodes 19..20: isolated OrphanGroup (2-cycle)
    wiki::core::CsrBuilder builder(21u);
    for (wiki::core::DocId i = 0u; i < 12u; ++i) {
        builder.addRawEdge(i, (i + 1u) % 12u);
        builder.addRawEdge(i, (i + 3u) % 12u);
    }
    builder.addRawEdge(15, 15);
    builder.addRawEdge(16, 17);
    builder.addRawEdge(17, 18);
    builder.addRawEdge(18, 16);
    builder.addRawEdge(19, 20);
    builder.addRawEdge(20, 19);

    OwnedGraph og = finalizeGraph(builder);
    const auto comms = wiki::core::detectCommunities(
        og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, 42u);
    for (wiki::core::DocId i = 0u; i < og.csr.node_count; ++i) {
        og.meta[i].community_id = comms.community_ids[i];
    }

    wiki::core::LayoutParams params{};
    params.iterations = 80u;
    params.seed = 42u;

    const auto coords = wiki::core::computeGlobalLayout(
        og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, og.meta, params);
    const auto coords2 = wiki::core::computeGlobalLayout(
        og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, og.meta, params);

    REQUIRE(coords.size() == 21u);
    for (std::size_t i = 0u; i < coords.size(); ++i) {
        CHECK(std::isfinite(coords[i].x));
        CHECK(std::isfinite(coords[i].y));
        CHECK(std::hypot(coords[i].x, coords[i].y) <= 1.75f);
        CHECK(coords[i].x == coords2[i].x);
        CHECK(coords[i].y == coords2[i].y);
    }

    float max_lcc_r = 0.0f;
    for (wiki::core::DocId i = 0u; i < 12u; ++i) {
        const float r = std::hypot(coords[i].x, coords[i].y);
        max_lcc_r = std::max(max_lcc_r, r);
        CHECK(r <= 1.05f);
        CHECK(r <= 1.0001f);
    }
    CHECK(std::abs(max_lcc_r - 1.0f) < 1e-4f);

    for (wiki::core::DocId i = 12u; i <= 15u; ++i) {
        const float r = std::hypot(coords[i].x, coords[i].y);
        const float angle = std::atan2(coords[i].y, coords[i].x);
        CHECK(coords[i].x > 0.0f);
        CHECK(r >= 1.10f);
        CHECK(r >= 1.13f);
        CHECK(r <= 1.3801f);
        CHECK(std::abs(angle) <= 0.7201f);
    }

    for (wiki::core::DocId i = 16u; i <= 20u; ++i) {
        const float r = std::hypot(coords[i].x, coords[i].y);
        const float angle = std::atan2(coords[i].y, coords[i].x);
        CHECK(coords[i].x > 0.0f);
        CHECK(r >= 1.10f);
        CHECK(r >= 1.39f);
        CHECK(r <= 1.62f);
        CHECK(std::abs(angle) <= 0.89f);
    }

    // Verify peripheral pockets stay locally compact (diameter <= 2 * 0.035).
    for (wiki::core::DocId a = 16u; a <= 18u; ++a) {
        for (wiki::core::DocId b = a + 1u; b <= 18u; ++b) {
            const float d = std::hypot(coords[a].x - coords[b].x, coords[a].y - coords[b].y);
            CHECK(d <= 0.071f);
        }
    }
    CHECK(std::hypot(coords[19].x - coords[20].x, coords[19].y - coords[20].y) <= 0.071f);
}

TEST_CASE("computeGlobalLayout scatters DeadEndOrphan nodes in non-collinear 2D crescent across categories",
          "[core][algorithms][layout]") {
    auto verifyNonCollinearSpread = [](std::span<const wiki::core::Vec2f> orphan_pts,
                                       std::size_t min_x_buckets,
                                       std::size_t min_y_buckets,
                                       double min_var_x,
                                       double min_var_y) {
        REQUIRE(orphan_pts.size() >= 8u);
        double mean_x = 0.0;
        double mean_y = 0.0;
        std::vector<int> x_buckets;
        std::vector<int> y_buckets;
        x_buckets.reserve(orphan_pts.size());
        y_buckets.reserve(orphan_pts.size());

        for (const auto& p : orphan_pts) {
            mean_x += static_cast<double>(p.x);
            mean_y += static_cast<double>(p.y);
            x_buckets.push_back(static_cast<int>(std::floor(p.x * 25.0f)));
            y_buckets.push_back(static_cast<int>(std::floor(p.y * 25.0f)));
        }
        const double inv_n = 1.0 / static_cast<double>(orphan_pts.size());
        mean_x *= inv_n;
        mean_y *= inv_n;

        double var_x = 0.0;
        double var_y = 0.0;
        for (const auto& p : orphan_pts) {
            const double dx = static_cast<double>(p.x) - mean_x;
            const double dy = static_cast<double>(p.y) - mean_y;
            var_x += dx * dx;
            var_y += dy * dy;
        }
        var_x *= inv_n;
        var_y *= inv_n;

        std::ranges::sort(x_buckets);
        const auto ux = std::ranges::unique(x_buckets);
        x_buckets.erase(ux.begin(), ux.end());

        std::ranges::sort(y_buckets);
        const auto uy = std::ranges::unique(y_buckets);
        y_buckets.erase(uy.begin(), uy.end());

        CHECK(var_x > min_var_x);
        CHECK(var_y > min_var_y);
        CHECK(x_buckets.size() >= min_x_buckets);
        CHECK(y_buckets.size() >= min_y_buckets);
    };

    SECTION("Multi-category DeadEndOrphan nodes exhibit 2D crescent spread") {
        // 0..15: LCC, 16..39: 24 DeadEndOrphans across categories 0..12, 40..42: OrphanGroup
        constexpr wiki::core::DocId kLccCount = 16u;
        constexpr wiki::core::DocId kOrphanCount = 24u;
        constexpr wiki::core::DocId kTotalNodes = kLccCount + kOrphanCount + 3u;
        wiki::core::CsrBuilder builder(kTotalNodes);
        for (wiki::core::DocId i = 0u; i < kLccCount; ++i) {
            builder.addRawEdge(i, (i + 1u) % kLccCount);
            builder.addRawEdge(i, (i + 3u) % kLccCount);
        }
        builder.addRawEdge(40u, 41u);
        builder.addRawEdge(41u, 42u);
        builder.addRawEdge(42u, 40u);

        std::vector<wiki::core::NodeMeta> custom(kTotalNodes);
        for (wiki::core::DocId i = 0u; i < kOrphanCount; ++i) {
            custom[kLccCount + i].primary_category_id = static_cast<std::uint8_t>(i % 13u);
        }
        OwnedGraph og = finalizeGraph(builder, std::move(custom));
        const auto comms = wiki::core::detectCommunities(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, 42u);
        for (wiki::core::DocId i = 0u; i < og.csr.node_count; ++i) {
            og.meta[i].community_id = comms.community_ids[i];
        }

        wiki::core::LayoutParams params{};
        params.iterations = 80u;
        params.seed = 42u;
        const auto coords = wiki::core::computeGlobalLayout(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, og.meta, params);
        REQUIRE(coords.size() == kTotalNodes);

        for (wiki::core::DocId i = 0u; i < kTotalNodes; ++i) {
            REQUIRE(std::isfinite(coords[i].x));
            REQUIRE(std::isfinite(coords[i].y));
            const float r = std::hypot(coords[i].x, coords[i].y);
            CHECK(r <= 1.75f);
            if (i < kLccCount) {
                CHECK(r <= 1.05f);
            } else if (i < kLccCount + kOrphanCount) {
                CHECK(r >= 1.10f);
                CHECK(r >= 1.13f);
                CHECK(r <= 1.3801f);
            } else {
                CHECK(r >= 1.10f);
                CHECK(r >= 1.39f);
            }
        }

        const std::span<const wiki::core::Vec2f> orphan_span(
            coords.data() + kLccCount, kOrphanCount);
        verifyNonCollinearSpread(orphan_span, 4u, 6u, 1e-3, 1e-2);
    }

    SECTION("Single-category DeadEndOrphan nodes remain non-collinear") {
        constexpr wiki::core::DocId kLccCount = 16u;
        constexpr wiki::core::DocId kOrphanCount = 12u;
        constexpr wiki::core::DocId kTotalNodes = kLccCount + kOrphanCount;
        wiki::core::CsrBuilder builder(kTotalNodes);
        for (wiki::core::DocId i = 0u; i < kLccCount; ++i) {
            builder.addRawEdge(i, (i + 1u) % kLccCount);
            builder.addRawEdge(i, (i + 3u) % kLccCount);
        }

        std::vector<wiki::core::NodeMeta> custom(kTotalNodes);
        for (wiki::core::DocId i = 0u; i < kOrphanCount; ++i) {
            custom[kLccCount + i].primary_category_id = 3u;
        }
        OwnedGraph og = finalizeGraph(builder, std::move(custom));
        const auto comms = wiki::core::detectCommunities(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, 42u);
        for (wiki::core::DocId i = 0u; i < og.csr.node_count; ++i) {
            og.meta[i].community_id = comms.community_ids[i];
        }

        wiki::core::LayoutParams params{};
        params.iterations = 80u;
        params.seed = 42u;
        const auto coords = wiki::core::computeGlobalLayout(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, og.meta, params);
        REQUIRE(coords.size() == kTotalNodes);

        for (wiki::core::DocId i = 0u; i < kTotalNodes; ++i) {
            const float r = std::hypot(coords[i].x, coords[i].y);
            CHECK(std::isfinite(coords[i].x));
            CHECK(std::isfinite(coords[i].y));
            CHECK(r <= 1.75f);
            if (i < kLccCount) {
                CHECK(r <= 1.05f);
            } else {
                CHECK(r >= 1.10f);
                CHECK(r >= 1.13f);
            }
        }

        const std::span<const wiki::core::Vec2f> orphan_span(
            coords.data() + kLccCount, kOrphanCount);
        verifyNonCollinearSpread(orphan_span, 3u, 3u, 5e-4, 1e-3);
    }
}

TEST_CASE("computeGlobalLayout preserves topological community proximity and non-hollow organic spread",
          "[core][algorithms][layout]") {
    SECTION("Two 20-node cliques connected by 2 bridges stay compact and non-circular") {
        wiki::core::CsrBuilder builder(40u);
        for (wiki::core::DocId c = 0u; c < 2u; ++c) {
            const wiki::core::DocId base = c * 20u;
            for (wiki::core::DocId i = 0u; i < 20u; ++i) {
                for (wiki::core::DocId j = 0u; j < 20u; ++j) {
                    if (i != j) {
                        builder.addRawEdge(base + i, base + j);
                    }
                }
            }
        }
        builder.addRawEdge(0u, 20u);
        builder.addRawEdge(21u, 1u);

        OwnedGraph og = finalizeGraph(builder);
        const auto comms = wiki::core::detectCommunities(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, 42u);
        REQUIRE(comms.community_count == 2u);
        for (wiki::core::DocId i = 0u; i < og.csr.node_count; ++i) {
            og.meta[i].community_id = comms.community_ids[i];
        }

        wiki::core::LayoutParams params{};
        params.iterations = 120u;
        params.seed = 42u;
        const auto coords = wiki::core::computeGlobalLayout(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, og.meta, params);
        REQUIRE(coords.size() == 40u);

        double intra_sum = 0.0;
        std::size_t intra_count = 0u;
        double inter_sum = 0.0;
        std::size_t inter_count = 0u;

        for (wiki::core::DocId u = 0u; u < 40u; ++u) {
            for (const wiki::core::DocId v : og.graph.outNeighbors(u)) {
                const double d = static_cast<double>(
                    std::hypot(coords[u].x - coords[v].x, coords[u].y - coords[v].y));
                if (comms.community_ids[u] == comms.community_ids[v]) {
                    intra_sum += d;
                    ++intra_count;
                } else {
                    inter_sum += d;
                    ++inter_count;
                }
            }
        }
        REQUIRE(intra_count > 0u);
        REQUIRE(inter_count == 2u);

        const float mean_intra_edge_len =
            static_cast<float>(intra_sum / static_cast<double>(intra_count));
        const float mean_inter_edge_len =
            static_cast<float>(inter_sum / static_cast<double>(inter_count));
        CHECK(mean_intra_edge_len < 0.65f * mean_inter_edge_len);

        // Verify non-circular variance/spread (eigenvalue ratio of 2D covariance >> 1).
        double mean_x = 0.0;
        double mean_y = 0.0;
        for (const auto& p : coords) {
            mean_x += static_cast<double>(p.x);
            mean_y += static_cast<double>(p.y);
        }
        mean_x /= 40.0;
        mean_y /= 40.0;

        double var_x = 0.0;
        double var_y = 0.0;
        double cov_xy = 0.0;
        for (const auto& p : coords) {
            const double dx = static_cast<double>(p.x) - mean_x;
            const double dy = static_cast<double>(p.y) - mean_y;
            var_x += dx * dx;
            var_y += dy * dy;
            cov_xy += dx * dy;
        }
        var_x /= 40.0;
        var_y /= 40.0;
        cov_xy /= 40.0;

        const double trace = var_x + var_y;
        const double det = var_x * var_y - cov_xy * cov_xy;
        const double disc = std::sqrt(std::max(0.0, trace * trace - 4.0 * det));
        const double lambda_max = 0.5 * (trace + disc);
        const double lambda_min = 0.5 * (trace - disc);
        CHECK(lambda_max > 2.5 * std::max(lambda_min, 1e-6));
    }

    SECTION("Multi-community core-periphery graph populates both interior and exterior radii") {
        // Central 24-node hub clique (0..23) + 4 peripheral 16-node cliques (24..87).
        constexpr wiki::core::DocId kCoreSize = 24u;
        constexpr wiki::core::DocId kPeriSize = 16u;
        constexpr wiki::core::DocId kTotalNodes = kCoreSize + 4u * kPeriSize;
        wiki::core::CsrBuilder builder(kTotalNodes);

        for (wiki::core::DocId i = 0u; i < kCoreSize; ++i) {
            for (wiki::core::DocId j = 0u; j < kCoreSize; ++j) {
                if (i != j) {
                    builder.addRawEdge(i, j);
                }
            }
        }
        for (wiki::core::DocId p = 0u; p < 4u; ++p) {
            const wiki::core::DocId base = kCoreSize + p * kPeriSize;
            for (wiki::core::DocId i = 0u; i < kPeriSize; ++i) {
                for (wiki::core::DocId j = 0u; j < kPeriSize; ++j) {
                    if (i != j) {
                        builder.addRawEdge(base + i, base + j);
                    }
                }
            }
            // Two bidirectional bridges linking each peripheral cluster to the central core.
            builder.addRawEdge(p * 4u, base);
            builder.addRawEdge(base, p * 4u);
            builder.addRawEdge(p * 4u + 1u, base + 1u);
            builder.addRawEdge(base + 1u, p * 4u + 1u);
        }

        OwnedGraph og = finalizeGraph(builder);
        const auto comms = wiki::core::detectCommunities(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, 42u);
        REQUIRE(comms.community_count == 5u);
        for (wiki::core::DocId i = 0u; i < og.csr.node_count; ++i) {
            og.meta[i].community_id = comms.community_ids[i];
        }

        wiki::core::LayoutParams params{};
        params.iterations = 150u;
        params.seed = 42u;
        const auto coords = wiki::core::computeGlobalLayout(
            og.csr.node_count, og.csr.out_row_ptr, og.csr.out_col_idx, og.meta, params);
        REQUIRE(coords.size() == kTotalNodes);

        double intra_sum = 0.0;
        std::size_t intra_count = 0u;
        double inter_sum = 0.0;
        std::size_t inter_count = 0u;
        for (wiki::core::DocId u = 0u; u < kTotalNodes; ++u) {
            for (const wiki::core::DocId v : og.graph.outNeighbors(u)) {
                const double d = static_cast<double>(
                    std::hypot(coords[u].x - coords[v].x, coords[u].y - coords[v].y));
                if (comms.community_ids[u] == comms.community_ids[v]) {
                    intra_sum += d;
                    ++intra_count;
                } else {
                    inter_sum += d;
                    ++inter_count;
                }
            }
        }
        REQUIRE(intra_count > 0u);
        REQUIRE(inter_count > 0u);
        CHECK((intra_sum / static_cast<double>(intra_count)) <
              0.65 * (inter_sum / static_cast<double>(inter_count)));

        std::size_t inner_count = 0u;
        std::size_t outer_count = 0u;
        for (const auto& p : coords) {
            const float r = std::hypot(p.x, p.y);
            if (r < 0.45f) {
                ++inner_count;
            }
            if (r > 0.60f) {
                ++outer_count;
            }
        }
        CHECK(inner_count >= 10u);
        CHECK(outer_count >= 10u);
    }
}

TEST_CASE("generateRacePair picks valid Normal LCC endpoints within par bounds",
          "[core][algorithms][race]") {
    // Build a 21-node graph: two dense 10-node clusters (0..9 and 10..19) connected by
    // sparse bridges 0 -> 10 and 15 -> 0, plus an external Orphan feeder 20 -> 0 so the
    // main SCC is Normal rather than an OrphanGroup.
    wiki::core::CsrBuilder builder(21u);
    for (wiki::core::DocId u = 0u; u < 10u; ++u) {
        for (wiki::core::DocId step = 1u; step <= 5u; ++step) {
            builder.addRawEdge(u, (u + step) % 10u);
        }
    }
    for (wiki::core::DocId u = 10u; u < 20u; ++u) {
        for (wiki::core::DocId step = 1u; step <= 5u; ++step) {
            builder.addRawEdge(u, 10u + ((u - 10u + step) % 10u));
        }
    }
    builder.addRawEdge(0, 10);
    builder.addRawEdge(15, 0);
    builder.addRawEdge(20, 0);

    std::vector<wiki::core::NodeMeta> custom(21u);
    custom[5].flags |= wiki::core::NodeFlags::kDisambiguation;
    custom[14].flags |= wiki::core::NodeFlags::kListPage;

    const OwnedGraph og = finalizeGraph(builder, std::move(custom));

    wiki::core::RacePairConfig cfg{};
    cfg.seed = 77u;
    cfg.min_par = 3u;
    cfg.max_par = 7u;
    cfg.min_in_degree = 5u;
    cfg.min_out_degree = 3u;
    cfg.max_attempts = 256u;

    const auto pair1 = wiki::core::generateRacePair(og.graph, cfg);
    const auto pair2 = wiki::core::generateRacePair(og.graph, cfg);
    REQUIRE(pair1.has_value());
    REQUIRE(pair2.has_value());
    CHECK(pair1->start == pair2->start);
    CHECK(pair1->target == pair2->target);
    CHECK(pair1->start != pair1->target);
    CHECK(pair1->optimal_path.found);
    CHECK(pair1->optimal_path.distance >= cfg.min_par);
    CHECK(pair1->optimal_path.distance <= cfg.max_par);

    for (const wiki::core::DocId endpoint : {pair1->start, pair1->target}) {
        const auto& m = og.graph.meta(endpoint);
        CHECK(m.structuralClassEnum() == wiki::core::StructuralClass::Normal);
        CHECK(m.isInLargestComponent());
        CHECK_FALSE(m.isDisambiguation());
        CHECK_FALSE(m.isListPage());
        CHECK(m.in_degree >= cfg.min_in_degree);
        CHECK(m.out_degree >= cfg.min_out_degree);
    }
    for (const wiki::core::DocId step : pair1->optimal_path.path) {
        CHECK_FALSE(og.graph.meta(step).isDisambiguation());
        CHECK_FALSE(og.graph.meta(step).isListPage());
    }

    wiki::core::RacePairConfig bad_cfg = cfg;
    bad_cfg.min_par = 9u;
    bad_cfg.max_par = 3u;
    CHECK_FALSE(wiki::core::generateRacePair(og.graph, bad_cfg).has_value());

    // Prominence shaping + graceful fallback when preferred degree exceeds graph max degree.
    wiki::core::RacePairConfig shaped_cfg = cfg;
    shaped_cfg.start_top_fraction = 0.25f;
    shaped_cfg.target_top_fraction = 0.25f;
    shaped_cfg.preferred_start_out_degree = 50u;   // Exceeds graph max; must gracefully fall back.
    shaped_cfg.preferred_target_in_degree = 50u;   // Exceeds graph max; must gracefully fall back.
    shaped_cfg.avoid_numeric_titles = true;
    const auto shaped_pair = wiki::core::generateRacePair(og.graph, shaped_cfg);
    REQUIRE(shaped_pair.has_value());
    CHECK(shaped_pair->optimal_path.found);
    CHECK(shaped_pair->optimal_path.distance >= shaped_cfg.min_par);
    CHECK(shaped_pair->optimal_path.distance <= shaped_cfg.max_par);
}

TEST_CASE("computeReverseDistances computes exact directed distances to target and honors PathFilter",
          "[core][algorithms][bfs][race]") {
    // 0 -> 1 -> 2 -> 3, 4 -> 2, 5 -> 6 (unreachable from target 3), 2 -> 0 (cycle).
    wiki::core::CsrBuilder builder(7u);
    builder.addRawEdge(0, 1);
    builder.addRawEdge(1, 2);
    builder.addRawEdge(2, 3);
    builder.addRawEdge(4, 2);
    builder.addRawEdge(2, 0);
    builder.addRawEdge(5, 6);

    std::vector<wiki::core::NodeMeta> custom(7u);
    custom[2].flags |= wiki::core::NodeFlags::kDisambiguation;
    const OwnedGraph og = finalizeGraph(builder, std::move(custom));

    const auto unfiltered = wiki::core::computeReverseDistances(og.graph, 3u);
    REQUIRE(unfiltered.size() == 7u);
    CHECK(unfiltered[3] == 0u);
    CHECK(unfiltered[2] == 1u);
    CHECK(unfiltered[1] == 2u);
    CHECK(unfiltered[4] == 2u);
    CHECK(unfiltered[0] == 3u);
    CHECK(unfiltered[5] == 255u);
    CHECK(unfiltered[6] == 255u);

    wiki::core::PathFilter filter{};
    filter.exclude_disambiguation = true;
    const auto filtered = wiki::core::computeReverseDistances(og.graph, 3u, filter);
    REQUIRE(filtered.size() == 7u);
    CHECK(filtered[3] == 0u);
    CHECK(filtered[2] == 255u);
    CHECK(filtered[1] == 255u);
    CHECK(filtered[4] == 255u);
    CHECK(filtered[0] == 255u);
}
