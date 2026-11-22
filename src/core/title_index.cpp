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

[[nodiscard]] std::pair<DocId, std::string_view> unpackTopKEntry(
    std::string_view packed) noexcept {
    DocId id = kInvalidDocId;
    if (packed.size() < sizeof(DocId)) {
        return {id, {}};
    }
    std::memcpy(&id, packed.data(), sizeof(DocId));
    return {id, packed.substr(sizeof(DocId))};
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

    const std::size_t top_k = std::min(n, kTopKPreindexLimit);
    sorted_keys_.reserve((has_order ? n : 0u) + top_k);

    if (has_order) {
        for (std::size_t i = 0u; i < n; ++i) {
            sorted_keys_.push_back(normalizeSearchKey(graph.title(order[i])));
        }
    }

    // Build top-25k pre-index sorted by in_degree desc, pagerank desc, doc_id asc
    // so subword and Damerau-Levenshtein<=2 scans remain strictly sub-2ms at full scale.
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

    if (top_k < n) {
        std::ranges::partial_sort(
            ranked_docs.begin(),
            ranked_docs.begin() + static_cast<std::ptrdiff_t>(top_k),
            ranked_docs.end(),
            pop_cmp);
    } else {
        std::ranges::sort(ranked_docs, pop_cmp);
    }

    for (std::size_t i = 0u; i < top_k; ++i) {
        const DocId id = ranked_docs[i];
        const std::string key = normalizeSearchKey(graph.title(id));
        std::string packed;
        packed.resize(sizeof(DocId) + key.size());
        std::memcpy(packed.data(), &id, sizeof(DocId));
        if (!key.empty()) {
            std::memcpy(packed.data() + sizeof(DocId), key.data(), key.size());
        }
        sorted_keys_.push_back(std::move(packed));
    }
}

std::string_view DefaultSearchRanker::keyAtOrderIndex(std::size_t order_idx) const noexcept {
    if (graph_ == nullptr || order_idx >= graph_->nodeCount() ||
        order_idx >= sorted_keys_.size()) {
        return {};
    }
    return sorted_keys_[order_idx];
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
    if (order.size() != n || sorted_keys_.size() < n) {
        return kInvalidDocId;
    }

    const auto begin = sorted_keys_.begin();
    const auto end = begin + static_cast<std::ptrdiff_t>(n);
    const auto it = std::lower_bound(begin, end, key);
    if (it == end || *it != key) {
        return kInvalidDocId;
    }

    // Prefer exact raw title match if multiple titles normalize to the same search key.
    const std::size_t first_idx = static_cast<std::size_t>(std::distance(begin, it));
    for (std::size_t idx = first_idx; idx < n && sorted_keys_[idx] == key; ++idx) {
        const DocId id = order[idx];
        if (graph_->title(id) == title) {
            return id;
        }
    }
    return order[first_idx];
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
    const bool has_sorted_index = (order.size() == n && sorted_keys_.size() >= n);
    const std::size_t top_k_offset = has_sorted_index ? n : 0u;

    std::vector<SearchMatch> candidates;
    candidates.reserve(std::min<std::size_t>(limit * 8u, 512u));

    // Tier 0 (Exact) and Tier 1 (Prefix) via full O(log N) binary-search prefix index.
    if (has_sorted_index) {
        const auto begin = sorted_keys_.begin();
        const auto end = begin + static_cast<std::ptrdiff_t>(n);
        const auto start_it = std::lower_bound(begin, end, q);
        const std::size_t start_idx =
            static_cast<std::size_t>(std::distance(begin, start_it));

        constexpr std::size_t kMaxPrefixScan = 4096u;
        std::size_t scanned = 0u;
        for (std::size_t idx = start_idx; idx < n && scanned < kMaxPrefixScan; ++idx, ++scanned) {
            const std::string_view key = sorted_keys_[idx];
            if (!key.starts_with(q)) {
                break;
            }
            const DocId id = order[idx];
            const NodeMeta& m = graph_->meta(id);
            const float boost = popularityBoost(m);

            if (key.size() == q.size()) {
                candidates.push_back(SearchMatch{id, 2000.0f + boost, 0u});
            } else {
                const float len_pen = 0.5f * static_cast<float>(key.size() - q.size());
                candidates.push_back(SearchMatch{id, 1000.0f + boost - len_pen, 1u});
            }
        }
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
    const std::uint32_t max_edit_dist = (q.size() >= 3u) ? 2u : (q.size() == 2u ? 1u : 0u);
    const bool single_token_query = (q_tokens.size() == 1u);

    // Scan top-25k popularity pre-index for prefix overflow, subword/token, and fuzzy matches.
    for (std::size_t idx = top_k_offset; idx < sorted_keys_.size(); ++idx) {
        const auto [id, key] = unpackTopKEntry(sorted_keys_[idx]);
        if (id >= n || key.empty()) {
            continue;
        }

        const NodeMeta& m = graph_->meta(id);
        const float boost = popularityBoost(m);

        if (key == q) {
            candidates.push_back(SearchMatch{id, 2000.0f + boost, 0u});
            continue;
        }
        if (key.starts_with(q)) {
            const float len_pen = 0.5f * static_cast<float>(key.size() - q.size());
            candidates.push_back(SearchMatch{id, 1000.0f + boost - len_pen, 1u});
            continue;
        }

        // Tier 2: subword / multi-token match.
        if (const std::size_t sub_pos = key.find(q); sub_pos != std::string_view::npos) {
            const bool word_boundary = (sub_pos == 0u || key[sub_pos - 1u] == ' ');
            const float boundary_bonus = word_boundary ? 120.0f : 0.0f;
            const float len_pen = 0.25f * static_cast<float>(key.size() - q.size());
            candidates.push_back(
                SearchMatch{id, 500.0f + boundary_bonus + boost - len_pen, 2u});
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
                candidates.push_back(SearchMatch{id, 450.0f + boost, 2u});
                continue;
            }
        }

        // Tier 3: fuzzy Damerau-Levenshtein <= 2 with fast bitmask prefilter.
        if (max_edit_dist > 0u) {
            const std::uint32_t k_mask = charMask(key);
            const std::uint32_t missing_from_q =
                static_cast<std::uint32_t>(std::popcount(q_mask & ~k_mask));
            if (missing_from_q > max_edit_dist) {
                continue;
            }

            std::uint32_t best_dist = max_edit_dist + 1u;
            const std::size_t full_diff =
                (key.size() > q.size()) ? (key.size() - q.size()) : (q.size() - key.size());
            const std::uint32_t extra_in_k =
                static_cast<std::uint32_t>(std::popcount(k_mask & ~q_mask));
            if (full_diff <= max_edit_dist && extra_in_k <= max_edit_dist) {
                best_dist = boundedOsaDistance(q, key, max_edit_dist);
            }

            if (best_dist > 1u && single_token_query && key.contains(' ')) {
                std::size_t wpos = 0u;
                while (wpos < key.size()) {
                    const std::size_t wsp = key.find(' ', wpos);
                    const std::size_t wlen =
                        (wsp == std::string_view::npos) ? (key.size() - wpos) : (wsp - wpos);
                    const std::string_view word = key.substr(wpos, wlen);
                    const std::size_t wdiff =
                        (word.size() > q.size()) ? (word.size() - q.size()) : (q.size() - word.size());
                    if (wdiff <= max_edit_dist) {
                        const std::uint32_t d = boundedOsaDistance(q, word, max_edit_dist);
                        best_dist = std::min(best_dist, d);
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
                candidates.push_back(SearchMatch{id, 100.0f + dist_bonus + boost, 3u});
            }
        }
    }

    if (candidates.empty()) {
        return {};
    }

    // Deduplicate by doc_id keeping the highest-priority tier (lowest match_tier) and score.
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
        if (unique_count == 0u || candidates[unique_count - 1u].doc_id != candidates[i].doc_id) {
            candidates[unique_count++] = candidates[i];
        }
    }
    candidates.resize(unique_count);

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
    return candidates;
}

}  // namespace wiki::core
