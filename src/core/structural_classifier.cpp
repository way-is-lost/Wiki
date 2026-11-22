#include "core/structural_classifier.hpp"

#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

namespace wiki::core {

namespace {

constexpr std::uint32_t kUnvisited = std::numeric_limits<std::uint32_t>::max();

struct TarjanFrame {
    DocId u = 0;
    EdgeOffset edge_idx = 0;
};

}  // namespace

ClassificationOutput classifyGraphStructure(
    std::uint32_t node_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::span<const EdgeOffset> in_row_ptr,
    std::span<const DocId> in_col_idx,
    std::span<const std::uint8_t> had_raw_links) {
    ClassificationOutput output{};
    const std::size_t n = static_cast<std::size_t>(node_count);
    if (n == 0u || out_row_ptr.size() < n + 1u || in_row_ptr.size() < n + 1u) {
        return output;
    }

    output.classes.assign(n, StructuralClass::Normal);
    output.in_lcc.assign(n, 0u);

    // 1. Iterative Tarjan's Strongly Connected Components (stack-safe on 50k+ deep chains).
    std::vector<std::uint32_t> index(n, kUnvisited);
    std::vector<std::uint32_t> lowlink(n, 0u);
    std::vector<std::uint8_t> on_stack(n, 0u);
    std::vector<DocId> tarjan_stack;
    tarjan_stack.reserve(std::min<std::size_t>(n, 4096u));

    std::vector<std::uint32_t> scc_id(n, 0u);
    std::vector<std::uint32_t> scc_sizes;
    std::vector<TarjanFrame> dfs_stack;
    dfs_stack.reserve(std::min<std::size_t>(n, 4096u));

    std::uint32_t next_index = 0u;

    auto pushVertex = [&](DocId v) {
        index[v] = next_index;
        lowlink[v] = next_index;
        ++next_index;
        tarjan_stack.push_back(v);
        on_stack[v] = 1u;
        dfs_stack.push_back(TarjanFrame{v, out_row_ptr[v]});
    };

    for (DocId start = 0; start < node_count; ++start) {
        if (index[start] != kUnvisited) {
            continue;
        }
        pushVertex(start);
        while (!dfs_stack.empty()) {
            TarjanFrame& frame = dfs_stack.back();
            const DocId u = frame.u;
            const EdgeOffset end_edge = out_row_ptr[static_cast<std::size_t>(u) + 1u];

            if (frame.edge_idx < end_edge) {
                const DocId w = out_col_idx[frame.edge_idx];
                ++frame.edge_idx;
                if (w >= node_count) {
                    continue;
                }
                if (index[w] == kUnvisited) {
                    pushVertex(w);
                } else if (on_stack[w] != 0u) {
                    lowlink[u] = std::min(lowlink[u], index[w]);
                }
            } else {
                dfs_stack.pop_back();
                if (!dfs_stack.empty()) {
                    const DocId parent = dfs_stack.back().u;
                    lowlink[parent] = std::min(lowlink[parent], lowlink[u]);
                }
                if (lowlink[u] == index[u]) {
                    const std::uint32_t cid = static_cast<std::uint32_t>(scc_sizes.size());
                    std::uint32_t size = 0u;
                    while (true) {
                        const DocId member = tarjan_stack.back();
                        tarjan_stack.pop_back();
                        on_stack[member] = 0u;
                        scc_id[member] = cid;
                        ++size;
                        if (member == u) {
                            break;
                        }
                    }
                    scc_sizes.push_back(size);
                }
            }
        }
    }

    const std::size_t num_scc = scc_sizes.size();
    std::vector<std::uint8_t> scc_has_external_in(num_scc, 0u);
    for (DocId v = 0; v < node_count; ++v) {
        const std::uint32_t cid = scc_id[v];
        const EdgeOffset begin = in_row_ptr[v];
        const EdgeOffset end = in_row_ptr[static_cast<std::size_t>(v) + 1u];
        for (EdgeOffset e = begin; e < end; ++e) {
            const DocId u = in_col_idx[e];
            if (u < node_count && scc_id[u] != cid) {
                scc_has_external_in[cid] = 1u;
                break;
            }
        }
    }

    std::vector<std::uint8_t> scc_is_orphan_group(num_scc, 0u);
    output.stats.scc_count = static_cast<std::uint32_t>(num_scc);
    for (std::size_t cid = 0; cid < num_scc; ++cid) {
        if (scc_sizes[cid] > 1u) {
            ++output.stats.nontrivial_scc_count;
            if (scc_has_external_in[cid] == 0u) {
                scc_is_orphan_group[cid] = 1u;
                ++output.stats.orphan_group_scc_count;
            }
        }
    }

    // 2. Assign the 7 mutually exclusive structural classes.
    for (DocId v = 0; v < node_count; ++v) {
        const std::uint32_t in_deg =
            in_row_ptr[static_cast<std::size_t>(v) + 1u] - in_row_ptr[v];
        const std::uint32_t out_deg =
            out_row_ptr[static_cast<std::size_t>(v) + 1u] - out_row_ptr[v];
        const bool had_raw =
            (v < had_raw_links.size()) ? (had_raw_links[v] != 0u) : false;

        StructuralClass cls = StructuralClass::Normal;
        if (scc_is_orphan_group[scc_id[v]] != 0u) {
            cls = StructuralClass::OrphanGroup;
        } else if (in_deg == 0u && out_deg == 0u) {
            cls = had_raw ? StructuralClass::DisguisedDeadEndOrphan
                          : StructuralClass::DeadEndOrphan;
        } else if (in_deg >= 1u && out_deg == 0u) {
            cls = had_raw ? StructuralClass::DisguisedDeadEnd
                          : StructuralClass::DeadEnd;
        } else if (in_deg == 0u && out_deg >= 1u) {
            cls = StructuralClass::Orphan;
        } else {
            cls = StructuralClass::Normal;
        }

        output.classes[v] = cls;
        ++output.stats.class_counts[std::to_underlying(cls)];
    }

    // 3. Iterative Weakly Connected Components (undirected traversal over out + in edges).
    std::vector<std::uint32_t> comp_id(n, kUnvisited);
    std::vector<DocId> queue;
    queue.reserve(std::min<std::size_t>(n, 4096u));

    std::uint32_t comp_count = 0u;
    std::uint32_t best_comp = 0u;
    std::uint32_t best_size = 0u;

    for (DocId start = 0; start < node_count; ++start) {
        if (comp_id[start] != kUnvisited) {
            continue;
        }
        const std::uint32_t cid = comp_count++;
        comp_id[start] = cid;
        queue.clear();
        queue.push_back(start);

        std::size_t head = 0u;
        while (head < queue.size()) {
            const DocId u = queue[head++];

            const EdgeOffset out_b = out_row_ptr[u];
            const EdgeOffset out_e = out_row_ptr[static_cast<std::size_t>(u) + 1u];
            for (EdgeOffset e = out_b; e < out_e; ++e) {
                const DocId w = out_col_idx[e];
                if (w < node_count && comp_id[w] == kUnvisited) {
                    comp_id[w] = cid;
                    queue.push_back(w);
                }
            }

            const EdgeOffset in_b = in_row_ptr[u];
            const EdgeOffset in_e = in_row_ptr[static_cast<std::size_t>(u) + 1u];
            for (EdgeOffset e = in_b; e < in_e; ++e) {
                const DocId w = in_col_idx[e];
                if (w < node_count && comp_id[w] == kUnvisited) {
                    comp_id[w] = cid;
                    queue.push_back(w);
                }
            }
        }

        const std::uint32_t comp_size = static_cast<std::uint32_t>(queue.size());
        if (comp_size > best_size) {
            best_size = comp_size;
            best_comp = cid;
        }
    }

    output.stats.weak_component_count = comp_count;
    output.stats.lcc_size = best_size;
    if (best_size > 0u) {
        for (std::size_t i = 0; i < n; ++i) {
            if (comp_id[i] == best_comp) {
                output.in_lcc[i] = 1u;
            }
        }
    }

    return output;
}

}  // namespace wiki::core
