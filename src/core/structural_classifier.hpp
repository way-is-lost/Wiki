#pragma once

#include "core/types.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace wiki::core {

struct StructuralStats {
    std::array<std::uint32_t, kStructuralClassCount> class_counts{};
    std::uint32_t scc_count = 0;
    std::uint32_t nontrivial_scc_count = 0;
    std::uint32_t orphan_group_scc_count = 0;
    std::uint32_t lcc_size = 0;
    std::uint32_t weak_component_count = 0;
};

struct ClassificationOutput {
    std::vector<StructuralClass> classes;
    std::vector<std::uint8_t> in_lcc;
    StructuralStats stats{};
};

// Runs iterative Tarjan SCC (recursion-free for deep graphs) and assigns one of
// the 7 mutually exclusive structural classes to every vertex, plus LCC flags.
[[nodiscard]] ClassificationOutput classifyGraphStructure(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::span<const EdgeOffset> in_row_ptr,
    std::span<const DocId> in_col_idx,
    std::span<const std::uint8_t> had_raw_links);

}  // namespace wiki::core
