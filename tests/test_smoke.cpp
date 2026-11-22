#include "core/types.hpp"

#include <catch2/catch_test_macros.hpp>

#include <QFile>

#include <bzlib.h>
#include <nlohmann/json.hpp>
#include <pugixml.hpp>
#include <sqlite3.h>

#include <bit>
#include <expected>
#include <format>
#include <memory>
#include <string_view>
#include <utility>

#ifdef _OPENMP
#include <omp.h>
#endif

namespace {

std::expected<int, std::string_view> checkCpp23Expected(std::string_view s) {
    if (!s.contains("wiki")) {
        return std::unexpected("missing keyword");
    }
    return static_cast<int>(std::to_underlying(wiki::core::StructuralClass::OrphanGroup));
}

}  // namespace

TEST_CASE("Core type invariants and C++23 features compile and pass", "[smoke]") {
    CHECK(sizeof(wiki::core::NodeMeta) == 24);
    CHECK(sizeof(wiki::core::GraphFileHeader) == 64);
    CHECK(sizeof(wiki::core::LayoutFileHeader) == 64);
    CHECK(sizeof(wiki::core::GraphSectionDirectory) == 128);
    CHECK(wiki::core::structuralClassName(wiki::core::StructuralClass::DisguisedDeadEnd) ==
          "DisguisedDeadEnd");
    CHECK(wiki::core::categoryName(9) == "Technology & Computing");

    const auto exp = checkCpp23Expected("simplewiki");
    REQUIRE(exp.has_value());
    CHECK(*exp == 4);
    CHECK(std::format("v={:x}", std::byteswap(0x01020304u)) == "v=4030201");
}

TEST_CASE("Project-local dependencies link and SQLite FTS5 works", "[smoke]") {
    sqlite3* raw_db = nullptr;
    REQUIRE(sqlite3_open(":memory:", &raw_db) == SQLITE_OK);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw_db, &sqlite3_close);
    REQUIRE(db != nullptr);

    char* raw_err = nullptr;
    const int rc = sqlite3_exec(
        db.get(),
        "CREATE VIRTUAL TABLE docs USING fts5(title, body, tokenize='unicode61'); "
        "INSERT INTO docs(title, body) VALUES('Graph', 'Bidirectional breadth first search');",
        nullptr, nullptr, &raw_err);
    const std::unique_ptr<char, decltype(&sqlite3_free)> err_guard(raw_err, &sqlite3_free);
    CHECK(rc == SQLITE_OK);

    nlohmann::json j = {{"ok", true}, {"count", 7}};
    CHECK(j["count"] == 7);

    pugi::xml_document doc;
    REQUIRE(doc.load_string("<page><title>Atom</title><ns>0</ns></page>"));
    CHECK(std::string_view(doc.child("page").child_value("title")) == "Atom");

    CHECK(BZ2_bzlibVersion() != nullptr);

#ifdef _OPENMP
    CHECK(omp_get_max_threads() >= 1);
#endif
}

TEST_CASE("Bundled IBM Plex fonts are embedded in Qt resources", "[smoke]") {
    constexpr const char* kFontPaths[] = {
        ":/fonts/IBMPlexSans-Regular.ttf",
        ":/fonts/IBMPlexSans-Medium.ttf",
        ":/fonts/IBMPlexSans-SemiBold.ttf",
        ":/fonts/IBMPlexSans-Bold.ttf",
        ":/fonts/IBMPlexSans-Italic.ttf",
        ":/fonts/IBMPlexMono-Regular.ttf",
        ":/fonts/IBMPlexMono-Medium.ttf",
    };
    for (const char* path : kFontPaths) {
        QFile f(path);
        INFO("Font path: " << path);
        REQUIRE(f.open(QIODevice::ReadOnly));
        CHECK(f.size() > 20000);
    }
}
