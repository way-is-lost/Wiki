#pragma once

#include "core/csr_graph.hpp"
#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wiki::core {

// Normalizes raw MediaWiki target text according to <case>first-letter</case>:
// strips fragment '#...', converts '_' to ' ', collapses spaces, uppercases first ASCII letter.
[[nodiscard]] std::string normalizeMediaWikiTitle(std::string_view raw);

// Lowercases ASCII letters and normalizes separators for fast prefix/subword/fuzzy lookup.
[[nodiscard]] std::string normalizeSearchKey(std::string_view title);

[[nodiscard]] std::vector<DocId> buildSortedTitleOrder(
    std::uint32_t node_count,
    std::span<const std::uint32_t> title_offsets,
    std::span<const char> title_blob);

struct SearchMatch {
    DocId doc_id = kInvalidDocId;
    float score = 0.0f;
    // 0 = exact, 1 = prefix, 2 = token/subword, 3 = fuzzy edit-distance
    std::uint8_t match_tier = 0;
};

class ISearchRanker {
public:
    virtual ~ISearchRanker() = default;

    [[nodiscard]] virtual std::vector<SearchMatch> search(
        std::string_view query, std::size_t limit = 15) const = 0;
};

class DefaultSearchRanker final : public ISearchRanker {
public:
    explicit DefaultSearchRanker(const CsrGraph& graph);

    [[nodiscard]] std::vector<SearchMatch> search(
        std::string_view query, std::size_t limit = 15) const override;

    [[nodiscard]] DocId findExactTitle(std::string_view title) const noexcept;
    [[nodiscard]] std::size_t memoryUsageBytes() const noexcept;

private:
    struct TopKEntry {
        DocId id = kInvalidDocId;
        float boost = 0.0f;
        std::uint32_t offset = 0u;
        std::uint32_t char_mask = 0u;
        std::uint16_t len = 0u;
        std::uint8_t has_space = 0u;
        std::uint8_t first_char = 0u;
    };

    const CsrGraph* graph_ = nullptr;
    std::string sorted_arena_;
    std::vector<std::uint32_t> sorted_offsets_;
    std::string topk_arena_;
    std::vector<TopKEntry> top_k_;

    [[nodiscard]] std::string_view keyAtOrderIndex(std::size_t order_idx) const noexcept;
    [[nodiscard]] std::string_view topkKeyAt(const TopKEntry& entry) const noexcept;
};

}  // namespace wiki::core
