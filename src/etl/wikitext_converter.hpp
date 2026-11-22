#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace wiki::etl {

struct ConvertedArticle {
    std::string html_body;
    std::string plain_text;
    std::string toc_json;
    std::string categories_json;
    std::vector<std::string> raw_categories;
    std::vector<core::DocId> resolved_targets;
    bool had_raw_links = false;
    std::uint32_t flags = core::NodeFlags::kNone;
};

struct RedirectResolver {
    std::function<core::DocId(std::string_view normalized_title)> resolve_target;
};

[[nodiscard]] std::string extractRedirectFromWikitext(std::string_view wikitext);

[[nodiscard]] ConvertedArticle convertSimpleWikiArticle(
    std::string_view title,
    std::string_view wikitext,
    const RedirectResolver& resolver);

}  // namespace wiki::etl
