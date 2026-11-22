#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/title_index.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <numeric>
#include <ranges>
#include <string>
#include <vector>

namespace {

struct TestGraphFixture {
    wiki::core::CsrBuildResult csr;
    std::vector<wiki::core::NodeMeta> meta;
    std::vector<std::uint32_t> title_offsets;
    std::vector<char> title_blob;
    std::vector<wiki::core::DocId> sorted_order;

    [[nodiscard]] wiki::core::GraphWriteInput writeInput() const noexcept {
        return wiki::core::GraphWriteInput{
            .node_count = csr.node_count,
            .edge_count = csr.edge_count,
            .out_row_ptr = csr.out_row_ptr,
            .out_col_idx = csr.out_col_idx,
            .in_row_ptr = csr.in_row_ptr,
            .in_col_idx = csr.in_col_idx,
            .node_meta = meta,
            .title_offsets = title_offsets,
            .title_blob = title_blob,
            .sorted_title_order = sorted_order,
        };
    }
};

TestGraphFixture makeSampleFixture() {
    TestGraphFixture f{};
    wiki::core::CsrBuilder builder(5);
    builder.addRawEdge(0, 2);
    builder.addRawEdge(0, 1);
    builder.addRawEdge(0, 1);  // duplicate
    builder.addRawEdge(0, 0);  // self-loop
    builder.addRawEdge(1, 0);
    builder.addRawEdge(1, 3);
    builder.addRawEdge(2, 3);
    builder.addRawEdge(4, 4);  // disguised dead-end orphan self-loop
    f.csr = builder.build();

    f.meta.resize(5);
    for (wiki::core::DocId i = 0; i < 5; ++i) {
        f.meta[i].out_degree = f.csr.out_row_ptr[i + 1u] - f.csr.out_row_ptr[i];
        f.meta[i].in_degree = f.csr.in_row_ptr[i + 1u] - f.csr.in_row_ptr[i];
        if (f.csr.had_raw_links[i] != 0u) {
            f.meta[i].flags |= wiki::core::NodeFlags::kHadRawLinks;
        }
    }

    const std::array<std::string_view, 5> titles = {
        "Physics", "Atom", "Quantum", "Electron", "Void"};
    f.title_offsets.push_back(0u);
    for (const auto t : titles) {
        f.title_blob.insert(f.title_blob.end(), t.begin(), t.end());
        f.title_offsets.push_back(static_cast<std::uint32_t>(f.title_blob.size()));
    }
    f.sorted_order = wiki::core::buildSortedTitleOrder(
        5u, f.title_offsets, f.title_blob);
    return f;
}

void recomputeGraphChecksum(std::vector<std::byte>& bytes) {
    wiki::core::GraphFileHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    header.payload_fnv1a_64 = wiki::core::fnv1a64(
        std::span<const std::byte>(bytes).subspan(sizeof(wiki::core::GraphFileHeader)));
    std::memcpy(bytes.data(), &header, sizeof(header));
}

void recomputeLayoutChecksum(std::vector<std::byte>& bytes) {
    wiki::core::LayoutFileHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    header.payload_fnv1a_64 = wiki::core::fnv1a64(
        std::span<const std::byte>(bytes).subspan(sizeof(wiki::core::LayoutFileHeader)));
    std::memcpy(bytes.data(), &header, sizeof(header));
}

}  // namespace

TEST_CASE("CsrBuilder deduplicates edges, tracks raw links, and preserves transpose symmetry",
          "[core][csr]") {
    const TestGraphFixture f = makeSampleFixture();

    REQUIRE(f.csr.node_count == 5u);
    REQUIRE(f.csr.edge_count == 5u);
    REQUIRE(f.csr.had_raw_links == std::vector<std::uint8_t>{1, 1, 1, 0, 1});

    // Forward neighbors must be sorted ascending without self-loops or duplicates.
    for (wiki::core::DocId u = 0; u < f.csr.node_count; ++u) {
        const auto out_begin = f.csr.out_col_idx.begin() + f.csr.out_row_ptr[u];
        const auto out_end = f.csr.out_col_idx.begin() + f.csr.out_row_ptr[u + 1u];
        CHECK(std::is_sorted(out_begin, out_end));
        CHECK(std::adjacent_find(out_begin, out_end) == out_end);

        const auto in_begin = f.csr.in_col_idx.begin() + f.csr.in_row_ptr[u];
        const auto in_end = f.csr.in_col_idx.begin() + f.csr.in_row_ptr[u + 1u];
        CHECK(std::is_sorted(in_begin, in_end));
        CHECK(std::adjacent_find(in_begin, in_end) == in_end);
    }

    auto bytes = wiki::core::serializeGraph(f.writeInput());
    REQUIRE(bytes.has_value());
    auto view = wiki::core::validateAndBindGraph(*bytes);
    REQUIRE(view.has_value());

    const wiki::core::CsrGraph graph(*view);
    CHECK(graph.hasEdge(0, 1));
    CHECK(graph.hasEdge(0, 2));
    CHECK_FALSE(graph.hasEdge(0, 0));
    CHECK_FALSE(graph.hasEdge(3, 0));
    CHECK_FALSE(graph.hasEdge(99, 0));

    CHECK(graph.classifyEdge(0, 1) == wiki::core::EdgeDirection::Mutual);
    CHECK(graph.classifyEdge(0, 2) == wiki::core::EdgeDirection::Outgoing);
    CHECK(graph.classifyEdge(2, 0) == wiki::core::EdgeDirection::Incoming);
    CHECK(graph.classifyEdge(0, 4) == wiki::core::EdgeDirection::None);

    // Transpose symmetry across every pair (u, v).
    for (wiki::core::DocId u = 0; u < graph.nodeCount(); ++u) {
        for (wiki::core::DocId v = 0; v < graph.nodeCount(); ++v) {
            const bool in_out = std::ranges::binary_search(graph.outNeighbors(u), v);
            const bool in_in = std::ranges::binary_search(graph.inNeighbors(v), u);
            CHECK(in_out == in_in);
        }
    }
}

TEST_CASE("Binary graph codec round-trips empty and populated graphs and writes to disk",
          "[core][codec]") {
    SECTION("Empty 0-node graph") {
        wiki::core::CsrBuilder empty_builder(0u);
        const auto empty_csr = empty_builder.build();
        const std::array<std::uint32_t, 1> zero_off = {0u};
        const wiki::core::GraphWriteInput input{
            .node_count = 0u,
            .edge_count = 0u,
            .out_row_ptr = empty_csr.out_row_ptr,
            .out_col_idx = empty_csr.out_col_idx,
            .in_row_ptr = empty_csr.in_row_ptr,
            .in_col_idx = empty_csr.in_col_idx,
            .node_meta = {},
            .title_offsets = zero_off,
            .title_blob = {},
            .sorted_title_order = {},
        };
        auto bytes = wiki::core::serializeGraph(input);
        REQUIRE(bytes.has_value());
        auto view = wiki::core::validateAndBindGraph(*bytes);
        REQUIRE(view.has_value());
        CHECK(view->node_count == 0u);
        CHECK(view->edge_count == 0u);
    }

    SECTION("Populated graph and layout file write/read") {
        const TestGraphFixture f = makeSampleFixture();
        const std::filesystem::path tmp_dir =
            std::filesystem::temp_directory_path() / "wiki_codec_test_dir";
        std::filesystem::create_directories(tmp_dir);
        const std::filesystem::path graph_path = tmp_dir / "graph.bin";
        const std::filesystem::path layout_path = tmp_dir / "layout.bin";

        auto written_checksum = wiki::core::writeGraphFile(graph_path, f.writeInput());
        REQUIRE(written_checksum.has_value());

        auto bytes = wiki::core::serializeGraph(f.writeInput());
        REQUIRE(bytes.has_value());

        wiki::core::GraphFileHeader header{};
        std::memcpy(&header, bytes->data(), sizeof(header));
        CHECK(header.section_dir_offset == sizeof(wiki::core::GraphFileHeader));
        CHECK(header.payload_fnv1a_64 == *written_checksum);

        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bytes->data() + header.section_dir_offset, sizeof(dir));
        CHECK(dir.out_row_ptr.offset % 8u == 0u);
        CHECK(dir.out_col_idx.offset % 8u == 0u);
        CHECK(dir.in_row_ptr.offset % 8u == 0u);
        CHECK(dir.in_col_idx.offset % 8u == 0u);
        CHECK(dir.node_meta.offset % 8u == 0u);
        CHECK(dir.title_offsets.offset % 8u == 0u);
        CHECK(dir.title_blob.offset % 8u == 0u);
        CHECK(dir.sorted_title_order.offset % 8u == 0u);

        auto view = wiki::core::validateAndBindGraph(*bytes);
        REQUIRE(view.has_value());
        CHECK(view->title(0) == "Physics");
        CHECK(view->title(3) == "Electron");

        const std::vector<wiki::core::Vec2f> coords = {
            {0.0f, 0.0f}, {0.5f, -0.25f}, {-0.5f, 0.75f}, {1.0f, 0.0f}, {1.25f, 0.0f}};
        REQUIRE(wiki::core::writeLayoutFile(layout_path, coords, *written_checksum, 7u).has_value());
        auto lbytes = wiki::core::serializeLayout(coords, *written_checksum, 7u);
        REQUIRE(lbytes.has_value());
        auto lview = wiki::core::validateAndBindLayout(*lbytes, *written_checksum, 5u);
        REQUIRE(lview.has_value());
        CHECK(lview->algorithm_id == 7u);
        CHECK(lview->bounds_min_x == -0.5f);
        CHECK(lview->bounds_max_x == 1.25f);
        CHECK(lview->coords.size() == 5u);

        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
    }
}

TEST_CASE("validateAndBindGraph rejects all corrupt header, directory, checksum, and CSR cases",
          "[core][codec]") {
    const TestGraphFixture f = makeSampleFixture();
    auto valid_res = wiki::core::serializeGraph(f.writeInput());
    REQUIRE(valid_res.has_value());
    const std::vector<std::byte> clean = *valid_res;

    SECTION("Truncated header") {
        std::vector<std::byte> bad(clean.begin(), clean.begin() + 32);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Corrupt magic") {
        auto bad = clean;
        bad[0] = std::byte{'X'};
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Unsupported format version") {
        auto bad = clean;
        wiki::core::GraphFileHeader h{};
        std::memcpy(&h, bad.data(), sizeof(h));
        h.format_version = 99u;
        std::memcpy(bad.data(), &h, sizeof(h));
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Bad endian marker") {
        auto bad = clean;
        wiki::core::GraphFileHeader h{};
        std::memcpy(&h, bad.data(), sizeof(h));
        h.endian_marker = 0x04030201u;
        std::memcpy(bad.data(), &h, sizeof(h));
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Mismatched total_file_bytes") {
        auto bad = clean;
        wiki::core::GraphFileHeader h{};
        std::memcpy(&h, bad.data(), sizeof(h));
        h.total_file_bytes += 8u;
        std::memcpy(bad.data(), &h, sizeof(h));
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Out-of-bounds or misaligned section_dir_offset") {
        auto bad = clean;
        wiki::core::GraphFileHeader h{};
        std::memcpy(&h, bad.data(), sizeof(h));
        h.section_dir_offset = 68u;
        std::memcpy(bad.data(), &h, sizeof(h));
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Checksum mismatch from single bit flip in payload") {
        auto bad = clean;
        bad.back() ^= std::byte{0x01};
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Section overflow wrap-around attack with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        dir.title_blob.offset = std::numeric_limits<std::uint64_t>::max() - 8u;
        dir.title_blob.byte_size = 64u;
        std::memcpy(bad.data() + sizeof(wiki::core::GraphFileHeader), &dir, sizeof(dir));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Unaligned section slice with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        dir.node_meta.offset += 4u;
        std::memcpy(bad.data() + sizeof(wiki::core::GraphFileHeader), &dir, sizeof(dir));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Overlapping sections with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        dir.in_col_idx.offset = dir.out_col_idx.offset;
        std::memcpy(bad.data() + sizeof(wiki::core::GraphFileHeader), &dir, sizeof(dir));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Corrupt out_row_ptr monotonicity with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        wiki::core::EdgeOffset bad_val = 99u;
        std::memcpy(bad.data() + dir.out_row_ptr.offset + sizeof(wiki::core::EdgeOffset),
                    &bad_val, sizeof(bad_val));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Corrupt col_idx >= node_count with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        wiki::core::DocId oob = 99u;
        std::memcpy(bad.data() + dir.out_col_idx.offset, &oob, sizeof(oob));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Corrupt unsorted out_col_idx segment with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        // Vertex 0 has edges [1, 2]; swap them to [2, 1] so segment is unsorted.
        const std::array<wiki::core::DocId, 2> unsorted = {2u, 1u};
        std::memcpy(bad.data() + dir.out_col_idx.offset, unsorted.data(), sizeof(unsorted));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Corrupt title_offsets bounds with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        const std::uint32_t bad_end = 99999u;
        std::memcpy(bad.data() + dir.title_offsets.offset + 5u * sizeof(std::uint32_t),
                    &bad_end, sizeof(bad_end));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }

    SECTION("Corrupt sorted_title_order DocId >= node_count with valid checksum") {
        auto bad = clean;
        wiki::core::GraphSectionDirectory dir{};
        std::memcpy(&dir, bad.data() + sizeof(wiki::core::GraphFileHeader), sizeof(dir));
        const wiki::core::DocId bad_id = 50u;
        std::memcpy(bad.data() + dir.sorted_title_order.offset, &bad_id, sizeof(bad_id));
        recomputeGraphChecksum(bad);
        CHECK_FALSE(wiki::core::validateAndBindGraph(bad).has_value());
    }
}

TEST_CASE("validateAndBindLayout rejects corrupt layout headers, checksums, and non-finite coords",
          "[core][codec]") {
    const std::vector<wiki::core::Vec2f> coords = {{0.0f, 0.0f}, {1.0f, -1.0f}};
    constexpr std::uint64_t kChecksum = 0x123456789abcdef0ULL;

    SECTION("serializeLayout rejects NaN and Inf") {
        const std::vector<wiki::core::Vec2f> nan_coords = {
            {std::numeric_limits<float>::quiet_NaN(), 0.0f}};
        CHECK_FALSE(wiki::core::serializeLayout(nan_coords, kChecksum).has_value());

        const std::vector<wiki::core::Vec2f> inf_coords = {
            {0.0f, std::numeric_limits<float>::infinity()}};
        CHECK_FALSE(wiki::core::serializeLayout(inf_coords, kChecksum).has_value());
    }

    auto valid_bytes = wiki::core::serializeLayout(coords, kChecksum, 1u);
    REQUIRE(valid_bytes.has_value());
    const std::vector<std::byte> clean = *valid_bytes;

    SECTION("Rejects bad magic, version, endian, checksum, node_count, size") {
        auto bad_magic = clean;
        bad_magic[0] = std::byte{'Z'};
        CHECK_FALSE(wiki::core::validateAndBindLayout(bad_magic, kChecksum, 2u).has_value());

        CHECK_FALSE(wiki::core::validateAndBindLayout(clean, kChecksum + 1u, 2u).has_value());
        CHECK_FALSE(wiki::core::validateAndBindLayout(clean, kChecksum, 3u).has_value());

        auto truncated = clean;
        truncated.pop_back();
        CHECK_FALSE(wiki::core::validateAndBindLayout(truncated, kChecksum, 2u).has_value());

        auto flipped = clean;
        flipped.back() ^= std::byte{0x40};
        CHECK_FALSE(wiki::core::validateAndBindLayout(flipped, kChecksum, 2u).has_value());
    }

    SECTION("Rejects injected NaN inside payload even when checksum matches") {
        auto injected = clean;
        const float nan_val = std::numeric_limits<float>::quiet_NaN();
        std::memcpy(injected.data() + sizeof(wiki::core::LayoutFileHeader), &nan_val, sizeof(float));
        recomputeLayoutChecksum(injected);
        CHECK_FALSE(wiki::core::validateAndBindLayout(injected, kChecksum, 2u).has_value());
    }
}
