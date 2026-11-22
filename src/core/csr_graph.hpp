#pragma once

#include "core/binary_codec.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace wiki::core {

enum class EdgeDirection : std::uint8_t {
    None = 0,
    Outgoing = 1,
    Incoming = 2,
    Mutual = 3,
};

class CsrGraph {
public:
    CsrGraph() = default;
    explicit CsrGraph(const GraphView& view) noexcept;

    [[nodiscard]] std::uint32_t nodeCount() const noexcept { return view_.node_count; }
    [[nodiscard]] std::uint32_t edgeCount() const noexcept { return view_.edge_count; }
    [[nodiscard]] std::uint64_t checksum() const noexcept { return view_.payload_fnv1a_64; }
    [[nodiscard]] bool validDoc(DocId id) const noexcept { return id < view_.node_count; }

    [[nodiscard]] std::span<const DocId> outNeighbors(DocId u) const noexcept;
    [[nodiscard]] std::span<const DocId> inNeighbors(DocId v) const noexcept;

    [[nodiscard]] const NodeMeta& meta(DocId id) const noexcept;
    [[nodiscard]] std::span<const NodeMeta> allMeta() const noexcept { return view_.node_meta; }
    [[nodiscard]] std::string_view title(DocId id) const noexcept { return view_.title(id); }

    [[nodiscard]] std::span<const std::uint32_t> titleOffsets() const noexcept {
        return view_.title_offsets;
    }
    [[nodiscard]] std::span<const char> titleBlob() const noexcept { return view_.title_blob; }
    [[nodiscard]] std::span<const DocId> sortedTitleOrder() const noexcept {
        return view_.sorted_title_order;
    }

    // Requires sorted adjacency segments (guaranteed by CsrBuilder and binary validator).
    [[nodiscard]] bool hasEdge(DocId u, DocId v) const noexcept;
    [[nodiscard]] EdgeDirection classifyEdge(DocId origin, DocId neighbor) const noexcept;

    [[nodiscard]] const GraphView& view() const noexcept { return view_; }

private:
    GraphView view_{};
    static inline const NodeMeta kEmptyMeta_{};
};

struct CsrBuildResult {
    std::uint32_t node_count = 0;
    std::uint32_t edge_count = 0;
    std::vector<EdgeOffset> out_row_ptr;
    std::vector<DocId> out_col_idx;
    std::vector<EdgeOffset> in_row_ptr;
    std::vector<DocId> in_col_idx;
    // Tracks whether a node had raw wikitext [[links]] prior to self-loop removal.
    std::vector<std::uint8_t> had_raw_links;
};

class CsrBuilder {
public:
    explicit CsrBuilder(std::uint32_t node_count);

    // Records a raw directed link before self-loop pruning and deduplication.
    void addRawEdge(DocId from, DocId to);
    void markHadRawLinks(DocId from) noexcept;
    void reserveEdges(std::size_t expected_edges);

    [[nodiscard]] CsrBuildResult build();

private:
    struct DirectedEdge {
        DocId from = 0;
        DocId to = 0;
    };

    std::uint32_t node_count_ = 0;
    std::vector<DirectedEdge> raw_edges_;
    std::vector<std::uint8_t> had_raw_links_;
};

}  // namespace wiki::core
