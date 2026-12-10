#include "ui/graph/graph_viewport.hpp"

#include "core/csr_graph.hpp"
#include "core/types.hpp"
#include "ui/format_utils.hpp"
#include "ui/graph/spatial_index.hpp"
#include "ui/graph/touchpad_pan_backend.hpp"

#include <QColor>
#include <QEvent>
#include <QFont>
#include <QFontMetricsF>
#include <QInputDevice>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QOpenGLContext>
#include <QPaintDevice>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QTimer>
#include <QWheelEvent>
#include <QElapsedTimer>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
constexpr float kHoverHysteresisFactor = 1.45f;
constexpr int kHoverSettleMs = 45;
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

constexpr std::uint32_t kVisibleBit = 1u << 24u;
constexpr std::uint32_t kInLccBit = 1u << 25u;
constexpr std::uint32_t kOnPathBit = 1u << 26u;
constexpr std::uint32_t kOnRaceBit = 1u << 27u;
constexpr std::uint32_t kActiveSelectedBit = 1u << 28u;
constexpr std::uint32_t kActiveHoverBit = 1u << 29u;

struct NodeInstanceGpu {
    float x = 0.0f;
    float y = 0.0f;
    float degree_norm = 0.0f;
    std::uint32_t packed_meta = 0u;
};

static_assert(sizeof(NodeInstanceGpu) == 16);

struct ActiveNodeGpu {
    NodeInstanceGpu node{};
    std::uint32_t hop_distance = 255u;
};

static_assert(sizeof(ActiveNodeGpu) == 20);

[[nodiscard]] inline float smoothstep(float edge0, float edge1, float x) noexcept {
    const float denom = edge1 - edge0;
    if (denom <= 1e-6f) {
        return (x >= edge1) ? 1.0f : 0.0f;
    }
    const float t = std::clamp((x - edge0) / denom, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

[[nodiscard]] inline float computeZoomBoost(float z) noexcept {
    const float inner = 0.84f + 0.22f * std::log2(1.0f + std::max(z, 0.25f));
    return std::clamp(inner, 0.78f, 1.52f);
}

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
uniform float u_node_size_scale;
uniform float u_degree_contrast;
uniform uint u_active_pass;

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

    bool is_selected = (u_active_pass != 0u)
                           ? (((a_packed_meta >> 28u) & 1u) != 0u)
                           : (doc_id == u_selected_id);
    bool is_hovered = (u_active_pass != 0u)
                          ? (((a_packed_meta >> 29u) & 1u) != 0u)
                          : (doc_id == u_hovered_id);

    // Selected and hovered nodes render exclusively in Pass 4 so neighbors never clip their rings.
    if (u_active_pass == 0u && (is_selected || is_hovered)) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_local_px = vec2(0.0);
        v_radius_px = 0.0;
        v_fill_color = vec4(0.0);
        v_ring_color = vec4(0.0);
        v_ring_flags = 0u;
        return;
    }

    float d_norm = clamp(a_degree_norm, 0.0, 1.0);
    float contrast_t = clamp((u_degree_contrast - 0.35) / 1.45, 0.0, 1.0);
    float contrast_exp = mix(1.05, 0.45, contrast_t);
    float shaped = (d_norm > 1e-5) ? pow(d_norm, contrast_exp) : 0.0;
    float base_r = (u_sizing_mode == 0u)
                       ? mix(1.9, 10.0 * u_degree_contrast, shaped) * u_node_size_scale
                       : 3.0 * u_node_size_scale;
    if (in_lcc == 0u && u_sizing_mode == 0u) {
        base_r = max(base_r * 0.85, 1.5 * u_node_size_scale);
    }

    float zoom_boost = clamp(0.84 + 0.22 * log2(1.0 + max(u_zoom, 0.25)), 0.78, 1.52);
    float low_deg_t = 1.0 - smoothstep(0.05, 0.25, d_norm);
    float deep_zoom_t = smoothstep(6.0, 24.0, u_zoom);
    float taper = mix(1.0, 0.72, low_deg_t * deep_zoom_t);

    float r_px = base_r * zoom_boost * taper;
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
        if (in_lcc == 0u && u_color_mode != 2u) {
            alpha *= 0.42;
        }
        if (length(a_pos) > 1.08) {
            alpha *= 0.68;
        }
    }

    float ring_pad = (ring_flags != 0u) ? 4.6 : 1.0;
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
        float core_r = v_radius_px;
        float gap_outer_r = v_radius_px + 1.7;
        float ring_outer_r = v_radius_px + 4.1;
        float outer_cov = 1.0 - smoothstep(ring_outer_r - aa, ring_outer_r + aa, dist);
        if (outer_cov <= 0.004) {
            discard;
        }
        float in_gap = smoothstep(core_r - aa, core_r + aa, dist);
        float in_ring = smoothstep(gap_outer_r - aa, gap_outer_r + aa, dist);
        vec3 col = mix(v_fill_color.rgb, u_canvas_bg.rgb, in_gap);
        col = mix(col, v_ring_color.rgb, in_ring);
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
uniform float u_glow_intensity;
uniform float u_node_size_scale;
uniform float u_degree_contrast;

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

    if (a_degree_norm <= 0.12 && !is_selected && !is_hovered &&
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

    float d_norm = clamp(a_degree_norm, 0.0, 1.0);
    float contrast_t = clamp((u_degree_contrast - 0.35) / 1.45, 0.0, 1.0);
    float contrast_exp = mix(1.05, 0.45, contrast_t);
    float shaped = (d_norm > 1e-5) ? pow(d_norm, contrast_exp) : 0.0;
    float base_r = (u_sizing_mode == 0u)
                       ? mix(1.9, 10.0 * u_degree_contrast, shaped) * u_node_size_scale
                       : 3.0 * u_node_size_scale;
    if (in_lcc == 0u && u_sizing_mode == 0u) {
        base_r = max(base_r * 0.85, 1.5 * u_node_size_scale);
    }
    float zoom_boost = clamp(0.84 + 0.22 * log2(1.0 + max(u_zoom, 0.25)), 0.78, 1.52);
    float low_deg_t = 1.0 - smoothstep(0.05, 0.25, d_norm);
    float deep_zoom_t = smoothstep(6.0, 24.0, u_zoom);
    float taper = mix(1.0, 0.72, low_deg_t * deep_zoom_t);
    float r_px = base_r * zoom_boost * taper;
    if (on_path != 0u || on_race != 0u) {
        r_px = max(r_px * 1.25, 5.2);
    }
    if (is_hovered) {
        r_px = max(r_px * 1.35, 6.8);
    }
    if (is_selected) {
        r_px = max(r_px * 1.50, 8.0);
    }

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

    float hub_t = clamp((a_degree_norm - 0.12) / 0.88, 0.0, 1.0);
    float hub_ramp = (hub_t > 1e-5) ? pow(hub_t, 1.15) : 0.0;
    float macro_att = mix(0.42, 1.0, clamp((u_zoom - 0.8) / 6.0, 0.0, 1.0));
    float halo_alpha = mix(0.04, 0.22, hub_ramp) * macro_att * u_glow_intensity;
    float halo_r_px = r_px * mix(1.9, 2.75, hub_ramp) + 2.5 * u_node_size_scale;

    if (in_lcc == 0u && u_color_mode != 2u && !is_selected && !is_hovered &&
        on_path == 0u && on_race == 0u) {
        halo_alpha *= 0.30;
    }

    if (u_color_mode == 3u && a_hop_distance > 10u) {
        halo_alpha *= 0.18;
    } else if (u_has_selection != 0u) {
        halo_alpha *= 0.78;
    }

    float active_glow_scale = clamp(u_glow_intensity, 0.35, 1.25);
    if (on_path != 0u) {
        halo_rgb = u_edge_path.rgb;
        halo_alpha = 0.28 * active_glow_scale;
        halo_r_px = max(r_px * 2.7, 15.0);
    }
    if (on_race != 0u) {
        halo_rgb = u_edge_race.rgb;
        halo_alpha = 0.28 * active_glow_scale;
        halo_r_px = max(r_px * 2.7, 15.0);
    }
    if (is_hovered) {
        halo_rgb = u_node_hover.rgb;
        halo_alpha = 0.34 * active_glow_scale;
        halo_r_px = max(r_px * 3.0, 18.0);
    }
    if (is_selected) {
        halo_rgb = u_node_selected.rgb;
        halo_alpha = 0.36 * active_glow_scale;
        halo_r_px = max(r_px * 3.2, 22.0);
    }
    if (u_params.x <= 0.5 && !is_selected && !is_hovered && on_path == 0u && on_race == 0u) {
        halo_alpha *= 0.75;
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
    if (u_params.x > 0.5) {
        frag_color = vec4(v_halo_color.rgb * alpha, alpha);
    } else {
        frag_color = vec4(v_halo_color.rgb, alpha);
    }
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

    bool glow_enabled = true;
    float glow_intensity = 0.70f;
    float node_size_scale = 1.00f;
    float degree_contrast = 1.00f;
    bool show_detached_orphans = true;
    NavigationMode navigation_mode = NavigationMode::Auto;
    // Latched per-gesture classification of wheel streams (Auto mode).
    bool wheel_stream_is_pan = false;
    bool wheel_stream_valid = false;
    QElapsedTimer wheel_stream_clock;
    std::unique_ptr<TouchpadPanBackend> touchpad_backend;
    QString status_overlay_text;

    core::DocId selected_id = core::kInvalidDocId;
    core::DocId hovered_id = core::kInvalidDocId;
    core::DocId pending_hover_id = core::kInvalidDocId;
    QPointF hover_cursor_pos{};
    QTimer* hover_settle_timer = nullptr;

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
    bool camera_anim_pan_fast = false;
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

    GLuint active_node_vao = 0u;
    GLuint active_node_vbo = 0u;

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
    GLint u_node_size_scale = -1;
    GLint u_node_degree_contrast = -1;
    GLint u_node_active_pass = -1;

    GLint u_glow_camera_center = -1;
    GLint u_glow_world_to_ndc = -1;
    GLint u_glow_px_to_ndc = -1;
    GLint u_glow_zoom = -1;
    GLint u_glow_color_mode = -1;
    GLint u_glow_sizing_mode = -1;
    GLint u_glow_selected_id = -1;
    GLint u_glow_hovered_id = -1;
    GLint u_glow_has_selection = -1;
    GLint u_glow_intensity = -1;
    GLint u_glow_node_size_scale = -1;
    GLint u_glow_degree_contrast = -1;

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
        if (!show_detached_orphans && !meta.isInLargestComponent()) {
            return false;
        }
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

    [[nodiscard]] float computeNodeRadiusPx(core::DocId doc_id) const noexcept {
        const float deg_norm = (doc_id < nodes_staging.size())
                                   ? nodes_staging[doc_id].degree_norm
                                   : 0.0f;
        const bool in_lcc = (doc_id < nodes_staging.size())
                                ? ((nodes_staging[doc_id].packed_meta & kInLccBit) != 0u)
                                : true;
        const float d_norm = std::clamp(deg_norm, 0.0f, 1.0f);
        float base_r = 3.0f * node_size_scale;
        if (sizing_mode == NodeSizingMode::DegreeScaled) {
            const float contrast_t = std::clamp((degree_contrast - 0.35f) / 1.45f, 0.0f, 1.0f);
            const float contrast_exp = 1.05f + (0.45f - 1.05f) * contrast_t;
            const float shaped = (d_norm > 1e-5f) ? std::pow(d_norm, contrast_exp) : 0.0f;
            base_r = (1.9f + (10.0f * degree_contrast - 1.9f) * shaped) * node_size_scale;
            if (!in_lcc) {
                base_r = std::max(base_r * 0.85f, 1.5f * node_size_scale);
            }
        }
        const float low_deg_t = 1.0f - smoothstep(0.05f, 0.25f, d_norm);
        const float deep_zoom_t = smoothstep(6.0f, 24.0f, zoom);
        const float taper = 1.0f + (0.72f - 1.0f) * (low_deg_t * deep_zoom_t);

        float r_px = base_r * computeZoomBoost(zoom) * taper;
        const std::uint32_t meta =
            (doc_id < nodes_staging.size()) ? nodes_staging[doc_id].packed_meta : 0u;
        if ((meta & (kOnPathBit | kOnRaceBit)) != 0u) {
            r_px = std::max(r_px * 1.25f, 5.2f);
        }
        if (doc_id == hovered_id) {
            r_px = std::max(r_px * 1.35f, 6.8f);
        }
        if (doc_id == selected_id) {
            r_px = std::max(r_px * 1.50f, 8.0f);
        }
        return r_px;
    }

    [[nodiscard]] QFont makeDipFont(
        const QString& family, double px, QFont::Weight weight, const QPaintDevice& pd) const {
        QFont f(family);
        const double dpi = static_cast<double>(std::max(pd.logicalDpiY(), 72));
        f.setPointSizeF(px * 72.0 / dpi);
        f.setWeight(weight);
        return f;
    }

    void clearHoverState(GraphViewport& viewport) {
        if (hover_settle_timer != nullptr) {
            hover_settle_timer->stop();
        }
        pending_hover_id = core::kInvalidDocId;
        if (hovered_id != core::kInvalidDocId) {
            hovered_id = core::kInvalidDocId;
            viewport.update();
        }
    }

    void applyPendingHover(GraphViewport& viewport) {
        if (interaction_locked || dragging || store == nullptr || !store->isLoaded()) {
            clearHoverState(viewport);
            return;
        }
        core::DocId resolved = pending_hover_id;
        if (resolved != core::kInvalidDocId &&
            (!store->graph().validDoc(resolved) || !isNodeVisible(resolved))) {
            resolved = core::kInvalidDocId;
            pending_hover_id = core::kInvalidDocId;
        }
        if (resolved == hovered_id) {
            return;
        }
        hovered_id = resolved;
        if (hovered_id != core::kInvalidDocId) {
            emit viewport.nodeHovered(static_cast<std::uint32_t>(hovered_id));
        }
        viewport.update();
    }

    void applyCursorAnchoredZoom(
        const QPointF& cursor, float factor, bool smooth_animate, float vw, float vh) {
        const float base_scale = std::max(computeBaseScale(vw, vh), 1e-5f);
        if (smooth_animate) {
            const core::Vec2f anchor =
                screenToWorld(cursor, target_center_x, target_center_y, target_zoom, vw, vh);
            const float next_zoom = std::clamp(target_zoom * factor, kMinZoom, kMaxZoom);
            const float next_scale = next_zoom * base_scale;

            target_zoom = next_zoom;
            target_center_x =
                anchor.x - (static_cast<float>(cursor.x()) - 0.5f * vw) / next_scale;
            target_center_y =
                anchor.y + (static_cast<float>(cursor.y()) - 0.5f * vh) / next_scale;
            camera_anim_active = true;
            camera_anim_pan_fast = false;
            updateAnimTimerState();
            return;
        }

        const float prev_zoom = zoom;
        const core::Vec2f anchor = screenToWorld(cursor, center_x, center_y, zoom, vw, vh);
        const float next_zoom = std::clamp(zoom * factor, kMinZoom, kMaxZoom);
        const float next_scale = next_zoom * base_scale;

        zoom = next_zoom;
        center_x = anchor.x - (static_cast<float>(cursor.x()) - 0.5f * vw) / next_scale;
        center_y = anchor.y + (static_cast<float>(cursor.y()) - 0.5f * vh) / next_scale;
        target_zoom = zoom;
        target_center_x = center_x;
        target_center_y = center_y;
        camera_anim_active = false;
        camera_anim_pan_fast = false;
        updateAnimTimerState();

        if (view_mode == ViewMode::GlobalMap &&
            (prev_zoom >= kLocalEdgeZoomThreshold || zoom >= kLocalEdgeZoomThreshold)) {
            edges_dirty = true;
        }
    }

    void applyPanDelta(
        GraphViewport& viewport, float pan_dx, float pan_dy, bool smooth_animate, float vw, float vh) {
        if (!std::isfinite(pan_dx) || !std::isfinite(pan_dy) ||
            (std::abs(pan_dx) <= 1e-6f && std::abs(pan_dy) <= 1e-6f)) {
            return;
        }

        clearHoverState(viewport);
        const float scale = std::max(zoom * computeBaseScale(vw, vh), 1e-5f);

        if (smooth_animate) {
            // Coalesce split single-axis wheel events (e.g. WM_MOUSEWHEEL + WM_MOUSEHWHEEL)
            // into a shared 2D target so diagonal panning renders smoothly without stair-stepping.
            target_center_x -= pan_dx / scale;
            target_center_y += pan_dy / scale;
            target_zoom = zoom;
            camera_anim_active = true;
            camera_anim_pan_fast = true;
            updateAnimTimerState();
            return;
        }

        camera_anim_active = false;
        camera_anim_pan_fast = false;
        updateAnimTimerState();
        center_x -= pan_dx / scale;
        center_y += pan_dy / scale;
        target_center_x = center_x;
        target_center_y = center_y;
        target_zoom = zoom;

        if (view_mode == ViewMode::GlobalMap && zoom >= kLocalEdgeZoomThreshold) {
            edges_dirty = true;
        }
        viewport.update();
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
        }
        if (pending_hover_id != core::kInvalidDocId && !isNodeVisible(pending_hover_id)) {
            pending_hover_id = core::kInvalidDocId;
            if (hover_settle_timer != nullptr) {
                hover_settle_timer->stop();
            }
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

    [[nodiscard]] QRectF computeStatusOverlayLayout(
        const QPaintDevice& pd, float vw, float vh,
        QString* out_elided = nullptr, QFont* out_font = nullptr) const {
        if (status_overlay_text.isEmpty()) {
            return {};
        }
        const double view_w = static_cast<double>(vw);
        const double view_h = static_cast<double>(vh);
        if (view_w < 80.0 || view_h < 50.0) {
            return {};
        }
        const QFont mono_font =
            makeDipFont(QStringLiteral("IBM Plex Mono"), 10.5, QFont::Normal, pd);
        const QFontMetricsF fm(mono_font, &pd);
        constexpr double kMargin = 12.0;
        constexpr double kPadX = 10.0;
        constexpr double kPadY = 5.0;
        const double max_text_w = std::max(40.0, view_w - 2.0 * kMargin - 2.0 * kPadX);
        const QString elided = fm.elidedText(status_overlay_text, Qt::ElideRight, max_text_w);
        if (elided.isEmpty()) {
            return {};
        }
        const double badge_w = fm.horizontalAdvance(elided) + 2.0 * kPadX;
        const double badge_h = fm.height() + 2.0 * kPadY;
        const QRectF rect(kMargin, view_h - kMargin - badge_h, badge_w, badge_h);
        if (out_elided != nullptr) {
            *out_elided = elided;
        }
        if (out_font != nullptr) {
            *out_font = mono_font;
        }
        return rect;
    }

    void drawStatusOverlay(
        QPainter& painter, const QPaintDevice& pd, float vw, float vh) const {
        QString elided;
        QFont mono_font;
        const QRectF rect = computeStatusOverlayLayout(pd, vw, vh, &elided, &mono_font);
        if (rect.isEmpty() || elided.isEmpty()) {
            return;
        }

        QColor bg = theme.panel_bg;
        bg.setAlpha(209);
        QColor border = theme.border;
        border.setAlpha(220);

        painter.setBrush(bg);
        painter.setPen(QPen(border, 1.0));
        painter.drawRoundedRect(rect, 5.0, 5.0);

        painter.setFont(mono_font);
        painter.setPen(theme.text_secondary);
        painter.drawText(rect, Qt::AlignCenter, elided);
    }

    [[nodiscard]] QRectF computeHoverCardRect(
        const QPaintDevice& pd, float vw, float vh, const QRectF& status_rect,
        QString* out_title = nullptr, QString* out_meta = nullptr,
        QFont* out_title_font = nullptr, QFont* out_meta_font = nullptr) const {
        if (interaction_locked || store == nullptr || !store->isLoaded() ||
            !store->graph().validDoc(hovered_id) || !isNodeVisible(hovered_id) ||
            hovered_id >= active_coords.size()) {
            return {};
        }
        const core::Vec2f& wp = active_coords[hovered_id];
        if (!std::isfinite(wp.x) || !std::isfinite(wp.y)) {
            return {};
        }
        const double view_w = static_cast<double>(vw);
        const double view_h = static_cast<double>(vh);
        if (view_w < 120.0 || view_h < 80.0) {
            return {};
        }

        const float scale = std::max(zoom * computeBaseScale(vw, vh), 1e-5f);
        const double sx =
            0.5 * view_w + static_cast<double>(wp.x - center_x) * static_cast<double>(scale);
        const double sy =
            0.5 * view_h - static_cast<double>(wp.y - center_y) * static_cast<double>(scale);
        if (sx < -60.0 || sx > view_w + 60.0 || sy < -60.0 || sy > view_h + 60.0) {
            return {};
        }

        const auto& graph = store->graph();
        const std::string_view title_sv = graph.title(hovered_id);
        const QString raw_title =
            title_sv.empty()
                ? QStringLiteral("Untitled")
                : QString::fromUtf8(title_sv.data(), static_cast<qsizetype>(title_sv.size()));
        const auto& meta = graph.meta(hovered_id);
        const std::string_view cat_sv = core::categoryName(meta.primary_category_id);
        const QString group_name =
            (color_mode == ColorMode::StructuralClass)
                ? humanStructuralClassSingular(meta.structuralClassEnum())
                : QString::fromUtf8(cat_sv.data(), static_cast<qsizetype>(cat_sv.size()));
        QString meta_line = QStringLiteral("%1 \u00B7 %2 incoming \u00B7 %3 outgoing")
                                .arg(group_name,
                                     formatWithCommas(static_cast<std::uint64_t>(meta.in_degree)),
                                     formatWithCommas(static_cast<std::uint64_t>(meta.out_degree)));
        if (color_mode == ColorMode::HopDistance && hovered_id < hop_distances.size() &&
            hop_distances[hovered_id] <= 10u) {
            const std::uint8_t hops = hop_distances[hovered_id];
            meta_line += (hops == 1u)
                             ? QStringLiteral(" \u00B7 1 hop")
                             : QStringLiteral(" \u00B7 %1 hops").arg(hops);
        }

        const QFont title_font = makeDipFont(label_font_family, 12.5, QFont::DemiBold, pd);
        const QFont meta_font = makeDipFont(label_font_family, 11.0, QFont::Normal, pd);
        const QFontMetricsF title_fm(title_font, &pd);
        const QFontMetricsF meta_fm(meta_font, &pd);

        constexpr double kMargin = 14.0;
        constexpr double kPadX = 12.0;
        constexpr double kPadY = 8.0;
        constexpr double kLineGap = 3.0;
        const double max_card_w = std::max(140.0, std::min(360.0, view_w - 2.0 * kMargin));
        const double max_text_w = std::max(80.0, max_card_w - 2.0 * kPadX);

        const QString elided_title = title_fm.elidedText(raw_title, Qt::ElideRight, max_text_w);
        const QString elided_meta = meta_fm.elidedText(meta_line, Qt::ElideRight, max_text_w);

        const double content_w = std::max(
            title_fm.horizontalAdvance(elided_title),
            meta_fm.horizontalAdvance(elided_meta));
        const double card_w = std::clamp(content_w + 2.0 * kPadX, 120.0, max_card_w);
        const double card_h =
            2.0 * kPadY + title_fm.height() + kLineGap + meta_fm.height();

        const double r_px = static_cast<double>(computeNodeRadiusPx(hovered_id));
        const double offset = r_px + 14.0;

        const std::array<QPointF, 4> candidates = {
            QPointF(sx + offset, sy - 0.5 * card_h),
            QPointF(sx - offset - card_w, sy - 0.5 * card_h),
            QPointF(sx - 0.5 * card_w, sy - offset - card_h),
            QPointF(sx - 0.5 * card_w, sy + offset),
        };

        auto isClearRect = [&](const QRectF& r) -> bool {
            if (r.left() < kMargin || r.right() > view_w - kMargin ||
                r.top() < kMargin || r.bottom() > view_h - kMargin) {
                return false;
            }
            if (!status_rect.isEmpty() &&
                r.intersects(status_rect.adjusted(-8.0, -8.0, 8.0, 8.0))) {
                return false;
            }
            if (r.top() < 52.0 && (r.left() < 160.0 || r.right() > view_w - 160.0)) {
                return false;
            }
            return true;
        };

        QRectF chosen;
        for (const QPointF& top_left : candidates) {
            const QRectF cand(top_left.x(), top_left.y(), card_w, card_h);
            if (isClearRect(cand)) {
                chosen = cand;
                break;
            }
        }
        if (chosen.isEmpty()) {
            const double max_x = std::max(kMargin, view_w - kMargin - card_w);
            const double max_y = std::max(kMargin, view_h - kMargin - card_h);
            const double cx = std::clamp(sx + offset, kMargin, max_x);
            const double cy = std::clamp(sy - 0.5 * card_h, kMargin, max_y);
            chosen = QRectF(cx, cy, card_w, card_h);
            if (!status_rect.isEmpty() &&
                chosen.intersects(status_rect.adjusted(-8.0, -8.0, 8.0, 8.0))) {
                const double above_y = std::max(kMargin, status_rect.top() - 8.0 - card_h);
                chosen.moveTop(above_y);
            }
        }

        if (out_title != nullptr) {
            *out_title = elided_title;
        }
        if (out_meta != nullptr) {
            *out_meta = elided_meta;
        }
        if (out_title_font != nullptr) {
            *out_title_font = title_font;
        }
        if (out_meta_font != nullptr) {
            *out_meta_font = meta_font;
        }
        return chosen;
    }

    void drawHoverCard(
        QPainter& painter, const QPaintDevice& pd, float vw, float vh,
        const QRectF& status_rect) const {
        QString title_text;
        QString meta_text;
        QFont title_font;
        QFont meta_font;
        const QRectF card_rect = computeHoverCardRect(
            pd, vw, vh, status_rect, &title_text, &meta_text, &title_font, &meta_font);
        if (card_rect.isEmpty()) {
            return;
        }

        QColor bg = theme.elevated_bg;
        bg.setAlpha(242);
        QColor border = theme.border_strong;
        border.setAlpha(230);

        painter.setBrush(bg);
        painter.setPen(QPen(border, 1.0));
        painter.drawRoundedRect(card_rect, 7.0, 7.0);

        constexpr double kPadX = 12.0;
        constexpr double kPadY = 8.0;
        constexpr double kLineGap = 3.0;
        const QFontMetricsF title_fm(title_font, &pd);
        const QFontMetricsF meta_fm(meta_font, &pd);
        const double text_w = std::max(40.0, card_rect.width() - 2.0 * kPadX);

        const QRectF title_rect(
            card_rect.left() + kPadX,
            card_rect.top() + kPadY,
            text_w,
            title_fm.height());
        const QRectF meta_rect(
            card_rect.left() + kPadX,
            title_rect.bottom() + kLineGap,
            text_w,
            meta_fm.height());

        painter.setFont(title_font);
        painter.setPen(theme.text_primary);
        painter.drawText(title_rect, Qt::AlignLeft | Qt::AlignVCenter, title_text);

        painter.setFont(meta_font);
        painter.setPen(theme.text_secondary);
        painter.drawText(meta_rect, Qt::AlignLeft | Qt::AlignVCenter, meta_text);
    }

    void drawHubLabels(
        QPainter& painter, const QPaintDevice& pd, float vw, float vh,
        const QRectF& status_rect, const QRectF& hover_card_rect) const {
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

        const QFont priority_font =
            makeDipFont(label_font_family, 12.5, QFont::DemiBold, pd);
        const QFont hub_font =
            makeDipFont(label_font_family, 11.0, QFont::Medium, pd);
        const QFont local_font =
            makeDipFont(label_font_family, 10.5, QFont::Normal, pd);

        const QFontMetricsF priority_fm(priority_font, &pd);
        const QFontMetricsF hub_fm(hub_font, &pd);
        const QFontMetricsF local_fm(local_font, &pd);

        enum class LabelTier : std::uint8_t {
            Priority = 0,
            TopHub = 1,
            Local = 2,
        };
        struct LabelCandidate {
            core::DocId doc_id = core::kInvalidDocId;
            LabelTier tier = LabelTier::Local;
        };
        const auto& pool = (view_mode == ViewMode::LocalEgo) ? ego_nodes : top_label_hubs;
        std::vector<LabelCandidate> candidates;
        candidates.reserve(pool.size() + 2u);

        if (graph.validDoc(selected_id) && isNodeVisible(selected_id)) {
            candidates.push_back({selected_id, LabelTier::Priority});
        }
        if (graph.validDoc(hovered_id) && hovered_id != selected_id && isNodeVisible(hovered_id)) {
            candidates.push_back({hovered_id, LabelTier::Priority});
        }
        for (std::size_t idx = 0u; idx < pool.size(); ++idx) {
            const core::DocId cand_id = pool[idx];
            if (cand_id == selected_id || cand_id == hovered_id || !isNodeVisible(cand_id)) {
                continue;
            }
            const float deg_norm = (cand_id < nodes_staging.size())
                                       ? nodes_staging[cand_id].degree_norm
                                       : 0.0f;
            const bool is_top_hub = (view_mode == ViewMode::LocalEgo)
                                        ? (idx <= 8u || deg_norm >= 0.50f)
                                        : (idx < 32u || deg_norm >= 0.55f);
            candidates.push_back({cand_id, is_top_hub ? LabelTier::TopHub : LabelTier::Local});
        }

        struct PlacedLabel {
            double text_x = 0.0;
            double baseline_y = 0.0;
            QString text;
            LabelTier tier = LabelTier::Local;
        };
        std::vector<QRectF> placed_rects;
        std::vector<PlacedLabel> draw_list;
        placed_rects.reserve(kMaxRenderedLabels + 2u);
        draw_list.reserve(kMaxRenderedLabels);

        if (!status_rect.isEmpty()) {
            placed_rects.push_back(status_rect);
        }
        if (!hover_card_rect.isEmpty()) {
            placed_rects.push_back(hover_card_rect);
        }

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

            const double r_px = static_cast<double>(computeNodeRadiusPx(cand.doc_id));
            const std::string_view title_sv = graph.title(cand.doc_id);
            if (title_sv.empty()) {
                continue;
            }
            const QFontMetricsF& fm =
                (cand.tier == LabelTier::Priority)
                    ? priority_fm
                    : ((cand.tier == LabelTier::TopHub) ? hub_fm : local_fm);
            const QString raw_title = QString::fromUtf8(
                title_sv.data(), static_cast<qsizetype>(title_sv.size()));
            const double max_label_w = (cand.tier == LabelTier::Priority) ? 188.0 : 168.0;
            const QString elided = fm.elidedText(raw_title, Qt::ElideRight, max_label_w);
            if (elided.isEmpty()) {
                continue;
            }

            constexpr double kPadX = 2.5;
            constexpr double kPadY = 2.0;
            const double box_w = fm.horizontalAdvance(elided) + 2.0 * kPadX;
            const double box_h = fm.height() + 2.0 * kPadY;

            const bool is_priority = (cand.tier == LabelTier::Priority);
            const std::array<QPointF, 2> try_positions = {
                QPointF(sx - 0.5 * box_w, sy + r_px + 4.0),
                QPointF(sx - 0.5 * box_w, sy - r_px - 4.0 - box_h),
            };

            QRectF chosen_rect;
            for (const QPointF& pos_tl : try_positions) {
                double lx = pos_tl.x();
                double ly = pos_tl.y();
                if (is_priority && sx >= 0.0 && sx <= view_w && sy >= 0.0 && sy <= view_h) {
                    lx = std::clamp(lx, 6.0, std::max(6.0, view_w - 6.0 - box_w));
                    ly = std::clamp(ly, 6.0, std::max(6.0, view_h - 6.0 - box_h));
                } else if (lx < 6.0 || lx + box_w > view_w - 6.0 ||
                           ly < 6.0 || ly + box_h > view_h - 6.0) {
                    continue;
                }

                const QRectF cand_rect(lx, ly, box_w, box_h);
                const QRectF padded_rect = cand_rect.adjusted(
                    -kLabelPaddingPx, -kLabelPaddingPx, kLabelPaddingPx, kLabelPaddingPx);
                const bool overlaps = std::ranges::any_of(
                    placed_rects,
                    [&padded_rect](const QRectF& existing) {
                        return padded_rect.intersects(existing);
                    });
                if (!overlaps) {
                    chosen_rect = cand_rect;
                    break;
                }
            }

            if (chosen_rect.isEmpty()) {
                continue;
            }

            placed_rects.push_back(chosen_rect);
            draw_list.push_back(PlacedLabel{
                chosen_rect.left() + kPadX,
                chosen_rect.top() + kPadY + fm.ascent(),
                elided,
                cand.tier,
            });
        }

        if (draw_list.empty()) {
            return;
        }

        QColor halo_bg = theme.canvas_bg;
        halo_bg.setAlpha(235);
        const QPen halo_pen(halo_bg, 3.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);

        for (auto it = draw_list.rbegin(); it != draw_list.rend(); ++it) {
            const PlacedLabel& item = *it;
            const QFont& active_font =
                (item.tier == LabelTier::Priority)
                    ? priority_font
                    : ((item.tier == LabelTier::TopHub) ? hub_font : local_font);
            const QColor& text_color =
                (item.tier == LabelTier::Local) ? theme.text_secondary : theme.text_primary;

            QPainterPath path;
            path.addText(QPointF(item.text_x, item.baseline_y), active_font, item.text);
            painter.setBrush(Qt::NoBrush);
            painter.setPen(halo_pen);
            painter.drawPath(path);
            painter.fillPath(path, text_color);
        }
    }

    void drawLocalEgoEmptyPrompt(
        QPainter& painter, const QPaintDevice& pd, float vw, float vh) const {
        const double view_w = static_cast<double>(vw);
        const double view_h = static_cast<double>(vh);
        if (view_w < 80.0 || view_h < 60.0) {
            return;
        }

        const QString title = QStringLiteral("No Article Selected");
        const QString subtitle = QStringLiteral(
            "Select an article node on the map or search in the sidebar to view its local ego network.");

        const QFont title_font = makeDipFont(label_font_family, 14.0, QFont::DemiBold, pd);
        const QFont sub_font = makeDipFont(label_font_family, 12.0, QFont::Normal, pd);

        const QFontMetricsF title_fm(title_font, &pd);
        const QFontMetricsF sub_fm(sub_font, &pd);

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
        if (active_node_vao != 0u) {
            gl.glDeleteVertexArrays(1, &active_node_vao);
            active_node_vao = 0u;
        }
        if (active_node_vbo != 0u) {
            gl.glDeleteBuffers(1, &active_node_vbo);
            active_node_vbo = 0u;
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

    impl_->hover_settle_timer = new QTimer(this);
    impl_->hover_settle_timer->setSingleShot(true);
    impl_->hover_settle_timer->setInterval(kHoverSettleMs);
    connect(impl_->hover_settle_timer, &QTimer::timeout, this, [this]() {
        impl_->applyPendingHover(*this);
    });

    impl_->anim_timer.setInterval(16);
    connect(&impl_->anim_timer, &QTimer::timeout, this, [this]() {
        constexpr float kLerpAlpha = 0.22f;
        constexpr float kPanLerpAlpha = 0.42f;

        const float vw = static_cast<float>(std::max(width(), 1));
        const float vh = static_cast<float>(std::max(height(), 1));

        if (impl_->camera_anim_active) {
            const float alpha = impl_->camera_anim_pan_fast ? kPanLerpAlpha : kLerpAlpha;
            const float prev_zoom = impl_->zoom;
            impl_->center_x += (impl_->target_center_x - impl_->center_x) * alpha;
            impl_->center_y += (impl_->target_center_y - impl_->center_y) * alpha;

            const float log_cur = std::log(std::max(impl_->zoom, kMinZoom));
            const float log_tgt = std::log(std::max(impl_->target_zoom, kMinZoom));
            impl_->zoom = std::exp(log_cur + (log_tgt - log_cur) * alpha);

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
                impl_->camera_anim_pan_fast = false;
            }

            if (impl_->view_mode == ViewMode::GlobalMap &&
                (prev_zoom >= kLocalEdgeZoomThreshold ||
                 impl_->zoom >= kLocalEdgeZoomThreshold)) {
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

    impl_->touchpad_backend = std::make_unique<TouchpadPanBackend>(
        this,
        [this](float dx_dip, float dy_dip) {
            const float vw = static_cast<float>(std::max(width(), 1));
            const float vh = static_cast<float>(std::max(height(), 1));
            impl_->applyPanDelta(*this, dx_dip, dy_dip, false, vw, vh);
        },
        [this](const QPointF& local_pos, float scale_factor) {
            const float vw = static_cast<float>(std::max(width(), 1));
            const float vh = static_cast<float>(std::max(height(), 1));
            impl_->applyCursorAnchoredZoom(local_pos, scale_factor, false, vw, vh);
            update();
        },
        [this]() { return impl_->navigation_mode != NavigationMode::MouseWheelZoom; });
}

GraphViewport::~GraphViewport() {
    if (impl_ != nullptr) {
        impl_->touchpad_backend.reset();
    }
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
    impl_->pending_hover_id = core::kInvalidDocId;
    if (impl_->hover_settle_timer != nullptr) {
        impl_->hover_settle_timer->stop();
    }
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

    if (impl_->hover_settle_timer != nullptr) {
        impl_->hover_settle_timer->stop();
    }
    impl_->pending_hover_id = core::kInvalidDocId;
    impl_->hovered_id = core::kInvalidDocId;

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
        impl_->clearHoverState(*this);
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
            impl_->camera_anim_pan_fast = false;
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
            impl_->camera_anim_pan_fast = false;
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

void GraphViewport::setGlowEnabled(bool enabled) {
    if (impl_->glow_enabled == enabled) {
        return;
    }
    impl_->glow_enabled = enabled;
    update();
}

void GraphViewport::setGlowIntensity(float intensity) {
    const float clamped =
        std::isfinite(intensity) ? std::clamp(intensity, 0.0f, 1.50f) : 0.70f;
    if (impl_->glow_intensity == clamped) {
        return;
    }
    impl_->glow_intensity = clamped;
    update();
}

void GraphViewport::setNodeSizeScale(float scale) {
    const float clamped =
        std::isfinite(scale) ? std::clamp(scale, 0.60f, 1.80f) : 1.00f;
    if (impl_->node_size_scale == clamped) {
        return;
    }
    impl_->node_size_scale = clamped;
    update();
}

void GraphViewport::setDegreeContrast(float contrast) {
    const float clamped =
        std::isfinite(contrast) ? std::clamp(contrast, 0.35f, 1.80f) : 1.00f;
    if (impl_->degree_contrast == clamped) {
        return;
    }
    impl_->degree_contrast = clamped;
    update();
}

void GraphViewport::setShowDetachedOrphans(bool visible) {
    if (impl_->show_detached_orphans == visible) {
        return;
    }
    impl_->show_detached_orphans = visible;
    impl_->rebuildVisibleMask();
    impl_->edges_dirty = true;
    update();
}

void GraphViewport::setNavigationMode(NavigationMode mode) {
    if (impl_->navigation_mode == mode) {
        return;
    }
    impl_->navigation_mode = mode;
    impl_->wheel_stream_valid = false;
    impl_->wheel_stream_is_pan = false;
}

void GraphViewport::setStatusOverlayText(const QString& text) {
    if (impl_->status_overlay_text == text) {
        return;
    }
    impl_->status_overlay_text = text;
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
    impl_->camera_anim_pan_fast = false;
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

bool GraphViewport::glowEnabled() const noexcept {
    return impl_->glow_enabled;
}

float GraphViewport::glowIntensity() const noexcept {
    return impl_->glow_intensity;
}

float GraphViewport::nodeSizeScale() const noexcept {
    return impl_->node_size_scale;
}

float GraphViewport::degreeContrast() const noexcept {
    return impl_->degree_contrast;
}

bool GraphViewport::showDetachedOrphans() const noexcept {
    return impl_->show_detached_orphans;
}

NavigationMode GraphViewport::navigationMode() const noexcept {
    return impl_->navigation_mode;
}

bool GraphViewport::event(QEvent* event) {
    if (event != nullptr &&
        (event->type() == QEvent::Show || event->type() == QEvent::WinIdChange)) {
        if (impl_->touchpad_backend != nullptr) {
            impl_->touchpad_backend->ensureAttached();
        }
    }
    if (event != nullptr && event->type() == QEvent::NativeGesture) {
        auto* gesture = static_cast<QNativeGestureEvent*>(event);
        const float vw = static_cast<float>(std::max(width(), 1));
        const float vh = static_cast<float>(std::max(height(), 1));
        if (gesture->gestureType() == Qt::ZoomNativeGesture) {
            const double raw_val = gesture->value();
            if (std::isfinite(raw_val)) {
                const float factor =
                    std::clamp(static_cast<float>(1.0 + raw_val), 0.50f, 2.00f);
                impl_->applyCursorAnchoredZoom(gesture->position(), factor, false, vw, vh);
                update();
            }
            gesture->accept();
            return true;
        }
        if (gesture->gestureType() == Qt::PanNativeGesture) {
            const QPointF delta = gesture->delta();
            impl_->applyPanDelta(
                *this,
                static_cast<float>(delta.x()),
                static_cast<float>(delta.y()),
                false,
                vw,
                vh);
            gesture->accept();
            return true;
        }
    }
    return QOpenGLWidget::event(event);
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
        impl_->u_node_size_scale = glGetUniformLocation(impl_->node_program, "u_node_size_scale");
        impl_->u_node_degree_contrast =
            glGetUniformLocation(impl_->node_program, "u_degree_contrast");
        impl_->u_node_active_pass = glGetUniformLocation(impl_->node_program, "u_active_pass");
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
        impl_->u_glow_intensity = glGetUniformLocation(impl_->glow_program, "u_glow_intensity");
        impl_->u_glow_node_size_scale =
            glGetUniformLocation(impl_->glow_program, "u_node_size_scale");
        impl_->u_glow_degree_contrast =
            glGetUniformLocation(impl_->glow_program, "u_degree_contrast");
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

    // Configure 2-instance Pass 4 VAO for unclipped selection/hover rings.
    glGenVertexArrays(1, &impl_->active_node_vao);
    glGenBuffers(1, &impl_->active_node_vbo);

    glBindVertexArray(impl_->active_node_vao);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->quad_vbo);
    glEnableVertexAttribArray(0u);
    glVertexAttribPointer(0u, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
    glVertexAttribDivisor(0u, 0u);

    glBindBuffer(GL_ARRAY_BUFFER, impl_->active_node_vbo);
    glBufferData(
        GL_ARRAY_BUFFER,
        static_cast<GLsizeiptr>(2u * sizeof(ActiveNodeGpu)),
        nullptr,
        GL_DYNAMIC_DRAW);

    glEnableVertexAttribArray(1u);
    glVertexAttribPointer(
        1u,
        2,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(ActiveNodeGpu)),
        reinterpret_cast<const void*>(
            offsetof(ActiveNodeGpu, node) + offsetof(NodeInstanceGpu, x)));
    glVertexAttribDivisor(1u, 1u);

    glEnableVertexAttribArray(2u);
    glVertexAttribPointer(
        2u,
        1,
        GL_FLOAT,
        GL_FALSE,
        static_cast<GLsizei>(sizeof(ActiveNodeGpu)),
        reinterpret_cast<const void*>(
            offsetof(ActiveNodeGpu, node) + offsetof(NodeInstanceGpu, degree_norm)));
    glVertexAttribDivisor(2u, 1u);

    glEnableVertexAttribArray(3u);
    glVertexAttribIPointer(
        3u,
        1,
        GL_UNSIGNED_INT,
        static_cast<GLsizei>(sizeof(ActiveNodeGpu)),
        reinterpret_cast<const void*>(
            offsetof(ActiveNodeGpu, node) + offsetof(NodeInstanceGpu, packed_meta)));
    glVertexAttribDivisor(3u, 1u);

    glEnableVertexAttribArray(4u);
    glVertexAttribIPointer(
        4u,
        1,
        GL_UNSIGNED_INT,
        static_cast<GLsizei>(sizeof(ActiveNodeGpu)),
        reinterpret_cast<const void*>(offsetof(ActiveNodeGpu, hop_distance)));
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
        if (impl_->glow_program != 0u && impl_->glow_enabled && impl_->glow_intensity > 0.001f) {
            const bool is_dark = impl_->theme_uniforms.params[0] > 0.5f;
            if (is_dark) {
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_COLOR);
            } else {
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            }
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
            glUniform1f(impl_->u_glow_intensity, impl_->glow_intensity);
            glUniform1f(impl_->u_glow_node_size_scale, impl_->node_size_scale);
            glUniform1f(impl_->u_glow_degree_contrast, impl_->degree_contrast);

            glBindVertexArray(impl_->node_vao);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, impl_->node_gpu_count);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }

        // Pass 3: Crisp SDF node cores in 1 instanced draw call (excluding selected/hovered).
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
            glUniform1f(impl_->u_node_size_scale, impl_->node_size_scale);
            glUniform1f(impl_->u_node_degree_contrast, impl_->degree_contrast);
            glUniform1ui(impl_->u_node_active_pass, 0u);

            glBindVertexArray(impl_->node_vao);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, impl_->node_gpu_count);

            // Pass 4: Dedicated top pass for unclipped hover and selection double-rings.
            if (impl_->active_node_vao != 0u && impl_->active_node_vbo != 0u &&
                impl_->store != nullptr && impl_->store->isLoaded()) {
                std::array<ActiveNodeGpu, 2> active_instances{};
                std::size_t active_count = 0u;

                const auto pushActive = [&](core::DocId doc_id, std::uint32_t role_bit) {
                    if (active_count >= active_instances.size() ||
                        !impl_->store->graph().validDoc(doc_id) ||
                        !impl_->isNodeVisible(doc_id) ||
                        doc_id >= impl_->nodes_staging.size()) {
                        return;
                    }
                    ActiveNodeGpu inst{};
                    inst.node = impl_->nodes_staging[doc_id];
                    inst.node.packed_meta |= role_bit;
                    inst.hop_distance = (doc_id < impl_->hop_distances.size())
                                            ? static_cast<std::uint32_t>(impl_->hop_distances[doc_id])
                                            : 255u;
                    active_instances[active_count++] = inst;
                };

                if (impl_->hovered_id != impl_->selected_id) {
                    pushActive(impl_->hovered_id, kActiveHoverBit);
                }
                if (has_valid_selection) {
                    pushActive(impl_->selected_id, kActiveSelectedBit);
                }

                if (active_count > 0u) {
                    glUniform1ui(impl_->u_node_active_pass, 1u);
                    glBindBuffer(GL_ARRAY_BUFFER, impl_->active_node_vbo);
                    glBufferSubData(
                        GL_ARRAY_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(active_count * sizeof(ActiveNodeGpu)),
                        active_instances.data());
                    glBindVertexArray(impl_->active_node_vao);
                    glDrawArraysInstanced(
                        GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(active_count));
                }
            }
        }
    }

    glBindVertexArray(0u);
    glUseProgram(0u);
    glBindBuffer(GL_ARRAY_BUFFER, 0u);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0u, 0u);
    glBindBuffer(GL_UNIFORM_BUFFER, 0u);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);

    const bool draw_status = !impl_->status_overlay_text.isEmpty();
    const bool draw_labels =
        !show_ego_empty_prompt && impl_->show_labels && impl_->node_gpu_count > 0;
    const bool draw_hover =
        !show_ego_empty_prompt && !impl_->interaction_locked &&
        impl_->store != nullptr && impl_->store->isLoaded() &&
        impl_->store->graph().validDoc(impl_->hovered_id) &&
        impl_->isNodeVisible(impl_->hovered_id);

    if (show_ego_empty_prompt || draw_labels || draw_hover || draw_status) {
        const QRectF status_rect =
            draw_status ? impl_->computeStatusOverlayLayout(*this, vw, vh) : QRectF{};
        const QRectF hover_rect =
            draw_hover ? impl_->computeHoverCardRect(*this, vw, vh, status_rect) : QRectF{};

        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::TextAntialiasing, true);

        if (show_ego_empty_prompt) {
            impl_->drawLocalEgoEmptyPrompt(painter, *this, vw, vh);
        } else {
            if (draw_labels) {
                impl_->drawHubLabels(painter, *this, vw, vh, status_rect, hover_rect);
            }
            if (!hover_rect.isEmpty()) {
                impl_->drawHoverCard(painter, *this, vw, vh, status_rect);
            }
        }
        if (draw_status) {
            impl_->drawStatusOverlay(painter, *this, vw, vh);
        }

        painter.end();

        glBindVertexArray(0u);
        glUseProgram(0u);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBlendEquation(GL_FUNC_ADD);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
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
    impl_->hover_cursor_pos = event->position();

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
            impl_->clearHoverState(*this);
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
            update();
        }
        impl_->last_mouse_pos = event->position();
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    if (impl_->interaction_locked || impl_->store == nullptr || !impl_->store->isLoaded()) {
        impl_->clearHoverState(*this);
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    if (impl_->spatial_index_dirty) {
        impl_->rebuildSpatialIndex();
    }
    if (impl_->spatial_index.isEmpty()) {
        impl_->clearHoverState(*this);
        QOpenGLWidget::mouseMoveEvent(event);
        return;
    }

    // Hysteresis: keep current hovered node rock-steady during minor cursor jitter.
    if (impl_->hovered_id != core::kInvalidDocId &&
        impl_->store->graph().validDoc(impl_->hovered_id) &&
        impl_->isNodeVisible(impl_->hovered_id) &&
        impl_->hovered_id < impl_->active_coords.size()) {
        const core::Vec2f& hpos = impl_->active_coords[impl_->hovered_id];
        if (std::isfinite(hpos.x) && std::isfinite(hpos.y)) {
            const double hx =
                0.5 * static_cast<double>(vw) +
                static_cast<double>(hpos.x - impl_->center_x) * static_cast<double>(scale);
            const double hy =
                0.5 * static_cast<double>(vh) -
                static_cast<double>(hpos.y - impl_->center_y) * static_cast<double>(scale);
            const double dist_px = std::hypot(
                impl_->hover_cursor_pos.x() - hx,
                impl_->hover_cursor_pos.y() - hy);
            const double keep_radius = std::max(
                static_cast<double>(kHoverHysteresisFactor * kPickRadiusPx),
                static_cast<double>(impl_->computeNodeRadiusPx(impl_->hovered_id)) + 2.0);
            if (dist_px <= keep_radius) {
                impl_->pending_hover_id = impl_->hovered_id;
                if (impl_->hover_settle_timer != nullptr) {
                    impl_->hover_settle_timer->stop();
                }
                QOpenGLWidget::mouseMoveEvent(event);
                return;
            }
        }
    }

    const core::Vec2f world_pos = impl_->screenToWorld(
        impl_->hover_cursor_pos, impl_->center_x, impl_->center_y, impl_->zoom, vw, vh);
    const float max_world_r = std::max(kPickRadiusPx / scale, 1e-5f);
    const auto picked =
        impl_->spatial_index.pickNearest(world_pos, max_world_r, impl_->visible_mask);

    if (!picked.has_value()) {
        impl_->clearHoverState(*this);
    } else {
        const core::DocId picked_id = *picked;
        if (picked_id == impl_->hovered_id) {
            impl_->pending_hover_id = picked_id;
            if (impl_->hover_settle_timer != nullptr) {
                impl_->hover_settle_timer->stop();
            }
        } else if (picked_id != impl_->pending_hover_id ||
                   impl_->hover_settle_timer == nullptr ||
                   !impl_->hover_settle_timer->isActive()) {
            impl_->pending_hover_id = picked_id;
            if (impl_->hover_settle_timer != nullptr) {
                impl_->hover_settle_timer->start();
            }
        }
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
    const QPoint pixel_delta = event->pixelDelta();
    const bool ctrl_held = (event->modifiers() & Qt::ControlModifier) != 0;

    if (!ctrl_held && impl_->touchpad_backend != nullptr &&
        impl_->touchpad_backend->isGestureActive()) {
        event->accept();
        return;
    }

    bool do_zoom = false;
    if (ctrl_held) {
        do_zoom = true;
    } else {
        switch (impl_->navigation_mode) {
            case NavigationMode::TrackpadPan:
                do_zoom = false;
                break;
            case NavigationMode::MouseWheelZoom:
                do_zoom = true;
                break;
            case NavigationMode::Auto: {
                constexpr qint64 kStreamTimeoutMs = 450;
                const bool begins_stream =
                    event->phase() == Qt::ScrollBegin ||
                    !impl_->wheel_stream_valid ||
                    !impl_->wheel_stream_clock.isValid() ||
                    impl_->wheel_stream_clock.elapsed() > kStreamTimeoutMs;
                const QInputDevice* dev = event->device();
                const bool device_is_touchpad =
                    dev != nullptr &&
                    (dev->type() == QInputDevice::DeviceType::TouchPad ||
                     dev->hasCapability(QInputDevice::Capability::PixelScroll));
                // Mouse wheel notches are whole multiples of 120 on a single
                // axis; anything else (touchpad device, sub-notch, horizontal,
                // pixel based, phased) comes from a precision touchpad.
                const bool touchpad_evidence =
                    device_is_touchpad ||
                    !pixel_delta.isNull() ||
                    event->phase() != Qt::NoScrollPhase ||
                    event->source() == Qt::MouseEventSynthesizedBySystem ||
                    angle_delta.x() != 0 ||
                    (angle_delta.y() % 120) != 0;
                if (begins_stream) {
                    impl_->wheel_stream_is_pan = touchpad_evidence;
                    impl_->wheel_stream_valid = true;
                } else if (touchpad_evidence) {
                    impl_->wheel_stream_is_pan = true;
                }
                impl_->wheel_stream_clock.restart();
                do_zoom = !impl_->wheel_stream_is_pan;
                break;
            }
        }
    }

    const float vw = static_cast<float>(std::max(width(), 1));
    const float vh = static_cast<float>(std::max(height(), 1));

    if (do_zoom) {
        float steps = 0.0f;
        if (angle_delta.y() != 0) {
            steps = static_cast<float>(angle_delta.y()) / 120.0f;
        } else if (pixel_delta.y() != 0) {
            steps = static_cast<float>(pixel_delta.y()) / 40.0f;
        }
        if (std::abs(steps) <= 1e-6f) {
            QOpenGLWidget::wheelEvent(event);
            return;
        }
        const float factor = std::clamp(std::pow(1.18f, steps), 0.50f, 2.00f);
        const bool smooth = pixel_delta.isNull();
        impl_->applyCursorAnchoredZoom(event->position(), factor, smooth, vw, vh);
        if (!smooth) {
            update();
        }
        event->accept();
        return;
    }

    constexpr float kAnglePanScale = 0.45f;
    const bool has_pixel_delta = !pixel_delta.isNull();
    const float pan_dx = has_pixel_delta
                             ? static_cast<float>(pixel_delta.x())
                             : static_cast<float>(angle_delta.x()) * kAnglePanScale;
    const float pan_dy = has_pixel_delta
                             ? static_cast<float>(pixel_delta.y())
                             : static_cast<float>(angle_delta.y()) * kAnglePanScale;
    impl_->applyPanDelta(*this, pan_dx, pan_dy, !has_pixel_delta, vw, vh);
    event->accept();
}

void GraphViewport::leaveEvent(QEvent* event) {
    impl_->clearHoverState(*this);
    QOpenGLWidget::leaveEvent(event);
}

}  // namespace wiki::ui::graph
