#include "ui/graph/spatial_index.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace wiki::ui::graph {

namespace {

[[nodiscard]] std::uint32_t clampToGridCoord(float value, float min_val, float inv_cell) noexcept {
    if (!std::isfinite(value)) {
        return 0u;
    }
    const float scaled = (value - min_val) * inv_cell;
    const float max_coord = static_cast<float>(SpatialIndex::kGridDim - 1u);
    const float clamped = std::clamp(std::floor(scaled), 0.0f, max_coord);
    const auto idx = static_cast<std::uint32_t>(clamped);
    return std::min(idx, SpatialIndex::kGridDim - 1u);
}

}  // namespace

void SpatialIndex::clear() noexcept {
    coords_ = {};
    min_x_ = -1.0f;
    min_y_ = -1.0f;
    inv_cell_w_ = 1.0f;
    inv_cell_h_ = 1.0f;
    cell_offsets_.clear();
    cell_nodes_.clear();
}

void SpatialIndex::build(std::span<const core::Vec2f> coords,
                         float min_x,
                         float min_y,
                         float max_x,
                         float max_y) {
    if (coords.empty()) {
        clear();
        return;
    }

    // Ensure bounds enclose all finite coordinates even if caller passes degenerate bounds.
    bool bounds_valid = std::isfinite(min_x) && std::isfinite(min_y) &&
                        std::isfinite(max_x) && std::isfinite(max_y) &&
                        min_x <= max_x && min_y <= max_y;

    float actual_min_x = bounds_valid ? min_x : std::numeric_limits<float>::max();
    float actual_min_y = bounds_valid ? min_y : std::numeric_limits<float>::max();
    float actual_max_x = bounds_valid ? max_x : std::numeric_limits<float>::lowest();
    float actual_max_y = bounds_valid ? max_y : std::numeric_limits<float>::lowest();

    bool any_finite = false;
    for (const core::Vec2f& p : coords) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y)) {
            continue;
        }
        any_finite = true;
        actual_min_x = std::min(actual_min_x, p.x);
        actual_min_y = std::min(actual_min_y, p.y);
        actual_max_x = std::max(actual_max_x, p.x);
        actual_max_y = std::max(actual_max_y, p.y);
    }

    if (!any_finite) {
        clear();
        return;
    }

    const float span_x = std::max(actual_max_x - actual_min_x, 1e-4f);
    const float span_y = std::max(actual_max_y - actual_min_y, 1e-4f);

    coords_ = coords;
    min_x_ = actual_min_x;
    min_y_ = actual_min_y;
    inv_cell_w_ = static_cast<float>(kGridDim) / span_x;
    inv_cell_h_ = static_cast<float>(kGridDim) / span_y;

    cell_offsets_.assign(static_cast<std::size_t>(kCellCount) + 1u, 0u);

    for (const core::Vec2f& p : coords_) {
        const std::uint32_t cx = clampToGridCoord(p.x, min_x_, inv_cell_w_);
        const std::uint32_t cy = clampToGridCoord(p.y, min_y_, inv_cell_h_);
        const std::size_t cell_idx = static_cast<std::size_t>(cy) * kGridDim + cx;
        ++cell_offsets_[cell_idx + 1u];
    }

    for (std::size_t c = 0u; c < kCellCount; ++c) {
        cell_offsets_[c + 1u] += cell_offsets_[c];
    }

    std::vector<std::uint32_t> write_cursor = cell_offsets_;
    cell_nodes_.resize(coords_.size());

    for (std::size_t i = 0u; i < coords_.size(); ++i) {
        const core::Vec2f& p = coords_[i];
        const std::uint32_t cx = clampToGridCoord(p.x, min_x_, inv_cell_w_);
        const std::uint32_t cy = clampToGridCoord(p.y, min_y_, inv_cell_h_);
        const std::size_t cell_idx = static_cast<std::size_t>(cy) * kGridDim + cx;
        cell_nodes_[write_cursor[cell_idx]++] = static_cast<core::DocId>(i);
    }
}

std::optional<core::DocId> SpatialIndex::pickNearest(
    core::Vec2f world_pos,
    float max_world_radius,
    std::span<const std::uint8_t> visible_mask) const noexcept {
    if (coords_.empty() ||
        cell_offsets_.size() != static_cast<std::size_t>(kCellCount) + 1u ||
        !std::isfinite(world_pos.x) ||
        !std::isfinite(world_pos.y) ||
        !std::isfinite(max_world_radius) ||
        max_world_radius <= 0.0f) {
        return std::nullopt;
    }

    const std::uint32_t cx0 =
        clampToGridCoord(world_pos.x - max_world_radius, min_x_, inv_cell_w_);
    const std::uint32_t cx1 =
        clampToGridCoord(world_pos.x + max_world_radius, min_x_, inv_cell_w_);
    const std::uint32_t cy0 =
        clampToGridCoord(world_pos.y - max_world_radius, min_y_, inv_cell_h_);
    const std::uint32_t cy1 =
        clampToGridCoord(world_pos.y + max_world_radius, min_y_, inv_cell_h_);

    const bool has_mask = !visible_mask.empty();
    const float max_r_sq = max_world_radius * max_world_radius;

    float best_dist_sq = max_r_sq;
    std::optional<core::DocId> best_id;

    for (std::uint32_t cy = cy0; cy <= cy1; ++cy) {
        const std::size_t row_base = static_cast<std::size_t>(cy) * kGridDim;
        for (std::uint32_t cx = cx0; cx <= cx1; ++cx) {
            const std::size_t cell_idx = row_base + cx;
            const std::uint32_t begin = cell_offsets_[cell_idx];
            const std::uint32_t end = cell_offsets_[cell_idx + 1u];

            for (std::uint32_t k = begin; k < end; ++k) {
                const core::DocId doc_id = cell_nodes_[k];
                if (doc_id >= coords_.size()) {
                    continue;
                }
                if (has_mask && (doc_id >= visible_mask.size() || visible_mask[doc_id] == 0u)) {
                    continue;
                }

                const core::Vec2f& p = coords_[doc_id];
                const float dx = p.x - world_pos.x;
                const float dy = p.y - world_pos.y;
                const float dist_sq = dx * dx + dy * dy;

                if (dist_sq <= max_r_sq) {
                    if (!best_id.has_value() || dist_sq < best_dist_sq ||
                        (dist_sq == best_dist_sq && doc_id < *best_id)) {
                        best_dist_sq = dist_sq;
                        best_id = doc_id;
                    }
                }
            }
        }
    }

    return best_id;
}

}  // namespace wiki::ui::graph
