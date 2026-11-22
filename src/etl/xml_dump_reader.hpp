#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>

namespace wiki::etl {

struct RawWikiPage {
    std::string title;
    std::int32_t ns = -1;
    std::string redirect_target;
    std::string text;
};

// Streams a MediaWiki XML dump (.xml or .xml.bz2) per-<page> in bounded memory.
// Returning false from on_page stops streaming early cleanly.
[[nodiscard]] std::expected<std::uint64_t, std::string> streamWikiDump(
    const std::filesystem::path& dump_path,
    const std::function<bool(RawWikiPage&&)>& on_page);

}  // namespace wiki::etl
