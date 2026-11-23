#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        static std::atomic<std::uint64_t> counter{0};
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
        path_ = std::filesystem::temp_directory_path() /
                (std::string(prefix) + "_" + std::to_string(tick) + "_" + std::to_string(id));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

struct MiniGraphFixture {
    wiki::core::CsrBuildResult csr;
    std::vector<wiki::core::NodeMeta> metas;
    std::vector<std::uint32_t> title_offsets;
    std::vector<char> title_blob;
    std::vector<wiki::core::DocId> sorted_title_order;
    std::vector<wiki::core::Vec2f> coords;
};

MiniGraphFixture makeMiniGraphFixture() {
    MiniGraphFixture f;
    constexpr std::uint32_t kNodes = 4;

    wiki::core::CsrBuilder builder(kNodes);
    builder.addRawEdge(0, 1);
    builder.addRawEdge(0, 2);
    builder.addRawEdge(1, 2);
    builder.addRawEdge(1, 3);
    builder.addRawEdge(2, 0);
    builder.addRawEdge(2, 2);  // Self-loop must be pruned by CsrBuilder.
    f.csr = builder.build();

    f.metas.resize(kNodes);
    for (std::uint32_t u = 0; u < kNodes; ++u) {
        f.metas[u].out_degree = f.csr.out_row_ptr[u + 1] - f.csr.out_row_ptr[u];
        f.metas[u].in_degree = f.csr.in_row_ptr[u + 1] - f.csr.in_row_ptr[u];
        f.metas[u].pagerank_score = 0.25f;
        f.metas[u].primary_category_id = static_cast<std::uint8_t>(u + 1);
    }
    f.metas[3].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::DeadEnd);

    const std::vector<std::string> titles = {"Alpha", "Beta", "Gamma", "Delta"};
    f.title_offsets.push_back(0);
    for (const auto& t : titles) {
        f.title_blob.insert(f.title_blob.end(), t.begin(), t.end());
        f.title_offsets.push_back(static_cast<std::uint32_t>(f.title_blob.size()));
    }
    // Lexicographical order: Alpha(0), Beta(1), Delta(3), Gamma(2)
    f.sorted_title_order = {0, 1, 3, 2};

    f.coords = {
        {1.5f, -2.5f},
        {4.0f, 8.25f},
        {-3.5f, 0.75f},
        {0.0f, 12.0f},
    };
    return f;
}

std::uint64_t writeValidArtifacts(const std::filesystem::path& dir, const MiniGraphFixture& f) {
    wiki::core::GraphWriteInput input;
    input.node_count = f.csr.node_count;
    input.edge_count = f.csr.edge_count;
    input.out_row_ptr = f.csr.out_row_ptr;
    input.out_col_idx = f.csr.out_col_idx;
    input.in_row_ptr = f.csr.in_row_ptr;
    input.in_col_idx = f.csr.in_col_idx;
    input.node_meta = f.metas;
    input.title_offsets = f.title_offsets;
    input.title_blob = f.title_blob;
    input.sorted_title_order = f.sorted_title_order;

    const auto checksum = wiki::core::writeGraphFile(dir / "graph.bin", input);
    REQUIRE(checksum.has_value());

    const auto layout_res =
        wiki::core::writeLayoutFile(dir / "layout.bin", f.coords, *checksum, 1u);
    REQUIRE(layout_res.has_value());
    return *checksum;
}

}  // namespace

TEST_CASE("MappedGraphStore loads, exposes, moves, and unloads valid binaries", "[storage]") {
    ScopedTempDir tmp("wiki_mapped_ok");
    const auto fixture = makeMiniGraphFixture();
    const std::uint64_t expected_checksum = writeValidArtifacts(tmp.path(), fixture);

    wiki::storage::MappedGraphStore store;
    REQUIRE_FALSE(store.isLoaded());
    REQUIRE(store.graphChecksum() == 0);

    const auto loaded = store.load(tmp.path());
    REQUIRE(loaded.has_value());
    REQUIRE(store.isLoaded());
    REQUIRE(store.graphChecksum() == expected_checksum);

    const auto& g = store.graph();
    REQUIRE(g.nodeCount() == 4);
    REQUIRE(g.edgeCount() == 5);
    CHECK(g.title(0) == "Alpha");
    CHECK(g.title(1) == "Beta");
    CHECK(g.title(2) == "Gamma");
    CHECK(g.title(3) == "Delta");

    const auto out0 = g.outNeighbors(0);
    REQUIRE(out0.size() == 2);
    CHECK(out0[0] == 1);
    CHECK(out0[1] == 2);

    const auto in2 = g.inNeighbors(2);
    REQUIRE(in2.size() == 2);
    CHECK(in2[0] == 0);
    CHECK(in2[1] == 1);

    CHECK(g.classifyEdge(0, 1) == wiki::core::EdgeDirection::Outgoing);
    CHECK(g.classifyEdge(1, 0) == wiki::core::EdgeDirection::Incoming);
    CHECK(g.classifyEdge(0, 2) == wiki::core::EdgeDirection::Mutual);
    CHECK(g.classifyEdge(0, 3) == wiki::core::EdgeDirection::None);

    const auto& l = store.layout();
    REQUIRE(l.node_count == 4);
    REQUIRE(l.coords.size() == 4);
    CHECK_THAT(l.coords[0].x, Catch::Matchers::WithinRel(1.5f));
    CHECK_THAT(l.coords[0].y, Catch::Matchers::WithinRel(-2.5f));
    CHECK_THAT(l.coords[3].y, Catch::Matchers::WithinRel(12.0f));

    wiki::storage::MappedGraphStore moved_store = std::move(store);
    CHECK_FALSE(store.isLoaded());
    CHECK(store.graphChecksum() == 0);
    CHECK(store.graph().nodeCount() == 0);
    REQUIRE(moved_store.isLoaded());
    CHECK(moved_store.graphChecksum() == expected_checksum);
    CHECK(moved_store.graph().title(2) == "Gamma");

    moved_store.unload();
    CHECK_FALSE(moved_store.isLoaded());
    CHECK(moved_store.graphChecksum() == 0);
    CHECK(moved_store.graph().nodeCount() == 0);
    CHECK(moved_store.layout().coords.empty());
}

TEST_CASE("MappedGraphStore rejects missing, corrupted, or mismatched files", "[storage]") {
    ScopedTempDir tmp("wiki_mapped_bad");
    wiki::storage::MappedGraphStore store;

    SECTION("Missing directory fails cleanly") {
        const auto res = store.load(tmp.path() / "does_not_exist");
        CHECK_FALSE(res.has_value());
        CHECK_FALSE(store.isLoaded());
    }

    SECTION("Missing layout.bin fails cleanly") {
        const auto fixture = makeMiniGraphFixture();
        writeValidArtifacts(tmp.path(), fixture);
        std::filesystem::remove(tmp.path() / "layout.bin");

        const auto res = store.load(tmp.path());
        CHECK_FALSE(res.has_value());
        CHECK_FALSE(store.isLoaded());
    }

    SECTION("Corrupted graph.bin checksum fails cleanly") {
        const auto fixture = makeMiniGraphFixture();
        writeValidArtifacts(tmp.path(), fixture);

        const std::filesystem::path graph_path = tmp.path() / "graph.bin";
        const auto sz = std::filesystem::file_size(graph_path);
        REQUIRE(sz > 64);
        std::fstream fs(graph_path, std::ios::in | std::ios::out | std::ios::binary);
        REQUIRE(fs.is_open());
        fs.seekg(static_cast<std::streamoff>(sz - 1));
        char byte = 0;
        fs.get(byte);
        byte = static_cast<char>(byte ^ 0x5A);
        fs.seekp(static_cast<std::streamoff>(sz - 1));
        fs.put(byte);
        fs.close();

        const auto res = store.load(tmp.path());
        CHECK_FALSE(res.has_value());
        CHECK_FALSE(store.isLoaded());
    }

    SECTION("Layout checksum mismatch fails cleanly") {
        const auto fixture = makeMiniGraphFixture();
        const std::uint64_t checksum = writeValidArtifacts(tmp.path(), fixture);
        const auto overwrite =
            wiki::core::writeLayoutFile(tmp.path() / "layout.bin", fixture.coords, checksum ^ 1u);
        REQUIRE(overwrite.has_value());

        const auto res = store.load(tmp.path());
        CHECK_FALSE(res.has_value());
        CHECK_FALSE(store.isLoaded());
    }
}

TEST_CASE("ArticleDatabase handles batch writes, metadata, categories, and FTS5 queries", "[storage]") {
    ScopedTempDir tmp("wiki_db");
    const std::filesystem::path db_path = tmp.path() / "articles.db";

    {
        wiki::storage::ArticleDatabase writer;
        REQUIRE_FALSE(writer.isOpen());
        REQUIRE(writer.createAndOpen(db_path).has_value());
        REQUIRE(writer.isOpen());

        REQUIRE(writer.setMetadata("corpus", "simplewiki-test").has_value());
        REQUIRE(writer.setMetadata("article_count", "4").has_value());
        REQUIRE(writer.beginTransaction().has_value());

        const std::vector<std::string> cats0 = {"Programming languages", "Technology"};
        const std::vector<std::string> cats1 = {"Culture", "Food"};
        const std::vector<std::string> cats2 = {"Physics", "Technology"};
        const std::vector<std::string> cats3 = {};

        REQUIRE(writer.insertArticle({
            .doc_id = 0,
            .title = "C++",
            .html_body = "<h1>C++</h1><p>C++ is a systems programming language.</p>",
            .plain_text = "C++ is a systems programming language created by Bjarne Stroustrup.",
            .toc_json = R"([{"level":1,"title":"Overview"}])",
            .categories_json = R"(["Programming languages","Technology"])",
            .raw_categories = cats0,
        }).has_value());

        REQUIRE(writer.insertArticle({
            .doc_id = 1,
            .title = "Café",
            .html_body = "<h1>Café</h1><p>Espresso and pastries.</p>",
            .plain_text = "A café serves coffee and espresso in social neighborhood spaces.",
            .toc_json = "[]",
            .categories_json = R"(["Culture","Food"])",
            .raw_categories = cats1,
        }).has_value());

        REQUIRE(writer.insertArticle({
            .doc_id = 2,
            .title = "Quantum Mechanics",
            .html_body = "<h1>Quantum Mechanics</h1><p>Wave functions and C++ tools.</p>",
            .plain_text = "Quantum mechanics models atomic physics using wave functions and C++ simulations.",
            .toc_json = R"([{"level":1,"title":"History"}])",
            .categories_json = R"(["Physics","Technology"])",
            .raw_categories = cats2,
        }).has_value());

        REQUIRE(writer.insertArticle({
            .doc_id = 3,
            .title = "Minimal Stub",
            .html_body = {},
            .plain_text = {},
            .toc_json = {},
            .categories_json = {},
            .raw_categories = cats3,
        }).has_value());

        REQUIRE(writer.commitTransaction().has_value());
        REQUIRE(writer.writeTopCategories().has_value());
        REQUIRE(writer.rebuildFtsIndex().has_value());
        writer.close();
        REQUIRE_FALSE(writer.isOpen());
        CHECK_FALSE(std::filesystem::exists(std::filesystem::path(db_path).concat("-wal")));
        CHECK_FALSE(std::filesystem::exists(std::filesystem::path(db_path).concat("-shm")));
    }

    wiki::storage::ArticleDatabase reader;
    REQUIRE(reader.openReadOnly(db_path).has_value());
    REQUIRE(reader.isOpen());

    const auto meta_corpus = reader.readMetadata("corpus");
    REQUIRE(meta_corpus.has_value());
    CHECK(*meta_corpus == "simplewiki-test");
    CHECK_FALSE(reader.readMetadata("nonexistent_key").has_value());

    const auto art0 = reader.fetchArticle(0);
    REQUIRE(art0.has_value());
    CHECK(art0->doc_id == 0);
    CHECK(art0->title == "C++");
    CHECK(art0->html_body.contains("systems programming"));
    CHECK(art0->toc_json.contains("Overview"));

    const auto art3 = reader.fetchArticle(3);
    REQUIRE(art3.has_value());
    CHECK(art3->title == "Minimal Stub");
    CHECK(art3->html_body.empty());
    CHECK_FALSE(reader.fetchArticle(999).has_value());

    const auto top_cats = reader.listTopCategories(10);
    REQUIRE(top_cats.has_value());
    REQUIRE_FALSE(top_cats->empty());
    CHECK(top_cats->front().name == "Technology");
    CHECK(top_cats->front().article_count == 2);

    const auto tech_docs = reader.findArticlesByCategory("Technology");
    REQUIRE(tech_docs.has_value());
    REQUIRE(tech_docs->size() == 2);
    CHECK((*tech_docs)[0] == 0);
    CHECK((*tech_docs)[1] == 2);

    // Title weight (5.0) should rank "C++" (doc 0) ahead of body mention in doc 2.
    const auto cpp_hits = reader.searchFullText("C++", 10);
    REQUIRE(cpp_hits.has_value());
    REQUIRE(cpp_hits->size() == 2);
    CHECK((*cpp_hits)[0].doc_id == 0);
    CHECK((*cpp_hits)[0].bm25_score <= (*cpp_hits)[1].bm25_score);
    CHECK_FALSE((*cpp_hits)[0].snippet.empty());

    // Diacritic removal should match "Café" from ASCII "cafe".
    const auto cafe_hits = reader.searchFullText("cafe", 10);
    REQUIRE(cafe_hits.has_value());
    REQUIRE(cafe_hits->size() == 1);
    CHECK((*cafe_hits)[0].doc_id == 1);

    // Unsafe FTS5 punctuation / boolean operators / unbalanced quotes must never fail.
    const char* tricky_queries[] = {
        "",
        "   ",
        "+++",
        "---",
        "***",
        "\"unterminated quote",
        "(quantum OR NOT physics)",
        "title:quantum NEAR/2 mechanics",
        "C++ (programming)",
        "coffee — espresso",
        "—",
    };
    for (const char* q : tricky_queries) {
        const auto res = reader.searchFullText(q, 10);
        INFO("Tricky query: " << q);
        REQUIRE(res.has_value());
    }

    const auto coffee_dash = reader.searchFullText("coffee — espresso", 10);
    REQUIRE(coffee_dash.has_value());
    CHECK(coffee_dash->size() == 1);
    CHECK((*coffee_dash)[0].doc_id == 1);

    // Read-only connection must reject mutations.
    CHECK_FALSE(reader.setMetadata("x", "y").has_value());
    CHECK_FALSE(reader.beginTransaction().has_value());
    CHECK_FALSE(reader.rebuildFtsIndex().has_value());
}

TEST_CASE("ArticleDatabase rejects missing or corrupt database files", "[storage]") {
    ScopedTempDir tmp("wiki_db_bad");
    wiki::storage::ArticleDatabase db;

    CHECK_FALSE(db.openReadOnly(tmp.path() / "missing.db").has_value());
    CHECK_FALSE(db.isOpen());

    const std::filesystem::path corrupt = tmp.path() / "corrupt.db";
    {
        std::ofstream out(corrupt, std::ios::binary);
        out << "not a sqlite database file at all";
    }
    CHECK_FALSE(db.openReadOnly(corrupt).has_value());
    CHECK_FALSE(db.isOpen());
}
