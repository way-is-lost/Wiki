#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wiki::storage {

struct ArticleRecord {
    core::DocId doc_id = core::kInvalidDocId;
    std::string title;
    std::string html_body;
    std::string toc_json;
    std::string categories_json;
};

struct ArticleInsertInput {
    core::DocId doc_id = core::kInvalidDocId;
    std::string_view title;
    std::string_view html_body;
    std::string_view plain_text;
    std::string_view toc_json;
    std::string_view categories_json;
    std::span<const std::string> raw_categories;
};

struct FtsSearchHit {
    core::DocId doc_id = core::kInvalidDocId;
    std::string title;
    std::string snippet;
    double bm25_score = 0.0;
};

struct CategoryCount {
    std::string name;
    std::uint32_t article_count = 0;
};

// RAII SQLite 3 + FTS5 reader/writer for articles.db.
class ArticleDatabase {
public:
    ArticleDatabase();
    ~ArticleDatabase();

    ArticleDatabase(const ArticleDatabase&) = delete;
    ArticleDatabase& operator=(const ArticleDatabase&) = delete;
    ArticleDatabase(ArticleDatabase&&) noexcept;
    ArticleDatabase& operator=(ArticleDatabase&&) noexcept;

    // Writer lifecycle (used by offline wiki_etl and integration tests).
    [[nodiscard]] std::expected<void, std::string> createAndOpen(
        const std::filesystem::path& db_path);
    [[nodiscard]] std::expected<void, std::string> setMetadata(
        std::string_view key, std::string_view value);
    [[nodiscard]] std::expected<void, std::string> writeTopCategories();
    [[nodiscard]] std::expected<void, std::string> beginTransaction();
    [[nodiscard]] std::expected<void, std::string> insertArticle(
        const ArticleInsertInput& input);
    [[nodiscard]] std::expected<void, std::string> commitTransaction();
    [[nodiscard]] std::expected<void, std::string> rebuildFtsIndex();

    // Reader lifecycle (used by runtime wiki_app).
    [[nodiscard]] std::expected<void, std::string> openReadOnly(
        const std::filesystem::path& db_path);
    void close() noexcept;
    [[nodiscard]] bool isOpen() const noexcept;

    [[nodiscard]] std::expected<ArticleRecord, std::string> fetchArticle(
        core::DocId doc_id) const;
    [[nodiscard]] std::expected<std::vector<FtsSearchHit>, std::string> searchFullText(
        std::string_view query, std::size_t limit = 25) const;
    [[nodiscard]] std::expected<std::vector<core::DocId>, std::string> findArticlesByCategory(
        std::string_view category, std::size_t limit = 200) const;
    [[nodiscard]] std::expected<std::vector<CategoryCount>, std::string> listTopCategories(
        std::size_t limit = 100) const;
    [[nodiscard]] std::expected<std::string, std::string> readMetadata(
        std::string_view key) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::storage
