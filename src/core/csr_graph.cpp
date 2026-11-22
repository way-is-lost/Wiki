#include "core/csr_graph.hpp"

#include <algorithm>
#include <ranges>
#include <utility>

namespace wiki::core {

CsrGraph::CsrGraph(const GraphView& view) noexcept : view_(view) {}

std::span<const DocId> CsrGraph::outNeighbors(DocId u) const noexcept {
    if (u >= view_.node_count ||
        view_.out_row_ptr.size() <= static_cast<std::size_t>(u) + 1u) {
        return {};
    }
    const EdgeOffset begin = view_.out_row_ptr[u];
    const EdgeOffset end = view_.out_row_ptr[static_cast<std::size_t>(u) + 1u];
    if (begin > end || end > view_.out_col_idx.size()) {
        return {};
    }
    return view_.out_col_idx.subspan(begin, end - begin);
}

std::span<const DocId> CsrGraph::inNeighbors(DocId v) const noexcept {
    if (v >= view_.node_count ||
        view_.in_row_ptr.size() <= static_cast<std::size_t>(v) + 1u) {
        return {};
    }
    const EdgeOffset begin = view_.in_row_ptr[v];
    const EdgeOffset end = view_.in_row_ptr[static_cast<std::size_t>(v) + 1u];
    if (begin > end || end > view_.in_col_idx.size()) {
        return {};
    }
    return view_.in_col_idx.subspan(begin, end - begin);
}

const NodeMeta& CsrGraph::meta(DocId id) const noexcept {
    if (id >= view_.node_count || id >= view_.node_meta.size()) {
        return kEmptyMeta_;
    }
    return view_.node_meta[id];
}

bool CsrGraph::hasEdge(DocId u, DocId v) const noexcept {
    if (!validDoc(u) || !validDoc(v)) {
        return false;
    }
    return std::ranges::binary_search(outNeighbors(u), v);
}

EdgeDirection CsrGraph::classifyEdge(DocId origin, DocId neighbor) const noexcept {
    if (!validDoc(origin) || !validDoc(neighbor)) {
        return EdgeDirection::None;
    }
    const bool has_out = std::ranges::binary_search(outNeighbors(origin), neighbor);
    const bool has_in = std::ranges::binary_search(inNeighbors(origin), neighbor);
    if (has_out && has_in) {
        return EdgeDirection::Mutual;
    }
    if (has_out) {
        return EdgeDirection::Outgoing;
    }
    if (has_in) {
        return EdgeDirection::Incoming;
    }
    return EdgeDirection::None;
}

CsrBuilder::CsrBuilder(std::uint32_t node_count)
    : node_count_(node_count), had_raw_links_(node_count, 0u) {}

void CsrBuilder::addRawEdge(DocId from, DocId to) {
    if (from >= node_count_ || to >= node_count_) {
        return;
    }
    // Record raw wikitext link presence BEFORE pruning self-loops so DisguisedDeadEnd
    // remains distinguishable from genuine DeadEnd pages.
    had_raw_links_[from] = 1u;
    if (from == to) {
        return;
    }
    raw_edges_.push_back(DirectedEdge{from, to});
}

void CsrBuilder::markHadRawLinks(DocId from) noexcept {
    if (from < node_count_) {
        had_raw_links_[from] = 1u;
    }
}

void CsrBuilder::reserveEdges(std::size_t expected_edges) {
    raw_edges_.reserve(expected_edges);
}

CsrBuildResult CsrBuilder::build() {
    CsrBuildResult result{};
    result.node_count = node_count_;
    result.had_raw_links = had_raw_links_;

    const std::size_t n = static_cast<std::size_t>(node_count_);
    result.out_row_ptr.assign(n + 1u, 0u);
    result.in_row_ptr.assign(n + 1u, 0u);

    if (node_count_ == 0u || raw_edges_.empty()) {
        return result;
    }

    std::ranges::sort(raw_edges_, [](const DirectedEdge& a, const DirectedEdge& b) noexcept {
        return a.from < b.from || (a.from == b.from && a.to < b.to);
    });
    const auto dup = std::ranges::unique(
        raw_edges_, [](const DirectedEdge& a, const DirectedEdge& b) noexcept {
            return a.from == b.from && a.to == b.to;
        });
    raw_edges_.erase(dup.begin(), dup.end());

    const std::size_t m = raw_edges_.size();
    result.edge_count = static_cast<std::uint32_t>(m);
    result.out_col_idx.resize(m);
    result.in_col_idx.resize(m);

    for (const DirectedEdge& e : raw_edges_) {
        ++result.out_row_ptr[static_cast<std::size_t>(e.from) + 1u];
        ++result.in_row_ptr[static_cast<std::size_t>(e.to) + 1u];
    }

    for (std::size_t i = 1u; i <= n; ++i) {
        result.out_row_ptr[i] += result.out_row_ptr[i - 1u];
        result.in_row_ptr[i] += result.in_row_ptr[i - 1u];
    }

    for (std::size_t k = 0; k < m; ++k) {
        result.out_col_idx[k] = raw_edges_[k].to;
    }

    // Iterate source vertices u in ascending order so each target v receives sorted in_col_idx.
    std::vector<EdgeOffset> in_cursor = result.in_row_ptr;
    for (DocId u = 0; u < node_count_; ++u) {
        const EdgeOffset begin = result.out_row_ptr[u];
        const EdgeOffset end = result.out_row_ptr[static_cast<std::size_t>(u) + 1u];
        for (EdgeOffset k = begin; k < end; ++k) {
            const DocId v = result.out_col_idx[k];
            result.in_col_idx[in_cursor[v]++] = u;
        }
    }

    return result;
}

}  // namespace wiki::core
