#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace wiki::etl {

class CategoryMapper {
public:
    CategoryMapper();
    ~CategoryMapper();

    CategoryMapper(const CategoryMapper&) = delete;
    CategoryMapper& operator=(const CategoryMapper&) = delete;
    CategoryMapper(CategoryMapper&&) noexcept;
    CategoryMapper& operator=(CategoryMapper&&) noexcept;

    void addCategoryPage(std::string_view raw_category_title, std::string_view wikitext);
    void buildHierarchy();

    [[nodiscard]] bool isMaintenanceCategory(std::string_view normalized_cat) const noexcept;

    // Maps an article's cleaned categories to 0..12 (core::kTopCategoryCount - 1).
    [[nodiscard]] std::uint8_t classifyArticle(
        std::span<const std::string> cleaned_article_categories) const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::etl
