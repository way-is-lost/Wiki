#include "storage/article_database.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace wiki::storage {

namespace {

struct SqliteDeleter {
    void operator()(sqlite3* db) const noexcept {
        if (db != nullptr) {
            sqlite3_close_v2(db);
        }
    }
};

struct StmtDeleter {
    void operator()(sqlite3_stmt* stmt) const noexcept {
        if (stmt != nullptr) {
            sqlite3_finalize(stmt);
        }
    }
};

using SqlitePtr = std::unique_ptr<sqlite3, SqliteDeleter>;
using StmtPtr = std::unique_ptr<sqlite3_stmt, StmtDeleter>;

struct StmtResetGuard {
    sqlite3_stmt* stmt = nullptr;

    explicit StmtResetGuard(sqlite3_stmt* s) noexcept : stmt(s) {}
    ~StmtResetGuard() noexcept {
        if (stmt != nullptr) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
        }
    }

    StmtResetGuard(const StmtResetGuard&) = delete;
    StmtResetGuard& operator=(const StmtResetGuard&) = delete;
};

[[nodiscard]] std::string pathToUtf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t ch : u8) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

[[nodiscard]] std::string formatSqliteError(sqlite3* db, std::string_view context, int rc) {
    const char* msg = (db != nullptr) ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    return std::format(
        "{}: {} (code {})", context, msg != nullptr ? msg : "unknown sqlite error", rc);
}

[[nodiscard]] std::expected<void, std::string> execSql(sqlite3* db, const char* sql,
                                                       std::string_view context) {
    char* raw_err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &raw_err);
    const std::unique_ptr<char, decltype(&sqlite3_free)> err_guard(raw_err, &sqlite3_free);
    if (rc != SQLITE_OK) {
        return std::unexpected(std::format(
            "{}: {} (code {})", context, raw_err != nullptr ? raw_err : sqlite3_errstr(rc), rc));
    }
    return {};
}

[[nodiscard]] std::expected<StmtPtr, std::string> prepareStmt(sqlite3* db, const char* sql,
                                                              std::string_view context) {
    sqlite3_stmt* raw_stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, sql, -1, &raw_stmt, nullptr);
    StmtPtr stmt(raw_stmt);
    if (rc != SQLITE_OK || stmt == nullptr) {
        return std::unexpected(formatSqliteError(db, context, rc));
    }
    return stmt;
}

[[nodiscard]] int bindUtf8Text(sqlite3_stmt* stmt, int param_idx, std::string_view text) noexcept {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return SQLITE_TOOBIG;
    }
    // Pass non-null empty string so empty string_views bind '' instead of SQL NULL.
    const char* ptr = text.empty() ? "" : text.data();
    return sqlite3_bind_text(stmt, param_idx, ptr, static_cast<int>(text.size()), SQLITE_STATIC);
}

[[nodiscard]] std::string columnText(sqlite3_stmt* stmt, int col) {
    const unsigned char* raw = sqlite3_column_text(stmt, col);
    if (raw == nullptr) {
        return {};
    }
    const int bytes = sqlite3_column_bytes(stmt, col);
    if (bytes <= 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(raw), static_cast<std::size_t>(bytes));
}

[[nodiscard]] bool isAsciiWordChar(unsigned char ch) noexcept {
    return std::isalnum(ch) != 0;
}

// Rewrites arbitrary user input into quoted FTS5 terms so punctuation like "C++",
// boolean keywords ("AND", "OR"), or unbalanced quotes never cause FTS5 syntax errors.
[[nodiscard]] std::string buildSafeFtsQuery(std::string_view raw_query) {
    std::string fts_query;
    std::size_t pos = 0;

    while (pos < raw_query.size()) {
        while (pos < raw_query.size() &&
               std::isspace(static_cast<unsigned char>(raw_query[pos])) != 0) {
            ++pos;
        }
        if (pos >= raw_query.size()) {
            break;
        }

        const std::size_t start = pos;
        while (pos < raw_query.size() &&
               std::isspace(static_cast<unsigned char>(raw_query[pos])) == 0) {
            ++pos;
        }

        const std::string_view chunk = raw_query.substr(start, pos - start);

        // Extract contiguous searchable runs (ASCII alphanumeric or UTF-8 multibyte runs)
        // so standalone punctuation like "+++" or "---" never yields an empty FTS5 phrase.
        std::size_t i = 0;
        while (i < chunk.size()) {
            const auto uch = static_cast<unsigned char>(chunk[i]);
            if (!isAsciiWordChar(uch) && uch < 0x80u) {
                ++i;
                continue;
            }
            const std::size_t tok_start = i;
            while (i < chunk.size()) {
                const auto cur = static_cast<unsigned char>(chunk[i]);
                if (!isAsciiWordChar(cur) && cur < 0x80u) {
                    break;
                }
                ++i;
            }
            const std::string_view token = chunk.substr(tok_start, i - tok_start);
            if (!token.empty()) {
                if (!fts_query.empty()) {
                    fts_query.push_back(' ');
                }
                fts_query.push_back('"');
                for (const char c : token) {
                    if (c == '"') {
                        fts_query.push_back('"');
                    }
                    fts_query.push_back(c);
                }
                fts_query.push_back('"');
            }
        }
    }

    return fts_query;
}

constexpr const char* kCreateSchemaSql = R"sql(
CREATE TABLE IF NOT EXISTS metadata (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS articles (
    doc_id INTEGER PRIMARY KEY,
    title TEXT NOT NULL,
    html_body TEXT NOT NULL,
    plain_text TEXT NOT NULL,
    toc_json TEXT NOT NULL,
    categories_json TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS article_categories (
    category TEXT NOT NULL,
    doc_id INTEGER NOT NULL,
    PRIMARY KEY (category, doc_id)
) WITHOUT ROWID;

CREATE TABLE IF NOT EXISTS categories_meta (
    category TEXT PRIMARY KEY,
    article_count INTEGER NOT NULL
) WITHOUT ROWID;

CREATE INDEX IF NOT EXISTS idx_categories_meta_count
    ON categories_meta(article_count DESC, category ASC);

CREATE VIRTUAL TABLE IF NOT EXISTS articles_fts USING fts5(
    title,
    plain_text,
    content='articles',
    content_rowid='doc_id',
    tokenize='unicode61 remove_diacritics 2'
);
)sql";

}  // namespace

struct ArticleDatabase::Impl {
    mutable std::mutex mutex;
    SqlitePtr db;
    bool read_only = false;
    bool in_transaction = false;

    // Cached writer statements
    StmtPtr set_metadata_stmt;
    StmtPtr insert_article_stmt;
    StmtPtr insert_category_stmt;

    // Cached reader statements
    StmtPtr fetch_article_stmt;
    StmtPtr search_fts_stmt;
    StmtPtr find_by_category_stmt;
    StmtPtr list_top_categories_stmt;
    StmtPtr read_metadata_stmt;

    void closeLocked() noexcept {
        if (db != nullptr && in_transaction) {
            sqlite3_exec(db.get(), "ROLLBACK;", nullptr, nullptr, nullptr);
            in_transaction = false;
        }
        // Finalize all prepared statements before flushing WAL and closing the SQLite handle.
        set_metadata_stmt.reset();
        insert_article_stmt.reset();
        insert_category_stmt.reset();
        fetch_article_stmt.reset();
        search_fts_stmt.reset();
        find_by_category_stmt.reset();
        list_top_categories_stmt.reset();
        read_metadata_stmt.reset();
        if (db != nullptr && !read_only) {
            sqlite3_exec(db.get(),
                         "PRAGMA wal_checkpoint(TRUNCATE);"
                         "PRAGMA journal_mode = DELETE;",
                         nullptr, nullptr, nullptr);
        }
        db.reset();
        read_only = false;
    }

    [[nodiscard]] std::expected<void, std::string> prepareReaderStatements() {
        auto fetch_s = prepareStmt(
            db.get(),
            "SELECT doc_id, title, html_body, toc_json, categories_json "
            "FROM articles WHERE doc_id = ?1;",
            "Failed to prepare fetchArticle statement");
        if (!fetch_s) {
            return std::unexpected(std::move(fetch_s.error()));
        }
        fetch_article_stmt = std::move(*fetch_s);

        auto search_s = prepareStmt(
            db.get(),
            "SELECT rowid, title, snippet(articles_fts, 1, '', '', '...', 24), "
            "bm25(articles_fts, 5.0, 1.0) AS score "
            "FROM articles_fts "
            "WHERE articles_fts MATCH ?1 "
            "ORDER BY score ASC, rowid ASC "
            "LIMIT ?2;",
            "Failed to prepare searchFullText statement");
        if (!search_s) {
            return std::unexpected(std::move(search_s.error()));
        }
        search_fts_stmt = std::move(*search_s);

        auto cat_s = prepareStmt(
            db.get(),
            "SELECT doc_id FROM article_categories "
            "WHERE category = ?1 "
            "ORDER BY doc_id ASC "
            "LIMIT ?2;",
            "Failed to prepare findArticlesByCategory statement");
        if (!cat_s) {
            return std::unexpected(std::move(cat_s.error()));
        }
        find_by_category_stmt = std::move(*cat_s);

        auto top_cats_s = prepareStmt(
            db.get(),
            "SELECT category, article_count FROM categories_meta "
            "ORDER BY article_count DESC, category ASC "
            "LIMIT ?1;",
            "Failed to prepare listTopCategories statement");
        if (!top_cats_s) {
            return std::unexpected(std::move(top_cats_s.error()));
        }
        list_top_categories_stmt = std::move(*top_cats_s);

        auto meta_s = prepareStmt(
            db.get(),
            "SELECT value FROM metadata WHERE key = ?1;",
            "Failed to prepare readMetadata statement");
        if (!meta_s) {
            return std::unexpected(std::move(meta_s.error()));
        }
        read_metadata_stmt = std::move(*meta_s);

        return {};
    }

    [[nodiscard]] std::expected<void, std::string> prepareWriterStatements() {
        auto meta_s = prepareStmt(
            db.get(),
            "INSERT OR REPLACE INTO metadata(key, value) VALUES(?1, ?2);",
            "Failed to prepare setMetadata statement");
        if (!meta_s) {
            return std::unexpected(std::move(meta_s.error()));
        }
        set_metadata_stmt = std::move(*meta_s);

        auto art_s = prepareStmt(
            db.get(),
            "INSERT OR REPLACE INTO articles("
            "doc_id, title, html_body, plain_text, toc_json, categories_json) "
            "VALUES(?1, ?2, ?3, ?4, ?5, ?6);",
            "Failed to prepare insertArticle statement");
        if (!art_s) {
            return std::unexpected(std::move(art_s.error()));
        }
        insert_article_stmt = std::move(*art_s);

        auto cat_s = prepareStmt(
            db.get(),
            "INSERT OR IGNORE INTO article_categories(category, doc_id) VALUES(?1, ?2);",
            "Failed to prepare insertCategory statement");
        if (!cat_s) {
            return std::unexpected(std::move(cat_s.error()));
        }
        insert_category_stmt = std::move(*cat_s);

        return {};
    }
};

ArticleDatabase::ArticleDatabase() : impl_(std::make_unique<Impl>()) {}

ArticleDatabase::~ArticleDatabase() {
    if (impl_ != nullptr) {
        std::scoped_lock lock(impl_->mutex);
        impl_->closeLocked();
    }
}

ArticleDatabase::ArticleDatabase(ArticleDatabase&&) noexcept = default;
ArticleDatabase& ArticleDatabase::operator=(ArticleDatabase&&) noexcept = default;

std::expected<void, std::string> ArticleDatabase::createAndOpen(
    const std::filesystem::path& db_path) {
    if (impl_ == nullptr) {
        impl_ = std::make_unique<Impl>();
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->closeLocked();

    if (db_path.empty()) {
        return std::unexpected("Database path must not be empty");
    }

    const std::string utf8_path = pathToUtf8(db_path);
    if (utf8_path != ":memory:") {
        std::error_code ec;
        if (db_path.has_parent_path()) {
            std::filesystem::create_directories(db_path.parent_path(), ec);
            if (ec) {
                return std::unexpected(std::format(
                    "Failed to create directory for '{}': {}", db_path.string(), ec.message()));
            }
        }
        std::filesystem::remove(db_path, ec);
        std::filesystem::remove(std::filesystem::path(utf8_path + "-wal"), ec);
        std::filesystem::remove(std::filesystem::path(utf8_path + "-shm"), ec);
        std::filesystem::remove(std::filesystem::path(utf8_path + "-journal"), ec);
    }

    sqlite3* raw_db = nullptr;
    const int open_rc = sqlite3_open_v2(
        utf8_path.c_str(), &raw_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    SqlitePtr db(raw_db);
    if (open_rc != SQLITE_OK || db == nullptr) {
        return std::unexpected(formatSqliteError(db.get(), "Failed to create articles database", open_rc));
    }

    if (auto res = execSql(db.get(),
                           "PRAGMA journal_mode = WAL;"
                           "PRAGMA synchronous = NORMAL;"
                           "PRAGMA temp_store = MEMORY;"
                           "PRAGMA cache_size = -65536;",
                           "Failed to configure SQLite writer pragmas");
        !res) {
        return res;
    }

    if (auto res = execSql(db.get(), kCreateSchemaSql, "Failed to create articles schema"); !res) {
        return res;
    }

    impl_->db = std::move(db);
    impl_->read_only = false;

    if (auto res = impl_->prepareWriterStatements(); !res) {
        impl_->closeLocked();
        return res;
    }
    if (auto res = impl_->prepareReaderStatements(); !res) {
        impl_->closeLocked();
        return res;
    }

    return {};
}

std::expected<void, std::string> ArticleDatabase::setMetadata(std::string_view key,
                                                              std::string_view value) {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_only) {
        return std::unexpected("ArticleDatabase is not open for writing");
    }
    if (key.empty()) {
        return std::unexpected("Metadata key must not be empty");
    }

    sqlite3_stmt* stmt = impl_->set_metadata_stmt.get();
    StmtResetGuard guard(stmt);

    int rc = bindUtf8Text(stmt, 1, key);
    if (rc != SQLITE_OK) {
        return std::unexpected(formatSqliteError(impl_->db.get(), "Failed to bind metadata key", rc));
    }
    rc = bindUtf8Text(stmt, 2, value);
    if (rc != SQLITE_OK) {
        return std::unexpected(formatSqliteError(impl_->db.get(), "Failed to bind metadata value", rc));
    }

    rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        return std::unexpected(formatSqliteError(impl_->db.get(), "Failed to write metadata", rc));
    }
    return {};
}

std::expected<void, std::string> ArticleDatabase::writeTopCategories() {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_only) {
        return std::unexpected("ArticleDatabase is not open for writing");
    }

    if (auto res = execSql(impl_->db.get(), "SAVEPOINT wiki_top_categories;", "Failed to begin savepoint");
        !res) {
        return res;
    }

    auto res = execSql(
        impl_->db.get(),
        "DELETE FROM categories_meta;"
        "INSERT INTO categories_meta(category, article_count) "
        "SELECT category, COUNT(*) FROM article_categories GROUP BY category;",
        "Failed to materialize categories_meta");
    if (!res) {
        sqlite3_exec(impl_->db.get(),
                     "ROLLBACK TO wiki_top_categories; RELEASE wiki_top_categories;",
                     nullptr, nullptr, nullptr);
        return res;
    }

    return execSql(
        impl_->db.get(), "RELEASE wiki_top_categories;", "Failed to release top categories savepoint");
}

std::expected<void, std::string> ArticleDatabase::beginTransaction() {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_only) {
        return std::unexpected("ArticleDatabase is not open for writing");
    }
    if (impl_->in_transaction) {
        return std::unexpected("SQLite write transaction is already active");
    }

    if (auto res = execSql(impl_->db.get(), "BEGIN IMMEDIATE;", "Failed to begin transaction"); !res) {
        return res;
    }
    impl_->in_transaction = true;
    return {};
}

std::expected<void, std::string> ArticleDatabase::insertArticle(const ArticleInsertInput& input) {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_only) {
        return std::unexpected("ArticleDatabase is not open for writing");
    }
    if (input.doc_id == core::kInvalidDocId) {
        return std::unexpected("Cannot insert article with kInvalidDocId");
    }

    {
        sqlite3_stmt* stmt = impl_->insert_article_stmt.get();
        StmtResetGuard guard(stmt);

        int rc = sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(input.doc_id));
        if (rc == SQLITE_OK) {
            rc = bindUtf8Text(stmt, 2, input.title);
        }
        if (rc == SQLITE_OK) {
            rc = bindUtf8Text(stmt, 3, input.html_body);
        }
        if (rc == SQLITE_OK) {
            rc = bindUtf8Text(stmt, 4, input.plain_text);
        }
        if (rc == SQLITE_OK) {
            rc = bindUtf8Text(stmt, 5, input.toc_json);
        }
        if (rc == SQLITE_OK) {
            rc = bindUtf8Text(stmt, 6, input.categories_json);
        }
        if (rc != SQLITE_OK) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "Failed to bind article row", rc));
        }

        rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "Failed to insert article row", rc));
        }
    }

    for (const std::string& category : input.raw_categories) {
        if (category.empty()) {
            continue;
        }
        sqlite3_stmt* cat_stmt = impl_->insert_category_stmt.get();
        StmtResetGuard guard(cat_stmt);

        int rc = bindUtf8Text(cat_stmt, 1, category);
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(cat_stmt, 2, static_cast<sqlite3_int64>(input.doc_id));
        }
        if (rc != SQLITE_OK) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "Failed to bind article category", rc));
        }
        rc = sqlite3_step(cat_stmt);
        if (rc != SQLITE_DONE) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "Failed to insert article category", rc));
        }
    }

    return {};
}

std::expected<void, std::string> ArticleDatabase::commitTransaction() {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_only) {
        return std::unexpected("ArticleDatabase is not open for writing");
    }
    if (!impl_->in_transaction) {
        return std::unexpected("No active SQLite write transaction to commit");
    }

    if (auto res = execSql(impl_->db.get(), "COMMIT;", "Failed to commit transaction"); !res) {
        return res;
    }
    impl_->in_transaction = false;
    return {};
}

std::expected<void, std::string> ArticleDatabase::rebuildFtsIndex() {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_only) {
        return std::unexpected("ArticleDatabase is not open for writing");
    }

    return execSql(impl_->db.get(),
                   "INSERT INTO articles_fts(articles_fts) VALUES('rebuild');",
                   "Failed to rebuild FTS5 index");
}

std::expected<void, std::string> ArticleDatabase::openReadOnly(
    const std::filesystem::path& db_path) {
    if (impl_ == nullptr) {
        impl_ = std::make_unique<Impl>();
    }
    std::scoped_lock lock(impl_->mutex);
    impl_->closeLocked();

    std::error_code ec;
    if (!std::filesystem::exists(db_path, ec) || ec) {
        return std::unexpected(
            std::format("Articles database does not exist: '{}'", db_path.string()));
    }
    if (!std::filesystem::is_regular_file(db_path, ec) || ec) {
        return std::unexpected(
            std::format("Articles database path is not a regular file: '{}'", db_path.string()));
    }

    const std::string utf8_path = pathToUtf8(db_path);
    sqlite3* raw_db = nullptr;
    const int open_rc =
        sqlite3_open_v2(utf8_path.c_str(), &raw_db, SQLITE_OPEN_READONLY, nullptr);
    SqlitePtr db(raw_db);
    if (open_rc != SQLITE_OK || db == nullptr) {
        return std::unexpected(
            formatSqliteError(db.get(), "Failed to open articles database read-only", open_rc));
    }

    if (auto res = execSql(db.get(),
                           "PRAGMA query_only = ON;"
                           "PRAGMA temp_store = MEMORY;"
                           "PRAGMA cache_size = -32768;",
                           "Failed to configure SQLite reader pragmas");
        !res) {
        return res;
    }

    // Verify the database is a valid SQLite file containing all expected schema tables.
    auto check_stmt = prepareStmt(
        db.get(),
        "SELECT COUNT(*) FROM sqlite_master "
        "WHERE type = 'table' "
        "AND name IN ('metadata', 'articles', 'article_categories', 'categories_meta', 'articles_fts');",
        "Database schema validation failed");
    if (!check_stmt) {
        return std::unexpected(std::move(check_stmt.error()));
    }
    const int step_rc = sqlite3_step(check_stmt->get());
    if (step_rc != SQLITE_ROW || sqlite3_column_int(check_stmt->get(), 0) != 5) {
        return std::unexpected(
            std::format("Database '{}' is missing required SimpleWiki schema tables", db_path.string()));
    }
    (*check_stmt).reset();

    impl_->db = std::move(db);
    impl_->read_only = true;

    if (auto res = impl_->prepareReaderStatements(); !res) {
        impl_->closeLocked();
        return res;
    }

    return {};
}

void ArticleDatabase::close() noexcept {
    if (impl_ != nullptr) {
        std::scoped_lock lock(impl_->mutex);
        impl_->closeLocked();
    }
}

bool ArticleDatabase::isOpen() const noexcept {
    if (impl_ == nullptr) {
        return false;
    }
    std::scoped_lock lock(impl_->mutex);
    return impl_->db != nullptr;
}

std::expected<ArticleRecord, std::string> ArticleDatabase::fetchArticle(core::DocId doc_id) const {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->fetch_article_stmt == nullptr) {
        return std::unexpected("ArticleDatabase is not open");
    }
    if (doc_id == core::kInvalidDocId) {
        return std::unexpected("Invalid DocId requested");
    }

    sqlite3_stmt* stmt = impl_->fetch_article_stmt.get();
    StmtResetGuard guard(stmt);

    const int bind_rc = sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(doc_id));
    if (bind_rc != SQLITE_OK) {
        return std::unexpected(formatSqliteError(impl_->db.get(), "Failed to bind doc_id", bind_rc));
    }

    const int step_rc = sqlite3_step(stmt);
    if (step_rc == SQLITE_DONE) {
        return std::unexpected(std::format("Article with doc_id {} not found", doc_id));
    }
    if (step_rc != SQLITE_ROW) {
        return std::unexpected(formatSqliteError(impl_->db.get(), "Failed to fetch article", step_rc));
    }

    ArticleRecord record;
    record.doc_id = doc_id;
    record.title = columnText(stmt, 1);
    record.html_body = columnText(stmt, 2);
    record.toc_json = columnText(stmt, 3);
    record.categories_json = columnText(stmt, 4);
    return record;
}

std::expected<std::vector<FtsSearchHit>, std::string> ArticleDatabase::searchFullText(
    std::string_view query, std::size_t limit) const {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->search_fts_stmt == nullptr) {
        return std::unexpected("ArticleDatabase is not open");
    }
    if (limit == 0) {
        return std::vector<FtsSearchHit>{};
    }

    const std::string safe_query = buildSafeFtsQuery(query);
    if (safe_query.empty()) {
        return std::vector<FtsSearchHit>{};
    }

    sqlite3_stmt* stmt = impl_->search_fts_stmt.get();
    StmtResetGuard guard(stmt);

    int rc = bindUtf8Text(stmt, 1, safe_query);
    if (rc == SQLITE_OK) {
        const std::size_t clamped_limit = std::min(
            limit, static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()));
        rc = sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(clamped_limit));
    }
    if (rc != SQLITE_OK) {
        return std::unexpected(
            formatSqliteError(impl_->db.get(), "Failed to bind FTS5 search query", rc));
    }

    std::vector<FtsSearchHit> hits;
    while (true) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "FTS5 full-text query failed", rc));
        }
        const sqlite3_int64 raw_id = sqlite3_column_int64(stmt, 0);
        if (raw_id < 0 ||
            raw_id > static_cast<sqlite3_int64>(std::numeric_limits<core::DocId>::max())) {
            continue;
        }
        FtsSearchHit hit;
        hit.doc_id = static_cast<core::DocId>(raw_id);
        hit.title = columnText(stmt, 1);
        hit.snippet = columnText(stmt, 2);
        hit.bm25_score = sqlite3_column_double(stmt, 3);
        hits.push_back(std::move(hit));
    }

    return hits;
}

std::expected<std::vector<core::DocId>, std::string> ArticleDatabase::findArticlesByCategory(
    std::string_view category, std::size_t limit) const {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->find_by_category_stmt == nullptr) {
        return std::unexpected("ArticleDatabase is not open");
    }
    if (category.empty() || limit == 0) {
        return std::vector<core::DocId>{};
    }

    sqlite3_stmt* stmt = impl_->find_by_category_stmt.get();
    StmtResetGuard guard(stmt);

    int rc = bindUtf8Text(stmt, 1, category);
    if (rc == SQLITE_OK) {
        const std::size_t clamped_limit = std::min(
            limit, static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()));
        rc = sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(clamped_limit));
    }
    if (rc != SQLITE_OK) {
        return std::unexpected(
            formatSqliteError(impl_->db.get(), "Failed to bind category query", rc));
    }

    std::vector<core::DocId> doc_ids;
    while (true) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "Category lookup failed", rc));
        }
        const sqlite3_int64 raw_id = sqlite3_column_int64(stmt, 0);
        if (raw_id >= 0 &&
            raw_id <= static_cast<sqlite3_int64>(std::numeric_limits<core::DocId>::max())) {
            doc_ids.push_back(static_cast<core::DocId>(raw_id));
        }
    }

    return doc_ids;
}

std::expected<std::vector<CategoryCount>, std::string> ArticleDatabase::listTopCategories(
    std::size_t limit) const {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->list_top_categories_stmt == nullptr) {
        return std::unexpected("ArticleDatabase is not open");
    }
    if (limit == 0) {
        return std::vector<CategoryCount>{};
    }

    sqlite3_stmt* stmt = impl_->list_top_categories_stmt.get();
    StmtResetGuard guard(stmt);

    const std::size_t clamped_limit = std::min(
        limit, static_cast<std::size_t>(std::numeric_limits<sqlite3_int64>::max()));
    int rc = sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(clamped_limit));
    if (rc != SQLITE_OK) {
        return std::unexpected(
            formatSqliteError(impl_->db.get(), "Failed to bind top categories limit", rc));
    }

    std::vector<CategoryCount> result;
    while (true) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) {
            break;
        }
        if (rc != SQLITE_ROW) {
            return std::unexpected(
                formatSqliteError(impl_->db.get(), "Failed to list top categories", rc));
        }
        const sqlite3_int64 raw_count = sqlite3_column_int64(stmt, 1);
        const auto clamped_count = static_cast<std::uint32_t>(std::clamp<sqlite3_int64>(
            raw_count, 0, static_cast<sqlite3_int64>(std::numeric_limits<std::uint32_t>::max())));
        result.push_back(CategoryCount{
            .name = columnText(stmt, 0),
            .article_count = clamped_count,
        });
    }

    return result;
}

std::expected<std::string, std::string> ArticleDatabase::readMetadata(std::string_view key) const {
    if (impl_ == nullptr) {
        return std::unexpected("ArticleDatabase is not initialized");
    }
    std::scoped_lock lock(impl_->mutex);
    if (impl_->db == nullptr || impl_->read_metadata_stmt == nullptr) {
        return std::unexpected("ArticleDatabase is not open");
    }
    if (key.empty()) {
        return std::unexpected("Metadata key must not be empty");
    }

    sqlite3_stmt* stmt = impl_->read_metadata_stmt.get();
    StmtResetGuard guard(stmt);

    const int bind_rc = bindUtf8Text(stmt, 1, key);
    if (bind_rc != SQLITE_OK) {
        return std::unexpected(
            formatSqliteError(impl_->db.get(), "Failed to bind metadata key", bind_rc));
    }

    const int step_rc = sqlite3_step(stmt);
    if (step_rc == SQLITE_DONE) {
        return std::unexpected(std::format("Metadata key '{}' not found", key));
    }
    if (step_rc != SQLITE_ROW) {
        return std::unexpected(
            formatSqliteError(impl_->db.get(), "Failed to read metadata", step_rc));
    }

    return columnText(stmt, 0);
}

}  // namespace wiki::storage
