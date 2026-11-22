#include "etl/xml_dump_reader.hpp"

#include <bzlib.h>
#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace wiki::etl {

namespace {

constexpr std::size_t kIoChunkBytes = 256u * 1024u;
constexpr std::size_t kMaxSinglePageBytes = 32u * 1024u * 1024u;

[[nodiscard]] bool isAsciiSpace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] bool hasBz2Extension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    for (char& ch : ext) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ext == ".bz2";
}

[[nodiscard]] std::int32_t parseNamespaceId(const char* raw_ns) noexcept {
    if (raw_ns == nullptr) {
        return -1;
    }
    std::string_view sv(raw_ns);
    while (!sv.empty() && isAsciiSpace(sv.front())) {
        sv.remove_prefix(1u);
    }
    while (!sv.empty() && isAsciiSpace(sv.back())) {
        sv.remove_suffix(1u);
    }
    if (sv.empty()) {
        return -1;
    }
    std::int32_t value = -1;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return -1;
    }
    return value;
}

[[nodiscard]] std::string_view bzErrorString(int rc) noexcept {
    switch (rc) {
        case BZ_OK:
            return "BZ_OK";
        case BZ_STREAM_END:
            return "BZ_STREAM_END";
        case BZ_PARAM_ERROR:
            return "BZ_PARAM_ERROR";
        case BZ_MEM_ERROR:
            return "BZ_MEM_ERROR";
        case BZ_DATA_ERROR:
            return "BZ_DATA_ERROR";
        case BZ_DATA_ERROR_MAGIC:
            return "BZ_DATA_ERROR_MAGIC";
        case BZ_IO_ERROR:
            return "BZ_IO_ERROR";
        case BZ_UNEXPECTED_EOF:
            return "BZ_UNEXPECTED_EOF";
        case BZ_CONFIG_ERROR:
            return "BZ_CONFIG_ERROR";
        default:
            return "BZ_UNKNOWN_ERROR";
    }
}

struct BzDecompressGuard {
    bz_stream strm{};
    bool active = false;

    BzDecompressGuard() = default;
    ~BzDecompressGuard() { end(); }

    BzDecompressGuard(const BzDecompressGuard&) = delete;
    BzDecompressGuard& operator=(const BzDecompressGuard&) = delete;

    [[nodiscard]] std::expected<void, std::string> init() {
        end();
        strm = bz_stream{};
        const int rc = BZ2_bzDecompressInit(&strm, 0, 0);
        if (rc != BZ_OK) {
            return std::unexpected(
                std::format("BZ2_bzDecompressInit failed: {}", bzErrorString(rc)));
        }
        active = true;
        return {};
    }

    void end() noexcept {
        if (active) {
            BZ2_bzDecompressEnd(&strm);
            active = false;
        }
    }
};

// Finds "<page>" or "<page ...>" starting at offset `from`.
// Returns {pos, incomplete_tail_hint}.
[[nodiscard]] std::pair<std::size_t, bool> findPageOpenTag(
    std::string_view buf, std::size_t from) noexcept {
    std::size_t search_at = from;
    while (search_at < buf.size()) {
        const std::size_t pos = buf.find("<page", search_at);
        if (pos == std::string_view::npos) {
            return {std::string_view::npos, false};
        }
        const std::size_t after = pos + 5u;
        if (after >= buf.size()) {
            return {std::string_view::npos, true};
        }
        const char next_ch = buf[after];
        if (next_ch == '>' || isAsciiSpace(next_ch)) {
            return {pos, false};
        }
        search_at = pos + 5u;
    }
    return {std::string_view::npos, false};
}

[[nodiscard]] std::expected<RawWikiPage, std::string> parsePageChunk(
    char* page_ptr, std::size_t page_len) {
    pugi::xml_document doc;
    const pugi::xml_parse_result parse_res = doc.load_buffer_inplace(page_ptr, page_len);
    if (!parse_res) {
        return std::unexpected(std::format(
            "Failed to parse <page> XML chunk: {} (offset {})",
            parse_res.description(),
            parse_res.offset));
    }

    const pugi::xml_node page_node = doc.child("page");
    if (!page_node) {
        return std::unexpected("XML chunk missing root <page> element");
    }

    RawWikiPage page;
    page.title = page_node.child_value("title");
    page.ns = parseNamespaceId(page_node.child_value("ns"));

    if (const pugi::xml_node redirect_node = page_node.child("redirect")) {
        page.redirect_target = redirect_node.attribute("title").as_string();
    }

    if (const pugi::xml_node rev_node = page_node.child("revision")) {
        if (const pugi::xml_node text_node = rev_node.child("text")) {
            page.text = text_node.text().as_string();
        }
    }

    return page;
}

class PageScanner {
public:
    explicit PageScanner(const std::function<bool(RawWikiPage&&)>& on_page)
        : on_page_(on_page) {
        buffer_.reserve(kIoChunkBytes * 2u);
    }

    [[nodiscard]] std::expected<bool, std::string> feed(std::string_view bytes) {
        if (stopped_early_) {
            return false;
        }
        buffer_.append(bytes);
        if (in_page_ && (buffer_.size() - page_open_pos_) > kMaxSinglePageBytes) {
            return std::unexpected("Single <page> element exceeds 32 MiB safety limit");
        }

        while (true) {
            if (!in_page_) {
                const auto [open_pos, partial_match] = findPageOpenTag(buffer_, scan_pos_);
                if (open_pos == std::string_view::npos) {
                    const std::size_t keep_tail = partial_match ? 5u : 4u;
                    if (buffer_.size() > keep_tail) {
                        const std::size_t discard = buffer_.size() - keep_tail;
                        buffer_.erase(0u, discard);
                    }
                    scan_pos_ = 0u;
                    break;
                }
                if (open_pos > 0u) {
                    buffer_.erase(0u, open_pos);
                }
                in_page_ = true;
                page_open_pos_ = 0u;
                close_search_pos_ = 5u;
                scan_pos_ = 0u;
            }

            const std::size_t close_pos = buffer_.find("</page>", close_search_pos_);
            if (close_pos == std::string_view::npos) {
                if (buffer_.size() > 6u) {
                    close_search_pos_ = buffer_.size() - 6u;
                }
                break;
            }

            const std::size_t page_end = close_pos + 7u;
            auto parsed = parsePageChunk(buffer_.data(), page_end);
            if (!parsed) {
                return std::unexpected(std::move(parsed.error()));
            }

            // Erase consumed page bytes immediately to keep resident memory bounded.
            buffer_.erase(0u, page_end);
            in_page_ = false;
            page_open_pos_ = 0u;
            close_search_pos_ = 0u;
            scan_pos_ = 0u;

            ++page_count_;
            if (!on_page_(std::move(*parsed))) {
                stopped_early_ = true;
                return false;
            }
        }

        return true;
    }

    [[nodiscard]] std::expected<std::uint64_t, std::string> finish() const {
        if (!stopped_early_ && in_page_) {
            return std::unexpected("Truncated <page> element at end of XML dump");
        }
        return page_count_;
    }

private:
    const std::function<bool(RawWikiPage&&)>& on_page_;
    std::string buffer_;
    std::size_t scan_pos_ = 0u;
    std::size_t page_open_pos_ = 0u;
    std::size_t close_search_pos_ = 0u;
    bool in_page_ = false;
    bool stopped_early_ = false;
    std::uint64_t page_count_ = 0u;
};

[[nodiscard]] std::expected<std::uint64_t, std::string> streamPlainXml(
    std::ifstream& file, const std::function<bool(RawWikiPage&&)>& on_page) {
    PageScanner scanner(on_page);
    std::vector<char> read_buf(kIoChunkBytes);

    while (file) {
        file.read(read_buf.data(), static_cast<std::streamsize>(read_buf.size()));
        const std::streamsize got = file.gcount();
        if (got <= 0) {
            break;
        }
        auto step = scanner.feed(std::string_view(read_buf.data(), static_cast<std::size_t>(got)));
        if (!step) {
            return std::unexpected(std::move(step.error()));
        }
        if (!*step) {
            return scanner.finish();
        }
    }

    if (file.bad()) {
        return std::unexpected("I/O error while reading plain XML dump");
    }
    return scanner.finish();
}

[[nodiscard]] std::expected<std::uint64_t, std::string> streamBz2Xml(
    std::ifstream& file, const std::function<bool(RawWikiPage&&)>& on_page) {
    PageScanner scanner(on_page);
    std::vector<char> in_buf(kIoChunkBytes);
    std::vector<char> out_buf(kIoChunkBytes);

    BzDecompressGuard bz;
    if (auto init_res = bz.init(); !init_res) {
        return std::unexpected(std::move(init_res.error()));
    }

    bool eof_reached = false;
    bool stream_done = false;

    while (true) {
        if (bz.strm.avail_in == 0u && !eof_reached) {
            file.read(in_buf.data(), static_cast<std::streamsize>(in_buf.size()));
            const std::streamsize got = file.gcount();
            if (file.bad()) {
                return std::unexpected("I/O error while reading bzip2 XML dump");
            }
            if (got <= 0) {
                eof_reached = true;
            } else {
                bz.strm.next_in = in_buf.data();
                bz.strm.avail_in = static_cast<unsigned int>(got);
            }
        }

        if (bz.strm.avail_in == 0u && eof_reached) {
            if (!stream_done) {
                return std::unexpected("Unexpected EOF inside bzip2 stream");
            }
            break;
        }

        bz.strm.next_out = out_buf.data();
        bz.strm.avail_out = static_cast<unsigned int>(out_buf.size());

        const int rc = BZ2_bzDecompress(&bz.strm);
        const std::size_t produced = out_buf.size() - static_cast<std::size_t>(bz.strm.avail_out);
        if (produced > 0u) {
            auto step = scanner.feed(std::string_view(out_buf.data(), produced));
            if (!step) {
                return std::unexpected(std::move(step.error()));
            }
            if (!*step) {
                return scanner.finish();
            }
        }

        if (rc == BZ_STREAM_END) {
            stream_done = true;
            // Support concatenated multi-stream .xml.bz2 dumps seamlessly.
            if (bz.strm.avail_in == 0u && !eof_reached) {
                file.read(in_buf.data(), static_cast<std::streamsize>(in_buf.size()));
                const std::streamsize got = file.gcount();
                if (file.bad()) {
                    return std::unexpected("I/O error while probing next bzip2 stream");
                }
                if (got <= 0) {
                    eof_reached = true;
                } else {
                    bz.strm.next_in = in_buf.data();
                    bz.strm.avail_in = static_cast<unsigned int>(got);
                }
            }

            if (bz.strm.avail_in > 0u) {
                char* saved_next_in = bz.strm.next_in;
                const unsigned int saved_avail_in = bz.strm.avail_in;
                if (auto reinit_res = bz.init(); !reinit_res) {
                    return std::unexpected(std::move(reinit_res.error()));
                }
                bz.strm.next_in = saved_next_in;
                bz.strm.avail_in = saved_avail_in;
                stream_done = false;
                continue;
            }
            break;
        }

        if (rc != BZ_OK) {
            return std::unexpected(
                std::format("BZ2_bzDecompress failed: {}", bzErrorString(rc)));
        }
    }

    return scanner.finish();
}

}  // namespace

std::expected<std::uint64_t, std::string> streamWikiDump(
    const std::filesystem::path& dump_path,
    const std::function<bool(RawWikiPage&&)>& on_page) {
    if (!on_page) {
        return std::unexpected("streamWikiDump requires a non-empty on_page callback");
    }

    std::error_code ec;
    if (!std::filesystem::exists(dump_path, ec) || ec) {
        return std::unexpected(
            std::format("Dump file does not exist: '{}'", dump_path.string()));
    }
    if (!std::filesystem::is_regular_file(dump_path, ec) || ec) {
        return std::unexpected(
            std::format("Dump path is not a regular file: '{}'", dump_path.string()));
    }

    std::ifstream file(dump_path, std::ios::binary);
    if (!file.is_open()) {
        return std::unexpected(
            std::format("Failed to open dump file '{}'", dump_path.string()));
    }

    if (hasBz2Extension(dump_path)) {
        return streamBz2Xml(file, on_page);
    }
    return streamPlainXml(file, on_page);
}

}  // namespace wiki::etl
