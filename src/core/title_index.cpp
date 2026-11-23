#include "core/title_index.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::core {

namespace {

constexpr std::size_t kTopKPreindexLimit = 25000u;

[[nodiscard]] constexpr bool isAsciiSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

[[nodiscard]] constexpr char toAsciiLower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

[[nodiscard]] constexpr char toAsciiUpper(char c) noexcept {
    if (c >= 'a' && c <= 'z') {
        return static_cast<char>(c - 'a' + 'A');
    }
    return c;
}

[[nodiscard]] std::uint32_t charMask(std::string_view s) noexcept {
    std::uint32_t mask = 0u;
    for (const char c : s) {
        if (c >= 'a' && c <= 'z') {
            mask |= (1u << static_cast<unsigned>(c - 'a'));
        } else if (c >= '0' && c <= '9') {
            mask |= (1u << static_cast<unsigned>(26 + ((c - '0') % 5)));
        } else if (c != ' ') {
            mask |= (1u << 31u);
        }
    }
    return mask;
}

[[nodiscard]] std::uint32_t boundedOsaDistance(
    std::string_view a, std::string_view b, std::uint32_t max_dist) noexcept {
    const std::size_t la = a.size();
    const std::size_t lb = b.size();
    const std::size_t len_diff = (la > lb) ? (la - lb) : (lb - la);
    if (len_diff > max_dist) {
        return max_dist + 1u;
    }
    constexpr std::size_t kMaxLen = 96u;
    if (la > kMaxLen || lb > kMaxLen) {
        return max_dist + 1u;
    }

    std::array<std::uint32_t, kMaxLen + 1u> prev2{};
    std::array<std::uint32_t, kMaxLen + 1u> prev{};
    std::array<std::uint32_t, kMaxLen + 1u> curr{};

    for (std::size_t j = 0u; j <= lb; ++j) {
        prev[j] = static_cast<std::uint32_t>(j);
    }

    for (std::size_t i = 1u; i <= la; ++i) {
        curr[0] = static_cast<std::uint32_t>(i);
        std::uint32_t row_min = curr[0];
        const char ca = a[i - 1u];

        for (std::size_t j = 1u; j <= lb; ++j) {
            const char cb = b[j - 1u];
            const std::uint32_t cost = (ca == cb) ? 0u : 1u;
            std::uint32_t d = std::min({
                prev[j] + 1u,
                curr[j - 1u] + 1u,
                prev[j - 1u] + cost,
            });
            if (i > 1u && j > 1u && ca == b[j - 2u] && a[i - 2u] == cb) {
                d = std::min(d, prev2[j - 2u] + 1u);
            }
            curr[j] = d;
            row_min = std::min(row_min, d);
        }

        if (row_min > max_dist) {
            return max_dist + 1u;
        }
        prev2 = prev;
        prev = curr;
    }

    return prev[lb];
}

[[nodiscard]] float popularityBoost(const NodeMeta& meta) noexcept {
    const float deg_boost = std::log1p(static_cast<float>(meta.in_degree)) * 10.0f;
    const float pr_boost = meta.pagerank_score * 1000.0f;
    return deg_boost + pr_boost;
}

}  // namespace

std::string normalizeMediaWikiTitle(std::string_view raw) {
    if (const std::size_t hash_pos = raw.find('#'); hash_pos != std::string_view::npos) {
        raw = raw.substr(0u, hash_pos);
    }

    std::string out;
    out.reserve(raw.size());
    bool pending_space = false;

    for (const char c : raw) {
        if (c == '_' || isAsciiSpace(c)) {
            if (!out.empty()) {
                pending_space = true;
            }
        } else {
            if (pending_space) {
                out.push_back(' ');
                pending_space = false;
            }
            out.push_back(c);
        }
    }

    if (!out.empty()) {
        out[0] = toAsciiUpper(out[0]);
    }
    return out;
}

std::string normalizeSearchKey(std::string_view title) {
    std::string out;
    out.reserve(title.size());
    bool pending_space = false;

    for (const char c : title) {
        if (c == '_' || c == '-' || isAsciiSpace(c)) {
            if (!out.empty()) {
                pending_space = true;
            }
        } else {
            if (pending_space) {
                out.push_back(' ');
                pending_space = false;
            }
            out.push_back(toAsciiLower(c));
        }
    }
    return out;
}

std::vector<DocId> buildSortedTitleOrder(
    std::uint32_t node_count,
    std::span<const std::uint32_t> title_offsets,
    std::span<const char> title_blob) {
    std::vector<DocId> order;
    if (node_count == 0u || title_offsets.size() < static_cast<std::size_t>(node_count) + 1u) {
        return order;
    }

    struct KeyEntry {
        std::string key;
        DocId id = 0;
    };
    std::vector<KeyEntry> entries(node_count);
    for (DocId id = 0u; id < node_count; ++id) {
        const std::uint32_t begin = title_offsets[id];
        const std::uint32_t end = title_offsets[static_cast<std::size_t>(id) + 1u];
        std::string_view raw_title;
        if (begin <= end && static_cast<std::size_t>(end) <= title_blob.size()) {
            raw_title = std::string_view{title_blob.data() + begin, end - begin};
        }
        entries[id].key = normalizeSearchKey(raw_title);
        entries[id].id = id;
    }

    std::ranges::sort(entries, [](const KeyEntry& a, const KeyEntry& b) noexcept {
        if (a.key != b.key) {
            return a.key < b.key;
        }
        return a.id < b.id;
    });

    order.resize(node_count);
    for (std::size_t i = 0u; i < node_count; ++i) {
        order[i] = entries[i].id;
    }
    return order;
}

DefaultSearchRanker::DefaultSearchRanker(const CsrGraph& graph) : graph_(&graph) {
    const std::size_t n = graph.nodeCount();
    if (n == 0u) {
        return;
    }

    const std::span<const DocId> order = graph.sortedTitleOrder();
    const bool has_order = (order.size() == n);

    if (has_order) {
        sorted_arena_.reserve(graph.titleBlob().size());
        sorted_offsets_.reserve(n + 1u);
        sorted_offsets_.push_back(0u);
        for (std::size_t i = 0u; i < n; ++i) {
            const std::string key = normalizeSearchKey(graph.title(order[i]));
            sorted_arena_.append(key);
            sorted_offsets_.push_back(static_cast<std::uint32_t>(sorted_arena_.size()));
        }
    }

    // Build flat cache-friendly top-25k popularity pre-index with precomputed bitmasks & boosts.
    const std::size_t top_k_count = std::min(n, kTopKPreindexLimit);
    std::vector<DocId> ranked_docs(n);
    for (DocId id = 0u; id < graph.nodeCount(); ++id) {
        ranked_docs[id] = id;
    }

    auto pop_cmp = [&graph](DocId a, DocId b) noexcept {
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

    if (top_k_count < n) {
        std::ranges::partial_sort(
            ranked_docs.begin(),
            ranked_docs.begin() + static_cast<std::ptrdiff_t>(top_k_count),
            ranked_docs.end(),
            pop_cmp);
    } else {
        std::ranges::sort(ranked_docs, pop_cmp);
    }

    top_k_.reserve(top_k_count);
    topk_arena_.reserve(top_k_count * 24u);
    for (std::size_t i = 0u; i < top_k_count; ++i) {
        const DocId id = ranked_docs[i];
        const std::string key = normalizeSearchKey(graph.title(id));
        const std::uint32_t offset = static_cast<std::uint32_t>(topk_arena_.size());
        topk_arena_.append(key);
        const std::size_t capped_len = std::min<std::size_t>(
            key.size(), static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max()));
        TopKEntry entry{};
        entry.id = id;
        entry.boost = popularityBoost(graph.meta(id));
        entry.offset = offset;
        entry.char_mask = charMask(key);
        entry.len = static_cast<std::uint16_t>(capped_len);
        entry.has_space = key.contains(' ') ? 1u : 0u;
        entry.first_char = key.empty() ? 0u : static_cast<std::uint8_t>(key[0]);
        top_k_.push_back(entry);
    }
}

std::string_view DefaultSearchRanker::keyAtOrderIndex(std::size_t order_idx) const noexcept {
    if (graph_ == nullptr || order_idx + 1u >= sorted_offsets_.size()) {
        return {};
    }
    const std::uint32_t begin = sorted_offsets_[order_idx];
    const std::uint32_t end = sorted_offsets_[order_idx + 1u];
    if (begin > end || end > sorted_arena_.size()) {
        return {};
    }
    return std::string_view{sorted_arena_.data() + begin, end - begin};
}

std::string_view DefaultSearchRanker::topkKeyAt(const TopKEntry& entry) const noexcept {
    const std::size_t begin = entry.offset;
    const std::size_t len = entry.len;
    if (begin + len > topk_arena_.size()) {
        return {};
    }
    return std::string_view{topk_arena_.data() + begin, len};
}

std::size_t DefaultSearchRanker::memoryUsageBytes() const noexcept {
    return sorted_arena_.capacity() +
           sorted_offsets_.capacity() * sizeof(std::uint32_t) +
           topk_arena_.capacity() +
           top_k_.capacity() * sizeof(TopKEntry);
}

DocId DefaultSearchRanker::findExactTitle(std::string_view title) const noexcept {
    if (graph_ == nullptr || graph_->nodeCount() == 0u) {
        return kInvalidDocId;
    }
    const std::string key = normalizeSearchKey(title);
    if (key.empty()) {
        return kInvalidDocId;
    }

    const std::size_t n = graph_->nodeCount();
    const std::span<const DocId> order = graph_->sortedTitleOrder();
    if (order.size() != n || sorted_offsets_.size() != n + 1u) {
        return kInvalidDocId;
    }

    std::size_t lo = 0u;
    std::size_t hi = n;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2u;
        if (keyAtOrderIndex(mid) < key) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }

    if (lo >= n || keyAtOrderIndex(lo) != key) {
        return kInvalidDocId;
    }

    // Prefer exact raw title match if multiple titles normalize to the same search key.
    for (std::size_t idx = lo; idx < n && keyAtOrderIndex(idx) == key; ++idx) {
        const DocId id = order[idx];
        if (graph_->title(id) == title) {
            return id;
        }
    }
    return order[lo];
}

std::vector<SearchMatch> DefaultSearchRanker::search(
    std::string_view query, std::size_t limit) const {
    if (graph_ == nullptr || graph_->nodeCount() == 0u || limit == 0u) {
        return {};
    }

    const std::string q = normalizeSearchKey(query);
    if (q.empty()) {
        return {};
    }

    const std::size_t n = graph_->nodeCount();
    const std::span<const DocId> order = graph_->sortedTitleOrder();
    const bool has_sorted_index = (order.size() == n && sorted_offsets_.size() == n + 1u);

    std::vector<SearchMatch> candidates;
    candidates.reserve(std::min<std::size_t>(limit * 8u, 512u));

    bool prefix_overflow = false;

    // Tier 0 (Exact) and Tier 1 (Prefix) via full O(log N) binary-search prefix index.
    if (has_sorted_index) {
        std::size_t lo = 0u;
        std::size_t hi = n;
        while (lo < hi) {
            const std::size_t mid = lo + (hi - lo) / 2u;
            if (keyAtOrderIndex(mid) < q) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }

        constexpr std::size_t kMaxPrefixScan = 4096u;
        std::size_t scanned = 0u;
        for (std::size_t idx = lo; idx < n && scanned < kMaxPrefixScan; ++idx, ++scanned) {
            const std::string_view key = keyAtOrderIndex(idx);
            if (!key.starts_with(q)) {
                break;
            }
            const DocId id = order[idx];
            const float boost = popularityBoost(graph_->meta(id));

            if (key.size() == q.size()) {
                candidates.push_back(SearchMatch{id, 2000.0f + boost, 0u});
            } else {
                const float len_pen = 0.5f * static_cast<float>(key.size() - q.size());
                candidates.push_back(SearchMatch{id, 1000.0f + boost - len_pen, 1u});
            }
        }
        prefix_overflow = (scanned == kMaxPrefixScan);
    }

    auto rankAndTrim = [&](bool needs_dedup) -> std::vector<SearchMatch> {
        if (candidates.empty()) {
            return {};
        }
        if (needs_dedup) {
            std::ranges::sort(candidates, [](const SearchMatch& a, const SearchMatch& b) noexcept {
                if (a.doc_id != b.doc_id) {
                    return a.doc_id < b.doc_id;
                }
                if (a.match_tier != b.match_tier) {
                    return a.match_tier < b.match_tier;
                }
                return a.score > b.score;
            });

            std::size_t unique_count = 0u;
            for (std::size_t i = 0u; i < candidates.size(); ++i) {
                if (unique_count == 0u ||
                    candidates[unique_count - 1u].doc_id != candidates[i].doc_id) {
                    candidates[unique_count++] = candidates[i];
                }
            }
            candidates.resize(unique_count);
        }

        std::ranges::sort(candidates, [](const SearchMatch& a, const SearchMatch& b) noexcept {
            if (a.match_tier != b.match_tier) {
                return a.match_tier < b.match_tier;
            }
            if (a.score != b.score) {
                return a.score > b.score;
            }
            return a.doc_id < b.doc_id;
        });

        if (candidates.size() > limit) {
            candidates.resize(limit);
        }
        return std::move(candidates);
    };

    const std::uint8_t q0 = static_cast<std::uint8_t>(q[0]);

    // Fast Path A: Complete exact/prefix results already fill requested limit.
    if (has_sorted_index && !prefix_overflow && candidates.size() >= limit) {
        return rankAndTrim(false);
    }

    // Fast Path B: Prefix scan overflowed 4,096 items; merge high-popularity prefix hits from top-25k.
    if (prefix_overflow) {
        for (const TopKEntry& entry : top_k_) {
            if (entry.first_char != q0) {
                continue;
            }
            const std::string_view key = topkKeyAt(entry);
            if (!key.starts_with(q)) {
                continue;
            }
            if (key.size() == q.size()) {
                candidates.push_back(SearchMatch{entry.id, 2000.0f + entry.boost, 0u});
            } else {
                const float len_pen = 0.5f * static_cast<float>(key.size() - q.size());
                candidates.push_back(SearchMatch{entry.id, 1000.0f + entry.boost - len_pen, 1u});
            }
        }
        return rankAndTrim(true);
    }

    // Split multi-word query tokens for Tier 2 token matching.
    std::vector<std::string_view> q_tokens;
    {
        std::size_t pos = 0u;
        while (pos < q.size()) {
            const std::size_t sp = q.find(' ', pos);
            const std::size_t len = (sp == std::string_view::npos) ? (q.size() - pos) : (sp - pos);
            if (len > 0u) {
                q_tokens.push_back(std::string_view{q}.substr(pos, len));
            }
            if (sp == std::string_view::npos) {
                break;
            }
            pos = sp + 1u;
        }
    }

    const std::uint32_t q_mask = charMask(q);

    // Phase 2: Tier 2 subword & multi-token matches across flat top-25k arena.
    for (const TopKEntry& entry : top_k_) {
        if ((entry.char_mask & q_mask) != q_mask) {
            continue;
        }
        const std::string_view key = topkKeyAt(entry);
        if (key.empty()) {
            continue;
        }

        if (entry.first_char == q0 && key.starts_with(q)) {
            if (!has_sorted_index) {
                if (key.size() == q.size()) {
                    candidates.push_back(SearchMatch{entry.id, 2000.0f + entry.boost, 0u});
                } else {
                    const float len_pen = 0.5f * static_cast<float>(key.size() - q.size());
                    candidates.push_back(SearchMatch{entry.id, 1000.0f + entry.boost - len_pen, 1u});
                }
            }
            continue;
        }

        if (const std::size_t sub_pos = key.find(q); sub_pos != std::string_view::npos) {
            const bool word_boundary = (sub_pos == 0u || key[sub_pos - 1u] == ' ');
            const float boundary_bonus = word_boundary ? 120.0f : 0.0f;
            const float len_pen = 0.25f * static_cast<float>(key.size() - q.size());
            candidates.push_back(
                SearchMatch{entry.id, 500.0f + boundary_bonus + entry.boost - len_pen, 2u});
            continue;
        }

        if (q_tokens.size() > 1u) {
            bool all_tokens = true;
            for (const std::string_view tok : q_tokens) {
                if (!key.contains(tok)) {
                    all_tokens = false;
                    break;
                }
            }
            if (all_tokens) {
                candidates.push_back(SearchMatch{entry.id, 450.0f + entry.boost, 2u});
            }
        }
    }

    // Fast Path C: Tier 0/1/2 already produced enough unique hits; no Tier 3 fuzzy match can outrank them.
    if (candidates.size() >= limit) {
        return rankAndTrim(!has_sorted_index);
    }

    // Phase 3: Tier 3 fuzzy Damerau-Levenshtein fallback (when higher tiers yielded < limit matches).
    const std::uint32_t max_edit_dist = (q.size() >= 5u) ? 2u : (q.size() >= 3u ? 1u : 0u);
    const bool single_token_query = (q_tokens.size() == 1u);

    if (max_edit_dist > 0u) {
        for (const TopKEntry& entry : top_k_) {
            const std::uint32_t missing_from_q =
                static_cast<std::uint32_t>(std::popcount(q_mask & ~entry.char_mask));
            if (missing_from_q > max_edit_dist) {
                continue;
            }
            if (entry.first_char == q0 && (entry.char_mask & q_mask) == q_mask) {
                const std::string_view maybe_prefix = topkKeyAt(entry);
                if (maybe_prefix.starts_with(q) || maybe_prefix.contains(q)) {
                    continue;
                }
            }

            const std::string_view key = topkKeyAt(entry);
            std::uint32_t best_dist = max_edit_dist + 1u;
            const std::size_t full_diff =
                (key.size() > q.size()) ? (key.size() - q.size()) : (q.size() - key.size());
            const std::uint32_t extra_in_k =
                static_cast<std::uint32_t>(std::popcount(entry.char_mask & ~q_mask));
            if (full_diff <= max_edit_dist && extra_in_k <= max_edit_dist) {
                best_dist = boundedOsaDistance(q, key, max_edit_dist);
            }

            if (best_dist > 1u && single_token_query && entry.has_space != 0u) {
                std::size_t wpos = 0u;
                while (wpos < key.size()) {
                    const std::size_t wsp = key.find(' ', wpos);
                    const std::size_t wlen =
                        (wsp == std::string_view::npos) ? (key.size() - wpos) : (wsp - wpos);
                    const std::string_view word = key.substr(wpos, wlen);
                    const std::size_t wdiff =
                        (word.size() > q.size()) ? (word.size() - q.size()) : (q.size() - word.size());
                    if (wdiff <= max_edit_dist) {
                        const std::uint32_t w_mask = charMask(word);
                        const std::uint32_t w_miss =
                            static_cast<std::uint32_t>(std::popcount(q_mask & ~w_mask));
                        const std::uint32_t w_extra =
                            static_cast<std::uint32_t>(std::popcount(w_mask & ~q_mask));
                        if (w_miss <= max_edit_dist && w_extra <= max_edit_dist) {
                            const std::uint32_t d = boundedOsaDistance(q, word, max_edit_dist);
                            best_dist = std::min(best_dist, d);
                        }
                    }
                    if (wsp == std::string_view::npos) {
                        break;
                    }
                    wpos = wsp + 1u;
                }
            }

            if (best_dist <= max_edit_dist) {
                const float dist_bonus =
                    static_cast<float>(max_edit_dist + 1u - best_dist) * 100.0f;
                candidates.push_back(SearchMatch{entry.id, 100.0f + dist_bonus + entry.boost, 3u});
            }
        }
    }

    return rankAndTrim(true);
}

}  // namespace wiki::core
