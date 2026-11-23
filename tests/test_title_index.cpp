#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/title_index.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct TitleGraphFixture {
    wiki::core::CsrBuildResult csr;
    std::vector<wiki::core::NodeMeta> meta;
    std::vector<std::uint32_t> title_offsets;
    std::vector<char> title_blob;
    std::vector<wiki::core::DocId> sorted_order;
    std::vector<std::byte> bytes;
    wiki::core::GraphView view{};
    wiki::core::CsrGraph graph{};
};

TitleGraphFixture buildTitleFixture(
    const std::vector<std::string>& titles,
    const std::vector<std::uint32_t>& in_degrees) {
    TitleGraphFixture f{};
    const auto n = static_cast<std::uint32_t>(titles.size());
    wiki::core::CsrBuilder builder(n);
    f.csr = builder.build();

    f.meta.resize(n);
    f.title_offsets.push_back(0u);
    for (std::uint32_t i = 0u; i < n; ++i) {
        f.meta[i].in_degree = in_degrees[i];
        f.meta[i].pagerank_score = static_cast<float>(in_degrees[i]) * 1e-4f;
        f.title_blob.insert(f.title_blob.end(), titles[i].begin(), titles[i].end());
        f.title_offsets.push_back(static_cast<std::uint32_t>(f.title_blob.size()));
    }
    f.sorted_order = wiki::core::buildSortedTitleOrder(n, f.title_offsets, f.title_blob);

    const wiki::core::GraphWriteInput input{
        .node_count = n,
        .edge_count = 0u,
        .out_row_ptr = f.csr.out_row_ptr,
        .out_col_idx = f.csr.out_col_idx,
        .in_row_ptr = f.csr.in_row_ptr,
        .in_col_idx = f.csr.in_col_idx,
        .node_meta = f.meta,
        .title_offsets = f.title_offsets,
        .title_blob = f.title_blob,
        .sorted_title_order = f.sorted_order,
    };
    auto ser = wiki::core::serializeGraph(input);
    REQUIRE(ser.has_value());
    f.bytes = std::move(*ser);
    auto v = wiki::core::validateAndBindGraph(f.bytes);
    REQUIRE(v.has_value());
    f.view = *v;
    f.graph = wiki::core::CsrGraph(f.view);
    return f;
}

}  // namespace

TEST_CASE("MediaWiki title normalization and search key rules", "[core][title]") {
    CHECK(wiki::core::normalizeMediaWikiTitle("albert_einstein#Awards_and_honors") ==
          "Albert einstein");
    CHECK(wiki::core::normalizeMediaWikiTitle("  __physics__  ") == "Physics");
    CHECK(wiki::core::normalizeMediaWikiTitle("2nd__century_BC#Events") == "2nd century BC");
    CHECK(wiki::core::normalizeMediaWikiTitle("iPhone#History") == "IPhone");
    CHECK(wiki::core::normalizeMediaWikiTitle("#OnlyFragment").empty());

    CHECK(wiki::core::normalizeSearchKey("  New_York-City  ") == "new york city");
    CHECK(wiki::core::normalizeSearchKey("Theory of General Relativity") ==
          "theory of general relativity");
    CHECK(wiki::core::normalizeSearchKey("C++") == "c++");
}

TEST_CASE("DefaultSearchRanker ranks exact, prefix, subword, and Damerau-Levenshtein<=2 tiers",
          "[core][title]") {
    const std::vector<std::string> titles = {
        "Physics",                       // 0
        "Physical chemistry",            // 1
        "Quantum physics",               // 2
        "Albert Einstein",               // 3
        "Theory of general relativity",  // 4
        "Algorithm",                     // 5
        "Wikipedia",                     // 6
        "Physics (Aristotle)",           // 7
    };
    const std::vector<std::uint32_t> degs = {500u, 80u, 220u, 900u, 300u, 400u, 1000u, 20u};
    const auto fixture = buildTitleFixture(titles, degs);
    const wiki::core::DefaultSearchRanker ranker(fixture.graph);

    CHECK(ranker.memoryUsageBytes() > 0u);
    CHECK(ranker.findExactTitle("physics") == 0u);
    CHECK(ranker.findExactTitle("Albert_Einstein") == 3u);
    CHECK(ranker.findExactTitle("Nonexistent Page") == wiki::core::kInvalidDocId);

    SECTION("Exact and prefix tiers rank ahead of subword") {
        const auto matches = ranker.search("physics", 10u);
        REQUIRE(matches.size() >= 3u);
        CHECK(matches[0].doc_id == 0u);
        CHECK(matches[0].match_tier == 0u);  // Exact
        CHECK(matches[1].doc_id == 7u);
        CHECK(matches[1].match_tier == 1u);  // Prefix: "Physics (Aristotle)"
        CHECK(matches[2].doc_id == 2u);
        CHECK(matches[2].match_tier == 2u);  // Subword: "Quantum physics"
    }

    SECTION("Prefix tie-breaking prefers higher in_degree") {
        const auto matches = ranker.search("phys", 10u);
        REQUIRE(matches.size() >= 3u);
        CHECK(matches[0].doc_id == 0u);  // in_degree 500
        CHECK(matches[1].doc_id == 1u);  // in_degree 80
        CHECK(matches[2].doc_id == 7u);  // in_degree 20
    }

    SECTION("Multi-token subword matching") {
        const auto matches = ranker.search("general relativity", 5u);
        REQUIRE_FALSE(matches.empty());
        CHECK(matches[0].doc_id == 4u);
        CHECK(matches[0].match_tier == 2u);
    }

    SECTION("Damerau-Levenshtein <= 2 fuzzy matching handles transpositions and typos") {
        // Adjacent transposition distance 1: "phsyics" -> "physics"
        const auto m1 = ranker.search("phsyics", 5u);
        REQUIRE_FALSE(m1.empty());
        CHECK(m1[0].doc_id == 0u);
        CHECK(m1[0].match_tier == 3u);

        // Deletion distance 1: "algrithm" -> "algorithm"
        const auto m2 = ranker.search("algrithm", 5u);
        REQUIRE_FALSE(m2.empty());
        CHECK(m2[0].doc_id == 5u);
        CHECK(m2[0].match_tier == 3u);

        // Deletion + transposition distance 2: "wkipdeia" -> "wikipedia"
        const auto m3 = ranker.search("wkipdeia", 5u);
        REQUIRE_FALSE(m3.empty());
        CHECK(m3[0].doc_id == 6u);
        CHECK(m3[0].match_tier == 3u);

        // Distance 3 ("wkpdeia" vs "wikipedia": 2 deletions + 1 transposition) must NOT match
        CHECK(ranker.search("wkpdeia", 5u).empty());

        // Token-level fuzzy match inside multi-word title: "einstien" -> "Albert Einstein"
        const auto m4 = ranker.search("einstien", 5u);
        REQUIRE_FALSE(m4.empty());
        CHECK(m4[0].doc_id == 3u);
        CHECK(m4[0].match_tier == 3u);

        // Distance >= 3 must NOT match "wikipedia"
        const auto m5 = ranker.search("wxyzabcd", 5u);
        CHECK(m5.empty());
    }
}

TEST_CASE("DefaultSearchRanker serves 30k-title queries well under 2ms with top-25k pre-index",
          "[core][title][perf]") {
    constexpr std::uint32_t kCount = 30000u;
    std::vector<std::string> titles;
    std::vector<std::uint32_t> degs;
    titles.reserve(kCount);
    degs.reserve(kCount);

    for (std::uint32_t i = 0u; i < kCount; ++i) {
        if (i == 100u) {
            titles.push_back("Thermodynamics");
            degs.push_back(8000u);
        } else if (i == 29999u) {
            // Low-degree tail title outside top-25k; must still be found via full prefix index!
            titles.push_back("Zirconium hydride");
            degs.push_back(1u);
        } else {
            titles.push_back("Topic_" + std::to_string(i) + "_article");
            degs.push_back((i % 500u) + 5u);
        }
    }

    const auto fixture = buildTitleFixture(titles, degs);
    const wiki::core::DefaultSearchRanker ranker(fixture.graph);

    CHECK(ranker.findExactTitle("Zirconium hydride") == 29999u);
    const auto tail_prefix = ranker.search("zirconium hyd", 5u);
    REQUIRE_FALSE(tail_prefix.empty());
    CHECK(tail_prefix[0].doc_id == 29999u);
    CHECK(tail_prefix[0].match_tier == 1u);

    // Measure 20 iterations of fuzzy + subword + prefix queries; average must be well under 2ms.
    const auto t0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 20; ++iter) {
        const auto res = ranker.search("thermodnamics", 10u);
        REQUIRE_FALSE(res.empty());
        REQUIRE(res[0].doc_id == 100u);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double avg_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count() / 20.0;
    INFO("Average fuzzy search time across 30k articles: " << avg_ms << " ms");
    CHECK(avg_ms < 2.0);
}
