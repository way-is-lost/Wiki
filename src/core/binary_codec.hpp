#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wiki::core {

struct GraphView {
    std::uint32_t node_count = 0;
    std::uint32_t edge_count = 0;
    std::uint64_t payload_fnv1a_64 = 0;

    std::span<const EdgeOffset> out_row_ptr;
    std::span<const DocId> out_col_idx;
    std::span<const EdgeOffset> in_row_ptr;
    std::span<const DocId> in_col_idx;
    std::span<const NodeMeta> node_meta;
    std::span<const std::uint32_t> title_offsets;
    std::span<const char> title_blob;
    std::span<const DocId> sorted_title_order;

    [[nodiscard]] std::string_view title(DocId id) const noexcept {
        if (id >= node_count || title_offsets.size() < static_cast<std::size_t>(node_count) + 1) {
            return {};
        }
        const std::uint32_t begin = title_offsets[id];
        const std::uint32_t end = title_offsets[id + 1];
        if (begin > end || end > title_blob.size()) {
            return {};
        }
        return std::string_view{title_blob.data() + begin, end - begin};
    }
};

struct LayoutView {
    std::uint32_t node_count = 0;
    std::uint32_t algorithm_id = 0;
    std::uint64_t graph_checksum = 0;
    std::uint64_t payload_fnv1a_64 = 0;
    float bounds_min_x = 0.0f;
    float bounds_min_y = 0.0f;
    float bounds_max_x = 0.0f;
    float bounds_max_y = 0.0f;
    std::span<const Vec2f> coords;
};

struct GraphWriteInput {
    std::uint32_t node_count = 0;
    std::uint32_t edge_count = 0;
    std::span<const EdgeOffset> out_row_ptr;
    std::span<const DocId> out_col_idx;
    std::span<const EdgeOffset> in_row_ptr;
    std::span<const DocId> in_col_idx;
    std::span<const NodeMeta> node_meta;
    std::span<const std::uint32_t> title_offsets;
    std::span<const char> title_blob;
    std::span<const DocId> sorted_title_order;
};

[[nodiscard]] std::uint64_t fnv1a64(std::span<const std::byte> data) noexcept;

[[nodiscard]] std::expected<std::vector<std::byte>, std::string> serializeGraph(
    const GraphWriteInput& input);

[[nodiscard]] std::expected<std::uint64_t, std::string> writeGraphFile(
    const std::filesystem::path& path, const GraphWriteInput& input);

[[nodiscard]] std::expected<GraphView, std::string> validateAndBindGraph(
    std::span<const std::byte> bytes);

[[nodiscard]] std::expected<std::vector<std::byte>, std::string> serializeLayout(
    std::span<const Vec2f> coords, std::uint64_t graph_checksum,
    std::uint32_t algorithm_id = 1u);

[[nodiscard]] std::expected<void, std::string> writeLayoutFile(
    const std::filesystem::path& path, std::span<const Vec2f> coords,
    std::uint64_t graph_checksum, std::uint32_t algorithm_id = 1u);

[[nodiscard]] std::expected<LayoutView, std::string> validateAndBindLayout(
    std::span<const std::byte> bytes, std::uint64_t expected_graph_checksum,
    std::uint32_t expected_node_count);

}  // namespace wiki::core
