#pragma once

#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/types.hpp"

#include <expected>
#include <filesystem>
#include <memory>
#include <string>

namespace wiki::storage {

// Portable RAII memory-mapped loader over graph.bin and layout.bin using QFile::map.
// Validates headers, alignment, bounds, and FNV-1a-64 checksums before exposing spans.
class MappedGraphStore {
public:
    MappedGraphStore();
    ~MappedGraphStore();

    MappedGraphStore(const MappedGraphStore&) = delete;
    MappedGraphStore& operator=(const MappedGraphStore&) = delete;
    MappedGraphStore(MappedGraphStore&&) noexcept;
    MappedGraphStore& operator=(MappedGraphStore&&) noexcept;

    [[nodiscard]] std::expected<void, std::string> load(const std::filesystem::path& data_dir);
    void unload() noexcept;

    [[nodiscard]] bool isLoaded() const noexcept;
    [[nodiscard]] const core::CsrGraph& graph() const noexcept;
    [[nodiscard]] const core::LayoutView& layout() const noexcept;
    [[nodiscard]] std::uint64_t graphChecksum() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::storage
