#include "core/graph_algorithms.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace wiki::core {

namespace {

constexpr std::uint32_t kUnvisitedDist = std::numeric_limits<std::uint32_t>::max();
constexpr std::uint8_t kWavefrontUnreachable = 255u;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kGoldenAngle = 2.39996322972865332f;

[[nodiscard]] constexpr std::uint64_t splitMix64(std::uint64_t& state) noexcept {
    state += 0x9e3779b97f4a7c15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30u)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27u)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31u);
}

[[nodiscard]] float randomUnitFloat(std::uint64_t& state) noexcept {
    const std::uint64_t bits = splitMix64(state) >> 40u;
    return static_cast<float>(bits) / static_cast<float>(1ULL << 24u);
}

[[nodiscard]] Vec2f randomGaussian2D(std::uint64_t& state) noexcept {
    // Box-Muller transform yielding two independent N(0, 1) variates.
    const float u1 = std::max(randomUnitFloat(state), 1e-7f);
    const float u2 = randomUnitFloat(state);
    const float r = std::sqrt(-2.0f * std::log(u1));
    const float theta = 2.0f * kPi * u2;
    return Vec2f{r * std::cos(theta), r * std::sin(theta)};
}

[[nodiscard]] bool isAllowedVertex(
    const CsrGraph& graph, DocId id, const PathFilter& filter) noexcept {
    if (!graph.validDoc(id)) {
        return false;
    }
    const NodeMeta& m = graph.meta(id);
    if (filter.exclude_disambiguation && m.isDisambiguation()) {
        return false;
    }
    if (filter.exclude_list_pages && m.isListPage()) {
        return false;
    }
    if (!filter.custom_allowed_mask.empty()) {
        if (id >= filter.custom_allowed_mask.size() || filter.custom_allowed_mask[id] == 0u) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string buildUnreachableReason(
    const CsrGraph& graph, DocId start, DocId target, const PathFilter& filter) {
    const NodeMeta& start_meta = graph.meta(start);
    const NodeMeta& target_meta = graph.meta(target);
    const std::string_view start_title = graph.title(start);
    const std::string_view target_title = graph.title(target);

    if (graph.outNeighbors(start).empty()) {
        const StructuralClass cls = start_meta.structuralClassEnum();
        return std::string("No path exists: start article '") + std::string(start_title) +
               "' has 0 outgoing links (" + std::string(structuralClassName(cls)) + ").";
    }
    if (graph.inNeighbors(target).empty()) {
        const StructuralClass cls = target_meta.structuralClassEnum();
        return std::string("No path exists: target article '") + std::string(target_title) +
               "' has 0 incoming links (" + std::string(structuralClassName(cls)) + ").";
    }
    if (target_meta.structuralClassEnum() == StructuralClass::OrphanGroup) {
        return std::string("No path exists: target article '") + std::string(target_title) +
               "' belongs to an isolated OrphanGroup with no incoming links from outside.";
    }
    if (start_meta.isInLargestComponent() != target_meta.isInLargestComponent()) {
        return "No path exists: start and target articles lie in disconnected graph components.";
    }
    if (filter.exclude_disambiguation || filter.exclude_list_pages ||
        !filter.custom_allowed_mask.empty()) {
        return "No directed path exists under the active path filters.";
    }
    return "No directed path exists from start article to target article.";
}

struct SymGraph {
    std::uint32_t node_count = 0;
    std::vector<EdgeOffset> row_ptr;
    std::vector<DocId> col_idx;
    std::vector<double> weight;
    std::vector<double> self_weight;
    std::vector<double> strength;
    double total_weight_2m = 0.0;
};

[[nodiscard]] SymGraph buildSymmetrizedGraph(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx) {
    SymGraph sym{};
    sym.node_count = node_count;
    const std::size_t n = static_cast<std::size_t>(node_count);
    sym.row_ptr.assign(n + 1u, 0u);
    sym.self_weight.assign(n, 0.0);
    sym.strength.assign(n, 0.0);

    if (n == 0u || out_row_ptr.size() < n + 1u) {
        return sym;
    }

    struct WeightedEdge {
        DocId u = 0;
        DocId v = 0;
        double w = 1.0;
    };

    std::vector<WeightedEdge> edges;
    edges.reserve(out_col_idx.size() * 2u);
    for (DocId u = 0; u < node_count; ++u) {
        const EdgeOffset b = out_row_ptr[u];
        const EdgeOffset e = out_row_ptr[static_cast<std::size_t>(u) + 1u];
        for (EdgeOffset k = b; k < e; ++k) {
            const DocId v = out_col_idx[k];
            if (v >= node_count || u == v) {
                continue;
            }
            edges.push_back(WeightedEdge{u, v, 1.0});
            edges.push_back(WeightedEdge{v, u, 1.0});
        }
    }

    if (edges.empty()) {
        return sym;
    }

    std::ranges::sort(edges, [](const WeightedEdge& a, const WeightedEdge& b) noexcept {
        return a.u < b.u || (a.u == b.u && a.v < b.v);
    });

    std::size_t write_idx = 0u;
    for (std::size_t i = 0u; i < edges.size(); ++i) {
        if (write_idx > 0u &&
            edges[write_idx - 1u].u == edges[i].u &&
            edges[write_idx - 1u].v == edges[i].v) {
            edges[write_idx - 1u].w += edges[i].w;
        } else {
            edges[write_idx++] = edges[i];
        }
    }
    edges.resize(write_idx);

    sym.col_idx.resize(edges.size());
    sym.weight.resize(edges.size());

    for (const WeightedEdge& e : edges) {
        ++sym.row_ptr[static_cast<std::size_t>(e.u) + 1u];
        sym.strength[e.u] += e.w;
        sym.total_weight_2m += e.w;
    }
    for (std::size_t i = 1u; i <= n; ++i) {
        sym.row_ptr[i] += sym.row_ptr[i - 1u];
    }
    for (std::size_t k = 0u; k < edges.size(); ++k) {
        sym.col_idx[k] = edges[k].v;
        sym.weight[k] = edges[k].w;
    }

    return sym;
}

[[nodiscard]] SymGraph aggregateSymGraph(
    const SymGraph& g,
    std::span<const std::uint32_t> part,
    std::uint32_t new_n) {
    SymGraph coarse{};
    coarse.node_count = new_n;
    const std::size_t nn = static_cast<std::size_t>(new_n);
    coarse.row_ptr.assign(nn + 1u, 0u);
    coarse.self_weight.assign(nn, 0.0);
    coarse.strength.assign(nn, 0.0);
    coarse.total_weight_2m = g.total_weight_2m;

    for (DocId u = 0; u < g.node_count; ++u) {
        const std::uint32_t cu = part[u];
        coarse.self_weight[cu] += g.self_weight[u];
        coarse.strength[cu] += g.strength[u];
    }

    struct CoarseEdge {
        std::uint32_t u = 0;
        std::uint32_t v = 0;
        double w = 0.0;
    };
    std::vector<CoarseEdge> edges;
    edges.reserve(g.col_idx.size());

    for (DocId u = 0; u < g.node_count; ++u) {
        const std::uint32_t cu = part[u];
        const EdgeOffset b = g.row_ptr[u];
        const EdgeOffset e = g.row_ptr[static_cast<std::size_t>(u) + 1u];
        for (EdgeOffset k = b; k < e; ++k) {
            const std::uint32_t cv = part[g.col_idx[k]];
            const double w = g.weight[k];
            if (cu == cv) {
                coarse.self_weight[cu] += w;
            } else {
                edges.push_back(CoarseEdge{cu, cv, w});
            }
        }
    }

    if (edges.empty()) {
        return coarse;
    }

    std::ranges::sort(edges, [](const CoarseEdge& a, const CoarseEdge& b) noexcept {
        return a.u < b.u || (a.u == b.u && a.v < b.v);
    });

    std::size_t write_idx = 0u;
    for (std::size_t i = 0u; i < edges.size(); ++i) {
        if (write_idx > 0u &&
            edges[write_idx - 1u].u == edges[i].u &&
            edges[write_idx - 1u].v == edges[i].v) {
            edges[write_idx - 1u].w += edges[i].w;
        } else {
            edges[write_idx++] = edges[i];
        }
    }
    edges.resize(write_idx);

    coarse.col_idx.resize(edges.size());
    coarse.weight.resize(edges.size());

    for (const CoarseEdge& e : edges) {
        ++coarse.row_ptr[static_cast<std::size_t>(e.u) + 1u];
    }
    for (std::size_t i = 1u; i <= nn; ++i) {
        coarse.row_ptr[i] += coarse.row_ptr[i - 1u];
    }
    for (std::size_t k = 0u; k < edges.size(); ++k) {
        coarse.col_idx[k] = edges[k].v;
        coarse.weight[k] = edges[k].w;
    }

    return coarse;
}

[[nodiscard]] std::vector<DocId> deterministicPermutation(std::uint32_t n, std::uint64_t seed) {
    std::vector<DocId> order(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        order[i] = i;
    }
    std::uint64_t rng = seed + 0x517cc1b727220a95ULL;
    for (std::uint32_t i = n; i > 1u; --i) {
        const std::uint32_t j = static_cast<std::uint32_t>(splitMix64(rng) % i);
        std::swap(order[i - 1u], order[j]);
    }
    return order;
}

[[nodiscard]] double computeModularity(
    const SymGraph& g, std::span<const std::uint32_t> comm) {
    if (g.total_weight_2m <= 0.0 || g.node_count == 0u) {
        return 0.0;
    }
    std::uint32_t max_c = 0u;
    for (std::uint32_t c : comm) {
        max_c = std::max(max_c, c);
    }
    const std::size_t nc = static_cast<std::size_t>(max_c) + 1u;
    std::vector<double> tot_k(nc, 0.0);
    std::vector<double> in_w(nc, 0.0);

    for (DocId u = 0; u < g.node_count; ++u) {
        const std::uint32_t cu = comm[u];
        tot_k[cu] += g.strength[u];
        in_w[cu] += g.self_weight[u];
        const EdgeOffset b = g.row_ptr[u];
        const EdgeOffset e = g.row_ptr[static_cast<std::size_t>(u) + 1u];
        for (EdgeOffset k = b; k < e; ++k) {
            if (comm[g.col_idx[k]] == cu) {
                in_w[cu] += g.weight[k];
            }
        }
    }

    double q = 0.0;
    const double inv_2m = 1.0 / g.total_weight_2m;
    for (std::size_t c = 0u; c < nc; ++c) {
        if (tot_k[c] > 0.0) {
            q += in_w[c] * inv_2m - (tot_k[c] * inv_2m) * (tot_k[c] * inv_2m);
        }
    }
    return q;
}

// Barnes-Hut quadtree stored in a flat contiguous vector (zero owning raw pointers).
struct QuadNode {
    float cx = 0.0f;
    float cy = 0.0f;
    float half_size = 0.0f;
    float mass = 0.0f;
    float mass_x = 0.0f;
    float mass_y = 0.0f;
    std::int32_t body = -1;  // >= 0 single body, -1 empty, -2 internal or merged leaf
    std::array<std::int32_t, 4> children = {-1, -1, -1, -1};
};

[[nodiscard]] constexpr std::size_t quadrantOf(
    float x, float y, float cx, float cy) noexcept {
    const std::size_t right = (x >= cx) ? 1u : 0u;
    const std::size_t top = (y >= cy) ? 0u : 2u;
    return top | right;
}

void insertBodyIterative(
    std::vector<QuadNode>& tree,
    std::int32_t root_idx,
    std::int32_t body_idx,
    float bx,
    float by,
    float bmass) {
    constexpr int kMaxDepth = 30;
    std::int32_t cur = root_idx;
    int depth = 0;

    while (true) {
        QuadNode& node = tree[static_cast<std::size_t>(cur)];
        if (node.body == -1 && node.children[0] == -1) {
            node.body = body_idx;
            node.mass = bmass;
            node.mass_x = bx;
            node.mass_y = by;
            return;
        }

        if (depth >= kMaxDepth || node.half_size <= 1e-5f) {
            const float new_mass = node.mass + bmass;
            if (new_mass > 0.0f) {
                node.mass_x = (node.mass_x * node.mass + bx * bmass) / new_mass;
                node.mass_y = (node.mass_y * node.mass + by * bmass) / new_mass;
            }
            node.mass = new_mass;
            node.body = -2;
            return;
        }

        // Subdivide leaf if it holds a single body before inserting both.
        if (node.body >= 0) {
            const std::int32_t old_body = node.body;
            const float old_x = node.mass_x;
            const float old_y = node.mass_y;
            const float old_mass = node.mass;
            const float q_half = node.half_size * 0.5f;
            const float ncx = node.cx;
            const float ncy = node.cy;

            node.body = -2;
            const std::int32_t base_child = static_cast<std::int32_t>(tree.size());
            tree[static_cast<std::size_t>(cur)].children = {
                base_child, base_child + 1, base_child + 2, base_child + 3};

            tree.push_back(QuadNode{ncx - q_half, ncy + q_half, q_half, 0.0f, 0.0f, 0.0f, -1, {-1, -1, -1, -1}});
            tree.push_back(QuadNode{ncx + q_half, ncy + q_half, q_half, 0.0f, 0.0f, 0.0f, -1, {-1, -1, -1, -1}});
            tree.push_back(QuadNode{ncx - q_half, ncy - q_half, q_half, 0.0f, 0.0f, 0.0f, -1, {-1, -1, -1, -1}});
            tree.push_back(QuadNode{ncx + q_half, ncy - q_half, q_half, 0.0f, 0.0f, 0.0f, -1, {-1, -1, -1, -1}});

            // Note: `node` reference may be invalidated by push_back above; re-index `tree[cur]`.
            const std::size_t old_q = quadrantOf(old_x, old_y, ncx, ncy);
            QuadNode& old_child = tree[static_cast<std::size_t>(base_child) + old_q];
            old_child.body = old_body;
            old_child.mass = old_mass;
            old_child.mass_x = old_x;
            old_child.mass_y = old_y;
        }

        // Update center of mass on internal node and descend into child quadrant.
        QuadNode& cur_node = tree[static_cast<std::size_t>(cur)];
        const float new_mass = cur_node.mass + bmass;
        if (new_mass > 0.0f) {
            cur_node.mass_x = (cur_node.mass_x * cur_node.mass + bx * bmass) / new_mass;
            cur_node.mass_y = (cur_node.mass_y * cur_node.mass + by * bmass) / new_mass;
        }
        cur_node.mass = new_mass;

        const std::size_t q = quadrantOf(bx, by, cur_node.cx, cur_node.cy);
        cur = cur_node.children[q];
        ++depth;
    }
}

struct LocalLccGraph {
    std::vector<EdgeOffset> row_ptr;
    std::vector<std::int32_t> col_idx;
    std::vector<float> edge_w;
};

void buildBarnesHutTree(
    std::span<const Vec2f> pos,
    std::span<const float> mass,
    std::vector<QuadNode>& tree) {
    const std::size_t n = pos.size();
    float min_x = pos[0].x;
    float max_x = pos[0].x;
    float min_y = pos[0].y;
    float max_y = pos[0].y;
    for (std::size_t i = 1u; i < n; ++i) {
        min_x = std::min(min_x, pos[i].x);
        max_x = std::max(max_x, pos[i].x);
        min_y = std::min(min_y, pos[i].y);
        max_y = std::max(max_y, pos[i].y);
    }

    const float half_span =
        std::max({(max_x - min_x) * 0.5f, (max_y - min_y) * 0.5f, 1e-2f}) * 1.05f;
    const float root_cx = (min_x + max_x) * 0.5f;
    const float root_cy = (min_y + max_y) * 0.5f;

    tree.clear();
    tree.push_back(QuadNode{root_cx, root_cy, half_span, 0.0f, 0.0f, 0.0f, -1, {-1, -1, -1, -1}});
    for (std::size_t i = 0u; i < n; ++i) {
        insertBodyIterative(
            tree, 0, static_cast<std::int32_t>(i), pos[i].x, pos[i].y, mass[i]);
    }
}

void applyAdaptiveSwingStep(
    std::span<Vec2f> pos,
    std::span<Vec2f> prev_force,
    std::span<const Vec2f> cur_force,
    float cool,
    float max_step) {
    const std::ptrdiff_t s_n = static_cast<std::ptrdiff_t>(pos.size());
#ifdef _OPENMP
#pragma omp parallel for schedule(static) if (s_n >= 256)
#endif
    for (std::ptrdiff_t si = 0; si < s_n; ++si) {
        const std::size_t i = static_cast<std::size_t>(si);
        const float fx = cur_force[i].x;
        const float fy = cur_force[i].y;
        const float pfx = prev_force[i].x;
        const float pfy = prev_force[i].y;

        const float swx = fx - pfx;
        const float swy = fy - pfy;
        const float trx = 0.5f * (fx + pfx);
        const float try_val = 0.5f * (fy + pfy);

        const float swing = std::hypot(swx, swy);
        const float traction = std::hypot(trx, try_val);
        const float speed = cool * 0.25f * (traction + 0.5f) / (swing + 1.0f);

        float disp_x = fx * speed;
        float disp_y = fy * speed;
        const float disp_len = std::hypot(disp_x, disp_y);
        if (disp_len > max_step && disp_len > 1e-8f) {
            const float scale = max_step / disp_len;
            disp_x *= scale;
            disp_y *= scale;
        }

        pos[i].x += disp_x;
        pos[i].y += disp_y;
        prev_force[i] = cur_force[i];
    }
}

[[nodiscard]] std::vector<Vec2f> computeSuperGraphCentroids(
    std::span<const std::uint32_t> node_comm_idx,
    std::span<const std::uint32_t> comm_sizes,
    const LocalLccGraph& lcc,
    float r_world,
    float theta,
    std::uint64_t& rng) {
    const std::size_t k_comm = comm_sizes.size();
    std::vector<Vec2f> super_pos(k_comm, Vec2f{0.0f, 0.0f});
    if (k_comm <= 1u) {
        return super_pos;
    }

    std::vector<float> super_mass(k_comm);
    double sum_mass = 0.0;
    for (std::size_t c = 0u; c < k_comm; ++c) {
        super_mass[c] = std::sqrt(static_cast<float>(comm_sizes[c]));
        sum_mass += static_cast<double>(super_mass[c]);
    }

    // Build symmetrized inter-community CSR graph with normalized LinLog weights.
    struct CommEdge {
        std::uint32_t a = 0;
        std::uint32_t b = 0;
        float w = 0.0f;
    };
    std::vector<CommEdge> raw_edges;
    const std::size_t ln = node_comm_idx.size();
    for (std::size_t i = 0u; i < ln; ++i) {
        const std::uint32_t ca = node_comm_idx[i];
        const EdgeOffset eb = lcc.row_ptr[i];
        const EdgeOffset ee = lcc.row_ptr[i + 1u];
        for (EdgeOffset k = eb; k < ee; ++k) {
            const std::size_t j = static_cast<std::size_t>(lcc.col_idx[k]);
            const std::uint32_t cb = node_comm_idx[j];
            if (ca != cb) {
                raw_edges.push_back(CommEdge{ca, cb, lcc.edge_w[k]});
            }
        }
    }

    std::vector<EdgeOffset> comm_row_ptr(k_comm + 1u, 0u);
    std::vector<std::uint32_t> comm_col_idx;
    std::vector<float> comm_edge_w;
    double total_w_norm = 0.0;

    if (!raw_edges.empty()) {
        std::ranges::sort(raw_edges, [](const CommEdge& x, const CommEdge& y) noexcept {
            return x.a < y.a || (x.a == y.a && x.b < y.b);
        });

        std::size_t write_idx = 0u;
        for (std::size_t i = 0u; i < raw_edges.size(); ++i) {
            if (write_idx > 0u &&
                raw_edges[write_idx - 1u].a == raw_edges[i].a &&
                raw_edges[write_idx - 1u].b == raw_edges[i].b) {
                raw_edges[write_idx - 1u].w += raw_edges[i].w;
            } else {
                raw_edges[write_idx++] = raw_edges[i];
            }
        }
        raw_edges.resize(write_idx);

        comm_col_idx.resize(raw_edges.size());
        comm_edge_w.resize(raw_edges.size());
        for (const CommEdge& e : raw_edges) {
            ++comm_row_ptr[static_cast<std::size_t>(e.a) + 1u];
        }
        for (std::size_t c = 1u; c <= k_comm; ++c) {
            comm_row_ptr[c] += comm_row_ptr[c - 1u];
        }
        for (std::size_t k = 0u; k < raw_edges.size(); ++k) {
            const CommEdge& e = raw_edges[k];
            comm_col_idx[k] = e.b;
            const float w_norm =
                std::log1p(e.w) / std::sqrt(super_mass[e.a] * super_mass[e.b]);
            comm_edge_w[k] = w_norm;
            total_w_norm += static_cast<double>(w_norm);
        }
    }

    // Scatter super-nodes with deterministic 2D Gaussian jitter across [-sqrt(K), +sqrt(K)].
    const float sqrt_k = std::sqrt(static_cast<float>(k_comm));
    const float init_sigma = 0.48f * sqrt_k;
    for (std::size_t c = 0u; c < k_comm; ++c) {
        const Vec2f g = randomGaussian2D(rng);
        super_pos[c] = Vec2f{
            std::clamp(g.x * init_sigma, -sqrt_k, sqrt_k),
            std::clamp(g.y * init_sigma, -sqrt_k, sqrt_k)};
    }

    const float avg_sm =
        std::max(1.0f, static_cast<float>(sum_mass / static_cast<double>(k_comm)));
    const float avg_w_comm =
        std::max(0.25f, static_cast<float>(total_w_norm / static_cast<double>(k_comm)));
    const float rep_super =
        (0.045f * avg_sm + 0.25f * avg_w_comm / std::max(1.0f, sqrt_k)) / (avg_sm * avg_sm);

    std::vector<Vec2f> prev_force(k_comm);
    std::vector<Vec2f> cur_force(k_comm);
    std::vector<QuadNode> super_tree;
    if (k_comm > 400u) {
        super_tree.reserve(k_comm * 2u + 64u);
    }

    const float theta2 = theta * theta;
    constexpr std::uint32_t kSuperIters = 250u;
    const std::ptrdiff_t s_k = static_cast<std::ptrdiff_t>(k_comm);

    for (std::uint32_t iter = 0u; iter < kSuperIters; ++iter) {
        if (k_comm > 400u) {
            buildBarnesHutTree(super_pos, super_mass, super_tree);
        }

#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 32) if (k_comm >= 256u)
#endif
        for (std::ptrdiff_t sa = 0; sa < s_k; ++sa) {
            const std::size_t a = static_cast<std::size_t>(sa);
            const float px = super_pos[a].x;
            const float py = super_pos[a].y;
            const float ma = super_mass[a];

            float fx = -0.015f * ma * px;
            float fy = -0.015f * ma * py;

            if (k_comm <= 400u) {
                for (std::size_t b = 0u; b < k_comm; ++b) {
                    if (b == a) {
                        continue;
                    }
                    const float dx = px - super_pos[b].x;
                    const float dy = py - super_pos[b].y;
                    const float dist = std::hypot(dx, dy);
                    if (dist > 1e-6f) {
                        const float rep = rep_super * ma * super_mass[b] / (dist + 0.5f);
                        fx += rep * (dx / dist);
                        fy += rep * (dy / dist);
                    }
                }
            } else {
                std::array<std::int32_t, 128> stack{};
                std::size_t sp = 0u;
                stack[sp++] = 0;

                while (sp > 0u) {
                    const std::int32_t nid = stack[--sp];
                    const QuadNode& node = super_tree[static_cast<std::size_t>(nid)];
                    if (node.mass <= 0.0f || node.body == static_cast<std::int32_t>(a)) {
                        continue;
                    }

                    const float dx = px - node.mass_x;
                    const float dy = py - node.mass_y;
                    const float dist2 = dx * dx + dy * dy;
                    const float width = node.half_size * 2.0f;

                    const bool is_leaf = (node.children[0] == -1);
                    if (is_leaf || (width * width < theta2 * dist2)) {
                        const float dist = std::sqrt(dist2);
                        if (dist > 1e-6f) {
                            const float rep = rep_super * ma * node.mass / (dist + 0.5f);
                            fx += rep * (dx / dist);
                            fy += rep * (dy / dist);
                        }
                    } else {
                        for (const std::int32_t child : node.children) {
                            if (child >= 0 && sp < stack.size()) {
                                stack[sp++] = child;
                            }
                        }
                    }
                }
            }

            const EdgeOffset eb = comm_row_ptr[a];
            const EdgeOffset ee = comm_row_ptr[a + 1u];
            for (EdgeOffset k = eb; k < ee; ++k) {
                const std::size_t b = static_cast<std::size_t>(comm_col_idx[k]);
                const float dx = super_pos[b].x - px;
                const float dy = super_pos[b].y - py;
                const float dist = std::hypot(dx, dy);
                if (dist > 1e-6f) {
                    const float att = comm_edge_w[k] * std::log1p(dist);
                    fx += att * (dx / dist);
                    fy += att * (dy / dist);
                }
            }

            cur_force[a] = Vec2f{fx, fy};
        }

        const float progress = static_cast<float>(iter) / static_cast<float>(kSuperIters);
        const float cool = 1.0f - 0.85f * progress;
        const float max_step = 0.12f * sqrt_k * (0.15f + 0.85f * cool);
        applyAdaptiveSwingStep(super_pos, prev_force, cur_force, cool, max_step);
    }

    // Center super-graph on mean and scale bounding radius to 0.72 * R_world.
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (const Vec2f& p : super_pos) {
        sum_x += static_cast<double>(p.x);
        sum_y += static_cast<double>(p.y);
    }
    const float cx = static_cast<float>(sum_x / static_cast<double>(k_comm));
    const float cy = static_cast<float>(sum_y / static_cast<double>(k_comm));

    float max_r = 0.0f;
    for (Vec2f& p : super_pos) {
        p.x -= cx;
        p.y -= cy;
        max_r = std::max(max_r, std::hypot(p.x, p.y));
    }

    if (max_r > 1e-6f) {
        const float scale = (0.72f * r_world) / max_r;
        for (Vec2f& p : super_pos) {
            p.x *= scale;
            p.y *= scale;
        }
    }
    return super_pos;
}

void normalizeLccOrganic(
    std::span<const DocId> lcc_nodes,
    std::vector<Vec2f>& pos,
    std::span<Vec2f> coords) {
    const std::size_t ln = lcc_nodes.size();
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (const Vec2f& p : pos) {
        sum_x += static_cast<double>(p.x);
        sum_y += static_cast<double>(p.y);
    }
    const float cx = static_cast<float>(sum_x / static_cast<double>(ln));
    const float cy = static_cast<float>(sum_y / static_cast<double>(ln));

    std::vector<float> radii(ln);
    for (std::size_t i = 0u; i < ln; ++i) {
        pos[i].x -= cx;
        pos[i].y -= cy;
        radii[i] = std::hypot(pos[i].x, pos[i].y);
    }

    std::vector<float> sorted_r = radii;
    const std::size_t p98_idx = std::min(
        ln - 1u, static_cast<std::size_t>(0.985 * static_cast<double>(ln)));
    std::ranges::nth_element(
        sorted_r, sorted_r.begin() + static_cast<std::ptrdiff_t>(p98_idx));
    const float r_p98 = sorted_r[p98_idx];

    // Softly compress only extreme outliers above p98.5 while preserving exact angles.
    float max_r_after_soft = 0.0f;
    if (r_p98 > 1e-6f) {
        const float denom = std::max(r_p98, 1e-4f);
        for (std::size_t i = 0u; i < ln; ++i) {
            const float r = radii[i];
            if (r > r_p98) {
                const float r_soft =
                    r_p98 * (1.0f + 0.22f * std::tanh((r - r_p98) / denom));
                const float scale = r_soft / r;
                pos[i].x *= scale;
                pos[i].y *= scale;
                max_r_after_soft = std::max(max_r_after_soft, r_soft);
            } else {
                max_r_after_soft = std::max(max_r_after_soft, r);
            }
        }
    } else {
        for (const float r : radii) {
            max_r_after_soft = std::max(max_r_after_soft, r);
        }
    }

    const float inv_r = (max_r_after_soft > 1e-6f) ? (1.0f / max_r_after_soft) : 1.0f;
    for (std::size_t i = 0u; i < ln; ++i) {
        coords[lcc_nodes[i]] = Vec2f{pos[i].x * inv_r, pos[i].y * inv_r};
    }
}

void placeDetachedSideGallery(
    std::vector<DocId>& outer_ring_orphans,
    std::vector<std::vector<DocId>>& outer_pockets,
    std::span<const NodeMeta> meta,
    std::uint32_t seed,
    std::span<Vec2f> coords) {
    // Organic crescent archipelago on the right (+x) side of the LCC unit disk:
    // 1. Isolated singletons (DeadEndOrphan / DisguisedDeadEndOrphan) scatter along
    //    angle in [-0.72, +0.72] rad, radius r in [1.14, 1.38], gently clustered by category.
    if (!outer_ring_orphans.empty()) {
        std::ranges::sort(outer_ring_orphans, [&meta](DocId a, DocId b) noexcept {
            const std::uint8_t ca = (a < meta.size()) ? meta[a].primary_category_id : 0u;
            const std::uint8_t cb = (b < meta.size()) ? meta[b].primary_category_id : 0u;
            if (ca != cb) {
                return ca < cb;
            }
            return a < b;
        });

        constexpr float kMinSingletonR = 1.14f;
        constexpr float kSpanSingletonR = 0.24f;  // [1.14f, 1.38f]
        constexpr float kMaxSingletonAngle = 0.72f;

        const std::size_t k_count = outer_ring_orphans.size();
        for (std::size_t i = 0u; i < k_count; ++i) {
            const DocId doc_id = outer_ring_orphans[i];
            const std::uint8_t cat_id =
                (doc_id < meta.size()) ? meta[doc_id].primary_category_id : 0u;

            std::uint64_t rng_state =
                ((static_cast<std::uint64_t>(doc_id) + 1ULL) * 0x9e3779b97f4a7c15ULL) ^
                ((static_cast<std::uint64_t>(i) + 1ULL) * 0xbf58476d1ce4e5b9ULL) ^
                ((static_cast<std::uint64_t>(cat_id) + 1ULL) * 0x94d049bb133111ebULL) ^
                static_cast<std::uint64_t>(seed);
            (void)splitMix64(rng_state);

            const float u_a1 = randomUnitFloat(rng_state);
            const float u_a2 = randomUnitFloat(rng_state);
            const float u_r = randomUnitFloat(rng_state);

            float angle = 0.0f;
            if (cat_id == 0u) {
                // Uncategorized isolates spread softly across the crescent [-0.68, +0.68].
                angle = (0.70f * u_a1 + 0.30f * u_a2 - 0.5f) * 1.36f;
            } else {
                const std::uint8_t cat_slot =
                    static_cast<std::uint8_t>((cat_id - 1u) % 12u);
                const float cat_center =
                    (static_cast<float>(cat_slot) / 11.0f - 0.5f) * 1.08f;
                // Smooth symmetric triangular jitter in [-0.18, +0.18] -> total in [-0.72, +0.72].
                const float jitter = (u_a1 + u_a2 - 1.0f) * 0.18f;
                angle = std::clamp(
                    cat_center + jitter, -kMaxSingletonAngle, kMaxSingletonAngle);
            }

            const float r = kMinSingletonR + kSpanSingletonR * u_r;
            coords[doc_id] = Vec2f{r * std::cos(angle), r * std::sin(angle)};
        }
    }

    // 2. Small non-LCC connected components (>1 nodes) form compact peripheral pockets
    //    along angle in [-0.85, +0.85] rad, center_r in [1.44, 1.58], pocket_r <= 0.035.
    if (!outer_pockets.empty()) {
        auto dominantCategory = [&meta](const std::vector<DocId>& comp) noexcept -> std::uint8_t {
            if (comp.empty()) {
                return 0u;
            }
            const DocId head = comp.front();
            return (head < meta.size()) ? meta[head].primary_category_id : 0u;
        };

        std::ranges::sort(
            outer_pockets, [&dominantCategory](const auto& a, const auto& b) noexcept {
                const std::uint8_t ca = dominantCategory(a);
                const std::uint8_t cb = dominantCategory(b);
                if (ca != cb) {
                    return ca < cb;
                }
                if (a.size() != b.size()) {
                    return a.size() > b.size();
                }
                return a.front() < b.front();
            });

        constexpr float kMinPocketR = 1.44f;
        constexpr float kSpanPocketR = 0.14f;  // [1.44f, 1.58f]
        constexpr float kMaxPocketArc = 0.85f;
        constexpr float kMaxLocalPocketR = 0.035f;

        const std::size_t m_count = outer_pockets.size();
        for (std::size_t p_idx = 0u; p_idx < m_count; ++p_idx) {
            const auto& comp = outer_pockets[p_idx];
            if (comp.empty()) {
                continue;
            }
            const DocId rep_id = comp.front();
            const std::uint8_t cat_id = dominantCategory(comp);

            std::uint64_t rng_state =
                ((static_cast<std::uint64_t>(rep_id) + 1ULL) * 0x9e3779b97f4a7c15ULL) ^
                ((static_cast<std::uint64_t>(p_idx) + 1ULL) * 0xbf58476d1ce4e5b9ULL) ^
                ((static_cast<std::uint64_t>(cat_id) + 1ULL) * 0x94d049bb133111ebULL) ^
                (static_cast<std::uint64_t>(seed) ^ 0x517cc1b727220a95ULL);
            (void)splitMix64(rng_state);

            const float u_ang = randomUnitFloat(rng_state);
            const float u_rad = randomUnitFloat(rng_state);
            const float phase = 2.0f * kPi * randomUnitFloat(rng_state);

            float center_angle = 0.0f;
            if (m_count == 1u) {
                center_angle = (u_ang - 0.5f) * 1.30f;
            } else {
                const float slot_t =
                    (static_cast<float>(p_idx) + 0.5f) / static_cast<float>(m_count);
                const float base_angle = (slot_t - 0.5f) * 1.56f;
                const float max_jitter =
                    std::min(0.14f, 1.56f / static_cast<float>(m_count));
                const float jitter = (u_ang - 0.5f) * max_jitter;
                center_angle =
                    std::clamp(base_angle + jitter, -kMaxPocketArc, kMaxPocketArc);
            }

            const float center_r = kMinPocketR + kSpanPocketR * u_rad;
            const float cx = center_r * std::cos(center_angle);
            const float cy = center_r * std::sin(center_angle);

            const float pocket_r = std::min(
                kMaxLocalPocketR, 0.011f * std::sqrt(static_cast<float>(comp.size())));

            for (std::size_t j = 0u; j < comp.size(); ++j) {
                const float local_frac =
                    (static_cast<float>(j) + 0.5f) / static_cast<float>(comp.size());
                const float lr = pocket_r * std::sqrt(local_frac);
                const float la = phase + static_cast<float>(j) * kGoldenAngle;
                coords[comp[j]] = Vec2f{cx + lr * std::cos(la), cy + lr * std::sin(la)};
            }
        }
    }
}

}  // namespace

ShortestPathResult findShortestPath(
    const CsrGraph& graph, DocId start, DocId target, const PathFilter& filter) {
    ShortestPathResult result{};
    if (!graph.validDoc(start) || !graph.validDoc(target)) {
        result.reason = "Invalid start or target article ID.";
        return result;
    }
    if (!isAllowedVertex(graph, start, filter)) {
        result.reason = "Start article is excluded by active path filters.";
        return result;
    }
    if (!isAllowedVertex(graph, target, filter)) {
        result.reason = "Target article is excluded by active path filters.";
        return result;
    }
    if (start == target) {
        result.found = true;
        result.distance = 0u;
        result.path = {start};
        return result;
    }

    const std::size_t n = graph.nodeCount();
    std::vector<std::uint32_t> fwd_dist(n, kUnvisitedDist);
    std::vector<std::uint32_t> bwd_dist(n, kUnvisitedDist);
    std::vector<DocId> fwd_parent(n, kInvalidDocId);
    std::vector<DocId> bwd_parent(n, kInvalidDocId);

    fwd_dist[start] = 0u;
    bwd_dist[target] = 0u;

    std::vector<DocId> fwd_frontier = {start};
    std::vector<DocId> bwd_frontier = {target};
    std::vector<DocId> next_frontier;

    DocId meet_node = kInvalidDocId;
    std::uint32_t best_dist = kUnvisitedDist;

    while (!fwd_frontier.empty() && !bwd_frontier.empty()) {
        next_frontier.clear();
        if (fwd_frontier.size() <= bwd_frontier.size()) {
            for (const DocId u : fwd_frontier) {
                const std::uint32_t next_d = fwd_dist[u] + 1u;
                for (const DocId v : graph.outNeighbors(u)) {
                    if (!isAllowedVertex(graph, v, filter)) {
                        continue;
                    }
                    if (fwd_dist[v] == kUnvisitedDist) {
                        fwd_dist[v] = next_d;
                        fwd_parent[v] = u;
                        next_frontier.push_back(v);
                        if (bwd_dist[v] != kUnvisitedDist) {
                            const std::uint32_t total = next_d + bwd_dist[v];
                            if (total < best_dist || (total == best_dist && v < meet_node)) {
                                best_dist = total;
                                meet_node = v;
                            }
                        }
                    }
                }
            }
            fwd_frontier.swap(next_frontier);
        } else {
            for (const DocId v : bwd_frontier) {
                const std::uint32_t next_d = bwd_dist[v] + 1u;
                for (const DocId u : graph.inNeighbors(v)) {
                    if (!isAllowedVertex(graph, u, filter)) {
                        continue;
                    }
                    if (bwd_dist[u] == kUnvisitedDist) {
                        bwd_dist[u] = next_d;
                        bwd_parent[u] = v;
                        next_frontier.push_back(u);
                        if (fwd_dist[u] != kUnvisitedDist) {
                            const std::uint32_t total = fwd_dist[u] + next_d;
                            if (total < best_dist || (total == best_dist && u < meet_node)) {
                                best_dist = total;
                                meet_node = u;
                            }
                        }
                    }
                }
            }
            bwd_frontier.swap(next_frontier);
        }

        if (meet_node != kInvalidDocId) {
            break;
        }
    }

    if (meet_node == kInvalidDocId) {
        result.reason = buildUnreachableReason(graph, start, target, filter);
        return result;
    }

    std::vector<DocId> prefix;
    for (DocId cur = meet_node; cur != kInvalidDocId; cur = fwd_parent[cur]) {
        prefix.push_back(cur);
    }
    std::ranges::reverse(prefix);

    for (DocId cur = bwd_parent[meet_node]; cur != kInvalidDocId; cur = bwd_parent[cur]) {
        prefix.push_back(cur);
    }

    result.found = true;
    result.distance = static_cast<std::uint32_t>(prefix.size() - 1u);
    result.path = std::move(prefix);
    return result;
}

ShortestPathResult findShortestPathUnidirectional(
    const CsrGraph& graph, DocId start, DocId target, const PathFilter& filter) {
    ShortestPathResult result{};
    if (!graph.validDoc(start) || !graph.validDoc(target)) {
        result.reason = "Invalid start or target article ID.";
        return result;
    }
    if (!isAllowedVertex(graph, start, filter)) {
        result.reason = "Start article is excluded by active path filters.";
        return result;
    }
    if (!isAllowedVertex(graph, target, filter)) {
        result.reason = "Target article is excluded by active path filters.";
        return result;
    }
    if (start == target) {
        result.found = true;
        result.distance = 0u;
        result.path = {start};
        return result;
    }

    const std::size_t n = graph.nodeCount();
    std::vector<std::uint8_t> visited(n, 0u);
    std::vector<DocId> parent(n, kInvalidDocId);
    std::vector<DocId> queue;
    queue.reserve(std::min<std::size_t>(n, 4096u));

    visited[start] = 1u;
    queue.push_back(start);

    bool found = false;
    std::size_t head = 0u;
    while (head < queue.size() && !found) {
        const DocId u = queue[head++];
        for (const DocId v : graph.outNeighbors(u)) {
            if (visited[v] != 0u || !isAllowedVertex(graph, v, filter)) {
                continue;
            }
            visited[v] = 1u;
            parent[v] = u;
            if (v == target) {
                found = true;
                break;
            }
            queue.push_back(v);
        }
    }

    if (!found) {
        result.reason = buildUnreachableReason(graph, start, target, filter);
        return result;
    }

    std::vector<DocId> path;
    for (DocId cur = target; cur != kInvalidDocId; cur = parent[cur]) {
        path.push_back(cur);
    }
    std::ranges::reverse(path);

    result.found = true;
    result.distance = static_cast<std::uint32_t>(path.size() - 1u);
    result.path = std::move(path);
    return result;
}

HopWavefrontResult computeHopWavefront(
    const CsrGraph& graph, DocId source, std::size_t top_k_per_level) {
    HopWavefrontResult result{};
    const std::size_t n = graph.nodeCount();
    result.distances.assign(n, kWavefrontUnreachable);
    for (std::size_t i = 0u; i < result.levels.size(); ++i) {
        result.levels[i].depth = static_cast<std::uint8_t>(i + 1u);
    }

    if (!graph.validDoc(source)) {
        return result;
    }

    result.source = source;
    result.distances[source] = 0u;

    std::vector<DocId> frontier = {source};
    std::vector<DocId> next_frontier;

    auto rank_cmp = [&graph](DocId a, DocId b) noexcept {
        const NodeMeta& ma = graph.meta(a);
        const NodeMeta& mb = graph.meta(b);
        if (ma.in_degree != mb.in_degree) {
            return ma.in_degree > mb.in_degree;
        }
        if (ma.pagerank_score != mb.pagerank_score) {
            return ma.pagerank_score > mb.pagerank_score;
        }
        return a < b;
    };

    for (std::uint8_t depth = 1u; depth <= 10u; ++depth) {
        next_frontier.clear();
        for (const DocId u : frontier) {
            for (const DocId v : graph.outNeighbors(u)) {
                if (result.distances[v] == kWavefrontUnreachable) {
                    result.distances[v] = depth;
                    next_frontier.push_back(v);
                }
            }
        }

        HopLevelSummary& summary = result.levels[static_cast<std::size_t>(depth) - 1u];
        summary.total_count = static_cast<std::uint32_t>(next_frontier.size());

        if (next_frontier.empty()) {
            break;
        }

        const std::size_t k = std::min(top_k_per_level, next_frontier.size());
        if (k > 0u) {
            if (k < next_frontier.size()) {
                std::ranges::partial_sort(
                    next_frontier.begin(),
                    next_frontier.begin() + static_cast<std::ptrdiff_t>(k),
                    next_frontier.end(),
                    rank_cmp);
            } else {
                std::ranges::sort(next_frontier, rank_cmp);
            }
            summary.top_ranked.assign(
                next_frontier.begin(),
                next_frontier.begin() + static_cast<std::ptrdiff_t>(k));
        }

        frontier.swap(next_frontier);
    }

    return result;
}

std::vector<float> computePageRank(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    float damping,
    std::uint32_t iterations) {
    const std::size_t n = static_cast<std::size_t>(node_count);
    if (n == 0u || out_row_ptr.size() < n + 1u) {
        return {};
    }

    const double d = static_cast<double>(damping);
    const double inv_n = 1.0 / static_cast<double>(n);
    const double teleport_base = (1.0 - d) * inv_n;

    std::vector<double> rank(n, inv_n);
    std::vector<double> next_rank(n, 0.0);

    for (std::uint32_t iter = 0u; iter < iterations; ++iter) {
        std::ranges::fill(next_rank, 0.0);
        double dangling_sum = 0.0;

        for (DocId u = 0; u < node_count; ++u) {
            const EdgeOffset begin = out_row_ptr[u];
            const EdgeOffset end = out_row_ptr[static_cast<std::size_t>(u) + 1u];
            const EdgeOffset deg = end - begin;
            if (deg == 0u) {
                dangling_sum += rank[u];
            } else {
                const double share = d * rank[u] / static_cast<double>(deg);
                for (EdgeOffset e = begin; e < end; ++e) {
                    const DocId v = out_col_idx[e];
                    if (v < node_count) {
                        next_rank[v] += share;
                    }
                }
            }
        }

        const double uniform_add = teleport_base + d * dangling_sum * inv_n;
        for (std::size_t i = 0u; i < n; ++i) {
            next_rank[i] += uniform_add;
        }
        rank.swap(next_rank);
    }

    std::vector<float> result(n);
    for (std::size_t i = 0u; i < n; ++i) {
        result[i] = static_cast<float>(rank[i]);
    }
    return result;
}

CommunityResult detectCommunities(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::uint32_t seed) {
    CommunityResult result{};
    if (node_count == 0u) {
        return result;
    }

    const SymGraph base_graph = buildSymmetrizedGraph(node_count, out_row_ptr, out_col_idx);
    const std::size_t n_orig = static_cast<std::size_t>(node_count);

    if (base_graph.total_weight_2m <= 0.0) {
        result.community_ids.resize(n_orig);
        for (std::uint32_t i = 0u; i < node_count; ++i) {
            result.community_ids[i] =
                static_cast<std::uint16_t>(std::min<std::uint32_t>(i, 65535u));
        }
        result.community_count = std::min<std::uint32_t>(node_count, 65536u);
        result.modularity = 0.0;
        return result;
    }

    std::vector<std::uint32_t> orig_to_curr(n_orig);
    for (std::uint32_t i = 0u; i < node_count; ++i) {
        orig_to_curr[i] = i;
    }

    SymGraph cur_graph = base_graph;
    std::vector<std::uint32_t> init_comm(node_count);
    for (std::uint32_t i = 0u; i < node_count; ++i) {
        init_comm[i] = i;
    }

    for (std::uint32_t level = 0u; level < 16u; ++level) {
        const std::uint32_t n = cur_graph.node_count;
        std::vector<std::uint32_t> comm = std::move(init_comm);
        std::vector<double> tot_weight(n, 0.0);
        for (std::uint32_t u = 0u; u < n; ++u) {
            tot_weight[comm[u]] += cur_graph.strength[u];
        }

        const std::vector<DocId> order =
            deterministicPermutation(n, static_cast<std::uint64_t>(seed) + level * 131u);

        // Fast queue-based local moving phase.
        std::vector<DocId> active_queue = order;
        std::vector<std::uint8_t> in_queue(n, 1u);
        std::vector<double> comm_edge_w(n, 0.0);
        std::vector<std::uint32_t> comm_stamp(n, 0u);
        std::vector<std::uint32_t> touched_comms;
        touched_comms.reserve(64u);

        std::uint32_t stamp = 1u;
        bool any_local_move = false;
        const double inv_2m = 1.0 / cur_graph.total_weight_2m;
        const std::size_t max_pops = static_cast<std::size_t>(n) * 16u;
        std::size_t head = 0u;

        while (head < active_queue.size() && head < max_pops) {
            const DocId u = active_queue[head++];
            in_queue[u] = 0u;

            const std::uint32_t old_c = comm[u];
            const double ku = cur_graph.strength[u];
            tot_weight[old_c] -= ku;

            ++stamp;
            if (stamp == 0u) {
                std::ranges::fill(comm_stamp, 0u);
                stamp = 1u;
            }
            touched_comms.clear();

            comm_stamp[old_c] = stamp;
            comm_edge_w[old_c] = 0.0;
            touched_comms.push_back(old_c);

            const EdgeOffset eb = cur_graph.row_ptr[u];
            const EdgeOffset ee = cur_graph.row_ptr[static_cast<std::size_t>(u) + 1u];
            for (EdgeOffset k = eb; k < ee; ++k) {
                const DocId v = cur_graph.col_idx[k];
                const std::uint32_t cv = comm[v];
                if (comm_stamp[cv] != stamp) {
                    comm_stamp[cv] = stamp;
                    comm_edge_w[cv] = 0.0;
                    touched_comms.push_back(cv);
                }
                comm_edge_w[cv] += cur_graph.weight[k];
            }

            std::uint32_t best_c = old_c;
            double best_score = comm_edge_w[old_c] - ku * tot_weight[old_c] * inv_2m;
            const double old_score = best_score;

            for (const std::uint32_t c : touched_comms) {
                const double score = comm_edge_w[c] - ku * tot_weight[c] * inv_2m;
                if (score > best_score + 1e-12 ||
                    (std::abs(score - best_score) <= 1e-12 && c < best_c &&
                     score > old_score + 1e-12)) {
                    best_score = score;
                    best_c = c;
                }
            }

            comm[u] = best_c;
            tot_weight[best_c] += ku;

            if (best_c != old_c) {
                any_local_move = true;
                for (EdgeOffset k = eb; k < ee; ++k) {
                    const DocId v = cur_graph.col_idx[k];
                    if (comm[v] != best_c && in_queue[v] == 0u) {
                        in_queue[v] = 1u;
                        active_queue.push_back(v);
                    }
                }
            }
        }

        // Leiden connectivity refinement pass: singleton-only merging constrained inside
        // each coarse community so every refined subcommunity is guaranteed connected.
        std::vector<std::uint32_t> ref_comm(n);
        std::vector<std::uint32_t> ref_size(n, 1u);
        std::vector<double> ref_tot(n, 0.0);
        for (std::uint32_t u = 0u; u < n; ++u) {
            ref_comm[u] = u;
            ref_tot[u] = cur_graph.strength[u];
        }

        for (const DocId u : order) {
            if (ref_size[ref_comm[u]] != 1u) {
                continue;
            }
            const std::uint32_t coarse_u = comm[u];
            const double ku = cur_graph.strength[u];

            ++stamp;
            if (stamp == 0u) {
                std::ranges::fill(comm_stamp, 0u);
                stamp = 1u;
            }
            touched_comms.clear();

            const EdgeOffset eb = cur_graph.row_ptr[u];
            const EdgeOffset ee = cur_graph.row_ptr[static_cast<std::size_t>(u) + 1u];
            for (EdgeOffset k = eb; k < ee; ++k) {
                const DocId v = cur_graph.col_idx[k];
                if (comm[v] != coarse_u) {
                    continue;
                }
                const std::uint32_t rv = ref_comm[v];
                if (comm_stamp[rv] != stamp) {
                    comm_stamp[rv] = stamp;
                    comm_edge_w[rv] = 0.0;
                    touched_comms.push_back(rv);
                }
                comm_edge_w[rv] += cur_graph.weight[k];
            }

            std::uint32_t best_rc = ref_comm[u];
            double best_gain = 0.0;
            for (const std::uint32_t rc : touched_comms) {
                if (rc == ref_comm[u]) {
                    continue;
                }
                const double gain = comm_edge_w[rc] - ku * ref_tot[rc] * inv_2m;
                if (gain > best_gain + 1e-12 ||
                    (std::abs(gain - best_gain) <= 1e-12 && gain > 0.0 && rc < best_rc)) {
                    best_gain = gain;
                    best_rc = rc;
                }
            }

            if (best_rc != ref_comm[u]) {
                const std::uint32_t old_rc = ref_comm[u];
                ref_size[old_rc] = 0u;
                ref_tot[old_rc] = 0.0;
                ref_comm[u] = best_rc;
                ++ref_size[best_rc];
                ref_tot[best_rc] += ku;
            }
        }

        // Dense-number refined communities and coarse communities.
        constexpr std::uint32_t kUnassigned = std::numeric_limits<std::uint32_t>::max();
        std::vector<std::uint32_t> ref_remap(n, kUnassigned);
        std::uint32_t new_n = 0u;
        for (std::uint32_t u = 0u; u < n; ++u) {
            const std::uint32_t rc = ref_comm[u];
            if (ref_remap[rc] == kUnassigned) {
                ref_remap[rc] = new_n++;
            }
        }
        std::vector<std::uint32_t> dense_ref(n);
        for (std::uint32_t u = 0u; u < n; ++u) {
            dense_ref[u] = ref_remap[ref_comm[u]];
        }

        std::vector<std::uint32_t> coarse_remap(n, kUnassigned);
        std::uint32_t num_coarse = 0u;
        std::vector<std::uint32_t> next_init_comm(new_n, 0u);
        for (std::uint32_t u = 0u; u < n; ++u) {
            const std::uint32_t cc = comm[u];
            if (coarse_remap[cc] == kUnassigned) {
                coarse_remap[cc] = num_coarse++;
            }
            next_init_comm[dense_ref[u]] = coarse_remap[cc];
        }

        for (std::size_t orig = 0u; orig < n_orig; ++orig) {
            orig_to_curr[orig] = dense_ref[orig_to_curr[orig]];
        }

        if (new_n == n || (!any_local_move && new_n == num_coarse)) {
            break;
        }

        cur_graph = aggregateSymGraph(cur_graph, dense_ref, new_n);
        init_comm = std::move(next_init_comm);
    }

    // Final connectivity safeguard on the original graph: ensure every community is
    // strictly connected by splitting any accidentally disconnected subgraph.
    std::vector<std::uint32_t> connected_comm(n_orig, kUnvisitedDist);
    std::vector<DocId> bfs_queue;
    std::uint32_t split_count = 0u;
    for (DocId s = 0u; s < node_count; ++s) {
        if (connected_comm[s] != kUnvisitedDist) {
            continue;
        }
        const std::uint32_t target_c = orig_to_curr[s];
        const std::uint32_t cid = split_count++;
        connected_comm[s] = cid;
        bfs_queue.clear();
        bfs_queue.push_back(s);
        std::size_t qh = 0u;
        while (qh < bfs_queue.size()) {
            const DocId u = bfs_queue[qh++];
            const EdgeOffset eb = base_graph.row_ptr[u];
            const EdgeOffset ee = base_graph.row_ptr[static_cast<std::size_t>(u) + 1u];
            for (EdgeOffset k = eb; k < ee; ++k) {
                const DocId v = base_graph.col_idx[k];
                if (connected_comm[v] == kUnvisitedDist && orig_to_curr[v] == target_c) {
                    connected_comm[v] = cid;
                    bfs_queue.push_back(v);
                }
            }
        }
    }

    // Remap community IDs in descending order of community size (tie-break by min DocId).
    struct CommSummary {
        std::uint32_t old_id = 0;
        std::uint32_t size = 0;
        DocId min_doc = kInvalidDocId;
    };
    std::vector<CommSummary> summaries(split_count);
    for (std::uint32_t c = 0u; c < split_count; ++c) {
        summaries[c].old_id = c;
    }
    for (DocId u = 0u; u < node_count; ++u) {
        CommSummary& s = summaries[connected_comm[u]];
        ++s.size;
        s.min_doc = std::min(s.min_doc, u);
    }

    std::ranges::sort(summaries, [](const CommSummary& a, const CommSummary& b) noexcept {
        if (a.size != b.size) {
            return a.size > b.size;
        }
        return a.min_doc < b.min_doc;
    });

    std::vector<std::uint32_t> final_remap(split_count, 0u);
    for (std::uint32_t rank = 0u; rank < split_count; ++rank) {
        final_remap[summaries[rank].old_id] = rank;
    }

    std::vector<std::uint32_t> final_comm_32(n_orig);
    result.community_ids.resize(n_orig);
    for (std::size_t i = 0u; i < n_orig; ++i) {
        const std::uint32_t rank = final_remap[connected_comm[i]];
        final_comm_32[i] = rank;
        result.community_ids[i] =
            static_cast<std::uint16_t>(std::min<std::uint32_t>(rank, 65535u));
    }
    result.community_count = std::min<std::uint32_t>(split_count, 65536u);
    result.modularity = computeModularity(base_graph, final_comm_32);
    return result;
}

std::vector<Vec2f> computeGlobalLayout(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::span<const NodeMeta> meta,
    const LayoutParams& params) {
    const std::size_t n = static_cast<std::size_t>(node_count);
    std::vector<Vec2f> coords(n);
    if (n == 0u) {
        return coords;
    }

    const SymGraph sym = buildSymmetrizedGraph(node_count, out_row_ptr, out_col_idx);

    // 1. Identify Weakly Connected Components to separate LCC vs outer gallery islands.
    std::vector<std::uint32_t> comp_id(n, kUnvisitedDist);
    std::vector<std::vector<DocId>> components;
    std::vector<DocId> queue;
    std::uint32_t lcc_comp = 0u;
    std::size_t lcc_size = 0u;

    for (DocId start = 0u; start < node_count; ++start) {
        if (comp_id[start] != kUnvisitedDist) {
            continue;
        }
        const std::uint32_t cid = static_cast<std::uint32_t>(components.size());
        comp_id[start] = cid;
        queue.clear();
        queue.push_back(start);

        std::size_t head = 0u;
        while (head < queue.size()) {
            const DocId u = queue[head++];
            const EdgeOffset eb = sym.row_ptr[u];
            const EdgeOffset ee = sym.row_ptr[static_cast<std::size_t>(u) + 1u];
            for (EdgeOffset k = eb; k < ee; ++k) {
                const DocId v = sym.col_idx[k];
                if (comp_id[v] == kUnvisitedDist) {
                    comp_id[v] = cid;
                    queue.push_back(v);
                }
            }
        }
        if (queue.size() > lcc_size) {
            lcc_size = queue.size();
            lcc_comp = cid;
        }
        components.push_back(queue);
    }

    // Partition vertices into LCC, outer-ring singletons (DeadEndOrphan / DisguisedDeadEndOrphan),
    // and outer cluster pockets (isolated non-LCC components / OrphanGroup).
    std::vector<DocId> lcc_nodes;
    std::vector<DocId> outer_ring_orphans;
    std::vector<std::vector<DocId>> outer_pockets;

    for (std::uint32_t cid = 0u; cid < components.size(); ++cid) {
        const auto& comp = components[cid];
        if (cid == lcc_comp && lcc_size > 1u) {
            lcc_nodes = comp;
        } else if (comp.size() == 1u) {
            const DocId u = comp[0];
            const StructuralClass cls =
                (u < meta.size()) ? meta[u].structuralClassEnum() : StructuralClass::DeadEndOrphan;
            if (cid == lcc_comp && cls != StructuralClass::DeadEndOrphan &&
                cls != StructuralClass::DisguisedDeadEndOrphan) {
                lcc_nodes = comp;
            } else {
                outer_ring_orphans.push_back(u);
            }
        } else {
            outer_pockets.push_back(comp);
        }
    }

    // 2. Three-stage organic LinLog ForceAtlas2 layout for the LCC.
    if (lcc_nodes.size() == 1u) {
        coords[lcc_nodes[0]] = Vec2f{0.0f, 0.0f};
    } else if (lcc_nodes.size() > 1u) {
        const std::size_t ln = lcc_nodes.size();
        std::vector<std::int32_t> global_to_local(n, -1);
        for (std::size_t i = 0u; i < ln; ++i) {
            global_to_local[lcc_nodes[i]] = static_cast<std::int32_t>(i);
        }

        // Build compact CSR adjacency for LCC local indices.
        LocalLccGraph lcc{};
        lcc.row_ptr.assign(ln + 1u, 0u);
        for (std::size_t i = 0u; i < ln; ++i) {
            const DocId u = lcc_nodes[i];
            lcc.row_ptr[i + 1u] = sym.row_ptr[static_cast<std::size_t>(u) + 1u] - sym.row_ptr[u];
        }
        for (std::size_t i = 1u; i <= ln; ++i) {
            lcc.row_ptr[i] += lcc.row_ptr[i - 1u];
        }
        lcc.col_idx.resize(lcc.row_ptr[ln]);
        lcc.edge_w.resize(lcc.row_ptr[ln]);
        for (std::size_t i = 0u; i < ln; ++i) {
            const DocId u = lcc_nodes[i];
            const EdgeOffset sb = sym.row_ptr[u];
            const EdgeOffset se = sym.row_ptr[static_cast<std::size_t>(u) + 1u];
            EdgeOffset dst = lcc.row_ptr[i];
            for (EdgeOffset k = sb; k < se; ++k) {
                lcc.col_idx[dst] = global_to_local[sym.col_idx[k]];
                lcc.edge_w[dst] = static_cast<float>(sym.weight[k]);
                ++dst;
            }
        }

        // Group LCC vertices by community_id into K dense super-nodes (0..K-1).
        std::vector<std::uint16_t> comm_ids;
        comm_ids.reserve(ln);
        for (const DocId u : lcc_nodes) {
            comm_ids.push_back((u < meta.size()) ? meta[u].community_id : std::uint16_t{0u});
        }
        std::vector<std::uint16_t> unique_comms = comm_ids;
        std::ranges::sort(unique_comms);
        const auto uniq = std::ranges::unique(unique_comms);
        unique_comms.erase(uniq.begin(), uniq.end());

        const std::size_t k_comm = unique_comms.size();
        std::vector<std::uint32_t> node_comm_idx(ln, 0u);
        std::vector<std::uint32_t> comm_sizes(k_comm, 0u);
        for (std::size_t i = 0u; i < ln; ++i) {
            const auto it = std::ranges::lower_bound(unique_comms, comm_ids[i]);
            const auto c_idx =
                static_cast<std::uint32_t>(std::distance(unique_comms.begin(), it));
            node_comm_idx[i] = c_idx;
            ++comm_sizes[c_idx];
        }

        const float r_world = 40.0f * std::sqrt(static_cast<float>(ln));
        std::uint64_t rng = static_cast<std::uint64_t>(params.seed) + 0x243f6a8885a308d3ULL;

        // Stage 1: Multi-level community super-graph layout.
        const std::vector<Vec2f> super_pos = computeSuperGraphCentroids(
            node_comm_idx, comm_sizes, lcc, r_world, params.theta, rng);

        // Stage 2: Community-anchored initialization + scale-invariant LinLog ForceAtlas2.
        std::vector<Vec2f> pos(ln);
        std::vector<float> mass(ln, 1.0f);
        std::vector<float> inv_deg_factor(ln, 1.0f);
        double total_mass_d = 0.0;

        for (std::size_t i = 0u; i < ln; ++i) {
            const std::uint32_t deg_i = lcc.row_ptr[i + 1u] - lcc.row_ptr[i];
            const float deg_f = static_cast<float>(deg_i);
            const float m_i = 1.0f + 1.5f * std::log2(1.0f + deg_f);
            mass[i] = m_i;
            total_mass_d += static_cast<double>(m_i);
            inv_deg_factor[i] = 1.0f / (1.0f + 0.15f * std::sqrt(deg_f));

            const std::size_t c_idx = node_comm_idx[i];
            const float sc_ratio =
                static_cast<float>(comm_sizes[c_idx]) / static_cast<float>(ln);
            const float sigma =
                0.22f * r_world * std::sqrt(sc_ratio) / (1.0f + 0.08f * std::log1p(deg_f));
            const Vec2f jitter = randomGaussian2D(rng);
            pos[i].x = super_pos[c_idx].x + jitter.x * sigma;
            pos[i].y = super_pos[c_idx].y + jitter.y * sigma;
        }

        const float avg_m = static_cast<float>(total_mass_d / static_cast<double>(ln));
        const float avg_deg = std::max(
            1.0f, static_cast<float>(lcc.col_idx.size()) / static_cast<float>(ln));
        const float rep_k = params.scaling * (r_world / static_cast<float>(ln)) *
                            (avg_deg / (avg_m * avg_m)) * 1.4f;
        const float grav_k = params.gravity * 0.015f * (avg_deg / avg_m);
        const float inv_r_world = 1.0f / std::max(r_world, 1e-4f);
        const float theta2 = params.theta * params.theta;
        const float eps2 = 0.25f;
        const std::uint32_t total_iters = std::max<std::uint32_t>(1u, params.iterations);

        std::vector<Vec2f> prev_force(ln);
        std::vector<Vec2f> cur_force(ln);
        std::vector<QuadNode> tree;
        tree.reserve(ln * 2u + 64u);

        const std::ptrdiff_t s_ln = static_cast<std::ptrdiff_t>(ln);
        for (std::uint32_t iter = 0u; iter < total_iters; ++iter) {
            buildBarnesHutTree(pos, mass, tree);

#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 64) if (ln >= 256u)
#endif
            for (std::ptrdiff_t si = 0; si < s_ln; ++si) {
                const std::size_t i = static_cast<std::size_t>(si);
                const float px = pos[i].x;
                const float py = pos[i].y;
                const float mi = mass[i];
                const float idf = inv_deg_factor[i];

                float fx = -grav_k * mi * px * inv_r_world;
                float fy = -grav_k * mi * py * inv_r_world;

                // Iterative Barnes-Hut repulsion traversal (zero per-thread heap allocs).
                std::array<std::int32_t, 128> stack{};
                std::size_t sp = 0u;
                stack[sp++] = 0;

                while (sp > 0u) {
                    const std::int32_t nid = stack[--sp];
                    const QuadNode& node = tree[static_cast<std::size_t>(nid)];
                    if (node.mass <= 0.0f || node.body == static_cast<std::int32_t>(i)) {
                        continue;
                    }

                    const float dx = px - node.mass_x;
                    const float dy = py - node.mass_y;
                    const float dist2 = dx * dx + dy * dy;
                    const float width = node.half_size * 2.0f;

                    const bool is_leaf = (node.children[0] == -1);
                    if (is_leaf || (width * width < theta2 * dist2)) {
                        const float inv = rep_k * mi * node.mass / (dist2 + eps2);
                        fx += dx * inv;
                        fy += dy * inv;
                    } else {
                        for (const std::int32_t child : node.children) {
                            if (child >= 0 && sp < stack.size()) {
                                stack[sp++] = child;
                            }
                        }
                    }
                }

                // LinLog attraction along undirected LCC edges.
                const EdgeOffset eb = lcc.row_ptr[i];
                const EdgeOffset ee = lcc.row_ptr[i + 1u];
                for (EdgeOffset k = eb; k < ee; ++k) {
                    const std::size_t j = static_cast<std::size_t>(lcc.col_idx[k]);
                    const float dx = pos[j].x - px;
                    const float dy = pos[j].y - py;
                    const float dist = std::sqrt(dx * dx + dy * dy + 1e-4f);
                    const float att = lcc.edge_w[k] * std::log1p(dist) * idf;
                    fx += att * (dx / dist);
                    fy += att * (dy / dist);
                }

                cur_force[i] = Vec2f{fx, fy};
            }

            const float progress =
                static_cast<float>(iter) / static_cast<float>(total_iters);
            const float cool = 1.0f - 0.85f * progress;
            const float max_step = 0.06f * r_world * (0.15f + 0.85f * cool);
            applyAdaptiveSwingStep(pos, prev_force, cur_force, cool, max_step);
        }

        // Stage 3a: Center LCC and softly compress extreme outliers before normalizing max_r to 1.0.
        normalizeLccOrganic(lcc_nodes, pos, coords);
    }

    // Stage 3b: Place DeadEndOrphan/DisguisedDeadEndOrphan & OrphanGroup in organic crescent archipelago.
    placeDetachedSideGallery(outer_ring_orphans, outer_pockets, meta, params.seed, coords);

    return coords;
}

std::vector<std::uint8_t> computeReverseDistances(
    const CsrGraph& graph, DocId target, const PathFilter& filter) {
    const std::size_t n = graph.nodeCount();
    std::vector<std::uint8_t> distances(n, kWavefrontUnreachable);
    if (!graph.validDoc(target) || !isAllowedVertex(graph, target, filter)) {
        return distances;
    }

    std::vector<DocId> queue;
    queue.reserve(std::min<std::size_t>(n, 4096u));
    distances[target] = 0u;
    queue.push_back(target);

    std::size_t head = 0u;
    while (head < queue.size()) {
        const DocId v = queue[head++];
        const std::uint8_t cur_d = distances[v];
        if (cur_d >= 254u) {
            continue;
        }
        const auto next_d = static_cast<std::uint8_t>(cur_d + 1u);
        for (const DocId u : graph.inNeighbors(v)) {
            if (distances[u] == kWavefrontUnreachable && isAllowedVertex(graph, u, filter)) {
                distances[u] = next_d;
                queue.push_back(u);
            }
        }
    }

    return distances;
}

std::expected<RacePairResult, std::string> generateRacePair(
    const CsrGraph& graph, const RacePairConfig& config) {
    if (config.min_par > config.max_par) {
        return std::unexpected("Invalid RacePairConfig: min_par exceeds max_par");
    }

    std::vector<DocId> base_candidates;
    const std::uint32_t n = graph.nodeCount();
    base_candidates.reserve(n / 4u + 16u);

    for (DocId id = 0u; id < n; ++id) {
        const NodeMeta& m = graph.meta(id);
        if (m.structuralClassEnum() == StructuralClass::Normal &&
            m.isInLargestComponent() &&
            !m.isDisambiguation() &&
            !m.isListPage() &&
            m.in_degree >= config.min_in_degree &&
            m.out_degree >= config.min_out_degree) {
            base_candidates.push_back(id);
        }
    }

    if (base_candidates.size() < 2u) {
        return std::unexpected(
            "Insufficient eligible Normal LCC articles matching race criteria");
    }

    auto isNumericYearLikeTitle = [](std::string_view title) noexcept -> bool {
        if (title.empty() || title.size() > 5u) {
            return false;
        }
        std::size_t digit_len = title.size();
        if (title.size() == 5u) {
            if (title[4] != 's') {
                return false;
            }
            digit_len = 4u;
        }
        for (std::size_t i = 0u; i < digit_len; ++i) {
            if (title[i] < '0' || title[i] > '9') {
                return false;
            }
        }
        return true;
    };

    std::vector<DocId> eligible;
    if (config.avoid_numeric_titles) {
        eligible.reserve(base_candidates.size());
        for (const DocId id : base_candidates) {
            if (!isNumericYearLikeTitle(graph.title(id))) {
                eligible.push_back(id);
            }
        }
    }
    const std::vector<DocId>& working_pool =
        (eligible.size() >= 2u) ? eligible : base_candidates;

    const std::size_t min_pref_pool = std::max<std::size_t>(
        2u, std::min<std::size_t>(working_pool.size(), 16u));

    std::vector<DocId> start_pool;
    if (config.preferred_start_out_degree > config.min_out_degree) {
        start_pool.reserve(working_pool.size());
        for (const DocId id : working_pool) {
            if (graph.meta(id).out_degree >= config.preferred_start_out_degree) {
                start_pool.push_back(id);
            }
        }
    }
    if (start_pool.size() < min_pref_pool) {
        start_pool = working_pool;
    }

    if (config.start_top_fraction > 0.0f && config.start_top_fraction < 1.0f &&
        start_pool.size() > 2u) {
        const std::size_t floor_count = std::min<std::size_t>(start_pool.size(), 8u);
        const auto desired = static_cast<std::size_t>(
            std::ceil(static_cast<double>(start_pool.size()) *
                      static_cast<double>(config.start_top_fraction)));
        const std::size_t k_start = std::clamp(desired, floor_count, start_pool.size());
        if (k_start < start_pool.size()) {
            auto start_cmp = [&graph](DocId a, DocId b) noexcept {
                const NodeMeta& ma = graph.meta(a);
                const NodeMeta& mb = graph.meta(b);
                const float sa =
                    ma.pagerank_score * std::log2(static_cast<float>(ma.out_degree) + 2.0f);
                const float sb =
                    mb.pagerank_score * std::log2(static_cast<float>(mb.out_degree) + 2.0f);
                if (sa != sb) {
                    return sa > sb;
                }
                if (ma.out_degree != mb.out_degree) {
                    return ma.out_degree > mb.out_degree;
                }
                if (ma.in_degree != mb.in_degree) {
                    return ma.in_degree > mb.in_degree;
                }
                return a < b;
            };
            std::ranges::partial_sort(
                start_pool.begin(),
                start_pool.begin() + static_cast<std::ptrdiff_t>(k_start),
                start_pool.end(),
                start_cmp);
            start_pool.resize(k_start);
        }
    }

    std::vector<DocId> target_pool;
    if (config.preferred_target_in_degree > config.min_in_degree) {
        target_pool.reserve(working_pool.size());
        for (const DocId id : working_pool) {
            if (graph.meta(id).in_degree >= config.preferred_target_in_degree) {
                target_pool.push_back(id);
            }
        }
    }
    if (target_pool.size() < min_pref_pool) {
        target_pool = working_pool;
    }

    if (config.target_top_fraction > 0.0f && config.target_top_fraction < 1.0f &&
        target_pool.size() > 2u) {
        const std::size_t floor_count = std::min<std::size_t>(target_pool.size(), 8u);
        const auto desired = static_cast<std::size_t>(
            std::ceil(static_cast<double>(target_pool.size()) *
                      static_cast<double>(config.target_top_fraction)));
        const std::size_t k_target = std::clamp(desired, floor_count, target_pool.size());
        if (k_target < target_pool.size()) {
            auto target_cmp = [&graph](DocId a, DocId b) noexcept {
                const NodeMeta& ma = graph.meta(a);
                const NodeMeta& mb = graph.meta(b);
                if (ma.pagerank_score != mb.pagerank_score) {
                    return ma.pagerank_score > mb.pagerank_score;
                }
                if (ma.in_degree != mb.in_degree) {
                    return ma.in_degree > mb.in_degree;
                }
                return a < b;
            };
            std::ranges::partial_sort(
                target_pool.begin(),
                target_pool.begin() + static_cast<std::ptrdiff_t>(k_target),
                target_pool.end(),
                target_cmp);
            target_pool.resize(k_target);
        }
    }

    PathFilter filter{};
    filter.exclude_disambiguation = true;
    filter.exclude_list_pages = true;

    std::uint64_t rng = config.seed;

    auto trySampleFromPools =
        [&](const std::vector<DocId>& starts,
            const std::vector<DocId>& targets) -> std::expected<RacePairResult, std::string> {
        const std::size_t s_count = starts.size();
        const std::size_t t_count = targets.size();
        if (s_count == 0u || t_count == 0u || (s_count == 1u && t_count == 1u && starts[0] == targets[0])) {
            return std::unexpected("Insufficient candidates in sampling pools");
        }
        for (std::uint32_t attempt = 0u; attempt < config.max_attempts; ++attempt) {
            const std::size_t idx_a = static_cast<std::size_t>(splitMix64(rng) % s_count);
            std::size_t idx_b = static_cast<std::size_t>(splitMix64(rng) % t_count);
            const DocId start = starts[idx_a];
            DocId target = targets[idx_b];
            if (target == start) {
                if (t_count <= 1u) {
                    continue;
                }
                idx_b = (idx_b + 1u) % t_count;
                target = targets[idx_b];
                if (target == start) {
                    continue;
                }
            }

            ShortestPathResult path = findShortestPath(graph, start, target, filter);
            if (path.found && path.distance >= config.min_par && path.distance <= config.max_par) {
                return RacePairResult{start, target, std::move(path)};
            }
        }
        return std::unexpected(
            "Could not find a race pair within par bounds after max_attempts");
    };

    if (auto res = trySampleFromPools(start_pool, target_pool); res.has_value()) {
        return res;
    }

    if (start_pool.size() < base_candidates.size() || target_pool.size() < base_candidates.size()) {
        if (auto fallback = trySampleFromPools(base_candidates, base_candidates);
            fallback.has_value()) {
            return fallback;
        }
    }

    return std::unexpected(
        "Could not find a race pair within par bounds after max_attempts");
}

}  // namespace wiki::core
