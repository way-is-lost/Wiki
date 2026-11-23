#include "ui/graph/graph_viewport.hpp"

#include "core/csr_graph.hpp"
#include "core/types.hpp"
#include "ui/graph/spatial_index.hpp"

#include <QColor>
#include <QEvent>
#include <QFont>
#include <QFontMetricsF>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QPainter>
#include <QPen>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QTimer>
#include <QToolTip>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::ui::graph {

namespace {

constexpr float kMinZoom = 0.25f;
constexpr float kMaxZoom = 250.0f;
constexpr float kLocalEdgeZoomThreshold = 8.0f;
constexpr float kClickMaxDragPx = 4.0f;
constexpr float kPickRadiusPx = 12.0f;
constexpr float kFocusMinZoom = 12.0f;

constexpr std::size_t kMaxSelectedEdges = 1500u;
constexpr std::size_t kMaxTotalEdgesPerFrame = 6000u;
constexpr std::size_t kMaxBackboneEdges = 5000u;
constexpr std::size_t kMaxTopLabelHubs = 300u;
constexpr std::size_t kMaxRenderedLabels = 24u;
constexpr double kLabelPaddingPx = 8.0;

constexpr std::size_t kMaxEgoNeighbors = 150u;
constexpr std::size_t kMaxEgoNodes = 1u + kMaxEgoNeighbors;
constexpr float kEgoMutualRadius = 0.42f;
constexpr float kEgoDirectedRadius = 0.78f;
constexpr float kEgoMaxRadius = 0.95f;
constexpr std::uint32_t kEgoSpringStepsPerFrame = 4u;
constexpr std::uint32_t kMaxEgoSpringSteps = 240u;
constexpr float kEgoConvergenceEps = 1e-4f;

constexpr std::uint32_t kOnPathBit = 1u << 26u;
constexpr std::uint32_t kOnRaceBit = 1u << 27u;
constexpr std::uint32_t kVisibleBit = 1u << 24u;
constexpr std::uint32_t kInLccBit = 1u << 25u;

struct NodeInstanceGpu {
    float x = 0.0f;
    float y = 0.0f;
    float degree_norm = 0.0f;
    std::uint32_t packed_meta = 0u;
};

static_assert(sizeof(NodeInstanceGpu) == 16);

struct EdgeInstanceGpu {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    std::uint32_t edge_type = 0u;
    float width_px = 1.4f;
    float alpha = 0.8f;
};

static_assert(sizeof(EdgeInstanceGpu) == 28);

struct BackboneEdgeGpu {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    std::uint32_t meta0 = 0u;
    std::uint32_t meta1 = 0u;
};

static_assert(sizeof(BackboneEdgeGpu) == 24);

struct BackboneCandidate {
    float score = 0.0f;
    core::DocId a = 0u;
    core::DocId b = 0u;
};

// Strict weak ordering where true means lhs has higher salience than rhs.
// Used with std::push_heap / std::pop_heap so the lowest-salience candidate sits at front().
[[nodiscard]] bool isBetterBackbone(const BackboneCandidate& lhs,
                                    const BackboneCandidate& rhs) noexcept {
    if (lhs.score != rhs.score) {
        return lhs.score > rhs.score;
    }
    if (lhs.a != rhs.a) {
        return lhs.a < rhs.a;
    }
    return lhs.b < rhs.b;
}

constexpr std::array<float, 8> kUnitQuadVertices = {
    -1.0f, -1.0f,
     1.0f, -1.0f,
    -1.0f,  1.0f,
     1.0f,  1.0f,
};

constexpr const char* kNodeVertexShader = R"glsl(
#version 330 core

layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec2 a_pos;
layout(location = 2) in float a_degree_norm;
layout(location = 3) in uint a_packed_meta;
layout(location = 4) in uint a_hop_distance;

layout(std140) uniform ThemeBlock {
    vec4 u_canvas_bg;
    vec4 u_node_default;
    vec4 u_node_selected;
    vec4 u_node_hover;
    vec4 u_edge_outgoing;
    vec4 u_edge_incoming;
    vec4 u_edge_mutual;
    vec4 u_edge_path;
    vec4 u_edge_race;
    vec4 u_params;
    vec4 u_categories[13];
    vec4 u_structural_classes[7];
};

uniform vec2 u_camera_center;
uniform vec2 u_world_to_ndc;
uniform vec2 u_px_to_ndc;
uniform float u_zoom;
uniform uint u_color_mode;
uniform uint u_sizing_mode;
uniform uint u_selected_id;
uniform uint u_hovered_id;
uniform uint u_has_selection;

out vec2 v_local_px;
out float v_radius_px;
out vec4 v_fill_color;
out vec4 v_ring_color;
flat out uint v_ring_flags;

void main() {
    uint vis_bit = (a_packed_meta >> 24u) & 1u;
    if (vis_bit == 0u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_local_px = vec2(0.0);
        v_radius_px = 0.0;
        v_fill_color = vec4(0.0);
        v_ring_color = vec4(0.0);
        v_ring_flags = 0u;
        return;
    }

    uint doc_id = uint(gl_InstanceID);
    uint comm_id = a_packed_meta & 0xFFFFu;
    uint cat_id = (a_packed_meta >> 16u) & 0x1Fu;
    uint s_cls = (a_packed_meta >> 21u) & 7u;
    uint in_lcc = (a_packed_meta >> 25u) & 1u;
    uint on_path = (a_packed_meta >> 26u) & 1u;
    uint on_race = (a_packed_meta >> 27u) & 1u;

    bool is_selected = (doc_id == u_selected_id);
    bool is_hovered = (doc_id == u_hovered_id);

    float zoom_boost = clamp(pow(max(u_zoom, 0.25), 0.24), 0.75, 2.25);
    float base_r = (u_sizing_mode == 0u)
                       ? mix(2.1, 9.2, pow(clamp(a_degree_norm, 0.0, 1.0), 0.72))
                       : 3.1;
    if (in_lcc == 0u && u_sizing_mode == 0u) {
        base_r = max(base_r * 0.85, 1.8);
    }

    float r_px = base_r * zoom_boost;
    if (on_path != 0u || on_race != 0u) {
        r_px = max(r_px * 1.25, 5.2);
    }
    if (is_hovered) {
        r_px = max(r_px * 1.35, 6.8);
    }
    if (is_selected) {
        r_px = max(r_px * 1.50, 8.0);
    }

    vec3 fill_rgb = u_node_default.rgb;
    float alpha = 0.92;

    if (u_color_mode == 0u) {
        uint cidx = 1u + (comm_id % 12u);
        uint tier = (comm_id / 12u) % 3u;
        fill_rgb = u_categories[cidx].rgb;
        if (tier == 1u) {
            fill_rgb = mix(fill_rgb, u_node_hover.rgb, 0.20);
        } else if (tier == 2u) {
            fill_rgb = mix(fill_rgb, u_node_default.rgb, 0.24);
        }
    } else if (u_color_mode == 1u) {
        fill_rgb = u_categories[min(cat_id, 12u)].rgb;
    } else if (u_color_mode == 2u) {
        fill_rgb = u_structural_classes[min(s_cls, 6u)].rgb;
    } else {
        if (a_hop_distance == 0u) {
            fill_rgb = u_node_selected.rgb;
            alpha = 1.0;
        } else if (a_hop_distance == 1u) {
            fill_rgb = u_edge_outgoing.rgb;
            alpha = 0.98;
        } else if (a_hop_distance == 2u) {
            fill_rgb = u_edge_race.rgb;
            alpha = 0.96;
        } else if (a_hop_distance == 3u) {
            fill_rgb = u_edge_incoming.rgb;
            alpha = 0.94;
        } else if (a_hop_distance == 4u) {
            fill_rgb = u_edge_mutual.rgb;
            alpha = 0.92;
        } else if (a_hop_distance <= 10u) {
            float t = float(a_hop_distance - 4u) / 6.0;
            fill_rgb = mix(u_edge_mutual.rgb, u_edge_path.rgb, t);
            alpha = 0.88;
        } else {
            fill_rgb = mix(u_node_default.rgb, u_canvas_bg.rgb, 0.58);
            alpha = 0.30;
        }
    }

    vec3 ring_rgb = u_canvas_bg.rgb;
    uint ring_flags = 0u;
    if (is_selected) {
        ring_rgb = u_node_selected.rgb;
        ring_flags = 1u;
        alpha = 1.0;
    } else if (is_hovered) {
        ring_rgb = u_node_hover.rgb;
        ring_flags = 1u;
        alpha = 1.0;
    } else if (on_race != 0u) {
        ring_rgb = u_edge_race.rgb;
        ring_flags = 1u;
        alpha = 1.0;
    } else if (on_path != 0u) {
        ring_rgb = u_edge_path.rgb;
        ring_flags = 1u;
        alpha = 1.0;
    } else {
        if (u_has_selection != 0u && u_color_mode != 3u) {
            alpha *= 0.82;
        }
        if (length(a_pos) > 1.08) {
            alpha *= 0.68;
        }
    }

    float ring_pad = (ring_flags != 0u) ? 3.2 : 1.0;
    float quad_half_px = r_px + ring_pad + 1.5;

    vec2 ndc_center = (a_pos - u_camera_center) * u_world_to_ndc;
    vec2 ndc_offset = a_corner * quad_half_px * u_px_to_ndc;
    gl_Position = vec4(ndc_center + ndc_offset, 0.0, 1.0);

    v_local_px = a_corner * quad_half_px;
    v_radius_px = r_px;
    v_fill_color = vec4(fill_rgb, alpha);
    v_ring_color = vec4(ring_rgb, 1.0);
    v_ring_flags = ring_flags;
}
)glsl";

constexpr const char* kNodeFragmentShader = R"glsl(
#version 330 core

layout(std140) uniform ThemeBlock {
    vec4 u_canvas_bg;
    vec4 u_node_default;
    vec4 u_node_selected;
    vec4 u_node_hover;
    vec4 u_edge_outgoing;
    vec4 u_edge_incoming;
    vec4 u_edge_mutual;
    vec4 u_edge_path;
    vec4 u_edge_race;
    vec4 u_params;
    vec4 u_categories[13];
    vec4 u_structural_classes[7];
};

in vec2 v_local_px;
in float v_radius_px;
in vec4 v_fill_color;
in vec4 v_ring_color;
flat in uint v_ring_flags;

out vec4 frag_color;

void main() {
    float dist = length(v_local_px);
    float aa = max(fwidth(dist), 0.45);

    if (v_ring_flags != 0u) {
        float inner_r = max(v_radius_px - 1.4, 1.0);
        float outer_r = v_radius_px + 2.4;
        float outer_cov = 1.0 - smoothstep(outer_r - aa, outer_r + aa, dist);
        if (outer_cov <= 0.004) {
            discard;
        }
        float ring_mix = smoothstep(inner_r - aa, inner_r + aa, dist);
        vec3 gap_rgb = mix(v_fill_color.rgb, u_canvas_bg.rgb, 0.35);
        float gap_mask = smoothstep(v_radius_px - 0.6 - aa, v_radius_px - 0.6 + aa, dist) *
                         (1.0 - smoothstep(v_radius_px + 0.5 - aa, v_radius_px + 0.5 + aa, dist));
        vec3 col = mix(v_fill_color.rgb, v_ring_color.rgb, ring_mix);
        col = mix(col, gap_rgb, gap_mask * 0.45);
        frag_color = vec4(col, outer_cov);
        return;
    }

    float cov = 1.0 - smoothstep(v_radius_px - aa, v_radius_px + aa, dist);
    if (cov <= 0.004) {
        discard;
    }

    vec3 col = v_fill_color.rgb;
    if (v_radius_px > 3.6) {
        float rim = smoothstep(v_radius_px - 1.1 - aa, v_radius_px - 0.2 + aa, dist);
        col = mix(col, u_canvas_bg.rgb, rim * 0.40);
    }
    frag_color = vec4(col, v_fill_color.a * cov);
}
)glsl";

constexpr const char* kEdgeVertexShader = R"glsl(
#version 330 core

layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec2 a_p0;
layout(location = 2) in vec2 a_p1;
layout(location = 3) in uint a_edge_type;
layout(location = 4) in float a_width_px;
layout(location = 5) in float a_alpha;

layout(std140) uniform ThemeBlock {
    vec4 u_canvas_bg;
    vec4 u_node_default;
    vec4 u_node_selected;
    vec4 u_node_hover;
    vec4 u_edge_outgoing;
    vec4 u_edge_incoming;
    vec4 u_edge_mutual;
    vec4 u_edge_path;
    vec4 u_edge_race;
    vec4 u_params;
    vec4 u_categories[13];
    vec4 u_structural_classes[7];
};

uniform vec2 u_camera_center;
uniform vec2 u_world_to_ndc;
uniform vec2 u_px_to_ndc;
uniform vec2 u_viewport_px;

out float v_perp_px;
out float v_half_w_px;
out float v_t;
out vec4 v_color;

void main() {
    vec2 ndc0 = (a_p0 - u_camera_center) * u_world_to_ndc;
    vec2 ndc1 = (a_p1 - u_camera_center) * u_world_to_ndc;

    vec2 delta_px = (ndc1 - ndc0) * 0.5 * u_viewport_px;
    float seg_len = length(delta_px);
    if (seg_len < 0.5) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_perp_px = 0.0;
        v_half_w_px = 0.0;
        v_t = 0.0;
        v_color = vec4(0.0);
        return;
    }

    vec2 dir = delta_px / seg_len;
    vec2 perp = vec2(-dir.y, dir.x);
    float half_w = a_width_px * 0.5;
    float pad_half_w = half_w + 1.1;

    float t = a_corner.x * 0.5 + 0.5;
    vec2 ndc_pos = mix(ndc0, ndc1, t) + perp * (a_corner.y * pad_half_w) * u_px_to_ndc;
    gl_Position = vec4(ndc_pos, 0.0, 1.0);

    v_perp_px = a_corner.y * pad_half_w;
    v_half_w_px = half_w;
    v_t = t;

    vec3 edge_rgb = u_edge_outgoing.rgb;
    if (a_edge_type == 1u) {
        edge_rgb = u_edge_incoming.rgb;
    } else if (a_edge_type == 2u) {
        edge_rgb = u_edge_mutual.rgb;
    } else if (a_edge_type == 3u) {
        edge_rgb = u_edge_path.rgb;
    } else if (a_edge_type == 4u) {
        edge_rgb = u_edge_race.rgb;
    }
    v_color = vec4(edge_rgb, a_alpha);
}
)glsl";

constexpr const char* kEdgeFragmentShader = R"glsl(
#version 330 core

in float v_perp_px;
in float v_half_w_px;
in float v_t;
in vec4 v_color;

out vec4 frag_color;

void main() {
    float aa = max(fwidth(v_perp_px), 0.45);
    float cov = 1.0 - smoothstep(v_half_w_px - aa, v_half_w_px + aa, abs(v_perp_px));
    if (cov <= 0.004) {
        discard;
    }
    float dir_fade = mix(0.62, 1.0, v_t);
    frag_color = vec4(v_color.rgb, v_color.a * cov * dir_fade);
}
)glsl";

constexpr const char* kBackboneVertexShader = R"glsl(
#version 330 core

layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec2 a_p0;
layout(location = 2) in vec2 a_p1;
layout(location = 3) in uint a_meta0;
layout(location = 4) in uint a_meta1;

layout(std140) uniform ThemeBlock {
    vec4 u_canvas_bg;
    vec4 u_node_default;
    vec4 u_node_selected;
    vec4 u_node_hover;
    vec4 u_edge_outgoing;
    vec4 u_edge_incoming;
    vec4 u_edge_mutual;
    vec4 u_edge_path;
    vec4 u_edge_race;
    vec4 u_params;
    vec4 u_categories[13];
    vec4 u_structural_classes[7];
};

uniform vec2 u_camera_center;
uniform vec2 u_world_to_ndc;
uniform vec2 u_px_to_ndc;
uniform vec2 u_viewport_px;
uniform uint u_color_mode;
uniform uint u_has_selection;

out float v_perp_px;
out float v_half_w_px;
out vec4 v_color;

vec3 resolveEndpointColor(uint meta) {
    uint comm_id = meta & 0xFFFFu;
    uint cat_id = (meta >> 16u) & 0x1Fu;
    uint s_cls = (meta >> 21u) & 7u;
    vec3 col = u_node_default.rgb;
    if (u_color_mode == 0u) {
        col = u_categories[1u + (comm_id % 12u)].rgb;
    } else if (u_color_mode == 1u) {
        col = u_categories[min(cat_id, 12u)].rgb;
    } else if (u_color_mode == 2u) {
        col = u_structural_classes[min(s_cls, 6u)].rgb;
    }
    return mix(col, u_node_default.rgb, 0.48);
}

void main() {
    uint vis0 = (a_meta0 >> 24u) & 1u;
    uint vis1 = (a_meta1 >> 24u) & 1u;
    if (vis0 == 0u || vis1 == 0u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_perp_px = 0.0;
        v_half_w_px = 0.0;
        v_color = vec4(0.0);
        return;
    }

    vec2 ndc0 = (a_p0 - u_camera_center) * u_world_to_ndc;
    vec2 ndc1 = (a_p1 - u_camera_center) * u_world_to_ndc;
    vec2 delta_px = (ndc1 - ndc0) * 0.5 * u_viewport_px;
    float seg_len = length(delta_px);
    if (seg_len < 0.75) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_perp_px = 0.0;
        v_half_w_px = 0.0;
        v_color = vec4(0.0);
        return;
    }

    vec2 dir = delta_px / seg_len;
    vec2 perp = vec2(-dir.y, dir.x);
    float half_w = 0.50;
    float pad_half_w = half_w + 0.90;

    float t = a_corner.x * 0.5 + 0.5;
    vec2 ndc_pos = mix(ndc0, ndc1, t) + perp * (a_corner.y * pad_half_w) * u_px_to_ndc;
    gl_Position = vec4(ndc_pos, 0.0, 1.0);

    vec3 col0 = resolveEndpointColor(a_meta0);
    vec3 col1 = resolveEndpointColor(a_meta1);
    float alpha = (u_params.x > 0.5) ? 0.09 : 0.11;
    if (u_has_selection != 0u) {
        alpha *= 0.72;
    }

    v_perp_px = a_corner.y * pad_half_w;
    v_half_w_px = half_w;
    v_color = vec4(mix(col0, col1, t), alpha);
}
)glsl";

constexpr const char* kBackboneFragmentShader = R"glsl(
#version 330 core

in float v_perp_px;
in float v_half_w_px;
in vec4 v_color;

out vec4 frag_color;

void main() {
    float aa = max(fwidth(v_perp_px), 0.45);
    float cov = 1.0 - smoothstep(v_half_w_px - aa, v_half_w_px + aa, abs(v_perp_px));
    if (cov <= 0.004) {
        discard;
    }
    frag_color = vec4(v_color.rgb, v_color.a * cov);
}
)glsl";

constexpr const char* kGlowVertexShader = R"glsl(
#version 330 core

layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec2 a_pos;
layout(location = 2) in float a_degree_norm;
layout(location = 3) in uint a_packed_meta;
layout(location = 4) in uint a_hop_distance;

layout(std140) uniform ThemeBlock {
    vec4 u_canvas_bg;
    vec4 u_node_default;
    vec4 u_node_selected;
    vec4 u_node_hover;
    vec4 u_edge_outgoing;
    vec4 u_edge_incoming;
    vec4 u_edge_mutual;
    vec4 u_edge_path;
    vec4 u_edge_race;
    vec4 u_params;
    vec4 u_categories[13];
    vec4 u_structural_classes[7];
};

uniform vec2 u_camera_center;
uniform vec2 u_world_to_ndc;
uniform vec2 u_px_to_ndc;
uniform float u_zoom;
uniform uint u_color_mode;
uniform uint u_sizing_mode;
uniform uint u_selected_id;
uniform uint u_hovered_id;
uniform uint u_has_selection;

out vec2 v_uv;
out vec4 v_halo_color;

void main() {
    uint vis_bit = (a_packed_meta >> 24u) & 1u;
    if (vis_bit == 0u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_uv = vec2(0.0);
        v_halo_color = vec4(0.0);
        return;
    }

    uint doc_id = uint(gl_InstanceID);
    uint on_path = (a_packed_meta >> 26u) & 1u;
    uint on_race = (a_packed_meta >> 27u) & 1u;
    bool is_selected = (doc_id == u_selected_id);
    bool is_hovered = (doc_id == u_hovered_id);

    if (a_degree_norm <= 0.25 && !is_selected && !is_hovered &&
        on_path == 0u && on_race == 0u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_uv = vec2(0.0);
        v_halo_color = vec4(0.0);
        return;
    }

    uint comm_id = a_packed_meta & 0xFFFFu;
    uint cat_id = (a_packed_meta >> 16u) & 0x1Fu;
    uint s_cls = (a_packed_meta >> 21u) & 7u;
    uint in_lcc = (a_packed_meta >> 25u) & 1u;

    float zoom_boost = clamp(pow(max(u_zoom, 0.25), 0.24), 0.75, 2.25);
    float base_r = (u_sizing_mode == 0u)
                       ? mix(2.1, 9.2, pow(clamp(a_degree_norm, 0.0, 1.0), 0.72))
                       : 3.1;
    if (in_lcc == 0u && u_sizing_mode == 0u) {
        base_r = max(base_r * 0.85, 1.8);
    }
    float r_px = base_r * zoom_boost;

    vec3 halo_rgb = u_node_default.rgb;
    if (u_color_mode == 0u) {
        halo_rgb = u_categories[1u + (comm_id % 12u)].rgb;
    } else if (u_color_mode == 1u) {
        halo_rgb = u_categories[min(cat_id, 12u)].rgb;
    } else if (u_color_mode == 2u) {
        halo_rgb = u_structural_classes[min(s_cls, 6u)].rgb;
    } else {
        if (a_hop_distance == 0u) {
            halo_rgb = u_node_selected.rgb;
        } else if (a_hop_distance == 1u) {
            halo_rgb = u_edge_outgoing.rgb;
        } else if (a_hop_distance == 2u) {
            halo_rgb = u_edge_race.rgb;
        } else if (a_hop_distance == 3u) {
            halo_rgb = u_edge_incoming.rgb;
        } else if (a_hop_distance <= 10u) {
            halo_rgb = u_edge_mutual.rgb;
        }
    }

    float hub_t = clamp((a_degree_norm - 0.25) / 0.75, 0.0, 1.0);
    float halo_alpha = mix(0.16, 0.32, hub_t);
    float halo_r_px = r_px * mix(2.2, 2.9, hub_t) + 3.0;

    if (u_color_mode == 3u && a_hop_distance > 10u) {
        halo_alpha *= 0.18;
    } else if (u_has_selection != 0u) {
        halo_alpha *= 0.75;
    }

    if (on_path != 0u) {
        halo_rgb = u_edge_path.rgb;
        halo_alpha = 0.34;
        halo_r_px = max(r_px * 2.7, 15.0);
    }
    if (on_race != 0u) {
        halo_rgb = u_edge_race.rgb;
        halo_alpha = 0.34;
        halo_r_px = max(r_px * 2.7, 15.0);
    }
    if (is_hovered) {
        halo_rgb = u_node_hover.rgb;
        halo_alpha = 0.45;
        halo_r_px = max(r_px * 3.0, 18.0);
    }
    if (is_selected) {
        halo_rgb = u_node_selected.rgb;
        halo_alpha = 0.45;
        halo_r_px = max(r_px * 3.2, 22.0);
    }

    vec2 ndc_center = (a_pos - u_camera_center) * u_world_to_ndc;
    vec2 ndc_offset = a_corner * halo_r_px * u_px_to_ndc;
    gl_Position = vec4(ndc_center + ndc_offset, 0.0, 1.0);

    v_uv = a_corner;
    v_halo_color = vec4(halo_rgb, halo_alpha);
}
)glsl";

constexpr const char* kGlowFragmentShader = R"glsl(
#version 330 core

in vec2 v_uv;
in vec4 v_halo_color;

out vec4 frag_color;

void main() {
    float d = length(v_uv);
    if (d >= 1.0) {
        discard;
    }
    float falloff = exp(-3.4 * d * d) * (1.0 - smoothstep(0.75, 1.0, d));
    float alpha = v_halo_color.a * falloff;
    if (alpha <= 0.002) {
        discard;
    }
    frag_color = vec4(v_halo_color.rgb, alpha);
}
)glsl";

[[nodiscard]] std::uint32_t packNodeMeta(const core::NodeMeta& meta) noexcept {
    const std::uint32_t comm = static_cast<std::uint32_t>(meta.community_id) & 0xFFFFu;
    const std::uint32_t cat =
        std::min<std::uint32_t>(meta.primary_category_id, 31u) & 0x1Fu;
    const std::uint32_t s_cls =
        std::min<std::uint32_t>(meta.structural_class, 7u) & 0x07u;
    const std::uint32_t in_lcc = meta.isInLargestComponent() ? kInLccBit : 0u;

    return comm | (cat << 16u) | (s_cls << 21u) | kVisibleBit | in_lcc;
}

[[nodiscard]] bool isClassAllowed(std::uint8_t mask, std::uint8_t s_cls) noexcept {
    if (s_cls >= core::kStructuralClassCount) {
        return false;
    }
    return ((static_cast<unsigned>(mask) >> s_cls) & 1u) != 0u;
}

}  // namespace

struct GraphViewport::Impl {
    enum class EgoRelation : std::uint8_t {
        Center = 0,
        Mutual = 1,
        Outgoing = 2,
        Incoming = 3,
    };

    struct EgoEdge {
        core::DocId u = 0u;
        core::DocId v = 0u;
        std::uint16_t u_slot = 0u;
        std::uint16_t v_slot = 0u;
        bool is_mutual = false;
    };

    const storage::MappedGraphStore* store = nullptr;
    SpatialIndex spatial_index;

    theme::ThemePalette theme = theme::ThemePalette::obsidianDark();
    theme::GlThemeUniformBlock theme_uniforms = theme.packGlUniforms();

    ColorMode color_mode = ColorMode::Community;
    NodeSizingMode sizing_mode = NodeSizingMode::DegreeScaled;
    ViewMode view_mode = ViewMode::GlobalMap;
    bool ego_spring_enabled = true;
    std::uint8_t structural_mask = 0x7Fu;
    int category_filter = -1;
    bool interaction_locked = false;

    core::DocId selected_id = core::kInvalidDocId;
    core::DocId hovered_id = core::kInvalidDocId;

    std::vector<core::DocId> optimal_path;
    std::vector<core::DocId> player_trail;
    std::vector<std::uint8_t> hop_distances;
    std::vector<std::uint8_t> visible_mask;
    std::vector<std::uint8_t> subset_mask;
    std::vector<core::Vec2f> active_coords;
    std::vector<core::DocId> top_label_hubs;
    std::vector<std::pair<core::DocId, core::DocId>> backbone_pairs;
    std::vector<NodeInstanceGpu> nodes_staging;
    std::vector<EdgeInstanceGpu> edges_staging;
    std::vector<BackboneEdgeGpu> backbone_staging;

    // Local Ego subgraph state (<= 151 nodes: center at index 0 + up to 150 neighbors).
    core::DocId ego_center_id = core::kInvalidDocId;
    std::vector<core::DocId> ego_nodes;
    std::vector<EgoRelation> ego_relations;
    std::vector<std::int16_t> ego_slot;
    std::vector<EgoEdge> ego_edges;

    bool show_labels = true;
    QString label_font_family = QStringLiteral("IBM Plex Sans");

    float bounds_min_x = -1.5f;
    float bounds_min_y = -1.5f;
    float bounds_max_x = 1.5f;
    float bounds_max_y = 1.5f;

    float center_x = 0.0f;
    float center_y = 0.0f;
    float zoom = 1.0f;
    float target_center_x = 0.0f;
    float target_center_y = 0.0f;
    float target_zoom = 1.0f;

    float bookmarked_global_center_x = 0.0f;
    float bookmarked_global_center_y = 0.0f;
    float bookmarked_global_zoom = 1.0f;
    bool has_global_bookmark = false;

    QTimer anim_timer;
    bool camera_anim_active = false;
    bool ego_spring_active = false;
    std::uint32_t ego_spring_steps_done = 0u;
    bool spatial_index_dirty = false;

    bool dragging = false;
    QPointF press_pos{};
    QPointF last_mouse_pos{};

    bool gl_initialized = false;
    bool nodes_gpu_dirty = false;
    bool hops_gpu_dirty = false;
    bool theme_dirty = true;
    bool edges_dirty = false;
    bool backbone_dirty = false;

    GLuint quad_vbo = 0u;
    GLuint theme_ubo = 0u;

    GLuint node_program = 0u;
    GLuint node_vao = 0u;
    GLuint node_instance_vbo = 0u;
    GLuint hop_vbo = 0u;
    GLsizei node_gpu_count = 0;

    GLuint glow_program = 0u;

    GLuint backbone_program = 0u;
    GLuint backbone_vao = 0u;
    GLuint backbone_vbo = 0u;
    GLsizei backbone_gpu_count = 0;

    GLuint edge_program = 0u;
    GLuint edge_vao = 0u;
    GLuint edge_instance_vbo = 0u;
    GLsizei edge_gpu_count = 0;

    GLint u_node_camera_center = -1;
    GLint u_node_world_to_ndc = -1;
    GLint u_node_px_to_ndc = -1;
    GLint u_node_zoom = -1;
    GLint u_node_color_mode = -1;
    GLint u_node_sizing_mode = -1;
    GLint u_node_selected_id = -1;
    GLint u_node_hovered_id = -1;
    GLint u_node_has_selection = -1;

    GLint u_glow_camera_center = -1;
    GLint u_glow_world_to_ndc = -1;
    GLint u_glow_px_to_ndc = -1;
    GLint u_glow_zoom = -1;
    GLint u_glow_color_mode = -1;
    GLint u_glow_sizing_mode = -1;
    GLint u_glow_selected_id = -1;
    GLint u_glow_hovered_id = -1;
    GLint u_glow_has_selection = -1;

    GLint u_backbone_camera_center = -1;
    GLint u_backbone_world_to_ndc = -1;
    GLint u_backbone_px_to_ndc = -1;
    GLint u_backbone_viewport_px = -1;
    GLint u_backbone_color_mode = -1;
    GLint u_backbone_has_selection = -1;

    GLint u_edge_camera_center = -1;
    GLint u_edge_world_to_ndc = -1;
    GLint u_edge_px_to_ndc = -1;
    GLint u_edge_viewport_px = -1;

    [[nodiscard]] float computeBaseScale(float vw, float vh) const noexcept {
        if (view_mode == ViewMode::LocalEgo) {
            // LocalEgo subgraph is bounded within [-1, +1] world units.
            return 0.90f * std::min(vw, vh) * 0.5f;
        }
        const float span_x = std::max(bounds_max_x - bounds_min_x, 1e-3f);
        const float span_y = std::max(bounds_max_y - bounds_min_y, 1e-3f);
        return 0.90f * std::min(vw / span_x, vh / span_y);
    }

    [[nodiscard]] core::Vec2f screenToWorld(
        const QPointF& pos, float cx, float cy, float z, float vw, float vh) const noexcept {
        const float scale = std::max(z * computeBaseScale(vw, vh), 1e-5f);
        const float wx = cx + (static_cast<float>(pos.x()) - 0.5f * vw) / scale;
        const float wy = cy - (static_cast<float>(pos.y()) - 0.5f * vh) / scale;
        return core::Vec2f{wx, wy};
    }

    [[nodiscard]] bool isNodeVisible(core::DocId id) const noexcept {
        return id < visible_mask.size() && visible_mask[id] != 0u;
    }

    [[nodiscard]] bool passesAttributeFilters(
        core::DocId id, const core::NodeMeta& meta) const noexcept {
        if (!isClassAllowed(structural_mask, meta.structural_class)) {
            return false;
        }
        if (category_filter >= 0 &&
            static_cast<int>(meta.primary_category_id) != category_filter) {
            return false;
        }
        if (!subset_mask.empty() && (id >= subset_mask.size() || subset_mask[id] == 0u)) {
            return false;
        }
        return true;
    }

    void updateAnimTimerState() {
        if (camera_anim_active || ego_spring_active) {
            if (!anim_timer.isActive()) {
                anim_timer.start();
            }
        } else {
            if (anim_timer.isActive()) {
                anim_timer.stop();
            }
        }
    }

    void rebuildSpatialIndex() {
        if (store == nullptr || !store->isLoaded() || active_coords.empty()) {
            spatial_index.clear();
            spatial_index_dirty = false;
            return;
        }
        if (view_mode == ViewMode::LocalEgo) {
            spatial_index.build(active_coords, -1.0f, -1.0f, 1.0f, 1.0f);
        } else {
            spatial_index.build(
                active_coords, bounds_min_x, bounds_min_y, bounds_max_x, bounds_max_y);
        }
        spatial_index_dirty = false;
    }

    void rebuildVisibleMask() {
        if (store == nullptr || !store->isLoaded()) {
            visible_mask.clear();
            return;
        }
        const auto& graph = store->graph();
        const std::size_t n = graph.nodeCount();
        visible_mask.resize(n);

        bool vis_bits_changed = false;
        const bool is_ego = (view_mode == ViewMode::LocalEgo);

        for (std::size_t i = 0u; i < n; ++i) {
            const auto doc_id = static_cast<core::DocId>(i);
            const auto& meta = graph.meta(doc_id);
            bool vis = false;
            if (is_ego) {
                if (doc_id == selected_id && graph.validDoc(selected_id)) {
                    vis = true;
                } else if (i < ego_slot.size() && ego_slot[i] >= 0) {
                    vis = passesAttributeFilters(doc_id, meta);
                }
            } else {
                vis = passesAttributeFilters(doc_id, meta);
            }

            visible_mask[i] = vis ? 1u : 0u;
            if (i < nodes_staging.size()) {
                const std::uint32_t old_meta = nodes_staging[i].packed_meta;
                const std::uint32_t next_meta =
                    vis ? (old_meta | kVisibleBit) : (old_meta & ~kVisibleBit);
                if (next_meta != old_meta) {
                    nodes_staging[i].packed_meta = next_meta;
                    vis_bits_changed = true;
                }
            }
        }

        if (vis_bits_changed) {
            nodes_gpu_dirty = true;
            if (backbone_pairs.size() == backbone_staging.size() && !backbone_staging.empty()) {
                for (std::size_t k = 0u; k < backbone_pairs.size(); ++k) {
                    const auto [a, b] = backbone_pairs[k];
                    if (a < nodes_staging.size() && b < nodes_staging.size()) {
                        backbone_staging[k].meta0 = nodes_staging[a].packed_meta;
                        backbone_staging[k].meta1 = nodes_staging[b].packed_meta;
                    }
                }
                backbone_dirty = true;
            }
        }

        if (hovered_id != core::kInvalidDocId && !isNodeVisible(hovered_id)) {
            hovered_id = core::kInvalidDocId;
            QToolTip::hideText();
        }
    }

    void clearEgoSlotMarks() noexcept {
        for (const core::DocId doc_id : ego_nodes) {
            if (doc_id < ego_slot.size()) {
                ego_slot[doc_id] = -1;
            }
        }
        ego_nodes.clear();
        ego_relations.clear();
        ego_edges.clear();
        ego_center_id = core::kInvalidDocId;
    }

    void applyRadialEgoPositions() {
        if (ego_nodes.empty()) {
            return;
        }

        std::vector<std::size_t> mutual_idx;
        std::vector<std::size_t> outgoing_idx;
        std::vector<std::size_t> incoming_idx;
        mutual_idx.reserve(ego_nodes.size());
        outgoing_idx.reserve(ego_nodes.size());
        incoming_idx.reserve(ego_nodes.size());

        for (std::size_t i = 0u; i < ego_nodes.size(); ++i) {
            switch (ego_relations[i]) {
                case EgoRelation::Center:
                    break;
                case EgoRelation::Mutual:
                    mutual_idx.push_back(i);
                    break;
                case EgoRelation::Outgoing:
                    outgoing_idx.push_back(i);
                    break;
                case EgoRelation::Incoming:
                    incoming_idx.push_back(i);
                    break;
            }
        }

        auto assignPos = [&](std::size_t slot_idx, core::Vec2f p) {
            const core::DocId doc_id = ego_nodes[slot_idx];
            if (doc_id < active_coords.size()) {
                active_coords[doc_id] = p;
            }
            if (doc_id < nodes_staging.size()) {
                nodes_staging[doc_id].x = p.x;
                nodes_staging[doc_id].y = p.y;
            }
        };

        assignPos(0u, core::Vec2f{0.0f, 0.0f});

        constexpr float kPi = std::numbers::pi_v<float>;
        constexpr float kHalfArc = 0.40f * kPi;

        if (!mutual_idx.empty()) {
            const float step = (2.0f * kPi) / static_cast<float>(mutual_idx.size());
            for (std::size_t k = 0u; k < mutual_idx.size(); ++k) {
                const float angle = step * static_cast<float>(k);
                assignPos(
                    mutual_idx[k],
                    core::Vec2f{kEgoMutualRadius * std::cos(angle),
                                kEgoMutualRadius * std::sin(angle)});
            }
        }

        if (outgoing_idx.size() == 1u) {
            assignPos(outgoing_idx[0], core::Vec2f{kEgoDirectedRadius, 0.0f});
        } else if (outgoing_idx.size() > 1u) {
            const float denom = static_cast<float>(outgoing_idx.size() - 1u);
            for (std::size_t k = 0u; k < outgoing_idx.size(); ++k) {
                const float t = static_cast<float>(k) / denom;
                const float angle = -kHalfArc + t * (2.0f * kHalfArc);
                assignPos(
                    outgoing_idx[k],
                    core::Vec2f{kEgoDirectedRadius * std::cos(angle),
                                kEgoDirectedRadius * std::sin(angle)});
            }
        }

        if (incoming_idx.size() == 1u) {
            assignPos(incoming_idx[0], core::Vec2f{-kEgoDirectedRadius, 0.0f});
        } else if (incoming_idx.size() > 1u) {
            const float denom = static_cast<float>(incoming_idx.size() - 1u);
            for (std::size_t k = 0u; k < incoming_idx.size(); ++k) {
                const float t = static_cast<float>(k) / denom;
                const float angle = (kPi - kHalfArc) + t * (2.0f * kHalfArc);
                assignPos(
                    incoming_idx[k],
                    core::Vec2f{kEgoDirectedRadius * std::cos(angle),
                                kEgoDirectedRadius * std::sin(angle)});
            }
        }

        nodes_gpu_dirty = true;
    }

    void rebuildEgoGraphAndLayout(bool reset_all_active_coords) {
        const std::size_t n = (store != nullptr && store->isLoaded())
                                  ? store->graph().nodeCount()
                                  : active_coords.size();

        if (reset_all_active_coords) {
            // Park non-ego nodes outside the r <= 0.95 circle so SpatialIndex stays focused on [-1, 1].
            active_coords.assign(n, core::Vec2f{-1.0f, -1.0f});
            for (NodeInstanceGpu& inst : nodes_staging) {
                inst.x = -1.0f;
                inst.y = -1.0f;
            }
        } else {
            for (const core::DocId doc_id : ego_nodes) {
                if (doc_id < active_coords.size()) {
                    active_coords[doc_id] = core::Vec2f{-1.0f, -1.0f};
                }
                if (doc_id < nodes_staging.size()) {
                    nodes_staging[doc_id].x = -1.0f;
                    nodes_staging[doc_id].y = -1.0f;
                }
            }
        }

        clearEgoSlotMarks();

        center_x = 0.0f;
        center_y = 0.0f;
        zoom = 1.0f;
        target_center_x = 0.0f;
        target_center_y = 0.0f;
        target_zoom = 1.0f;
        camera_anim_active = false;
        ego_spring_active = false;
        ego_spring_steps_done = 0u;

        if (store != nullptr && store->isLoaded() && store->graph().validDoc(selected_id)) {
            const auto& graph = store->graph();
            if (ego_slot.size() != n) {
                ego_slot.assign(n, -1);
            }

            struct NeighborCand {
                core::DocId doc_id = 0u;
                EgoRelation rel = EgoRelation::Outgoing;
                std::uint64_t total_deg = 0u;
            };

            const auto out_n = graph.outNeighbors(selected_id);
            const auto in_n = graph.inNeighbors(selected_id);
            std::vector<NeighborCand> candidates;
            candidates.reserve(out_n.size() + in_n.size());

            for (const core::DocId v : out_n) {
                if (v == selected_id || !graph.validDoc(v)) {
                    continue;
                }
                const bool mutual = graph.hasEdge(v, selected_id);
                const auto& mv = graph.meta(v);
                candidates.push_back(NeighborCand{
                    v,
                    mutual ? EgoRelation::Mutual : EgoRelation::Outgoing,
                    static_cast<std::uint64_t>(mv.in_degree) + mv.out_degree,
                });
            }

            for (const core::DocId u : in_n) {
                if (u == selected_id || !graph.validDoc(u) || graph.hasEdge(selected_id, u)) {
                    continue;
                }
                const auto& mu = graph.meta(u);
                candidates.push_back(NeighborCand{
                    u,
                    EgoRelation::Incoming,
                    static_cast<std::uint64_t>(mu.in_degree) + mu.out_degree,
                });
            }

            auto rank_cmp = [](const NeighborCand& lhs, const NeighborCand& rhs) noexcept {
                const bool lhs_mut = (lhs.rel == EgoRelation::Mutual);
                const bool rhs_mut = (rhs.rel == EgoRelation::Mutual);
                if (lhs_mut != rhs_mut) {
                    return lhs_mut;
                }
                if (lhs.total_deg != rhs.total_deg) {
                    return lhs.total_deg > rhs.total_deg;
                }
                return lhs.doc_id < rhs.doc_id;
            };

            const std::size_t keep = std::min<std::size_t>(candidates.size(), kMaxEgoNeighbors);
            if (keep < candidates.size()) {
                std::ranges::partial_sort(
                    candidates.begin(),
                    candidates.begin() + static_cast<std::ptrdiff_t>(keep),
                    candidates.end(),
                    rank_cmp);
            } else {
                std::ranges::sort(candidates, rank_cmp);
            }

            ego_center_id = selected_id;
            ego_nodes.reserve(1u + keep);
            ego_relations.reserve(1u + keep);

            ego_nodes.push_back(selected_id);
            ego_relations.push_back(EgoRelation::Center);
            ego_slot[selected_id] = 0;

            for (std::size_t idx = 0u; idx < keep; ++idx) {
                const core::DocId nid = candidates[idx].doc_id;
                ego_slot[nid] = static_cast<std::int16_t>(ego_nodes.size());
                ego_nodes.push_back(nid);
                ego_relations.push_back(candidates[idx].rel);
            }

            for (std::size_t u_idx = 0u; u_idx < ego_nodes.size(); ++u_idx) {
                const core::DocId u = ego_nodes[u_idx];
                for (const core::DocId v : graph.outNeighbors(u)) {
                    if (v == u || v >= ego_slot.size()) {
                        continue;
                    }
                    const std::int16_t v_slot = ego_slot[v];
                    if (v_slot < 0) {
                        continue;
                    }
                    ego_edges.push_back(EgoEdge{
                        u,
                        v,
                        static_cast<std::uint16_t>(u_idx),
                        static_cast<std::uint16_t>(v_slot),
                        graph.hasEdge(v, u),
                    });
                }
            }

            applyRadialEgoPositions();
            if (ego_spring_enabled && ego_nodes.size() > 1u) {
                ego_spring_active = true;
            }
        }

        rebuildVisibleMask();
        rebuildSpatialIndex();
        nodes_gpu_dirty = true;
        edges_dirty = true;
        updateAnimTimerState();
    }

    // Runs up to 4 damped Fruchterman-Reingold spring steps on the <= 151 ego vertices.
    // Returns true if relaxation should continue on the next frame.
    [[nodiscard]] bool stepEgoSpringBatch() {
        const std::size_t k_count = ego_nodes.size();
        if (k_count <= 1u || ego_spring_steps_done >= kMaxEgoSpringSteps) {
            return false;
        }

        std::array<core::Vec2f, kMaxEgoNodes> pos{};
        std::array<core::Vec2f, kMaxEgoNodes> disp{};
        for (std::size_t i = 0u; i < k_count; ++i) {
            const core::DocId doc_id = ego_nodes[i];
            pos[i] = (doc_id < active_coords.size()) ? active_coords[doc_id] : core::Vec2f{};
        }
        pos[0] = core::Vec2f{0.0f, 0.0f};  // Center vertex stays pinned at the origin.

        const float k = std::clamp(
            0.85f * std::sqrt(2.83f / static_cast<float>(k_count)), 0.12f, 0.46f);
        const float k_sq = k * k;
        const float star_weight = 1.25f / std::sqrt(static_cast<float>(k_count));
        constexpr float kCrossWeight = 0.45f;
        constexpr float kRadialAnchorWeight = 0.25f;
        constexpr float kDamping = 0.08f;

        bool converged = false;
        for (std::uint32_t sub = 0u;
             sub < kEgoSpringStepsPerFrame && ego_spring_steps_done < kMaxEgoSpringSteps;
             ++sub) {
            disp.fill(core::Vec2f{0.0f, 0.0f});

            for (std::size_t i = 0u; i < k_count; ++i) {
                for (std::size_t j = i + 1u; j < k_count; ++j) {
                    float dx = pos[i].x - pos[j].x;
                    float dy = pos[i].y - pos[j].y;
                    float dist_sq = dx * dx + dy * dy;
                    if (dist_sq < 1e-8f) {
                        const float ang = static_cast<float>(i * 37u + j * 13u) * 0.1f;
                        dx = 1e-4f * std::cos(ang);
                        dy = 1e-4f * std::sin(ang);
                        dist_sq = 1e-8f;
                    }
                    const float safe_dist_sq = std::max(dist_sq, 1e-4f);
                    const float rep = k_sq / safe_dist_sq;
                    const float fx = dx * rep;
                    const float fy = dy * rep;
                    disp[i].x += fx;
                    disp[i].y += fy;
                    disp[j].x -= fx;
                    disp[j].y -= fy;
                }
            }

            for (const EgoEdge& edge : ego_edges) {
                if (edge.u_slot >= k_count || edge.v_slot >= k_count) {
                    continue;
                }
                const float dx = pos[edge.v_slot].x - pos[edge.u_slot].x;
                const float dy = pos[edge.v_slot].y - pos[edge.u_slot].y;
                const float dist = std::hypot(dx, dy);
                if (dist <= 1e-6f) {
                    continue;
                }
                const bool touches_center = (edge.u_slot == 0u || edge.v_slot == 0u);
                float weight = touches_center ? star_weight : kCrossWeight;
                if (edge.is_mutual) {
                    weight *= 0.65f;
                }
                const float attr = weight * (dist / k);
                const float fx = dx * attr;
                const float fy = dy * attr;
                disp[edge.u_slot].x += fx;
                disp[edge.u_slot].y += fy;
                disp[edge.v_slot].x -= fx;
                disp[edge.v_slot].y -= fy;
            }

            for (std::size_t i = 1u; i < k_count; ++i) {
                const float r = std::hypot(pos[i].x, pos[i].y);
                if (r <= 1e-5f) {
                    continue;
                }
                const float target_r = (ego_relations[i] == EgoRelation::Mutual)
                                           ? kEgoMutualRadius
                                           : kEgoDirectedRadius;
                const float radial_pull = kRadialAnchorWeight * (target_r - r) / r;
                disp[i].x += pos[i].x * radial_pull;
                disp[i].y += pos[i].y * radial_pull;
            }

            const float progress =
                static_cast<float>(ego_spring_steps_done) /
                static_cast<float>(kMaxEgoSpringSteps);
            const float cooling = std::max(0.0f, 1.0f - progress);
            const float max_step = 0.035f * cooling * cooling;

            float max_disp = 0.0f;
            for (std::size_t i = 1u; i < k_count; ++i) {
                float dx = disp[i].x * kDamping;
                float dy = disp[i].y * kDamping;
                const float step_len = std::hypot(dx, dy);
                if (step_len > max_step && step_len > 1e-8f) {
                    const float s = max_step / step_len;
                    dx *= s;
                    dy *= s;
                }
                float nx = pos[i].x + dx;
                float ny = pos[i].y + dy;
                const float r = std::hypot(nx, ny);
                if (r > kEgoMaxRadius) {
                    const float s = kEgoMaxRadius / r;
                    nx *= s;
                    ny *= s;
                }
                max_disp = std::max(max_disp, std::hypot(nx - pos[i].x, ny - pos[i].y));
                pos[i] = core::Vec2f{nx, ny};
            }

            ++ego_spring_steps_done;
            if (max_disp < kEgoConvergenceEps) {
                converged = true;
                break;
            }
        }

        for (std::size_t i = 0u; i < k_count; ++i) {
            const core::DocId doc_id = ego_nodes[i];
            if (doc_id < active_coords.size()) {
                active_coords[doc_id] = pos[i];
            }
            if (doc_id < nodes_staging.size()) {
                nodes_staging[doc_id].x = pos[i].x;
                nodes_staging[doc_id].y = pos[i].y;
            }
        }
        nodes_gpu_dirty = true;
        edges_dirty = true;
        spatial_index_dirty = true;

        return !converged && ego_spring_steps_done < kMaxEgoSpringSteps;
    }

    void refreshPathHighlightBits() {
        for (NodeInstanceGpu& inst : nodes_staging) {
            inst.packed_meta &= ~(kOnPathBit | kOnRaceBit);
        }
        for (const core::DocId id : optimal_path) {
            if (id < nodes_staging.size()) {
                nodes_staging[id].packed_meta |= kOnPathBit;
            }
        }
        for (const core::DocId id : player_trail) {
            if (id < nodes_staging.size()) {
                nodes_staging[id].packed_meta |= kOnRaceBit;
            }
        }
        nodes_gpu_dirty = true;
    }

    void rebuildEdgesStaging(float vw, float vh) {
        edges_staging.clear();
        if (store == nullptr || !store->isLoaded()) {
            return;
        }

        const auto& graph = store->graph();
        const auto& coords = active_coords;
        const std::uint32_t n = graph.nodeCount();
        if (n == 0u || coords.size() != n) {
            return;
        }

        auto pushEdge = [&](core::DocId u, core::DocId v, std::uint32_t edge_type,
                            float width_px, float alpha) {
            if (edges_staging.size() >= kMaxTotalEdgesPerFrame) {
                return;
            }
            if (u >= n || v >= n || !isNodeVisible(u) || !isNodeVisible(v)) {
                return;
            }
            edges_staging.push_back(EdgeInstanceGpu{
                coords[u].x,
                coords[u].y,
                coords[v].x,
                coords[v].y,
                edge_type,
                width_px,
                alpha,
            });
        };

        // 1. Shortest path and race trail corridors always render clearly when visible.
        for (std::size_t i = 1u; i < optimal_path.size(); ++i) {
            pushEdge(optimal_path[i - 1u], optimal_path[i], 3u, 3.0f, 0.96f);
        }
        for (std::size_t i = 1u; i < player_trail.size(); ++i) {
            pushEdge(player_trail[i - 1u], player_trail[i], 4u, 2.6f, 0.92f);
        }

        // In LocalEgo mode, render all ego star edges first, then cross-links between ego neighbors.
        if (view_mode == ViewMode::LocalEgo) {
            for (const EgoEdge& edge : ego_edges) {
                if (edges_staging.size() >= kMaxTotalEdgesPerFrame) {
                    break;
                }
                if (edge.u == selected_id) {
                    const std::uint32_t etype = edge.is_mutual ? 2u : 0u;
                    pushEdge(edge.u, edge.v, etype, edge.is_mutual ? 2.0f : 1.7f, 0.88f);
                } else if (edge.v == selected_id && !edge.is_mutual) {
                    pushEdge(edge.u, edge.v, 1u, 1.7f, 0.85f);
                }
            }
            for (const EgoEdge& edge : ego_edges) {
                if (edges_staging.size() >= kMaxTotalEdgesPerFrame) {
                    break;
                }
                if (edge.u == selected_id || edge.v == selected_id) {
                    continue;
                }
                if (edge.is_mutual && edge.u > edge.v) {
                    continue;
                }
                const std::uint32_t etype = edge.is_mutual ? 2u : 0u;
                pushEdge(edge.u, edge.v, etype, 1.05f, edge.is_mutual ? 0.34f : 0.22f);
            }
            return;
        }

        // 2. Selected node 1-hop neighborhood (Outgoing / Incoming / Mutual), capped.
        if (graph.validDoc(selected_id) && isNodeVisible(selected_id)) {
            std::size_t sel_count = 0u;
            const auto out_neighbors = graph.outNeighbors(selected_id);
            for (const core::DocId v : out_neighbors) {
                if (sel_count >= kMaxSelectedEdges ||
                    edges_staging.size() >= kMaxTotalEdgesPerFrame) {
                    break;
                }
                if (!isNodeVisible(v)) {
                    continue;
                }
                const auto dir = graph.classifyEdge(selected_id, v);
                const std::uint32_t etype = (dir == core::EdgeDirection::Mutual) ? 2u : 0u;
                pushEdge(selected_id, v, etype, (etype == 2u) ? 2.0f : 1.7f, 0.88f);
                ++sel_count;
            }

            const auto in_neighbors = graph.inNeighbors(selected_id);
            for (const core::DocId u : in_neighbors) {
                if (sel_count >= kMaxSelectedEdges ||
                    edges_staging.size() >= kMaxTotalEdgesPerFrame) {
                    break;
                }
                if (!isNodeVisible(u) || graph.hasEdge(selected_id, u)) {
                    continue;
                }
                pushEdge(u, selected_id, 1u, 1.7f, 0.85f);
                ++sel_count;
            }
        }

        // 3. Macro-zoom Edge Overdraw Safeguard: draw local cluster edges only when zoomed >= 8.0x.
        if (zoom >= kLocalEdgeZoomThreshold && edges_staging.size() < kMaxTotalEdgesPerFrame) {
            const float scale = std::max(zoom * computeBaseScale(vw, vh), 1e-5f);
            const float half_w = 0.55f * vw / scale;
            const float half_h = 0.55f * vh / scale;
            const float vx0 = center_x - half_w;
            const float vx1 = center_x + half_w;
            const float vy0 = center_y - half_h;
            const float vy1 = center_y + half_h;

            std::vector<core::DocId> visible_in_view;
            visible_in_view.reserve(512u);
            for (core::DocId u = 0u; u < n; ++u) {
                if (!isNodeVisible(u)) {
                    continue;
                }
                const core::Vec2f& p = coords[u];
                if (p.x >= vx0 && p.x <= vx1 && p.y >= vy0 && p.y <= vy1) {
                    visible_in_view.push_back(u);
                }
            }

            const std::size_t node_budget = 400u;
            const std::size_t stride =
                std::max<std::size_t>(1u, visible_in_view.size() / node_budget);
            constexpr std::size_t kPerNodeEdgeCap = 12u;

            for (std::size_t idx = 0u;
                 idx < visible_in_view.size() && edges_staging.size() < kMaxTotalEdgesPerFrame;
                 idx += stride) {
                const core::DocId u = visible_in_view[idx];
                if (u == selected_id) {
                    continue;
                }
                std::size_t emitted_for_u = 0u;
                for (const core::DocId v : graph.outNeighbors(u)) {
                    if (emitted_for_u >= kPerNodeEdgeCap ||
                        edges_staging.size() >= kMaxTotalEdgesPerFrame) {
                        break;
                    }
                    if (!isNodeVisible(v)) {
                        continue;
                    }
                    const core::Vec2f& vp = coords[v];
                    if (vp.x < vx0 || vp.x > vx1 || vp.y < vy0 || vp.y > vy1) {
                        continue;
                    }
                    pushEdge(u, v, 0u, 1.0f, 0.28f);
                    ++emitted_for_u;
                }
            }
        }
    }

    void rebuildBackboneAndTopHubs() {
        backbone_staging.clear();
        backbone_pairs.clear();
        top_label_hubs.clear();
        if (store == nullptr || !store->isLoaded()) {
            backbone_dirty = true;
            return;
        }

        const auto& graph = store->graph();
        const auto& coords = store->layout().coords;
        const std::uint32_t n = graph.nodeCount();
        if (n == 0u || coords.size() != n || nodes_staging.size() != n) {
            backbone_dirty = true;
            return;
        }

        // Precompute top-300 nodes sorted by PageRank descending for collision-avoided LOD labels.
        std::vector<core::DocId> ranked(n);
        for (core::DocId i = 0u; i < n; ++i) {
            ranked[i] = i;
        }
        const std::size_t hub_limit = std::min<std::size_t>(n, kMaxTopLabelHubs);
        auto hub_cmp = [&graph](core::DocId lhs, core::DocId rhs) noexcept {
            const auto& ma = graph.meta(lhs);
            const auto& mb = graph.meta(rhs);
            if (ma.pagerank_score != mb.pagerank_score) {
                return ma.pagerank_score > mb.pagerank_score;
            }
            if (ma.in_degree != mb.in_degree) {
                return ma.in_degree > mb.in_degree;
            }
            return lhs < rhs;
        };
        if (hub_limit < ranked.size()) {
            std::ranges::partial_sort(
                ranked.begin(),
                ranked.begin() + static_cast<std::ptrdiff_t>(hub_limit),
                ranked.end(),
                hub_cmp);
        } else {
            std::ranges::sort(ranked, hub_cmp);
        }
        top_label_hubs.assign(
            ranked.begin(),
            ranked.begin() + static_cast<std::ptrdiff_t>(hub_limit));

        // Select up to 5,000 highest-salience unique undirected edges deterministically.
        std::vector<BackboneCandidate> heap;
        heap.reserve(kMaxBackboneEdges);
        for (core::DocId u = 0u; u < n; ++u) {
            const core::Vec2f& pu = coords[u];
            if (!std::isfinite(pu.x) || !std::isfinite(pu.y)) {
                continue;
            }
            const auto& mu = graph.meta(u);
            const float deg_u = nodes_staging[u].degree_norm;
            for (const core::DocId v : graph.outNeighbors(u)) {
                if (u == v || v >= n) {
                    continue;
                }
                // Canonical deduplication: emit {u, v} once for each undirected pair.
                if (u > v && graph.hasEdge(v, u)) {
                    continue;
                }
                const core::Vec2f& pv = coords[v];
                if (!std::isfinite(pv.x) || !std::isfinite(pv.y)) {
                    continue;
                }
                const core::DocId a = std::min(u, v);
                const core::DocId b = std::max(u, v);
                const bool is_mutual = (u < v) && graph.hasEdge(v, u);
                const auto& mv = graph.meta(v);
                const float deg_v = nodes_staging[v].degree_norm;

                const float hub_score = 0.45f * (deg_u + deg_v) + 1.50f * (deg_u * deg_v);
                const float mutual_bonus = is_mutual ? 0.55f : 0.0f;
                const float bridge_bonus = (mu.community_id != mv.community_id) ? 0.50f : 0.0f;
                const float lcc_bonus =
                    (mu.isInLargestComponent() && mv.isInLargestComponent()) ? 0.15f : 0.0f;

                const BackboneCandidate cand{
                    hub_score + mutual_bonus + bridge_bonus + lcc_bonus, a, b};

                if (heap.size() < kMaxBackboneEdges) {
                    heap.push_back(cand);
                    std::push_heap(heap.begin(), heap.end(), isBetterBackbone);
                } else if (isBetterBackbone(cand, heap.front())) {
                    std::pop_heap(heap.begin(), heap.end(), isBetterBackbone);
                    heap.back() = cand;
                    std::push_heap(heap.begin(), heap.end(), isBetterBackbone);
                }
            }
        }

        // Draw weaker filaments first so strongest bridges sit cleanly on top.
        std::ranges::sort(heap, [](const BackboneCandidate& lhs, const BackboneCandidate& rhs) {
            return isBetterBackbone(rhs, lhs);
        });

        backbone_staging.reserve(heap.size());
        backbone_pairs.reserve(heap.size());
        for (const BackboneCandidate& c : heap) {
            backbone_pairs.emplace_back(c.a, c.b);
            backbone_staging.push_back(BackboneEdgeGpu{
                coords[c.a].x,
                coords[c.a].y,
                coords[c.b].x,
                coords[c.b].y,
                nodes_staging[c.a].packed_meta,
                nodes_staging[c.b].packed_meta,
            });
        }
        backbone_dirty = true;
    }

    void drawHubLabels(QWidget& target, float vw, float vh) const {
        if (store == nullptr || !store->isLoaded()) {
            return;
        }
        const auto& graph = store->graph();
        const auto& coords = active_coords;
        const std::uint32_t n = graph.nodeCount();
        if (n == 0u || coords.size() != n) {
            return;
        }

        const float scale = std::max(zoom * computeBaseScale(vw, vh), 1e-5f);
        const float zoom_boost = std::clamp(std::pow(std::max(zoom, 0.25f), 0.24f), 0.75f, 2.25f);

        QFont hub_font(label_font_family);
        hub_font.setPixelSize(10);
        hub_font.setWeight(QFont::Medium);

        QFont priority_font(label_font_family);
        priority_font.setPixelSize(10);
        priority_font.setWeight(QFont::DemiBold);

        const QFontMetricsF hub_fm(hub_font);
        const QFontMetricsF priority_fm(priority_font);

        struct LabelCandidate {
            core::DocId doc_id = core::kInvalidDocId;
            bool is_priority = false;
        };
        const auto& pool = (view_mode == ViewMode::LocalEgo) ? ego_nodes : top_label_hubs;
        std::vector<LabelCandidate> candidates;
        candidates.reserve(pool.size() + 2u);

        if (graph.validDoc(selected_id) && isNodeVisible(selected_id)) {
            candidates.push_back({selected_id, true});
        }
        if (graph.validDoc(hovered_id) && hovered_id != selected_id && isNodeVisible(hovered_id)) {
            candidates.push_back({hovered_id, true});
        }
        for (const core::DocId cand_id : pool) {
            if (cand_id == selected_id || cand_id == hovered_id || !isNodeVisible(cand_id)) {
                continue;
            }
            candidates.push_back({cand_id, false});
        }

        struct PlacedLabel {
            QRectF rect;
            QString text;
            bool is_priority = false;
        };
        std::vector<QRectF> placed_rects;
        std::vector<PlacedLabel> draw_list;
        placed_rects.reserve(kMaxRenderedLabels);
        draw_list.reserve(kMaxRenderedLabels);

        const double view_w = static_cast<double>(vw);
        const double view_h = static_cast<double>(vh);

        for (const LabelCandidate& cand : candidates) {
            if (draw_list.size() >= kMaxRenderedLabels) {
                break;
            }
            const core::Vec2f& wp = coords[cand.doc_id];
            if (!std::isfinite(wp.x) || !std::isfinite(wp.y)) {
                continue;
            }

            const double sx =
                0.5 * view_w + static_cast<double>(wp.x - center_x) * static_cast<double>(scale);
            const double sy =
                0.5 * view_h - static_cast<double>(wp.y - center_y) * static_cast<double>(scale);

            if (sx < -40.0 || sx > view_w + 40.0 || sy < -30.0 || sy > view_h + 30.0) {
                continue;
            }

            const float deg_norm = (cand.doc_id < nodes_staging.size())
                                       ? nodes_staging[cand.doc_id].degree_norm
                                       : 0.0f;
            const float base_r =
                (sizing_mode == NodeSizingMode::DegreeScaled)
                    ? (2.1f + (9.2f - 2.1f) * std::pow(std::clamp(deg_norm, 0.0f, 1.0f), 0.72f))
                    : 3.1f;
            double r_px = static_cast<double>(base_r * zoom_boost);
            if (cand.doc_id == selected_id) {
                r_px = std::max(r_px * 1.50, 8.0);
            } else if (cand.doc_id == hovered_id) {
                r_px = std::max(r_px * 1.35, 6.8);
            }

            const std::string_view title_sv = graph.title(cand.doc_id);
            if (title_sv.empty()) {
                continue;
            }
            const QFontMetricsF& fm = cand.is_priority ? priority_fm : hub_fm;
            const QString raw_title = QString::fromUtf8(
                title_sv.data(), static_cast<qsizetype>(title_sv.size()));
            const QString elided = fm.elidedText(raw_title, Qt::ElideRight, 168.0);
            if (elided.isEmpty()) {
                continue;
            }

            constexpr double kPadX = 6.0;
            constexpr double kPadY = 2.0;
            const double pill_w = fm.horizontalAdvance(elided) + 2.0 * kPadX;
            const double pill_h = fm.height() + 2.0 * kPadY;

            double pill_x = sx - 0.5 * pill_w;
            double pill_y = sy + r_px + 4.0;
            if (pill_y + pill_h > view_h - 4.0) {
                pill_y = sy - r_px - 4.0 - pill_h;
            }

            if (cand.is_priority && sx >= 0.0 && sx <= view_w && sy >= 0.0 && sy <= view_h) {
                pill_x = std::clamp(pill_x, 4.0, std::max(4.0, view_w - 4.0 - pill_w));
                pill_y = std::clamp(pill_y, 4.0, std::max(4.0, view_h - 4.0 - pill_h));
            } else if (pill_x < 4.0 || pill_x + pill_w > view_w - 4.0 ||
                       pill_y < 4.0 || pill_y + pill_h > view_h - 4.0) {
                continue;
            }

            const QRectF candidate_rect(pill_x, pill_y, pill_w, pill_h);
            const QRectF padded_rect = candidate_rect.adjusted(
                -kLabelPaddingPx, -kLabelPaddingPx, kLabelPaddingPx, kLabelPaddingPx);
            const bool overlaps = std::ranges::any_of(
                placed_rects,
                [&padded_rect](const QRectF& existing) { return padded_rect.intersects(existing); });
            if (overlaps) {
                continue;
            }

            placed_rects.push_back(candidate_rect);
            draw_list.push_back(PlacedLabel{candidate_rect, elided, cand.is_priority});
        }

        if (draw_list.empty()) {
            return;
        }

        QPainter painter(&target);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::TextAntialiasing, true);

        QColor backdrop = theme.canvas_bg;
        backdrop.setAlpha(205);

        QColor hub_border = theme.border;
        hub_border.setAlpha(115);

        QColor priority_border = theme.accent;
        priority_border.setAlpha(190);

        for (auto it = draw_list.rbegin(); it != draw_list.rend(); ++it) {
            const PlacedLabel& item = *it;
            painter.setFont(item.is_priority ? priority_font : hub_font);
            painter.setBrush(backdrop);
            painter.setPen(QPen(item.is_priority ? priority_border : hub_border, 1.0));
            painter.drawRoundedRect(item.rect, 4.0, 4.0);
            painter.setPen(item.is_priority ? theme.text_primary : theme.text_secondary);
            painter.drawText(item.rect, Qt::AlignCenter, item.text);
        }

        painter.end();
    }

    void drawLocalEgoEmptyPrompt(QWidget& target, float vw, float vh) const {
        const double view_w = static_cast<double>(vw);
        const double view_h = static_cast<double>(vh);
        if (view_w < 80.0 || view_h < 60.0) {
            return;
        }

        const QString title = QStringLiteral("No Article Selected");
        const QString subtitle = QStringLiteral(
            "Select an article node on the map or search in the sidebar to view its local ego network.");

        QFont title_font(label_font_family);
        title_font.setPixelSize(14);
        title_font.setWeight(QFont::DemiBold);

        QFont sub_font(label_font_family);
        sub_font.setPixelSize(12);
        sub_font.setWeight(QFont::Normal);

        const QFontMetricsF title_fm(title_font);
        const QFontMetricsF sub_fm(sub_font);

        constexpr double kPadX = 24.0;
        constexpr double kPadY = 18.0;
        constexpr double kGapY = 8.0;
        const double max_card_w = std::max(120.0, view_w - 48.0);
        const double card_w = std::min(400.0, max_card_w);
        const double text_w = std::max(60.0, card_w - 2.0 * kPadX);

        const QRectF title_measure = title_fm.boundingRect(
            QRectF(0.0, 0.0, text_w, 200.0), Qt::AlignCenter | Qt::TextWordWrap, title);
        const QRectF sub_measure = sub_fm.boundingRect(
            QRectF(0.0, 0.0, text_w, 300.0), Qt::AlignCenter | Qt::TextWordWrap, subtitle);

        const double content_h = title_measure.height() + kGapY + sub_measure.height();
        const double card_h = std::clamp(
            2.0 * kPadY + content_h, 48.0, std::max(48.0, view_h - 16.0));
        const double card_x = 0.5 * (view_w - card_w);
        const double card_y = 0.5 * (view_h - card_h);
        const QRectF card_rect(card_x, card_y, card_w, card_h);

        QPainter painter(&target);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::TextAntialiasing, true);

        QColor bg = theme.panel_bg;
        bg.setAlpha(235);
        QColor border = theme.border_strong;
        border.setAlpha(210);

        painter.setBrush(bg);
        painter.setPen(QPen(border, 1.0));
        painter.drawRoundedRect(card_rect, 8.0, 8.0);

        const QRectF title_rect(
            card_x + kPadX,
            card_y + kPadY,
            text_w,
            title_measure.height() + 2.0);
        const double sub_top = title_rect.bottom() + kGapY;
        const double sub_h = std::max(10.0, card_rect.bottom() - kPadY - sub_top + 4.0);
        const QRectF sub_rect(card_x + kPadX, sub_top, text_w, sub_h);

        painter.setFont(title_font);
        painter.setPen(theme.text_primary);
        painter.drawText(title_rect, Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, title);

        painter.setFont(sub_font);
        painter.setPen(theme.text_muted);
        painter.drawText(sub_rect, Qt::AlignHCenter | Qt::AlignTop | Qt::TextWordWrap, subtitle);

        painter.end();
    }

    [[nodiscard]] GLuint compileShader(
        QOpenGLFunctions_3_3_Core& gl, GLenum type, const char* src) const {
        const GLuint shader = gl.glCreateShader(type);
        gl.glShaderSource(shader, 1, &src, nullptr);
        gl.glCompileShader(shader);
        GLint ok = 0;
        gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (ok == GL_FALSE) {
            GLint len = 0;
            gl.glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &len);
            std::string log(static_cast<std::size_t>(std::max(len, 1)), '\0');
            gl.glGetShaderInfoLog(shader, len, nullptr, log.data());
            qWarning("GraphViewport shader compile failed: %s", log.c_str());
            gl.glDeleteShader(shader);
            return 0u;
        }
        return shader;
    }

    [[nodiscard]] GLuint linkProgram(
        QOpenGLFunctions_3_3_Core& gl, const char* vs_src, const char* fs_src) const {
        const GLuint vs = compileShader(gl, GL_VERTEX_SHADER, vs_src);
        const GLuint fs = compileShader(gl, GL_FRAGMENT_SHADER, fs_src);
        if (vs == 0u || fs == 0u) {
            if (vs != 0u) {
                gl.glDeleteShader(vs);
            }
            if (fs != 0u) {
                gl.glDeleteShader(fs);
            }
            return 0u;
        }
        const GLuint prog = gl.glCreateProgram();
        gl.glAttachShader(prog, vs);
        gl.glAttachShader(prog, fs);
        gl.glLinkProgram(prog);
        gl.glDeleteShader(vs);
        gl.glDeleteShader(fs);

        GLint ok = 0;
        gl.glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (ok == GL_FALSE) {
            GLint len = 0;
            gl.glGetProgramiv(prog, GL_INFO_LOG_LENGTH, &len);
            std::string log(static_cast<std::size_t>(std::max(len, 1)), '\0');
            gl.glGetProgramInfoLog(prog, len, nullptr, log.data());
            qWarning("GraphViewport shader link failed: %s", log.c_str());
            gl.glDeleteProgram(prog);
            return 0u;
        }

        const GLuint block_idx = gl.glGetUniformBlockIndex(prog, "ThemeBlock");
        if (block_idx != GL_INVALID_INDEX) {
            gl.glUniformBlockBinding(prog, block_idx, 0u);
        }
        return prog;
    }

    void destroyGlResources(QOpenGLFunctions_3_3_Core& gl) {
        if (backbone_vao != 0u) {
            gl.glDeleteVertexArrays(1, &backbone_vao);
            backbone_vao = 0u;
        }
        if (backbone_vbo != 0u) {
            gl.glDeleteBuffers(1, &backbone_vbo);
            backbone_vbo = 0u;
        }
        if (backbone_program != 0u) {
            gl.glDeleteProgram(backbone_program);
            backbone_program = 0u;
        }
        if (glow_program != 0u) {
            gl.glDeleteProgram(glow_program);
            glow_program = 0u;
        }
        if (edge_vao != 0u) {
            gl.glDeleteVertexArrays(1, &edge_vao);
            edge_vao = 0u;
        }
        if (edge_instance_vbo != 0u) {
            gl.glDeleteBuffers(1, &edge_instance_vbo);
            edge_instance_vbo = 0u;
        }
        if (edge_program != 0u) {
            gl.glDeleteProgram(edge_program);
            edge_program = 0u;
        }
        if (node_vao != 0u) {
            gl.glDeleteVertexArrays(1, &node_vao);
            node_vao = 0u;
        }
        if (node_instance_vbo != 0u) {
            gl.glDeleteBuffers(1, &node_instance_vbo);
            node_instance_vbo = 0u;
        }
        if (hop_vbo != 0u) {
            gl.glDeleteBuffers(1, &hop_vbo);
            hop_vbo = 0u;
        }
        if (node_program != 0u) {
            gl.glDeleteProgram(node_program);
            node_program = 0u;
        }
        if (quad_vbo != 0u) {
            gl.glDeleteBuffers(1, &quad_vbo);
            quad_vbo = 0u;
        }
        if (theme_ubo != 0u) {
            gl.glDeleteBuffers(1, &theme_ubo);
            theme_ubo = 0u;
        }
        gl_initialized = false;
    }

    void syncGpuBuffers(QOpenGLFunctions_3_3_Core& gl, float vw, float vh) {
        if (!gl_initialized) {
            return;
        }
        if (theme_dirty && theme_ubo != 0u) {
            gl.glBindBuffer(GL_UNIFORM_BUFFER, theme_ubo);
            gl.glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(theme_uniforms), &theme_uniforms);
            gl.glBindBuffer(GL_UNIFORM_BUFFER, 0u);
            theme_dirty = false;
        }
        if (nodes_gpu_dirty && node_instance_vbo != 0u) {
            gl.glBindBuffer(GL_ARRAY_BUFFER, node_instance_vbo);
            if (nodes_staging.empty()) {
                gl.glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
                node_gpu_count = 0;
            } else {
                const auto bytes =
                    static_cast<GLsizeiptr>(nodes_staging.size() * sizeof(NodeInstanceGpu));
                gl.glBufferData(GL_ARRAY_BUFFER, bytes, nodes_staging.data(), GL_DYNAMIC_DRAW);
                node_gpu_count = static_cast<GLsizei>(nodes_staging.size());
            }
            gl.glBindBuffer(GL_ARRAY_BUFFER, 0u);
            nodes_gpu_dirty = false;
        }
        if (hops_gpu_dirty && hop_vbo != 0u) {
            gl.glBindBuffer(GL_ARRAY_BUFFER, hop_vbo);
            if (hop_distances.empty()) {
                gl.glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
            } else {
                const auto bytes = static_cast<GLsizeiptr>(hop_distances.size());
                gl.glBufferData(GL_ARRAY_BUFFER, bytes, hop_distances.data(), GL_DYNAMIC_DRAW);
            }
            gl.glBindBuffer(GL_ARRAY_BUFFER, 0u);
            hops_gpu_dirty = false;
        }
        if (backbone_dirty && backbone_vbo != 0u) {
            gl.glBindBuffer(GL_ARRAY_BUFFER, backbone_vbo);
            if (backbone_staging.empty()) {
                gl.glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_STATIC_DRAW);
                backbone_gpu_count = 0;
            } else {
                const auto bytes =
                    static_cast<GLsizeiptr>(backbone_staging.size() * sizeof(BackboneEdgeGpu));
                gl.glBufferData(GL_ARRAY_BUFFER, bytes, backbone_staging.data(), GL_STATIC_DRAW);
                backbone_gpu_count = static_cast<GLsizei>(backbone_staging.size());
            }
            gl.glBindBuffer(GL_ARRAY_BUFFER, 0u);
            backbone_dirty = false;
        }
        if (edges_dirty && edge_instance_vbo != 0u) {
            rebuildEdgesStaging(vw, vh);
            gl.glBindBuffer(GL_ARRAY_BUFFER, edge_instance_vbo);
            if (edges_staging.empty()) {
                gl.glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
                edge_gpu_count = 0;
            } else {
                const auto bytes =
                    static_cast<GLsizeiptr>(edges_staging.size() * sizeof(EdgeInstanceGpu));
                gl.glBufferData(GL_ARRAY_BUFFER, bytes, edges_staging.data(), GL_DYNAMIC_DRAW);
                edge_gpu_count = static_cast<GLsizei>(edges_staging.size());
            }
            gl.glBindBuffer(GL_ARRAY_BUFFER, 0u);
            edges_dirty = false;
        }
    }
};

GraphViewport::GraphViewport(QWidget* parent)
    : QOpenGLWidget(parent), impl_(std::make_unique<Impl>()) {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(140, 140);

    impl_->anim_timer.setInterval(16);
    connect(&impl_->anim_timer, &QTimer::timeout, this, [this]() {
        constexpr float kLerpAlpha = 0.22f;

        const float vw = static_cast<float>(std::max(width(), 1));
        const float vh = static_cast<float>(std::max(height(), 1));

        if (impl_->camera_anim_active) {
            impl_->center_x += (impl_->target_center_x - impl_->center_x) * kLerpAlpha;
            impl_->center_y += (impl_->target_center_y - impl_->center_y) * kLerpAlpha;

            const float log_cur = std::log(std::max(impl_->zoom, kMinZoom));
            const float log_tgt = std::log(std::max(impl_->target_zoom, kMinZoom));
            impl_->zoom = std::exp(log_cur + (log_tgt - log_cur) * kLerpAlpha);

            const float scale = std::max(impl_->zoom * impl_->computeBaseScale(vw, vh), 1e-5f);
            const float px_delta = std::hypot(
                (impl_->target_center_x - impl_->center_x) * scale,
                (impl_->target_center_y - impl_->center_y) * scale);
            const float zoom_rel =
                std::abs(impl_->target_zoom - impl_->zoom) / std::max(impl_->target_zoom, 1e-4f);

            if (px_delta < 0.25f && zoom_rel < 0.002f) {
                impl_->center_x = impl_->target_center_x;
                impl_->center_y = impl_->target_center_y;
                impl_->zoom = impl_->target_zoom;
                impl_->camera_anim_active = false;
            }

            if (impl_->view_mode == ViewMode::GlobalMap &&
                impl_->zoom >= kLocalEdgeZoomThreshold) {
                impl_->edges_dirty = true;
            }
        }

        if (impl_->ego_spring_active) {
            if (impl_->view_mode != ViewMode::LocalEgo || !impl_->ego_spring_enabled) {
                impl_->ego_spring_active = false;
            } else if (!impl_->stepEgoSpringBatch()) {
                impl_->ego_spring_active = false;
                impl_->rebuildSpatialIndex();
            }
        }

        impl_->updateAnimTimerState();
        update();
    });
}

GraphViewport::~GraphViewport() {
    if (impl_ != nullptr && isValid() && context() != nullptr && context()->isValid()) {
        makeCurrent();
        impl_->destroyGlResources(*this);
        doneCurrent();
    }
}

void GraphViewport::setDataset(const storage::MappedGraphStore* store) {
    impl_->camera_anim_active = false;
    impl_->ego_spring_active = false;
    impl_->ego_spring_steps_done = 0u;
    impl_->updateAnimTimerState();

    impl_->store = store;
    impl_->selected_id = core::kInvalidDocId;
    impl_->hovered_id = core::kInvalidDocId;
    impl_->optimal_path.clear();
    impl_->player_trail.clear();
    impl_->subset_mask.clear();
    impl_->ego_nodes.clear();
    impl_->ego_relations.clear();
    impl_->ego_slot.clear();
    impl_->ego_edges.clear();
    impl_->ego_center_id = core::kInvalidDocId;
    impl_->edges_staging.clear();
    impl_->spatial_index.clear();
    impl_->spatial_index_dirty = false;

    if (store == nullptr || !store->isLoaded()) {
        impl_->active_coords.clear();
        impl_->visible_mask.clear();
        impl_->nodes_staging.clear();
        impl_->hop_distances.clear();
        impl_->backbone_staging.clear();
        impl_->backbone_pairs.clear();
        impl_->top_label_hubs.clear();
        impl_->bounds_min_x = -1.5f;
        impl_->bounds_min_y = -1.5f;
        impl_->bounds_max_x = 1.5f;
        impl_->bounds_max_y = 1.5f;
        impl_->bookmarked_global_center_x = 0.0f;
        impl_->bookmarked_global_center_y = 0.0f;
        impl_->bookmarked_global_zoom = 1.0f;
        impl_->has_global_bookmark = false;
        impl_->nodes_gpu_dirty = true;
        impl_->hops_gpu_dirty = true;
        impl_->backbone_dirty = true;
        impl_->edges_dirty = true;
        resetView();
        return;
    }

    const auto& graph = store->graph();
    const auto& layout = store->layout();
    const std::uint32_t n = graph.nodeCount();

    float min_x = std::numeric_limits<float>::max();
    float min_y = std::numeric_limits<float>::max();
    float max_x = std::numeric_limits<float>::lowest();
    float max_y = std::numeric_limits<float>::lowest();
    bool any_finite = false;

    for (const core::Vec2f& p : layout.coords) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y)) {
            continue;
        }
        any_finite = true;
        min_x = std::min(min_x, p.x);
        min_y = std::min(min_y, p.y);
        max_x = std::max(max_x, p.x);
        max_y = std::max(max_y, p.y);
    }

    if (any_finite) {
        impl_->bounds_min_x = min_x;
        impl_->bounds_min_y = min_y;
        impl_->bounds_max_x = std::max(max_x, min_x + 1e-3f);
        impl_->bounds_max_y = std::max(max_y, min_y + 1e-3f);
    } else {
        impl_->bounds_min_x = -1.5f;
        impl_->bounds_min_y = -1.5f;
        impl_->bounds_max_x = 1.5f;
        impl_->bounds_max_y = 1.5f;
    }

    impl_->bookmarked_global_center_x = 0.5f * (impl_->bounds_min_x + impl_->bounds_max_x);
    impl_->bookmarked_global_center_y = 0.5f * (impl_->bounds_min_y + impl_->bounds_max_y);
    impl_->bookmarked_global_zoom = 1.0f;
    impl_->has_global_bookmark = true;

    float max_log_deg = 1e-4f;
    for (std::uint32_t i = 0u; i < n; ++i) {
        const auto& meta = graph.meta(i);
        const float deg = static_cast<float>(meta.in_degree) + static_cast<float>(meta.out_degree);
        max_log_deg = std::max(max_log_deg, std::log1p(deg));
    }

    impl_->nodes_staging.resize(n);
    for (std::uint32_t i = 0u; i < n; ++i) {
        const core::Vec2f pos = (i < layout.coords.size()) ? layout.coords[i] : core::Vec2f{};
        const auto& meta = graph.meta(i);
        const float deg = static_cast<float>(meta.in_degree) + static_cast<float>(meta.out_degree);
        const float deg_norm = std::clamp(std::log1p(deg) / max_log_deg, 0.0f, 1.0f);

        impl_->nodes_staging[i] = NodeInstanceGpu{
            pos.x,
            pos.y,
            deg_norm,
            packNodeMeta(meta),
        };
    }

    impl_->hop_distances.assign(n, 255u);
    impl_->ego_slot.assign(n, -1);
    impl_->rebuildBackboneAndTopHubs();

    if (impl_->view_mode == ViewMode::LocalEgo) {
        impl_->rebuildEgoGraphAndLayout(true);
    } else {
        impl_->active_coords.assign(layout.coords.begin(), layout.coords.end());
        impl_->center_x = impl_->bookmarked_global_center_x;
        impl_->center_y = impl_->bookmarked_global_center_y;
        impl_->zoom = 1.0f;
        impl_->target_center_x = impl_->center_x;
        impl_->target_center_y = impl_->center_y;
        impl_->target_zoom = 1.0f;
        impl_->rebuildVisibleMask();
        impl_->rebuildSpatialIndex();
    }

    impl_->nodes_gpu_dirty = true;
    impl_->hops_gpu_dirty = true;
    impl_->edges_dirty = true;
    update();
}

void GraphViewport::setTheme(const theme::ThemePalette& palette) {
    impl_->theme = palette;
    impl_->theme_uniforms = palette.packGlUniforms();
    impl_->theme_dirty = true;
    update();
}

void GraphViewport::setColorMode(ColorMode mode) {
    if (impl_->color_mode == mode) {
        return;
    }
    impl_->color_mode = mode;
    update();
}

void GraphViewport::setNodeSizingMode(NodeSizingMode mode) {
    if (impl_->sizing_mode == mode) {
        return;
    }
    impl_->sizing_mode = mode;
    update();
}

void GraphViewport::setViewMode(ViewMode mode) {
    if (impl_->view_mode == mode) {
        return;
    }

    impl_->hovered_id = core::kInvalidDocId;
    QToolTip::hideText();

    if (mode == ViewMode::LocalEgo) {
        impl_->bookmarked_global_center_x = impl_->center_x;
        impl_->bookmarked_global_center_y = impl_->center_y;
        impl_->bookmarked_global_zoom = impl_->zoom;
        impl_->has_global_bookmark = true;

        impl_->view_mode = ViewMode::LocalEgo;
        impl_->rebuildEgoGraphAndLayout(true);
        update();
        return;
    }

    impl_->ego_spring_active = false;
    impl_->camera_anim_active = false;
    impl_->view_mode = ViewMode::GlobalMap;
    impl_->clearEgoSlotMarks();

    if (impl_->store != nullptr && impl_->store->isLoaded()) {
        const auto& layout_coords = impl_->store->layout().coords;
        impl_->active_coords.assign(layout_coords.begin(), layout_coords.end());
        const std::size_t sync_n =
            std::min(impl_->nodes_staging.size(), impl_->active_coords.size());
        for (std::size_t i = 0u; i < sync_n; ++i) {
            impl_->nodes_staging[i].x = impl_->active_coords[i].x;
            impl_->nodes_staging[i].y = impl_->active_coords[i].y;
        }
        impl_->nodes_gpu_dirty = true;
    }

    if (impl_->has_global_bookmark) {
        impl_->center_x = impl_->bookmarked_global_center_x;
        impl_->center_y = impl_->bookmarked_global_center_y;
        impl_->zoom = impl_->bookmarked_global_zoom;
    } else {
        impl_->center_x = 0.5f * (impl_->bounds_min_x + impl_->bounds_max_x);
        impl_->center_y = 0.5f * (impl_->bounds_min_y + impl_->bounds_max_y);
        impl_->zoom = 1.0f;
    }
    impl_->target_center_x = impl_->center_x;
    impl_->target_center_y = impl_->center_y;
    impl_->target_zoom = impl_->zoom;

    impl_->rebuildVisibleMask();
    impl_->rebuildSpatialIndex();
    impl_->edges_dirty = true;
    impl_->updateAnimTimerState();
    update();
}

void GraphViewport::setEgoSpringEnabled(bool enabled) {
    if (impl_->ego_spring_enabled == enabled) {
        return;
    }
    impl_->ego_spring_enabled = enabled;

    if (impl_->view_mode == ViewMode::LocalEgo && impl_->store != nullptr &&
        impl_->store->isLoaded()) {
        if (!enabled) {
            impl_->ego_spring_active = false;
            impl_->ego_spring_steps_done = 0u;
            impl_->applyRadialEgoPositions();
            impl_->rebuildSpatialIndex();
            impl_->edges_dirty = true;
        } else {
            impl_->ego_spring_steps_done = 0u;
            impl_->ego_spring_active = (impl_->ego_nodes.size() > 1u);
        }
        impl_->updateAnimTimerState();
        update();
    }
}

void GraphViewport::setStructuralClassMask(std::uint8_t bitmask) {
    const std::uint8_t masked = static_cast<std::uint8_t>(bitmask & 0x7Fu);
    if (impl_->structural_mask == masked) {
        return;
    }
    impl_->structural_mask = masked;
    impl_->rebuildVisibleMask();
    impl_->edges_dirty = true;
    update();
}

void GraphViewport::setCategoryFilter(int primary_category_id) {
    const int normalized = (primary_category_id < 0) ? -1 : primary_category_id;
    if (impl_->category_filter == normalized) {
        return;
    }
    impl_->category_filter = normalized;
    impl_->rebuildVisibleMask();
    impl_->edges_dirty = true;
    update();
}

void GraphViewport::setHighlightSubset(std::span<const core::DocId> subset) {
    if (subset.empty()) {
        if (impl_->subset_mask.empty()) {
            return;
        }
        impl_->subset_mask.clear();
    } else if (impl_->store != nullptr && impl_->store->isLoaded()) {
        const std::size_t n = impl_->store->graph().nodeCount();
        std::vector<std::uint8_t> next_mask(n, 0u);
        for (const core::DocId id : subset) {
            if (id < n) {
                next_mask[id] = 1u;
            }
        }
        if (next_mask == impl_->subset_mask) {
            return;
        }
        impl_->subset_mask = std::move(next_mask);
    } else {
        impl_->subset_mask.clear();
        return;
    }

    impl_->rebuildVisibleMask();
    impl_->edges_dirty = true;
    update();
}

void GraphViewport::setInteractionLocked(bool locked) {
    if (impl_->interaction_locked == locked) {
        return;
    }
    impl_->interaction_locked = locked;
    if (locked) {
        if (impl_->hovered_id != core::kInvalidDocId) {
            impl_->hovered_id = core::kInvalidDocId;
            update();
        }
        QToolTip::hideText();
    }
}

void GraphViewport::setSelectedNode(core::DocId doc_id, bool animate_focus) {
    if (impl_->store == nullptr || !impl_->store->isLoaded() ||
        !impl_->store->graph().validDoc(doc_id)) {
        impl_->selected_id = core::kInvalidDocId;
        if (impl_->view_mode == ViewMode::LocalEgo) {
            impl_->rebuildEgoGraphAndLayout(false);
        }
        impl_->edges_dirty = true;
        update();
        return;
    }

    if (impl_->view_mode == ViewMode::LocalEgo) {
        if (impl_->ego_center_id != doc_id) {
            impl_->selected_id = doc_id;
            impl_->rebuildEgoGraphAndLayout(false);
            update();
            return;
        }
        impl_->selected_id = doc_id;
        if (animate_focus) {
            impl_->target_center_x = 0.0f;
            impl_->target_center_y = 0.0f;
            impl_->target_zoom = 1.0f;
            impl_->camera_anim_active = true;
            impl_->updateAnimTimerState();
        }
        update();
        return;
    }

    impl_->selected_id = doc_id;
    impl_->edges_dirty = true;

    if (animate_focus && doc_id < impl_->active_coords.size()) {
        const core::Vec2f& pos = impl_->active_coords[doc_id];
        if (std::isfinite(pos.x) && std::isfinite(pos.y)) {
            impl_->target_center_x = pos.x;
            impl_->target_center_y = pos.y;
            impl_->target_zoom = std::max(impl_->zoom, kFocusMinZoom);
            impl_->camera_anim_active = true;
            impl_->updateAnimTimerState();
        }
    }

    update();
}

void GraphViewport::setHighlightPath(
    std::span<const core::DocId> optimal_path,
    std::span<const core::DocId> player_trail) {
    impl_->optimal_path.assign(optimal_path.begin(), optimal_path.end());
    impl_->player_trail.assign(player_trail.begin(), player_trail.end());
    impl_->refreshPathHighlightBits();
    impl_->edges_dirty = true;
    update();
}

void GraphViewport::setHopDistances(std::span<const std::uint8_t> distances) {
    const std::size_t n = impl_->nodes_staging.size();
    impl_->hop_distances.assign(n, 255u);
    const std::size_t copy_n = std::min(n, distances.size());
    for (std::size_t i = 0u; i < copy_n; ++i) {
        impl_->hop_distances[i] = distances[i];
    }
    impl_->hops_gpu_dirty = true;
    update();
}

void GraphViewport::setShowLabels(bool enabled) {
    if (impl_->show_labels == enabled) {
        return;
    }
    impl_->show_labels = enabled;
    update();
}

void GraphViewport::setLabelFontFamily(const QString& family) {
    const QString clean = family.trimmed();
    if (clean.isEmpty() || impl_->label_font_family == clean) {
        return;
    }
    impl_->label_font_family = clean;
    update();
}

void GraphViewport::resetView() {
    if (impl_->view_mode == ViewMode::LocalEgo) {
        impl_->target_center_x = 0.0f;
        impl_->target_center_y = 0.0f;
    } else {
        impl_->target_center_x = 0.5f * (impl_->bounds_min_x + impl_->bounds_max_x);
        impl_->target_center_y = 0.5f * (impl_->bounds_min_y + impl_->bounds_max_y);
    }
    impl_->target_zoom = 1.0f;

    if (!isVisible()) {
        impl_->center_x = impl_->target_center_x;
        impl_->center_y = impl_->target_center_y;
        impl_->zoom = impl_->target_zoom;
        impl_->camera_anim_active = false;
        impl_->updateAnimTimerState();
        impl_->edges_dirty = true;
        update();
        return;
    }

    impl_->camera_anim_active = true;
    impl_->updateAnimTimerState();
}

ColorMode GraphViewport::colorMode() const noexcept {
    return impl_->color_mode;
}

NodeSizingMode GraphViewport::nodeSizingMode() const noexcept {
    return impl_->sizing_mode;
}

ViewMode GraphViewport::viewMode() const noexcept {
    return impl_->view_mode;
}

bool GraphViewport::egoSpringEnabled() const noexcept {
    return impl_->ego_spring_enabled;
}

std::uint8_t GraphViewport::structuralClassMask() const noexcept {
    return impl_->structural_mask;
}

int GraphViewport::categoryFilter() const noexcept {
    return impl_->category_filter;
}

bool GraphViewport::interactionLocked() const noexcept {
    return impl_->interaction_locked;
}

core::DocId GraphViewport::selectedNode() const noexcept {
    return impl_->selected_id;
}

bool GraphViewport::showLabels() const noexcept {
    return impl_->show_labels;
}

void GraphViewport::initializeGL() {
    initializeOpenGLFunctions();

    impl_->node_program = impl_->linkProgram(*this, kNodeVertexShader, kNodeFragmentShader);
    impl_->glow_program = impl_->linkProgram(*this, kGlowVertexShader, kGlowFragmentShader);
    impl_->backbone_program =
        impl_->linkProgram(*this, kBackboneVertexShader, kBackboneFragmentShader);
    impl_->edge_program = impl_->linkProgram(*this, kEdgeVertexShader, kEdgeFragmentShader);

    if (impl_->node_program != 0u) {
        impl_->u_node_camera_center = glGetUniformLocation(impl_->node_program, "u_camera_center");
        impl_->u_node_world_to_ndc = glGetUniformLocation(impl_->node_program, "u_world_to_ndc");
        impl_->u_node_px_to_ndc = glGetUniformLocation(impl_->node_program, "u_px_to_ndc");
        impl_->u_node_zoom = glGetUniformLocation(impl_->node_program, "u_zoom");
        impl_->u_node_color_mode = glGetUniformLocation(impl_->node_program, "u_color_mode");
        impl_->u_node_sizing_mode = glGetUniformLocation(impl_->node_program, "u_sizing_mode");
        impl_->u_node_selected_id = glGetUniformLocation(impl_->node_program, "u_selected_id");
        impl_->u_node_hovered_id = glGetUniformLocation(impl_->node_program, "u_hovered_id");
        impl_->u_node_has_selection = glGetUniformLocation(impl_->node_program, "u_has_selection");
    }

    if (impl_->glow_program != 0u) {
        impl_->u_glow_camera_center = glGetUniformLocation(impl_->glow_program, "u_camera_center");
        impl_->u_glow_world_to_ndc = glGetUniformLocation(impl_->glow_program, "u_world_to_ndc");
        impl_->u_glow_px_to_ndc = glGetUniformLocation(impl_->glow_program, "u_px_to_ndc");
        impl_->u_glow_zoom = glGetUniformLocation(impl_->glow_program, "u_zoom");
        impl_->u_glow_color_mode = glGetUniformLocation(impl_->glow_program, "u_color_mode");
        impl_->u_glow_sizing_mode = glGetUniformLocation(impl_->glow_program, "u_sizing_mode");
        impl_->u_glow_selected_id = glGetUniformLocation(impl_->glow_program, "u_selected_id");
        impl_->u_glow_hovered_id = glGetUniformLocation(impl_->glow_program, "u_hovered_id");
        impl_->u_glow_has_selection = glGetUniformLocation(impl_->glow_program, "u_has_selection");
    }

    if (impl_->backbone_program != 0u) {
        impl_->u_backbone_camera_center =
            glGetUniformLocation(impl_->backbone_program, "u_camera_center");
        impl_->u_backbone_world_to_ndc =
            glGetUniformLocation(impl_->backbone_program, "u_world_to_ndc");
        impl_->u_backbone_px_to_ndc = glGetUniformLocation(impl_->backbone_program, "u_px_to_ndc");
        impl_->u_backbone_viewport_px =
            glGetUniformLocation(impl_->backbone_program, "u_viewport_px");
        impl_->u_backbone_color_mode =
            glGetUniformLocation(impl_->backbone_program, "u_color_mode");
        impl_->u_backbone_has_selection =
            glGetUniformLocation(impl_->backbone_program, "u_has_selection");
    }

    if (impl_->edge_program != 0u) {
        impl_->u_edge_camera_center = glGetUniformLocation(impl_->edge_program, "u_camera_center");
        impl_->u_edge_world_to_ndc = glGetUniformLocation(impl_->edge_program, "u_world_to_ndc");
        impl_->u_edge_px_to_ndc = glGetUniformLocation(impl_->edge_program, "u_px_to_ndc");
        impl_->u_edge_viewport_px = glGetUniformLocation(impl_->edge_program, "u_viewport_px");
    }

    glGenBuffers(1, &impl_->quad_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, impl_->quad_vbo);
    glBufferData(
        GL_ARRAY_BUFFER,
        static_cast<GLsizeiptr>(sizeof(kUnitQuadVertices)),
        kUnitQuadVertices.data(),
        GL_STATIC_DRAW);

    glGenBuffers(1, &impl_->theme_ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, impl_->theme_ubo);
    glBufferData(
        GL_UNIFORM_BUFFER,
        static_cast<GLsizeiptr>(sizeof(theme::GlThemeUniformBlock)),
        &impl_->theme_uniforms,
        GL_DYNAMIC_DRAW);
    glBindBuffer(GL_UNIFORM_BUFFER, 0u);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0u, impl_->theme_ubo);

    // Configure instanced node VAO.
    glGenVertexArrays(1, &impl_->node_vao);
    glGenBuffers(1, &impl_->node_instance_vbo);
    glGenBuffers(1, &impl_->hop_vbo);

    glBindVertexArray(impl_->node_vao);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->quad_vbo);
    glEnableVertexAttribArray(0u);
    glVertexAttribPointer(0u, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    glVertexAttribDivisor(0u, 0u);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->node_instance_vbo);
    glEnableVertexAttribArray(1u);
    glVertexAttribPointer(
        1u,
        2,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(NodeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(NodeInstanceGpu, x)));
    glVertexAttribDivisor(1u, 1u);

    glEnableVertexAttribArray(2u);
    glVertexAttribPointer(
        2u,
        1,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(NodeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(NodeInstanceGpu, degree_norm)));
    glVertexAttribDivisor(2u, 1u);

    glEnableVertexAttribArray(3u);
    glVertexAttribIPointer(
        3u,
        1,
        GL_UNSIGNED_INT,
        static_cast<GLsizei>(sizeof(NodeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(NodeInstanceGpu, packed_meta)));
    glVertexAttribDivisor(3u, 1u);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->hop_vbo);
    glEnableVertexAttribArray(4u);
    glVertexAttribIPointer(4u, 1, GL_UNSIGNED_BYTE, 1, nullptr);
    glVertexAttribDivisor(4u, 1u);

    // Configure instanced edge VAO.
    glGenVertexArrays(1, &impl_->edge_vao);
    glGenBuffers(1, &impl_->edge_instance_vbo);

    glBindVertexArray(impl_->edge_vao);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->quad_vbo);
    glEnableVertexAttribArray(0u);
    glVertexAttribPointer(0u, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    glVertexAttribDivisor(0u, 0u);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->edge_instance_vbo);
    glEnableVertexAttribArray(1u);
    glVertexAttribPointer(
        1u,
        2,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(EdgeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(EdgeInstanceGpu, x0)));
    glVertexAttribDivisor(1u, 1u);

    glEnableVertexAttribArray(2u);
    glVertexAttribPointer(
        2u,
        2,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(EdgeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(EdgeInstanceGpu, x1)));
    glVertexAttribDivisor(2u, 1u);

    glEnableVertexAttribArray(3u);
    glVertexAttribIPointer(
        3u,
        1,
        GL_UNSIGNED_INT,
        static_cast<GLsizei>(sizeof(EdgeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(EdgeInstanceGpu, edge_type)));
    glVertexAttribDivisor(3u, 1u);

    glEnableVertexAttribArray(4u);
    glVertexAttribPointer(
        4u,
        1,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(EdgeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(EdgeInstanceGpu, width_px)));
    glVertexAttribDivisor(4u, 1u);

    glEnableVertexAttribArray(5u);
    glVertexAttribPointer(
        5u,
        1,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(EdgeInstanceGpu)),
        reinterpret_cast<const void*>(offsetof(EdgeInstanceGpu, alpha)));
    glVertexAttribDivisor(5u, 1u);

    // Configure instanced structural backbone VAO.
    glGenVertexArrays(1, &impl_->backbone_vao);
    glGenBuffers(1, &impl_->backbone_vbo);

    glBindVertexArray(impl_->backbone_vao);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->quad_vbo);
    glEnableVertexAttribArray(0u);
    glVertexAttribPointer(0u, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    glVertexAttribDivisor(0u, 0u);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->backbone_vbo);
    glEnableVertexAttribArray(1u);
    glVertexAttribPointer(
        1u,
        2,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(BackboneEdgeGpu)),
        reinterpret_cast<const void*>(offsetof(BackboneEdgeGpu, x0)));
    glVertexAttribDivisor(1u, 1u);

    glEnableVertexAttribArray(2u);
    glVertexAttribPointer(
        2u,
        2,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(BackboneEdgeGpu)),
        reinterpret_cast<const void*>(offsetof(BackboneEdgeGpu, x1)));
    glVertexAttribDivisor(2u, 1u);

    glEnableVertexAttribArray(3u);
    glVertexAttribIPointer(
        3u,
        1,
        GL_UNSIGNED_INT,
        static_cast<GLsizei>(sizeof(BackboneEdgeGpu)),
        reinterpret_cast<const void*>(offsetof(BackboneEdgeGpu, meta0)));
    glVertexAttribDivisor(3u, 1u);

    glEnableVertexAttribArray(4u);
    glVertexAttribIPointer(
        4u,
        1,
        GL_UNSIGNED_INT,
        static_cast<GLsizei>(sizeof(BackboneEdgeGpu)),
        reinterpret_cast<const void*>(offsetof(BackboneEdgeGpu, meta1)));
    glVertexAttribDivisor(4u, 1u);

    glBindBuffer(GL_ARRAY_BUFFER, 0u);
    glBindVertexArray(0u);

    impl_->gl_initialized = true;
    impl_->theme_dirty = true;
    if (!impl_->nodes_staging.empty()) {
        impl_->nodes_gpu_dirty = true;
        impl_->hops_gpu_dirty = true;
        impl_->backbone_dirty = true;
        impl_->edges_dirty = true;
    }
}

void GraphViewport::resizeGL(int w, int h) {
    const double dpr = devicePixelRatioF();
    const auto fb_w = static_cast<GLsizei>(std::max(1.0, std::round(static_cast<double>(w) * dpr)));
    const auto fb_h = static_cast<GLsizei>(std::max(1.0, std::round(static_cast<double>(h) * dpr)));
    glViewport(0, 0, fb_w, fb_h);
    if (impl_->view_mode == ViewMode::GlobalMap && impl_->zoom >= kLocalEdgeZoomThreshold) {
        impl_->edges_dirty = true;
    }
}

void GraphViewport::paintGL() {
    if (!impl_->gl_initialized) {
        return;
    }

    const float vw = static_cast<float>(std::max(width(), 1));
    const float vh = static_cast<float>(std::max(height(), 1));
    const double dpr = devicePixelRatioF();
    const auto fb_w = static_cast<GLsizei>(std::max(1.0, std::round(static_cast<double>(vw) * dpr)));
    const auto fb_h = static_cast<GLsizei>(std::max(1.0, std::round(static_cast<double>(vh) * dpr)));

    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBlendEquation(GL_FUNC_ADD);
    glViewport(0, 0, fb_w, fb_h);

    impl_->syncGpuBuffers(*this, vw, vh);

    const auto& bg = impl_->theme_uniforms.canvas_bg;
    glClearColor(bg[0], bg[1], bg[2], 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const bool has_valid_selection =
        impl_->store != nullptr && impl_->store->isLoaded() &&
        impl_->store->graph().validDoc(impl_->selected_id);
    const bool show_ego_empty_prompt =
        (impl_->view_mode == ViewMode::LocalEgo && !has_valid_selection);

    if (impl_->node_gpu_count > 0 && !show_ego_empty_prompt) {
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0u, impl_->theme_ubo);

        const float scale = std::max(impl_->zoom * impl_->computeBaseScale(vw, vh), 1e-5f);
        const float w_to_ndc_x = (2.0f * scale) / vw;
        const float w_to_ndc_y = (2.0f * scale) / vh;
        const float px_to_ndc_x = 2.0f / vw;
        const float px_to_ndc_y = 2.0f / vh;
        const GLuint has_sel = has_valid_selection ? 1u : 0u;

        // Pass 0: Static structural backbone filaments (skipped in LocalEgo for neighborhood clarity).
        if (impl_->view_mode == ViewMode::GlobalMap && impl_->backbone_program != 0u &&
            impl_->backbone_gpu_count > 0) {
            glUseProgram(impl_->backbone_program);
            glUniform2f(impl_->u_backbone_camera_center, impl_->center_x, impl_->center_y);
            glUniform2f(impl_->u_backbone_world_to_ndc, w_to_ndc_x, w_to_ndc_y);
            glUniform2f(impl_->u_backbone_px_to_ndc, px_to_ndc_x, px_to_ndc_y);
            glUniform2f(impl_->u_backbone_viewport_px, vw, vh);
            glUniform1ui(impl_->u_backbone_color_mode, static_cast<GLuint>(impl_->color_mode));
            glUniform1ui(impl_->u_backbone_has_selection, has_sel);

            glBindVertexArray(impl_->backbone_vao);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, impl_->backbone_gpu_count);
        }

        // Pass 1: Dynamic edges (ego cluster, selected 1-hop, path/race, or local cluster at zoom >= 8x).
        if (impl_->edge_program != 0u && impl_->edge_gpu_count > 0) {
            glUseProgram(impl_->edge_program);
            glUniform2f(impl_->u_edge_camera_center, impl_->center_x, impl_->center_y);
            glUniform2f(impl_->u_edge_world_to_ndc, w_to_ndc_x, w_to_ndc_y);
            glUniform2f(impl_->u_edge_px_to_ndc, px_to_ndc_x, px_to_ndc_y);
            glUniform2f(impl_->u_edge_viewport_px, vw, vh);

            glBindVertexArray(impl_->edge_vao);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, impl_->edge_gpu_count);
        }

        // Pass 2: Restrained Gaussian halo pass for prominent hubs and active nodes.
        if (impl_->glow_program != 0u) {
            const bool is_dark = impl_->theme_uniforms.params[0] > 0.5f;
            glBlendFunc(GL_SRC_ALPHA, is_dark ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(impl_->glow_program);
            glUniform2f(impl_->u_glow_camera_center, impl_->center_x, impl_->center_y);
            glUniform2f(impl_->u_glow_world_to_ndc, w_to_ndc_x, w_to_ndc_y);
            glUniform2f(impl_->u_glow_px_to_ndc, px_to_ndc_x, px_to_ndc_y);
            glUniform1f(impl_->u_glow_zoom, impl_->zoom);
            glUniform1ui(impl_->u_glow_color_mode, static_cast<GLuint>(impl_->color_mode));
            glUniform1ui(impl_->u_glow_sizing_mode, static_cast<GLuint>(impl_->sizing_mode));
            glUniform1ui(impl_->u_glow_selected_id, static_cast<GLuint>(impl_->selected_id));
            glUniform1ui(impl_->u_glow_hovered_id, static_cast<GLuint>(impl_->hovered_id));
            glUniform1ui(impl_->u_glow_has_selection, has_sel);

            glBindVertexArray(impl_->node_vao);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, impl_->node_gpu_count);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }

        // Pass 3: Crisp SDF node cores in 1 instanced draw call.
        if (impl_->node_program != 0u) {
            glUseProgram(impl_->node_program);
            glUniform2f(impl_->u_node_camera_center, impl_->center_x, impl_->center_y);
            glUniform2f(impl_->u_node_world_to_ndc, w_to_ndc_x, w_to_ndc_y);
            glUniform2f(impl_->u_node_px_to_ndc, px_to_ndc_x, px_to_ndc_y);
            glUniform1f(impl_->u_node_zoom, impl_->zoom);
            glUniform1ui(impl_->u_node_color_mode, static_cast<GLuint>(impl_->color_mode));
            glUniform1ui(impl_->u_node_sizing_mode, static_cast<GLuint>(impl_->sizing_mode));
            glUniform1ui(impl_->u_node_selected_id, static_cast<GLuint>(impl_->selected_id));
            glUniform1ui(impl_->u_node_hovered_id, static_cast<GLuint>(impl_->hovered_id));
            glUniform1ui(impl_->u_node_has_selection, has_sel);

            glBindVertexArray(impl_->node_vao);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, impl_->node_gpu_count);
        }
    }

    glBindVertexArray(0u);
    glUseProgram(0u);
    glBindBuffer(GL_ARRAY_BUFFER, 0u);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0u, 0u);
    glBindBuffer(GL_UNIFORM_BUFFER, 0u);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    bool used_painter = false;
    if (show_ego_empty_prompt) {
        impl_->drawLocalEgoEmptyPrompt(*this, vw, vh);
        used_painter = true;
    } else if (impl_->show_labels && impl_->node_gpu_count > 0) {
        impl_->drawHubLabels(*this, vw, vh);
        used_painter = true;
    }

    if (used_painter) {
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBlendEquation(GL_FUNC_ADD);
        glViewport(0, 0, fb_w, fb_h);
    }
}

void GraphViewport::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        impl_->dragging = true;
        impl_->press_pos = event->position();
        impl_->last_mouse_pos = event->position();
    }
    QOpenGLWidget::mousePressEvent(event);
}

void GraphViewport::mouseMoveEvent(QMouseEvent* event) {
    const float vw = static_cast<float>(std::max(width(), 1));
    const float vh = static_cast<float>(std::max(height(), 1));
    const float scale = std::max(impl_->zoom * impl_->computeBaseScale(vw, vh), 1e-5f);

    if (impl_->dragging && (event->buttons() & Qt::LeftButton) != 0) {
        const float drag_dist = static_cast<float>(std::hypot(
            event->position().x() - impl_->press_pos.x(),
            event->position().y() - impl_->press_pos.y()));

        if (drag_dist >= kClickMaxDragPx) {
            impl_->camera_anim_active = false;
            impl_->updateAnimTimerState();
            const float dx = static_cast<float>(event->position().x() - impl_->last_mouse_pos.x());
            const float dy = static_cast<float>(event->position().y() - impl_->last_mouse_pos.y());

            impl_->center_x -= dx / scale;
            impl_->center_y += dy / scale;
            impl_->target_center_x = impl_->center_x;
            impl_->target_center_y = impl_->center_y;
            impl_->target_zoom = impl_->zoom;

            if (impl_->view_mode == ViewMode::GlobalMap &&
                impl_->zoom >= kLocalEdgeZoomThreshold) {
                impl_->edges_dirty = true;
            }
            QToolTip::hideText();
            update();
        }
        impl_->last_mouse_pos = event->position();
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    if (impl_->interaction_locked) {
        if (impl_->hovered_id != core::kInvalidDocId) {
            impl_->hovered_id = core::kInvalidDocId;
            update();
        }
        QToolTip::hideText();
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    if (impl_->store == nullptr || !impl_->store->isLoaded()) {
        if (impl_->hovered_id != core::kInvalidDocId) {
            impl_->hovered_id = core::kInvalidDocId;
            QToolTip::hideText();
            update();
        }
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    if (impl_->spatial_index_dirty) {
        impl_->rebuildSpatialIndex();
    }
    if (impl_->spatial_index.isEmpty()) {
        if (impl_->hovered_id != core::kInvalidDocId) {
            impl_->hovered_id = core::kInvalidDocId;
            QToolTip::hideText();
            update();
        }
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    const core::Vec2f world_pos = impl_->screenToWorld(
        event->position(), impl_->center_x, impl_->center_y, impl_->zoom, vw, vh);
    const float max_world_r = std::max(kPickRadiusPx / scale, 1e-5f);
    const auto picked =
        impl_->spatial_index.pickNearest(world_pos, max_world_r, impl_->visible_mask);

    const core::DocId next_hover = picked.value_or(core::kInvalidDocId);
    if (next_hover != impl_->hovered_id) {
        impl_->hovered_id = next_hover;
        if (next_hover != core::kInvalidDocId) {
            emit nodeHovered(static_cast<std::uint32_t>(next_hover));
        }
        update();
    }

    if (next_hover != core::kInvalidDocId) {
        const auto& graph = impl_->store->graph();
        const std::string_view title = graph.title(next_hover);
        const auto& meta = graph.meta(next_hover);
        const std::string tip = std::format(
            "{}\nIn: {} | Out: {}\nClass: {}\nCategory: {}\nCommunity: {}",
            title,
            meta.in_degree,
            meta.out_degree,
            core::structuralClassName(meta.structuralClassEnum()),
            core::categoryName(meta.primary_category_id),
            meta.community_id);
        QToolTip::showText(
            event->globalPosition().toPoint(),
            QString::fromUtf8(tip.data(), static_cast<qsizetype>(tip.size())),
            this);
    } else {
        QToolTip::hideText();
    }

    QOpenGLWidget::mouseMoveEvent(event);
}

void GraphViewport::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton && impl_->dragging) {
        impl_->dragging = false;
        const float drag_dist = static_cast<float>(std::hypot(
            event->position().x() - impl_->press_pos.x(),
            event->position().y() - impl_->press_pos.y()));

        if (!impl_->interaction_locked && drag_dist < kClickMaxDragPx &&
            impl_->store != nullptr && impl_->store->isLoaded()) {
            if (impl_->spatial_index_dirty) {
                impl_->rebuildSpatialIndex();
            }
            if (!impl_->spatial_index.isEmpty()) {
                const float vw = static_cast<float>(std::max(width(), 1));
                const float vh = static_cast<float>(std::max(height(), 1));
                const float scale = std::max(impl_->zoom * impl_->computeBaseScale(vw, vh), 1e-5f);
                const core::Vec2f world_pos = impl_->screenToWorld(
                    event->position(), impl_->center_x, impl_->center_y, impl_->zoom, vw, vh);
                const float max_world_r = std::max(kPickRadiusPx / scale, 1e-5f);

                if (const auto picked =
                        impl_->spatial_index.pickNearest(world_pos, max_world_r, impl_->visible_mask);
                    picked.has_value()) {
                    const core::DocId picked_id = *picked;
                    if (impl_->view_mode == ViewMode::LocalEgo) {
                        if (picked_id != impl_->selected_id || impl_->ego_center_id != picked_id) {
                            impl_->selected_id = picked_id;
                            impl_->rebuildEgoGraphAndLayout(false);
                            update();
                        }
                    } else {
                        impl_->selected_id = picked_id;
                        impl_->edges_dirty = true;
                        update();
                    }
                    emit nodeSelected(static_cast<std::uint32_t>(picked_id));
                }
            }
        }
    }
    QOpenGLWidget::mouseReleaseEvent(event);
}

void GraphViewport::wheelEvent(QWheelEvent* event) {
    const QPoint angle_delta = event->angleDelta();
    if (angle_delta.y() == 0) {
        QOpenGLWidget::wheelEvent(event);
        return;
    }

    const float steps = static_cast<float>(angle_delta.y()) / 120.0f;
    const float factor = std::pow(1.18f, steps);

    const float vw = static_cast<float>(std::max(width(), 1));
    const float vh = static_cast<float>(std::max(height(), 1));
    const float base_scale = std::max(impl_->computeBaseScale(vw, vh), 1e-5f);

    const QPointF cursor = event->position();
    const core::Vec2f anchor = impl_->screenToWorld(
        cursor, impl_->target_center_x, impl_->target_center_y, impl_->target_zoom, vw, vh);

    const float next_zoom = std::clamp(impl_->target_zoom * factor, kMinZoom, kMaxZoom);
    const float next_scale = next_zoom * base_scale;

    impl_->target_zoom = next_zoom;
    impl_->target_center_x = anchor.x - (static_cast<float>(cursor.x()) - 0.5f * vw) / next_scale;
    impl_->target_center_y = anchor.y + (static_cast<float>(cursor.y()) - 0.5f * vh) / next_scale;

    impl_->camera_anim_active = true;
    impl_->updateAnimTimerState();
    event->accept();
}

void GraphViewport::leaveEvent(QEvent* event) {
    if (impl_->hovered_id != core::kInvalidDocId) {
        impl_->hovered_id = core::kInvalidDocId;
        update();
    }
    QToolTip::hideText();
    QOpenGLWidget::leaveEvent(event);
}

}  // namespace wiki::ui::graph
