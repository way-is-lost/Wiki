#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace wiki::ui::graph {

// Flat 256 x 256 CSR-packed uniform spatial grid for O(1) hover/click node picking.
class SpatialIndex {
public:
    static constexpr std::uint32_t kGridDim = 256u;
    static constexpr std::uint32_t kCellCount = kGridDim * kGridDim;

    void clear() noexcept;

    void build(std::span<const core::Vec2f> coords,
               float min_x,
               float min_y,
               float max_x,
               float max_y);

    [[nodiscard]] bool isEmpty() const noexcept { return coords_.empty(); }

    [[nodiscard]] std::optional<core::DocId> pickNearest(
        core::Vec2f world_pos,
        float max_world_radius,
        std::span<const std::uint8_t> visible_mask) const noexcept;

private:
    std::span<const core::Vec2f> coords_{};
    float min_x_ = -1.0f;
    float min_y_ = -1.0f;
    float inv_cell_w_ = 1.0f;
    float inv_cell_h_ = 1.0f;
    std::vector<std::uint32_t> cell_offsets_;
    std::vector<core::DocId> cell_nodes_;
};

}  // namespace wiki::ui::graph
