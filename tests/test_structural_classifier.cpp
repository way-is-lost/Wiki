#include "core/csr_graph.hpp"
#include "core/structural_classifier.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

TEST_CASE("classifyGraphStructure assigns all 7 mutually exclusive structural classes and LCC",
          "[core][structural]") {
    // Nodes:
    // 0 -> 1 -> 2 -> 0 (LCC Normal core: 3 nodes)
    // 3 -> 0 (Orphan: in=0, out=1)
    // 1 -> 4 (DeadEnd: in=1, out=0, had_raw=0)
    // 1 -> 5, 5 -> 5 self-loop (DisguisedDeadEnd: in=1, out=0, had_raw=1)
    // 6 (DeadEndOrphan: in=0, out=0, had_raw=0)
    // 7 -> 7 self-loop (DisguisedDeadEndOrphan: in=0, out=0, had_raw=1)
    // 8 -> 9 -> 10 -> 8 (OrphanGroup isolated 3-cycle: SCC size=3, 0 external in-edges)
    // 11 <-> 12, 12 -> 0 (OrphanGroup feeding into Normal core: still SCC size=2 with 0 external in-edges)
    wiki::core::CsrBuilder builder(13u);
    builder.addRawEdge(0, 1);
    builder.addRawEdge(1, 2);
    builder.addRawEdge(2, 0);
    builder.addRawEdge(3, 0);
    builder.addRawEdge(1, 4);
    builder.addRawEdge(1, 5);
    builder.addRawEdge(5, 5);
    builder.addRawEdge(7, 7);
    builder.addRawEdge(8, 9);
    builder.addRawEdge(9, 10);
    builder.addRawEdge(10, 8);
    builder.addRawEdge(11, 12);
    builder.addRawEdge(12, 11);
    builder.addRawEdge(12, 0);

    const auto csr = builder.build();
    const auto out = wiki::core::classifyGraphStructure(
        csr.node_count,
        csr.out_row_ptr,
        csr.out_col_idx,
        csr.in_row_ptr,
        csr.in_col_idx,
        csr.had_raw_links);

    REQUIRE(out.classes.size() == 13u);
    REQUIRE(out.in_lcc.size() == 13u);

    CHECK(out.classes[0] == wiki::core::StructuralClass::Normal);
    CHECK(out.classes[1] == wiki::core::StructuralClass::Normal);
    CHECK(out.classes[2] == wiki::core::StructuralClass::Normal);
    CHECK(out.classes[3] == wiki::core::StructuralClass::Orphan);
    CHECK(out.classes[4] == wiki::core::StructuralClass::DeadEnd);
    CHECK(out.classes[5] == wiki::core::StructuralClass::DisguisedDeadEnd);
    CHECK(out.classes[6] == wiki::core::StructuralClass::DeadEndOrphan);
    CHECK(out.classes[7] == wiki::core::StructuralClass::DisguisedDeadEndOrphan);
    CHECK(out.classes[8] == wiki::core::StructuralClass::OrphanGroup);
    CHECK(out.classes[9] == wiki::core::StructuralClass::OrphanGroup);
    CHECK(out.classes[10] == wiki::core::StructuralClass::OrphanGroup);
    CHECK(out.classes[11] == wiki::core::StructuralClass::OrphanGroup);
    CHECK(out.classes[12] == wiki::core::StructuralClass::OrphanGroup);

    // Weak components:
    // Comp A: {0, 1, 2, 3, 4, 5, 11, 12} -> size 8 (LCC)
    // Comp B: {6} -> size 1
    // Comp C: {7} -> size 1
    // Comp D: {8, 9, 10} -> size 3
    CHECK(out.stats.weak_component_count == 4u);
    CHECK(out.stats.lcc_size == 8u);
    CHECK(out.in_lcc[0] == 1u);
    CHECK(out.in_lcc[3] == 1u);
    CHECK(out.in_lcc[5] == 1u);
    CHECK(out.in_lcc[11] == 1u);
    CHECK(out.in_lcc[6] == 0u);
    CHECK(out.in_lcc[7] == 0u);
    CHECK(out.in_lcc[8] == 0u);

    // SCCs:
    // {0,1,2} (size 3, external in from 3 and 12),
    // {3}, {4}, {5}, {6}, {7},
    // {8,9,10} (size 3, OrphanGroup),
    // {11,12} (size 2, OrphanGroup) -> total 8 SCCs, 3 nontrivial, 2 orphan groups.
    CHECK(out.stats.scc_count == 8u);
    CHECK(out.stats.nontrivial_scc_count == 3u);
    CHECK(out.stats.orphan_group_scc_count == 2u);

    std::uint32_t total_classified = 0u;
    for (const auto count : out.stats.class_counts) {
        total_classified += count;
    }
    CHECK(total_classified == 13u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::Normal)] == 3u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::Orphan)] == 1u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::DeadEnd)] == 1u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::DeadEndOrphan)] == 1u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::OrphanGroup)] == 5u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::DisguisedDeadEnd)] == 1u);
    CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::DisguisedDeadEndOrphan)] == 1u);
}

TEST_CASE("Iterative Tarjan SCC handles 50k-deep chain and 50k-node cycle without stack overflow",
          "[core][structural][stress]") {
    constexpr std::uint32_t kChainLen = 50000u;

    SECTION("50,000-node deep directed chain") {
        wiki::core::CsrBuilder builder(kChainLen);
        builder.reserveEdges(kChainLen - 1u);
        for (wiki::core::DocId i = 0u; i + 1u < kChainLen; ++i) {
            builder.addRawEdge(i, i + 1u);
        }
        const auto csr = builder.build();
        const auto out = wiki::core::classifyGraphStructure(
            csr.node_count,
            csr.out_row_ptr,
            csr.out_col_idx,
            csr.in_row_ptr,
            csr.in_col_idx,
            csr.had_raw_links);

        REQUIRE(out.classes.size() == kChainLen);
        CHECK(out.classes.front() == wiki::core::StructuralClass::Orphan);
        CHECK(out.classes[kChainLen / 2u] == wiki::core::StructuralClass::Normal);
        CHECK(out.classes.back() == wiki::core::StructuralClass::DeadEnd);
        CHECK(out.stats.scc_count == kChainLen);
        CHECK(out.stats.nontrivial_scc_count == 0u);
        CHECK(out.stats.orphan_group_scc_count == 0u);
        CHECK(out.stats.weak_component_count == 1u);
        CHECK(out.stats.lcc_size == kChainLen);
    }

    SECTION("50,000-node single giant cycle") {
        wiki::core::CsrBuilder builder(kChainLen);
        builder.reserveEdges(kChainLen);
        for (wiki::core::DocId i = 0u; i + 1u < kChainLen; ++i) {
            builder.addRawEdge(i, i + 1u);
        }
        builder.addRawEdge(kChainLen - 1u, 0u);

        const auto csr = builder.build();
        const auto out = wiki::core::classifyGraphStructure(
            csr.node_count,
            csr.out_row_ptr,
            csr.out_col_idx,
            csr.in_row_ptr,
            csr.in_col_idx,
            csr.had_raw_links);

        REQUIRE(out.classes.size() == kChainLen);
        CHECK(out.stats.scc_count == 1u);
        CHECK(out.stats.nontrivial_scc_count == 1u);
        CHECK(out.stats.orphan_group_scc_count == 1u);
        CHECK(out.stats.class_counts[std::to_underlying(wiki::core::StructuralClass::OrphanGroup)] ==
              kChainLen);
    }

    SECTION("Empty 0-node graph") {
        const std::vector<wiki::core::EdgeOffset> zero_row = {0u};
        const auto out = wiki::core::classifyGraphStructure(0u, zero_row, {}, zero_row, {}, {});
        CHECK(out.classes.empty());
        CHECK(out.in_lcc.empty());
        CHECK(out.stats.scc_count == 0u);
        CHECK(out.stats.lcc_size == 0u);
    }
}
