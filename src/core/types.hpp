#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <type_traits>

namespace wiki::core {

static_assert(std::endian::native == std::endian::little,
              "Wiki binary schemas require a little-endian host");

using DocId = std::uint32_t;
using EdgeOffset = std::uint32_t;
using FileOffset = std::uint64_t;

inline constexpr DocId kInvalidDocId = std::numeric_limits<DocId>::max();
inline constexpr std::uint32_t kEndianMarker = 0x01020304u;
inline constexpr std::uint32_t kGraphFormatVersion = 1u;
inline constexpr std::uint32_t kLayoutFormatVersion = 1u;

inline constexpr std::array<char, 8> kGraphFileMagic = {
    'W', 'I', 'K', 'I', 'G', 'R', 'P', 'H'};
inline constexpr std::array<char, 8> kLayoutFileMagic = {
    'W', 'I', 'K', 'I', 'L', 'A', 'Y', 'T'};

enum class StructuralClass : std::uint8_t {
    Normal = 0,
    Orphan = 1,
    DeadEnd = 2,
    DeadEndOrphan = 3,
    OrphanGroup = 4,
    DisguisedDeadEnd = 5,
    DisguisedDeadEndOrphan = 6,
};

inline constexpr std::size_t kStructuralClassCount = 7;

[[nodiscard]] constexpr std::string_view structuralClassName(StructuralClass cls) noexcept {
    switch (cls) {
        case StructuralClass::Normal:
            return "Normal";
        case StructuralClass::Orphan:
            return "Orphan";
        case StructuralClass::DeadEnd:
            return "DeadEnd";
        case StructuralClass::DeadEndOrphan:
            return "DeadEndOrphan";
        case StructuralClass::OrphanGroup:
            return "OrphanGroup";
        case StructuralClass::DisguisedDeadEnd:
            return "DisguisedDeadEnd";
        case StructuralClass::DisguisedDeadEndOrphan:
            return "DisguisedDeadEndOrphan";
    }
    return "Unknown";
}

namespace NodeFlags {
inline constexpr std::uint32_t kNone = 0u;
inline constexpr std::uint32_t kDisambiguation = 1u << 0;
inline constexpr std::uint32_t kListPage = 1u << 1;
inline constexpr std::uint32_t kInLargestComponent = 1u << 2;
inline constexpr std::uint32_t kHadRawLinks = 1u << 3;
}  // namespace NodeFlags

inline constexpr std::size_t kTopCategoryCount = 13;

[[nodiscard]] constexpr std::string_view categoryName(std::uint8_t category_id) noexcept {
    switch (category_id) {
        case 0:
            return "Uncategorized";
        case 1:
            return "Geography & Places";
        case 2:
            return "People & Biography";
        case 3:
            return "Science & Nature";
        case 4:
            return "History";
        case 5:
            return "Arts & Literature";
        case 6:
            return "Music";
        case 7:
            return "Sports & Games";
        case 8:
            return "Society & Politics";
        case 9:
            return "Technology & Computing";
        case 10:
            return "Mathematics & Logic";
        case 11:
            return "Philosophy & Religion";
        case 12:
            return "Culture & Everyday Life";
        default:
            return "Uncategorized";
    }
}

struct NodeMeta {
    std::uint32_t in_degree = 0;
    std::uint32_t out_degree = 0;
    float pagerank_score = 0.0f;
    std::uint16_t community_id = 0;
    std::uint8_t primary_category_id = 0;
    std::uint8_t structural_class = 0;
    std::uint32_t flags = NodeFlags::kNone;
    std::uint32_t reserved = 0;

    [[nodiscard]] constexpr StructuralClass structuralClassEnum() const noexcept {
        if (structural_class < kStructuralClassCount) {
            return static_cast<StructuralClass>(structural_class);
        }
        return StructuralClass::Normal;
    }

    [[nodiscard]] constexpr bool isDisambiguation() const noexcept {
        return (flags & NodeFlags::kDisambiguation) != 0u;
    }

    [[nodiscard]] constexpr bool isListPage() const noexcept {
        return (flags & NodeFlags::kListPage) != 0u;
    }

    [[nodiscard]] constexpr bool isInLargestComponent() const noexcept {
        return (flags & NodeFlags::kInLargestComponent) != 0u;
    }
};

static_assert(sizeof(NodeMeta) == 24, "NodeMeta must stay compact at 24 bytes");
static_assert(alignof(NodeMeta) <= 8, "NodeMeta alignment must fit 8-byte binary sections");
static_assert(std::is_trivially_copyable_v<NodeMeta>, "NodeMeta must be trivially copyable");

struct Vec2f {
    float x = 0.0f;
    float y = 0.0f;
};

static_assert(sizeof(Vec2f) == 8);
static_assert(std::is_trivially_copyable_v<Vec2f>);

struct GraphSectionSlice {
    FileOffset offset = 0;
    FileOffset byte_size = 0;
};

static_assert(sizeof(GraphSectionSlice) == 16);
static_assert(std::is_trivially_copyable_v<GraphSectionSlice>);

struct GraphSectionDirectory {
    GraphSectionSlice out_row_ptr{};
    GraphSectionSlice out_col_idx{};
    GraphSectionSlice in_row_ptr{};
    GraphSectionSlice in_col_idx{};
    GraphSectionSlice node_meta{};
    GraphSectionSlice title_offsets{};
    GraphSectionSlice title_blob{};
    GraphSectionSlice sorted_title_order{};
};

static_assert(sizeof(GraphSectionDirectory) == 128);
static_assert(std::is_trivially_copyable_v<GraphSectionDirectory>);

struct GraphFileHeader {
    std::array<char, 8> magic = kGraphFileMagic;
    std::uint32_t format_version = kGraphFormatVersion;
    std::uint32_t endian_marker = kEndianMarker;
    std::uint32_t node_count = 0;
    std::uint32_t edge_count = 0;
    FileOffset total_file_bytes = 0;
    std::uint64_t payload_fnv1a_64 = 0;
    FileOffset section_dir_offset = 0;
    std::array<std::uint64_t, 2> reserved = {0, 0};
};

static_assert(sizeof(GraphFileHeader) == 64);
static_assert(std::is_trivially_copyable_v<GraphFileHeader>);

struct LayoutFileHeader {
    std::array<char, 8> magic = kLayoutFileMagic;
    std::uint32_t format_version = kLayoutFormatVersion;
    std::uint32_t endian_marker = kEndianMarker;
    std::uint32_t node_count = 0;
    std::uint32_t algorithm_id = 1;
    std::uint64_t graph_checksum = 0;
    std::uint64_t payload_fnv1a_64 = 0;
    float bounds_min_x = 0.0f;
    float bounds_min_y = 0.0f;
    float bounds_max_x = 0.0f;
    float bounds_max_y = 0.0f;
    std::uint64_t reserved = 0;
};

static_assert(sizeof(LayoutFileHeader) == 64);
static_assert(std::is_trivially_copyable_v<LayoutFileHeader>);

}  // namespace wiki::core
