#include "storage/mapped_graph_store.hpp"

#include <QFile>
#include <QIODevice>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace wiki::storage {

namespace {

// Owns an open read-only QFile and its memory-mapped region, ensuring unmap precedes close.
struct MappedFile {
    QFile file;
    uchar* mapped_ptr = nullptr;
    std::size_t byte_size = 0;

    MappedFile() = default;
    ~MappedFile() { close(); }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    MappedFile(MappedFile&&) = delete;
    MappedFile& operator=(MappedFile&&) = delete;

    void close() noexcept {
        if (mapped_ptr != nullptr) {
            file.unmap(mapped_ptr);
            mapped_ptr = nullptr;
        }
        byte_size = 0;
        if (file.isOpen()) {
            file.close();
        }
    }

    [[nodiscard]] std::expected<std::span<const std::byte>, std::string> openAndMap(
        const std::filesystem::path& path) {
        close();

        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec) {
            return std::unexpected(
                std::format("Graph artifact does not exist: '{}'", path.string()));
        }
        if (!std::filesystem::is_regular_file(path, ec) || ec) {
            return std::unexpected(
                std::format("Graph artifact is not a regular file: '{}'", path.string()));
        }

        file.setFileName(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return std::unexpected(std::format("Failed to open '{}': {}",
                                               path.string(),
                                               file.errorString().toStdString()));
        }

        const qint64 raw_size = file.size();
        if (raw_size <= 0) {
            close();
            return std::unexpected(std::format("File '{}' is empty or invalid", path.string()));
        }
        const auto unsigned_size = static_cast<std::uint64_t>(raw_size);
        if (unsigned_size > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
            close();
            return std::unexpected(
                std::format("File '{}' exceeds addressable memory range", path.string()));
        }

        mapped_ptr = file.map(0, raw_size);
        if (mapped_ptr == nullptr) {
            const std::string err = file.errorString().toStdString();
            close();
            return std::unexpected(std::format("Failed to memory-map '{}': {}", path.string(), err));
        }

        byte_size = static_cast<std::size_t>(unsigned_size);
        return std::as_bytes(std::span<const uchar>{mapped_ptr, byte_size});
    }
};

}  // namespace

struct MappedGraphStore::Impl {
    // Files are declared before views so views (spans into mapped regions) are destroyed first.
    MappedFile graph_file;
    MappedFile layout_file;
    core::CsrGraph graph;
    core::LayoutView layout{};
    bool loaded = false;

    void reset() noexcept {
        loaded = false;
        layout = core::LayoutView{};
        graph = core::CsrGraph{};
        layout_file.close();
        graph_file.close();
    }
};

MappedGraphStore::MappedGraphStore() : impl_(std::make_unique<Impl>()) {}

MappedGraphStore::~MappedGraphStore() {
    if (impl_ != nullptr) {
        impl_->reset();
    }
}

MappedGraphStore::MappedGraphStore(MappedGraphStore&&) noexcept = default;
MappedGraphStore& MappedGraphStore::operator=(MappedGraphStore&&) noexcept = default;

std::expected<void, std::string> MappedGraphStore::load(const std::filesystem::path& data_dir) {
    if (impl_ == nullptr) {
        impl_ = std::make_unique<Impl>();
    }
    impl_->reset();

    std::error_code ec;
    if (!std::filesystem::exists(data_dir, ec) || ec ||
        !std::filesystem::is_directory(data_dir, ec) || ec) {
        return std::unexpected(
            std::format("Data directory does not exist or is not a directory: '{}'",
                        data_dir.string()));
    }

    const std::filesystem::path graph_path = data_dir / "graph.bin";
    const std::filesystem::path layout_path = data_dir / "layout.bin";

    auto graph_bytes = impl_->graph_file.openAndMap(graph_path);
    if (!graph_bytes) {
        impl_->reset();
        return std::unexpected(std::move(graph_bytes.error()));
    }

    auto graph_view = core::validateAndBindGraph(*graph_bytes);
    if (!graph_view) {
        impl_->reset();
        return std::unexpected(
            std::format("Invalid graph.bin in '{}': {}", data_dir.string(), graph_view.error()));
    }

    auto layout_bytes = impl_->layout_file.openAndMap(layout_path);
    if (!layout_bytes) {
        impl_->reset();
        return std::unexpected(std::move(layout_bytes.error()));
    }

    auto layout_view = core::validateAndBindLayout(
        *layout_bytes, graph_view->payload_fnv1a_64, graph_view->node_count);
    if (!layout_view) {
        impl_->reset();
        return std::unexpected(
            std::format("Invalid layout.bin in '{}': {}", data_dir.string(), layout_view.error()));
    }

    impl_->graph = core::CsrGraph(*graph_view);
    impl_->layout = *layout_view;
    impl_->loaded = true;
    return {};
}

void MappedGraphStore::unload() noexcept {
    if (impl_ != nullptr) {
        impl_->reset();
    }
}

bool MappedGraphStore::isLoaded() const noexcept {
    return impl_ != nullptr && impl_->loaded;
}

const core::CsrGraph& MappedGraphStore::graph() const noexcept {
    static const core::CsrGraph kEmptyGraph{};
    if (impl_ == nullptr || !impl_->loaded) {
        return kEmptyGraph;
    }
    return impl_->graph;
}

const core::LayoutView& MappedGraphStore::layout() const noexcept {
    static const core::LayoutView kEmptyLayout{};
    if (impl_ == nullptr || !impl_->loaded) {
        return kEmptyLayout;
    }
    return impl_->layout;
}

std::uint64_t MappedGraphStore::graphChecksum() const noexcept {
    if (impl_ == nullptr || !impl_->loaded) {
        return 0;
    }
    return impl_->graph.checksum();
}

}  // namespace wiki::storage
