#include "core/binary_codec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace wiki::core {

namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::size_t kSectionAlign = 8u;

[[nodiscard]] constexpr FileOffset alignUp8(FileOffset value) noexcept {
    constexpr FileOffset kMask = static_cast<FileOffset>(kSectionAlign - 1u);
    return (value + kMask) & ~kMask;
}

template <typename T>
[[nodiscard]] std::expected<std::span<const T>, std::string> bindTypedSpan(
    std::span<const std::byte> bytes,
    FileOffset offset,
    std::size_t element_count,
    std::string_view section_name) {
    if (element_count == 0u) {
        return std::span<const T>{};
    }
    const std::byte* ptr = bytes.data() + offset;
    if (reinterpret_cast<std::uintptr_t>(ptr) % alignof(T) != 0u) {
        return std::unexpected(
            std::string("Misaligned memory address for section: ") + std::string(section_name));
    }
    return std::span<const T>{reinterpret_cast<const T*>(ptr), element_count};
}

[[nodiscard]] std::expected<void, std::string> validateCsrAndMetaInvariants(
    std::uint32_t node_count,
    std::uint32_t edge_count,
    std::span<const EdgeOffset> out_row_ptr,
    std::span<const DocId> out_col_idx,
    std::span<const EdgeOffset> in_row_ptr,
    std::span<const DocId> in_col_idx,
    std::span<const NodeMeta> node_meta,
    std::span<const std::uint32_t> title_offsets,
    std::span<const char> title_blob,
    std::span<const DocId> sorted_title_order) {
    const std::size_t n = static_cast<std::size_t>(node_count);
    const std::size_t m = static_cast<std::size_t>(edge_count);

    if (out_row_ptr.size() != n + 1u || in_row_ptr.size() != n + 1u) {
        return std::unexpected("CSR row_ptr length does not match node_count + 1");
    }
    if (out_col_idx.size() != m || in_col_idx.size() != m) {
        return std::unexpected("CSR col_idx length does not match edge_count");
    }
    if (node_meta.size() != n) {
        return std::unexpected("node_meta length does not match node_count");
    }
    if (title_offsets.size() != n + 1u) {
        return std::unexpected("title_offsets length does not match node_count + 1");
    }
    if (sorted_title_order.size() != n) {
        return std::unexpected("sorted_title_order length does not match node_count");
    }

    auto checkCsr = [&](std::span<const EdgeOffset> row_ptr,
                        std::span<const DocId> col_idx,
                        std::string_view label) -> std::expected<void, std::string> {
        if (row_ptr[0] != 0u) {
            return std::unexpected(std::string(label) + " row_ptr[0] must be 0");
        }
        if (row_ptr[n] != edge_count) {
            return std::unexpected(std::string(label) + " row_ptr[node_count] != edge_count");
        }
        for (std::size_t u = 0; u < n; ++u) {
            const EdgeOffset begin = row_ptr[u];
            const EdgeOffset end = row_ptr[u + 1u];
            if (begin > end) {
                return std::unexpected(std::string(label) + " row_ptr is not monotonic");
            }
            for (EdgeOffset e = begin; e < end; ++e) {
                if (col_idx[e] >= node_count) {
                    return std::unexpected(std::string(label) + " col_idx exceeds node_count");
                }
                if (e > begin && col_idx[e] < col_idx[e - 1u]) {
                    return std::unexpected(std::string(label) + " adjacency segment is not sorted");
                }
            }
        }
        return {};
    };

    if (auto res = checkCsr(out_row_ptr, out_col_idx, "out"); !res) {
        return res;
    }
    if (auto res = checkCsr(in_row_ptr, in_col_idx, "in"); !res) {
        return res;
    }

    if (title_offsets[0] != 0u) {
        return std::unexpected("title_offsets[0] must be 0");
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (title_offsets[i] > title_offsets[i + 1u]) {
            return std::unexpected("title_offsets is not monotonic");
        }
    }
    if (static_cast<std::size_t>(title_offsets[n]) > title_blob.size()) {
        return std::unexpected("title_offsets exceeds title_blob byte size");
    }

    for (std::size_t i = 0; i < n; ++i) {
        if (sorted_title_order[i] >= node_count) {
            return std::unexpected("sorted_title_order contains out-of-range DocId");
        }
    }

    return {};
}

[[nodiscard]] std::expected<void, std::string> validateSectionSlice(
    const GraphSectionSlice& slice,
    std::uint64_t total_bytes,
    std::uint64_t min_offset,
    bool check_exact_size,
    std::uint64_t expected_size,
    std::string_view name) {
    if (slice.offset < min_offset) {
        return std::unexpected(std::string("Section overlaps header: ") + std::string(name));
    }
    if ((slice.offset % kSectionAlign) != 0u) {
        return std::unexpected(std::string("Section is not 8-byte aligned: ") + std::string(name));
    }
    if (slice.offset > total_bytes || slice.byte_size > total_bytes - slice.offset) {
        return std::unexpected(std::string("Section out of bounds: ") + std::string(name));
    }
    if (check_exact_size && slice.byte_size != expected_size) {
        return std::unexpected(std::string("Section byte size mismatch: ") + std::string(name));
    }
    return {};
}

[[nodiscard]] std::expected<void, std::string> validateNoOverlaps(
    std::span<const GraphSectionSlice> slices) {
    struct Interval {
        FileOffset begin;
        FileOffset end;
    };
    std::vector<Interval> active;
    active.reserve(slices.size());
    for (const auto& s : slices) {
        if (s.byte_size == 0u) {
            continue;
        }
        active.push_back(Interval{s.offset, s.offset + s.byte_size});
    }
    std::ranges::sort(active, [](const Interval& a, const Interval& b) {
        return a.begin < b.begin;
    });
    for (std::size_t i = 1; i < active.size(); ++i) {
        if (active[i].begin < active[i - 1u].end) {
            return std::unexpected("Graph sections overlap inside binary payload");
        }
    }
    return {};
}

template <typename T>
void copySpanBytes(std::vector<std::byte>& dst, FileOffset offset, std::span<const T> src) noexcept {
    if (!src.empty()) {
        std::memcpy(dst.data() + offset, src.data(), src.size_bytes());
    }
}

[[nodiscard]] std::expected<void, std::string> writeAllBytes(
    const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return std::unexpected("Failed to open output file for writing: " + path.string());
    }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    if (!out.good()) {
        return std::unexpected("Failed while writing binary file: " + path.string());
    }
    return {};
}

}  // namespace

std::uint64_t fnv1a64(std::span<const std::byte> data) noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    for (const std::byte b : data) {
        hash ^= std::to_integer<std::uint64_t>(b);
        hash *= kFnvPrime;
    }
    return hash;
}

std::expected<std::vector<std::byte>, std::string> serializeGraph(const GraphWriteInput& input) {
    if (auto ok = validateCsrAndMetaInvariants(
            input.node_count, input.edge_count,
            input.out_row_ptr, input.out_col_idx,
            input.in_row_ptr, input.in_col_idx,
            input.node_meta, input.title_offsets,
            input.title_blob, input.sorted_title_order);
        !ok) {
        return std::unexpected(ok.error());
    }

    GraphFileHeader header{};
    header.section_dir_offset = sizeof(GraphFileHeader);
    header.node_count = input.node_count;
    header.edge_count = input.edge_count;

    FileOffset cursor = alignUp8(header.section_dir_offset + sizeof(GraphSectionDirectory));
    auto allocSlice = [&cursor](std::uint64_t byte_size) noexcept -> GraphSectionSlice {
        cursor = alignUp8(cursor);
        const GraphSectionSlice s{cursor, byte_size};
        cursor += byte_size;
        return s;
    };

    GraphSectionDirectory dir{};
    dir.out_row_ptr = allocSlice(input.out_row_ptr.size_bytes());
    dir.out_col_idx = allocSlice(input.out_col_idx.size_bytes());
    dir.in_row_ptr = allocSlice(input.in_row_ptr.size_bytes());
    dir.in_col_idx = allocSlice(input.in_col_idx.size_bytes());
    dir.node_meta = allocSlice(input.node_meta.size_bytes());
    dir.title_offsets = allocSlice(input.title_offsets.size_bytes());
    dir.title_blob = allocSlice(input.title_blob.size_bytes());
    dir.sorted_title_order = allocSlice(input.sorted_title_order.size_bytes());

    const FileOffset total_bytes = alignUp8(cursor);
    if (total_bytes > std::numeric_limits<std::size_t>::max()) {
        return std::unexpected("Serialized graph exceeds addressable memory");
    }
    header.total_file_bytes = total_bytes;

    std::vector<std::byte> buffer(static_cast<std::size_t>(total_bytes), std::byte{0});
    std::memcpy(buffer.data() + header.section_dir_offset, &dir, sizeof(GraphSectionDirectory));

    copySpanBytes(buffer, dir.out_row_ptr.offset, input.out_row_ptr);
    copySpanBytes(buffer, dir.out_col_idx.offset, input.out_col_idx);
    copySpanBytes(buffer, dir.in_row_ptr.offset, input.in_row_ptr);
    copySpanBytes(buffer, dir.in_col_idx.offset, input.in_col_idx);
    copySpanBytes(buffer, dir.node_meta.offset, input.node_meta);
    copySpanBytes(buffer, dir.title_offsets.offset, input.title_offsets);
    copySpanBytes(buffer, dir.title_blob.offset, input.title_blob);
    copySpanBytes(buffer, dir.sorted_title_order.offset, input.sorted_title_order);

    const std::span<const std::byte> payload =
        std::span<const std::byte>(buffer).subspan(sizeof(GraphFileHeader));
    header.payload_fnv1a_64 = fnv1a64(payload);
    std::memcpy(buffer.data(), &header, sizeof(GraphFileHeader));

    return buffer;
}

std::expected<std::uint64_t, std::string> writeGraphFile(
    const std::filesystem::path& path, const GraphWriteInput& input) {
    auto bytes = serializeGraph(input);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    if (auto wr = writeAllBytes(path, *bytes); !wr) {
        return std::unexpected(wr.error());
    }
    GraphFileHeader header{};
    std::memcpy(&header, bytes->data(), sizeof(GraphFileHeader));
    return header.payload_fnv1a_64;
}

std::expected<GraphView, std::string> validateAndBindGraph(std::span<const std::byte> bytes) {
    if (bytes.size() < sizeof(GraphFileHeader)) {
        return std::unexpected("Graph buffer smaller than GraphFileHeader");
    }

    GraphFileHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(GraphFileHeader));

    if (header.magic != kGraphFileMagic) {
        return std::unexpected("Invalid graph file magic");
    }
    if (header.format_version != kGraphFormatVersion) {
        return std::unexpected("Unsupported graph format version");
    }
    if (header.endian_marker != kEndianMarker) {
        return std::unexpected("Invalid graph endianness marker");
    }
    if (header.total_file_bytes != bytes.size()) {
        return std::unexpected("Graph total_file_bytes does not match buffer size");
    }

    const std::uint64_t total_bytes = bytes.size();
    if (header.section_dir_offset < sizeof(GraphFileHeader) ||
        (header.section_dir_offset % kSectionAlign) != 0u ||
        header.section_dir_offset > total_bytes ||
        sizeof(GraphSectionDirectory) > total_bytes - header.section_dir_offset) {
        return std::unexpected("Graph section directory offset is out of bounds or misaligned");
    }

    const std::uint64_t actual_checksum = fnv1a64(bytes.subspan(sizeof(GraphFileHeader)));
    if (actual_checksum != header.payload_fnv1a_64) {
        return std::unexpected("Graph FNV-1a-64 payload checksum mismatch");
    }

    GraphSectionDirectory dir{};
    std::memcpy(&dir, bytes.data() + header.section_dir_offset, sizeof(GraphSectionDirectory));

    const std::uint64_t n64 = static_cast<std::uint64_t>(header.node_count);
    const std::uint64_t m64 = static_cast<std::uint64_t>(header.edge_count);
    constexpr FileOffset kMinDataOffset = sizeof(GraphFileHeader);

    if (auto ok = validateSectionSlice(dir.out_row_ptr, total_bytes, kMinDataOffset, true,
                                       (n64 + 1u) * sizeof(EdgeOffset), "out_row_ptr");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.out_col_idx, total_bytes, kMinDataOffset, true,
                                       m64 * sizeof(DocId), "out_col_idx");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.in_row_ptr, total_bytes, kMinDataOffset, true,
                                       (n64 + 1u) * sizeof(EdgeOffset), "in_row_ptr");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.in_col_idx, total_bytes, kMinDataOffset, true,
                                       m64 * sizeof(DocId), "in_col_idx");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.node_meta, total_bytes, kMinDataOffset, true,
                                       n64 * sizeof(NodeMeta), "node_meta");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.title_offsets, total_bytes, kMinDataOffset, true,
                                       (n64 + 1u) * sizeof(std::uint32_t), "title_offsets");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.title_blob, total_bytes, kMinDataOffset, false, 0u,
                                       "title_blob");
        !ok) {
        return std::unexpected(ok.error());
    }
    if (auto ok = validateSectionSlice(dir.sorted_title_order, total_bytes, kMinDataOffset, true,
                                       n64 * sizeof(DocId), "sorted_title_order");
        !ok) {
        return std::unexpected(ok.error());
    }

    const std::array<GraphSectionSlice, 9> all_slices = {
        GraphSectionSlice{header.section_dir_offset, sizeof(GraphSectionDirectory)},
        dir.out_row_ptr,
        dir.out_col_idx,
        dir.in_row_ptr,
        dir.in_col_idx,
        dir.node_meta,
        dir.title_offsets,
        dir.title_blob,
        dir.sorted_title_order,
    };
    if (auto ok = validateNoOverlaps(all_slices); !ok) {
        return std::unexpected(ok.error());
    }

    const std::size_t n = static_cast<std::size_t>(n64);
    const std::size_t m = static_cast<std::size_t>(m64);

    auto out_row = bindTypedSpan<EdgeOffset>(bytes, dir.out_row_ptr.offset, n + 1u, "out_row_ptr");
    if (!out_row) return std::unexpected(out_row.error());
    auto out_col = bindTypedSpan<DocId>(bytes, dir.out_col_idx.offset, m, "out_col_idx");
    if (!out_col) return std::unexpected(out_col.error());
    auto in_row = bindTypedSpan<EdgeOffset>(bytes, dir.in_row_ptr.offset, n + 1u, "in_row_ptr");
    if (!in_row) return std::unexpected(in_row.error());
    auto in_col = bindTypedSpan<DocId>(bytes, dir.in_col_idx.offset, m, "in_col_idx");
    if (!in_col) return std::unexpected(in_col.error());
    auto meta = bindTypedSpan<NodeMeta>(bytes, dir.node_meta.offset, n, "node_meta");
    if (!meta) return std::unexpected(meta.error());
    auto title_off = bindTypedSpan<std::uint32_t>(
        bytes, dir.title_offsets.offset, n + 1u, "title_offsets");
    if (!title_off) return std::unexpected(title_off.error());
    auto title_blob = bindTypedSpan<char>(
        bytes, dir.title_blob.offset, static_cast<std::size_t>(dir.title_blob.byte_size),
        "title_blob");
    if (!title_blob) return std::unexpected(title_blob.error());
    auto title_order = bindTypedSpan<DocId>(
        bytes, dir.sorted_title_order.offset, n, "sorted_title_order");
    if (!title_order) return std::unexpected(title_order.error());

    if (auto ok = validateCsrAndMetaInvariants(
            header.node_count, header.edge_count,
            *out_row, *out_col, *in_row, *in_col,
            *meta, *title_off, *title_blob, *title_order);
        !ok) {
        return std::unexpected(ok.error());
    }

    GraphView view{};
    view.node_count = header.node_count;
    view.edge_count = header.edge_count;
    view.payload_fnv1a_64 = header.payload_fnv1a_64;
    view.out_row_ptr = *out_row;
    view.out_col_idx = *out_col;
    view.in_row_ptr = *in_row;
    view.in_col_idx = *in_col;
    view.node_meta = *meta;
    view.title_offsets = *title_off;
    view.title_blob = *title_blob;
    view.sorted_title_order = *title_order;
    return view;
}

std::expected<std::vector<std::byte>, std::string> serializeLayout(
    std::span<const Vec2f> coords, std::uint64_t graph_checksum, std::uint32_t algorithm_id) {
    if (coords.size() > std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected("Layout coordinate count exceeds uint32_t limit");
    }

    LayoutFileHeader header{};
    header.node_count = static_cast<std::uint32_t>(coords.size());
    header.algorithm_id = algorithm_id;
    header.graph_checksum = graph_checksum;

    if (!coords.empty()) {
        float min_x = std::numeric_limits<float>::infinity();
        float min_y = std::numeric_limits<float>::infinity();
        float max_x = -std::numeric_limits<float>::infinity();
        float max_y = -std::numeric_limits<float>::infinity();
        for (const Vec2f& pt : coords) {
            if (!std::isfinite(pt.x) || !std::isfinite(pt.y)) {
                return std::unexpected("Layout contains non-finite coordinate");
            }
            min_x = std::min(min_x, pt.x);
            min_y = std::min(min_y, pt.y);
            max_x = std::max(max_x, pt.x);
            max_y = std::max(max_y, pt.y);
        }
        header.bounds_min_x = min_x;
        header.bounds_min_y = min_y;
        header.bounds_max_x = max_x;
        header.bounds_max_y = max_y;
    }

    const std::size_t total_bytes = sizeof(LayoutFileHeader) + coords.size_bytes();
    std::vector<std::byte> buffer(total_bytes, std::byte{0});
    copySpanBytes(buffer, sizeof(LayoutFileHeader), coords);

    header.payload_fnv1a_64 = fnv1a64(
        std::span<const std::byte>(buffer).subspan(sizeof(LayoutFileHeader)));
    std::memcpy(buffer.data(), &header, sizeof(LayoutFileHeader));
    return buffer;
}

std::expected<void, std::string> writeLayoutFile(
    const std::filesystem::path& path,
    std::span<const Vec2f> coords,
    std::uint64_t graph_checksum,
    std::uint32_t algorithm_id) {
    auto bytes = serializeLayout(coords, graph_checksum, algorithm_id);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    return writeAllBytes(path, *bytes);
}

std::expected<LayoutView, std::string> validateAndBindLayout(
    std::span<const std::byte> bytes,
    std::uint64_t expected_graph_checksum,
    std::uint32_t expected_node_count) {
    if (bytes.size() < sizeof(LayoutFileHeader)) {
        return std::unexpected("Layout buffer smaller than LayoutFileHeader");
    }

    LayoutFileHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(LayoutFileHeader));

    if (header.magic != kLayoutFileMagic) {
        return std::unexpected("Invalid layout file magic");
    }
    if (header.format_version != kLayoutFormatVersion) {
        return std::unexpected("Unsupported layout format version");
    }
    if (header.endian_marker != kEndianMarker) {
        return std::unexpected("Invalid layout endianness marker");
    }
    if (header.node_count != expected_node_count) {
        return std::unexpected("Layout node_count mismatch");
    }
    if (header.graph_checksum != expected_graph_checksum) {
        return std::unexpected("Layout graph_checksum mismatch");
    }

    const std::uint64_t expected_payload_bytes =
        static_cast<std::uint64_t>(header.node_count) * sizeof(Vec2f);
    if (bytes.size() != sizeof(LayoutFileHeader) + expected_payload_bytes) {
        return std::unexpected("Layout buffer size does not match node_count");
    }

    const std::uint64_t actual_checksum = fnv1a64(bytes.subspan(sizeof(LayoutFileHeader)));
    if (actual_checksum != header.payload_fnv1a_64) {
        return std::unexpected("Layout FNV-1a-64 payload checksum mismatch");
    }

    if (!std::isfinite(header.bounds_min_x) || !std::isfinite(header.bounds_min_y) ||
        !std::isfinite(header.bounds_max_x) || !std::isfinite(header.bounds_max_y) ||
        header.bounds_min_x > header.bounds_max_x ||
        header.bounds_min_y > header.bounds_max_y) {
        return std::unexpected("Layout header bounds are invalid");
    }

    auto coords = bindTypedSpan<Vec2f>(
        bytes, sizeof(LayoutFileHeader), static_cast<std::size_t>(header.node_count), "coords");
    if (!coords) {
        return std::unexpected(coords.error());
    }

    for (const Vec2f& pt : *coords) {
        if (!std::isfinite(pt.x) || !std::isfinite(pt.y)) {
            return std::unexpected("Layout payload contains non-finite coordinates");
        }
    }

    LayoutView view{};
    view.node_count = header.node_count;
    view.algorithm_id = header.algorithm_id;
    view.graph_checksum = header.graph_checksum;
    view.payload_fnv1a_64 = header.payload_fnv1a_64;
    view.bounds_min_x = header.bounds_min_x;
    view.bounds_min_y = header.bounds_min_y;
    view.bounds_max_x = header.bounds_max_x;
    view.bounds_max_y = header.bounds_max_y;
    view.coords = *coords;
    return view;
}

}  // namespace wiki::core
