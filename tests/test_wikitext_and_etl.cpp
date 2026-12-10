#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/structural_classifier.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "etl/category_mapper.hpp"
#include "etl/wikitext_converter.hpp"
#include "etl/xml_dump_reader.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"

#include <bzlib.h>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        static std::atomic<std::uint64_t> counter{0};
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::uint64_t id = counter.fetch_add(1u, std::memory_order_relaxed);
        path_ = std::filesystem::temp_directory_path() /
                (std::string(prefix) + "_" + std::to_string(tick) + "_" + std::to_string(id));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] std::string compressBz2String(std::string_view input) {
    unsigned int dest_len =
        static_cast<unsigned int>(input.size() + input.size() / 100u + 1024u);
    std::string out(dest_len, '\0');
    const int rc = BZ2_bzBuffToBuffCompress(
        out.data(),
        &dest_len,
        const_cast<char*>(input.data()),
        static_cast<unsigned int>(input.size()),
        1,
        0,
        30);
    REQUIRE(rc == BZ_OK);
    out.resize(dest_len);
    return out;
}

void writeFileBytes(const std::filesystem::path& path, std::string_view data) {
    std::ofstream out(path, std::ios::binary);
    REQUIRE(out.is_open());
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    REQUIRE(out.good());
}

}  // namespace

TEST_CASE("XmlDumpReader streams plain XML, bz2, multistream bz2, and early stop", "[etl][xml]") {
    ScopedTempDir tmp("wiki_etl_xml");

    const std::string xml_part1 = R"xml(<mediawiki>
  <siteinfo><sitename>Wikipedia</sitename></siteinfo>
  <page>
    <title>Atom</title>
    <ns>0</ns>
    <revision>
      <text xml:space="preserve">An '''atom''' &amp; molecule &lt;test&gt;.</text>
    </revision>
  </page>
  <page>
    <title>Atoms</title>
    <ns>0</ns>
    <redirect title="Atom" />
    <revision>
      <text xml:space="preserve">#REDIRECT [[Atom]]</text>
    </revision>
  </page>
)xml";
    const std::string xml_part2 = R"xml(  <page>
    <title>Category:Physics</title>
    <ns>14</ns>
    <revision>
      <text xml:space="preserve">[[Category:Science]]</text>
    </revision>
  </page>
</mediawiki>
)xml";

    const std::string full_xml = xml_part1 + xml_part2;
    const std::filesystem::path xml_path = tmp.path() / "sample.xml";
    writeFileBytes(xml_path, full_xml);

    SECTION("Plain XML extraction") {
        std::vector<wiki::etl::RawWikiPage> pages;
        const auto res = wiki::etl::streamWikiDump(
            xml_path,
            [&](wiki::etl::RawWikiPage&& page) {
                pages.push_back(std::move(page));
                return true;
            });
        REQUIRE(res.has_value());
        CHECK(*res == 3u);
        REQUIRE(pages.size() == 3u);

        CHECK(pages[0].title == "Atom");
        CHECK(pages[0].ns == 0);
        CHECK(pages[0].redirect_target.empty());
        CHECK(pages[0].text == "An '''atom''' & molecule <test>.");

        CHECK(pages[1].title == "Atoms");
        CHECK(pages[1].ns == 0);
        CHECK(pages[1].redirect_target == "Atom");

        CHECK(pages[2].title == "Category:Physics");
        CHECK(pages[2].ns == 14);
        CHECK(pages[2].text == "[[Category:Science]]");
    }

    SECTION("Early stop via callback returning false") {
        std::vector<std::string> titles;
        const auto res = wiki::etl::streamWikiDump(
            xml_path,
            [&](wiki::etl::RawWikiPage&& page) {
                titles.push_back(page.title);
                return titles.size() < 2u;
            });
        REQUIRE(res.has_value());
        CHECK(*res == 2u);
        REQUIRE(titles.size() == 2u);
        CHECK(titles[0] == "Atom");
        CHECK(titles[1] == "Atoms");
    }

    SECTION("Single-stream and concatenated multi-stream .xml.bz2") {
        const std::filesystem::path bz2_path = tmp.path() / "sample.xml.bz2";
        writeFileBytes(bz2_path, compressBz2String(full_xml));

        std::vector<std::string> single_titles;
        const auto res_single = wiki::etl::streamWikiDump(
            bz2_path,
            [&](wiki::etl::RawWikiPage&& page) {
                single_titles.push_back(page.title);
                return true;
            });
        REQUIRE(res_single.has_value());
        CHECK(*res_single == 3u);
        CHECK(single_titles == std::vector<std::string>{"Atom", "Atoms", "Category:Physics"});

        const std::filesystem::path multi_bz2_path = tmp.path() / "multistream.xml.bz2";
        const std::string concat_bz2 = compressBz2String(xml_part1) + compressBz2String(xml_part2);
        writeFileBytes(multi_bz2_path, concat_bz2);

        std::vector<std::string> multi_titles;
        const auto res_multi = wiki::etl::streamWikiDump(
            multi_bz2_path,
            [&](wiki::etl::RawWikiPage&& page) {
                multi_titles.push_back(page.title);
                return true;
            });
        REQUIRE(res_multi.has_value());
        CHECK(*res_multi == 3u);
        CHECK(multi_titles == std::vector<std::string>{"Atom", "Atoms", "Category:Physics"});
    }

    SECTION("Missing or truncated XML dump fails cleanly") {
        const auto missing = wiki::etl::streamWikiDump(
            tmp.path() / "does_not_exist.xml",
            [](wiki::etl::RawWikiPage&&) { return true; });
        CHECK_FALSE(missing.has_value());

        const std::filesystem::path trunc_path = tmp.path() / "truncated.xml";
        writeFileBytes(trunc_path, "<mediawiki><page><title>Broken</title><ns>0</ns>");
        const auto trunc = wiki::etl::streamWikiDump(
            trunc_path,
            [](wiki::etl::RawWikiPage&&) { return true; });
        CHECK_FALSE(trunc.has_value());
    }
}

TEST_CASE("WikitextConverter handles redirects, flags, footers, namespaces, and categories", "[etl][wikitext]") {
    CHECK(wiki::etl::extractRedirectFromWikitext("#REDIRECT [[United_States#History|USA]]") ==
          "United States");
    CHECK(wiki::etl::extractRedirectFromWikitext("<!-- note -->\n  #redirect: [[alpha_beta]]") ==
          "Alpha beta");
    CHECK(wiki::etl::extractRedirectFromWikitext("Normal article [[Link]]") == "");

    std::unordered_map<std::string, wiki::core::DocId> lookup{
        {"Physics", 10u},
        {"Chemistry", 11u},
        {"Star Trek: Voyager", 12u},
        {"It: Chapter Two", 13u},
        {"Footer Target", 99u},
        {"Navbox Target", 98u},
        {"Ref Target", 97u},
    };
    const wiki::etl::RedirectResolver resolver{
        .resolve_target = [&](std::string_view title) -> wiki::core::DocId {
            const auto it = lookup.find(std::string(title));
            return (it != lookup.end()) ? it->second : wiki::core::kInvalidDocId;
        },
    };

    SECTION("Footer headings and bottom navboxes halt link extraction while preserving categories") {
        const std::string wt = R"wiki(
Body mentions [[Physics]], [[Star Trek: Voyager]], [[It: Chapter Two]], and [[Missing Article]].
Non-article links: [[File:Atom.png|thumb|[[Footer Target]]]] [[Image:Pic.jpg]]
[[:Category:Physics|Physics]] [[Wikipedia:About]] [[WP:NPOV]] [[Help:Edit]]
[[Template:Foo]] [[Module:Bar]] [[Special:Search]] [[Portal:Science]]
[[User:Alice]] [[Talk:Physics]] [[en:Physics]] [[simple:Physics]] [[w:Physics]]
<ref>Citation with [[Ref Target]]</ref>
<!-- Hidden comment with [[Footer Target]] -->

== Related pages ==
* [[Footer Target]]

== Other websites ==
* [https://example.org Example] [[Footer Target]]

== References ==
{{reflist}}
{{Science navbox | list = [[Navbox Target]]}}
{{Authority control}}
{{physics-stub}}
{{commonscat|Physics}}

[[Category:Physics| ]]
[[Category:All articles with unsourced statements]]
[[Category:Articles needing cleanup]]
[[Category:Physics stubs]]
[[Category:Hidden categories]]
[[Category:Use dmy dates]]
[[Category:Good articles]]
[[Category:Very good articles]]
[[Category:Quantum mechanics]]
)wiki";

        const auto conv = wiki::etl::convertSimpleWikiArticle("Atom", wt, resolver);
        CHECK(conv.had_raw_links);
        CHECK((conv.flags & wiki::core::NodeFlags::kHadRawLinks) != 0u);
        CHECK(conv.resolved_targets == std::vector<wiki::core::DocId>{10u, 12u, 13u});

        CHECK(conv.html_body.contains("<a href=\"doc://10\">Physics</a>"));
        CHECK(conv.html_body.contains("<a href=\"doc://12\">Star Trek: Voyager</a>"));
        CHECK(conv.html_body.contains("<a href=\"doc://13\">It: Chapter Two</a>"));
        CHECK(conv.html_body.contains("<span class=\"redlink\">Missing Article</span>"));
        CHECK_FALSE(conv.html_body.contains("doc://99"));
        CHECK_FALSE(conv.html_body.contains("doc://98"));
        CHECK_FALSE(conv.html_body.contains("doc://97"));
        CHECK_FALSE(conv.html_body.contains("Related pages"));
        CHECK_FALSE(conv.html_body.contains("Other websites"));
        CHECK_FALSE(conv.html_body.contains("Atom.png"));

        CHECK(conv.raw_categories == std::vector<std::string>{"Physics", "Quantum mechanics"});
        const auto cats_parsed = nlohmann::json::parse(conv.categories_json);
        REQUIRE(cats_parsed.is_array());
        CHECK(cats_parsed.size() == 2u);
        CHECK(cats_parsed[0] == "Physics");
        CHECK(cats_parsed[1] == "Quantum mechanics");
    }

    SECTION("Footer-only page yields had_raw_links == false") {
        const std::string wt = R"wiki(
Plain text without any links in body.

=== See also ===
* [[Footer Target]]

== Bibliography ==
* [[Chemistry]]

[[Category:Physics]]
)wiki";
        const auto conv = wiki::etl::convertSimpleWikiArticle("Lonely Page", wt, resolver);
        CHECK_FALSE(conv.had_raw_links);
        CHECK(conv.resolved_targets.empty());
        CHECK(conv.raw_categories == std::vector<std::string>{"Physics"});
    }

    SECTION("Bottom navbox without preceding footer heading blocks navbox links") {
        const std::string wt = R"wiki(
Short stub body.
{{Topic navbox | group1 = Related | list1 = [[Navbox Target]]}}
[[Footer Target]]
)wiki";
        const auto conv = wiki::etl::convertSimpleWikiArticle("Stub Page", wt, resolver);
        CHECK_FALSE(conv.had_raw_links);
        CHECK(conv.resolved_targets.empty());
    }

    SECTION("Disambiguation and List page flags") {
        CHECK((wiki::etl::convertSimpleWikiArticle("Mercury (disambiguation)", "text", resolver).flags &
               wiki::core::NodeFlags::kDisambiguation) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Mercury", "{{disambig}}\n* [[Physics]]", resolver).flags &
               wiki::core::NodeFlags::kDisambiguation) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Smith", "{{surname}}", resolver).flags &
               wiki::core::NodeFlags::kDisambiguation) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Alex", "{{given name}}", resolver).flags &
               wiki::core::NodeFlags::kDisambiguation) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Jordan", "{{hndis}}", resolver).flags &
               wiki::core::NodeFlags::kDisambiguation) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Springfield", "{{geodis}}", resolver).flags &
               wiki::core::NodeFlags::kDisambiguation) != 0u);

        CHECK((wiki::etl::convertSimpleWikiArticle("List of planets", "text", resolver).flags &
               wiki::core::NodeFlags::kListPage) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Index of chemistry articles", "text", resolver).flags &
               wiki::core::NodeFlags::kListPage) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Timeline of computing", "text", resolver).flags &
               wiki::core::NodeFlags::kListPage) != 0u);
        CHECK((wiki::etl::convertSimpleWikiArticle("Glossary of physics", "text", resolver).flags &
               wiki::core::NodeFlags::kListPage) != 0u);
    }
}

TEST_CASE("WikitextConverter renders Infobox, TOC, inline templates, tables, and DisguisedDeadEnd", "[etl][wikitext]") {
    std::unordered_map<std::string, wiki::core::DocId> lookup{
        {"SelfArticle", 0u},
        {"SelfAlias", 0u},
        {"Mathematics", 1u},
        {"France", 2u},
        {"Ada Lovelace", 3u},
    };
    const wiki::etl::RedirectResolver resolver{
        .resolve_target = [&](std::string_view title) -> wiki::core::DocId {
            const auto it = lookup.find(std::string(title));
            return (it != lookup.end()) ? it->second : wiki::core::kInvalidDocId;
        },
    };

    const std::string wt = R"wiki({{Infobox scientist
| name = Ada Lovelace
| image = Ada.jpg
| known_for = [[Mathematics]]
}}
{{main|Mathematics}}
'''Ada''' worked on ''algorithms'' in {{lang|fr|Paris}} ({{nowrap|{{convert|10|km|mi}}}}) {{small|(note)}}.
Country: {{flag|France}} {{flagicon|FR}} by {{sortname|Ada|Lovelace}}.

== Early life ==
* First point
* Second point
# Step one

=== Notes on work ===
{| class="wikitable"
! Year !! Topic
|-
| 1843 || [[Mathematics]]
|}

=== Notes on work ===
Paragraph with [[Unresolved Topic]].
)wiki";

    const auto conv = wiki::etl::convertSimpleWikiArticle("Ada Lovelace", wt, resolver);
    CHECK(conv.html_body.contains("<table class=\"infobox\">"));
    CHECK_FALSE(conv.html_body.contains("Ada.jpg"));
    CHECK(conv.html_body.contains("<a href=\"doc://1\">Mathematics</a>"));
    CHECK(conv.html_body.contains("<a href=\"doc://2\">France</a>"));
    CHECK(conv.html_body.contains("<a href=\"doc://3\">Ada Lovelace</a>"));
    CHECK(conv.html_body.contains("<b>Ada</b>"));
    CHECK(conv.html_body.contains("<i>algorithms</i>"));
    CHECK(conv.html_body.contains("10 km"));
    CHECK(conv.html_body.contains("<small>(note)</small>"));
    CHECK(conv.html_body.contains("<ul><li>First point</li><li>Second point</li></ul>"));
    CHECK(conv.html_body.contains("<ol><li>Step one</li></ol>"));
    CHECK(conv.html_body.contains("<table class=\"wikitable\">"));
    CHECK(conv.html_body.contains("<span class=\"redlink\">Unresolved Topic</span>"));

    const auto toc = nlohmann::json::parse(conv.toc_json);
    REQUIRE(toc.is_array());
    REQUIRE(toc.size() == 3u);
    CHECK(toc[0]["level"] == 2);
    CHECK(toc[0]["id"] == "early-life");
    CHECK(toc[0]["title"] == "Early life");
    CHECK(toc[1]["level"] == 3);
    CHECK(toc[1]["id"] == "notes-on-work");
    CHECK(toc[2]["id"] == "notes-on-work_2");

    CHECK(conv.plain_text.contains("Ada worked on algorithms in Paris"));

    // DisguisedDeadEnd detection: body link resolves to SelfArticle (via redirect SelfAlias -> 0)
    const auto self_conv = wiki::etl::convertSimpleWikiArticle(
        "SelfArticle", "See [[SelfAlias]] for details.", resolver);
    REQUIRE(self_conv.had_raw_links);
    CHECK(self_conv.resolved_targets == std::vector<wiki::core::DocId>{0u});

    wiki::core::CsrBuilder builder(2u);
    builder.markHadRawLinks(0u);
    for (const wiki::core::DocId tgt : self_conv.resolved_targets) {
        builder.addRawEdge(0u, tgt);
    }
    // Node 1 links into Node 0 so Node 0 is DisguisedDeadEnd (not DisguisedDeadEndOrphan).
    builder.addRawEdge(1u, 0u);
    const auto csr = builder.build();
    CHECK(csr.edge_count == 1u);
    const auto cls = wiki::core::classifyGraphStructure(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx,
        csr.in_row_ptr, csr.in_col_idx, csr.had_raw_links);
    CHECK(cls.classes[0] == wiki::core::StructuralClass::DisguisedDeadEnd);
}

TEST_CASE("CategoryMapper filters maintenance categories and maps via BFS and keyword fallback", "[etl][category]") {
    wiki::etl::CategoryMapper mapper;

    CHECK(mapper.isMaintenanceCategory("All articles with dead external links"));
    CHECK(mapper.isMaintenanceCategory("Articles needing additional references"));
    CHECK(mapper.isMaintenanceCategory("Pages using infobox person"));
    CHECK(mapper.isMaintenanceCategory("Wikipedia articles with VIAF identifiers"));
    CHECK(mapper.isMaintenanceCategory("CS1 maint: archived copy as title"));
    CHECK(mapper.isMaintenanceCategory("Science stubs"));
    CHECK(mapper.isMaintenanceCategory("Redirects from alternative names"));
    CHECK(mapper.isMaintenanceCategory("Hidden categories"));
    CHECK(mapper.isMaintenanceCategory("Short description matches Wikidata"));
    CHECK(mapper.isMaintenanceCategory("Use dmy dates from January 2025"));
    CHECK(mapper.isMaintenanceCategory("Use mdy dates from March 2024"));
    CHECK(mapper.isMaintenanceCategory("Commons category link is on Wikidata"));
    CHECK(mapper.isMaintenanceCategory("Webarchive template wayback links"));
    CHECK(mapper.isMaintenanceCategory("Good articles"));
    CHECK(mapper.isMaintenanceCategory("Very good articles"));

    CHECK_FALSE(mapper.isMaintenanceCategory("Quantum mechanics"));
    CHECK_FALSE(mapper.isMaintenanceCategory("French literature"));
    CHECK_FALSE(mapper.isMaintenanceCategory("1974 births"));

    // Multi-source BFS hierarchy
    mapper.addCategoryPage("Category:Physics", "[[Category:Science]]");
    mapper.addCategoryPage("Category:Optics", "[[Category:Physics]]");
    mapper.addCategoryPage("Category:Quantum optics", "[[Category:Optics]]");
    mapper.addCategoryPage("Category:Synthpop", "#REDIRECT [[Category:Music]]");
    mapper.addCategoryPage("Category:1980s synthpop", "[[Category:Synthpop]]");
    mapper.buildHierarchy();

    const std::vector<std::string> optics_cats = {"Quantum optics"};
    CHECK(mapper.classifyArticle(optics_cats) == 3u);  // Science & Nature

    const std::vector<std::string> music_cats = {"1980s synthpop"};
    CHECK(mapper.classifyArticle(music_cats) == 6u);  // Music

    // Keyword fallback when ns=14 pages were not seen
    wiki::etl::CategoryMapper fallback_mapper;
    fallback_mapper.buildHierarchy();

    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Rivers of France"}) == 1u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"1950 births"}) == 2u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Organic chemistry"}) == 3u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Ancient Roman history"}) == 4u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"American novels"}) == 5u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Jazz musicians"}) == 6u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Olympic athletes"}) == 7u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Constitutional law"}) == 8u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Software engineering"}) == 9u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Linear algebra"}) == 10u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Greek mythology"}) == 11u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Italian cuisine"}) == 12u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{"Zyzzyva misc"}) == 0u);
    CHECK(fallback_mapper.classifyArticle(std::vector<std::string>{}) == 0u);
}

TEST_CASE("End-to-end miniature ETL produces verified Graph/Layout binaries and FTS5 SQLite DB", "[etl][integration]") {
    ScopedTempDir tmp("wiki_etl_e2e");

    const std::string dump_xml = R"xml(<mediawiki>
  <page>
    <title>Category:Quantum physics</title>
    <ns>14</ns>
    <revision><text xml:space="preserve">[[Category:Physics]]</text></revision>
  </page>
  <page>
    <title>Category:Computing pioneers</title>
    <ns>14</ns>
    <revision><text xml:space="preserve">[[Category:Computing]]</text></revision>
  </page>
  <page>
    <title>Atoms</title>
    <ns>0</ns>
    <redirect title="Atom" />
    <revision><text xml:space="preserve">#REDIRECT [[Atom]]</text></revision>
  </page>
  <page>
    <title>Quantum particle</title>
    <ns>0</ns>
    <redirect title="Atoms" />
    <revision><text xml:space="preserve">#REDIRECT [[Atoms]]</text></revision>
  </page>
  <page>
    <title>LoopA</title>
    <ns>0</ns>
    <redirect title="LoopB" />
    <revision><text xml:space="preserve">#REDIRECT [[LoopB]]</text></revision>
  </page>
  <page>
    <title>LoopB</title>
    <ns>0</ns>
    <redirect title="LoopA" />
    <revision><text xml:space="preserve">#REDIRECT [[LoopA]]</text></revision>
  </page>
  <page>
    <title>SelfAlias</title>
    <ns>0</ns>
    <redirect title="Disguised Page" />
    <revision><text xml:space="preserve">#REDIRECT [[Disguised Page]]</text></revision>
  </page>
  <page>
    <title>Atom</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">'''Atom''' is fundamental in [[Physics]] and [[Disguised Page]].
[[Category:Quantum physics]]
[[Category:All articles with unsourced statements]]</text></revision>
  </page>
  <page>
    <title>Physics</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">'''Physics''' studies [[Quantum particle]], [[Footer DeadEnd]], and [[LoopA]].
== Structure ==
Everything connects to [[Atom]].
== References ==
* [[Isolated Island]]
[[Category:Physics]]</text></revision>
  </page>
  <page>
    <title>Disguised Page</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">Only points back to [[SelfAlias]].
[[Category:Quantum physics]]</text></revision>
  </page>
  <page>
    <title>Footer DeadEnd</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">No body links here at all.
== Other websites ==
* [[Atom]]
{{Science navbox | list = [[Physics]]}}
[[Category:Computing pioneers]]</text></revision>
  </page>
  <page>
    <title>List of elements</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">List of [[Atom]] types.
[[Category:Chemistry]]</text></revision>
  </page>
  <page>
    <title>Mercury (disambiguation)</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">{{disambig}}
* [[Atom]]</text></revision>
  </page>
  <page>
    <title>Isolated Island</title>
    <ns>0</ns>
    <revision><text xml:space="preserve">Standalone stub article with zero links.</text></revision>
  </page>
</mediawiki>
)xml";

    const std::filesystem::path dump_path = tmp.path() / "mini.xml.bz2";
    writeFileBytes(dump_path, compressBz2String(dump_xml));
    const std::filesystem::path out_dir = tmp.path() / "out";
    std::filesystem::create_directories(out_dir);

    // Pass 1
    std::vector<std::string> canonical_titles;
    std::unordered_map<std::string, std::string> raw_redirects;
    wiki::etl::CategoryMapper mapper;

    const auto p1 = wiki::etl::streamWikiDump(
        dump_path,
        [&](wiki::etl::RawWikiPage&& page) {
            if (page.ns == 14) {
                mapper.addCategoryPage(page.title, page.text);
                return true;
            }
            if (page.ns != 0) {
                return true;
            }
            std::string norm = wiki::core::normalizeMediaWikiTitle(page.title);
            std::string redir = !page.redirect_target.empty()
                                    ? wiki::core::normalizeMediaWikiTitle(page.redirect_target)
                                    : wiki::etl::extractRedirectFromWikitext(page.text);
            if (!redir.empty()) {
                raw_redirects.emplace(std::move(norm), std::move(redir));
            } else {
                canonical_titles.push_back(std::move(norm));
            }
            return true;
        });
    REQUIRE(p1.has_value());
    mapper.buildHierarchy();

    std::ranges::sort(canonical_titles);
    const auto node_count = static_cast<std::uint32_t>(canonical_titles.size());
    REQUIRE(node_count == 7u);

    std::unordered_map<std::string, wiki::core::DocId> title_to_id;
    std::vector<std::uint32_t> title_offsets{0u};
    std::vector<char> title_blob;
    for (wiki::core::DocId id = 0u; id < node_count; ++id) {
        title_to_id.emplace(canonical_titles[id], id);
        title_blob.insert(title_blob.end(), canonical_titles[id].begin(), canonical_titles[id].end());
        title_offsets.push_back(static_cast<std::uint32_t>(title_blob.size()));
    }

    std::unordered_map<std::string, wiki::core::DocId> resolved_redirects;
    for (const auto& [src, first] : raw_redirects) {
        std::vector<std::string> visited{src};
        std::string cur = first;
        for (int d = 0; d < 16; ++d) {
            if (const auto tit = title_to_id.find(cur); tit != title_to_id.end()) {
                resolved_redirects.emplace(src, tit->second);
                break;
            }
            if (std::ranges::find(visited, cur) != visited.end()) {
                break;
            }
            visited.push_back(cur);
            const auto rit = raw_redirects.find(cur);
            if (rit == raw_redirects.end()) {
                break;
            }
            cur = rit->second;
        }
    }
    CHECK(resolved_redirects.at("Quantum particle") == title_to_id.at("Atom"));
    CHECK_FALSE(resolved_redirects.contains("LoopA"));

    const wiki::etl::RedirectResolver resolver{
        .resolve_target = [&](std::string_view t) -> wiki::core::DocId {
            const std::string key(t);
            if (const auto tit = title_to_id.find(key); tit != title_to_id.end()) {
                return tit->second;
            }
            if (const auto rit = resolved_redirects.find(key); rit != resolved_redirects.end()) {
                return rit->second;
            }
            return wiki::core::kInvalidDocId;
        },
    };

    // Pass 2
    wiki::storage::ArticleDatabase writer;
    REQUIRE(writer.createAndOpen(out_dir / "articles.db").has_value());
    REQUIRE(writer.beginTransaction().has_value());

    wiki::core::CsrBuilder csr_builder(node_count);
    std::vector<wiki::core::NodeMeta> metas(node_count);

    const auto p2 = wiki::etl::streamWikiDump(
        dump_path,
        [&](wiki::etl::RawWikiPage&& page) {
            if (page.ns != 0 || !page.redirect_target.empty() ||
                !wiki::etl::extractRedirectFromWikitext(page.text).empty()) {
                return true;
            }
            const std::string norm = wiki::core::normalizeMediaWikiTitle(page.title);
            const wiki::core::DocId id = title_to_id.at(norm);
            const auto conv =
                wiki::etl::convertSimpleWikiArticle(canonical_titles[id], page.text, resolver);
            if (conv.had_raw_links) {
                csr_builder.markHadRawLinks(id);
            }
            for (const wiki::core::DocId tgt : conv.resolved_targets) {
                csr_builder.addRawEdge(id, tgt);
            }
            metas[id].flags = conv.flags;
            metas[id].primary_category_id = mapper.classifyArticle(conv.raw_categories);

            REQUIRE(writer.insertArticle({
                .doc_id = id,
                .title = canonical_titles[id],
                .html_body = conv.html_body,
                .plain_text = conv.plain_text,
                .toc_json = conv.toc_json,
                .categories_json = conv.categories_json,
                .raw_categories = conv.raw_categories,
            }).has_value());
            return true;
        });
    REQUIRE(p2.has_value());
    REQUIRE(writer.commitTransaction().has_value());
    REQUIRE(writer.writeTopCategories().has_value());
    REQUIRE(writer.rebuildFtsIndex().has_value());
    REQUIRE(writer.setMetadata("corpus", "simplewiki-mini").has_value());
    writer.close();

    // Pass 3
    const auto csr = csr_builder.build();
    const auto cls = wiki::core::classifyGraphStructure(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx,
        csr.in_row_ptr, csr.in_col_idx, csr.had_raw_links);
    const auto pr = wiki::core::computePageRank(csr.node_count, csr.out_row_ptr, csr.out_col_idx);
    const auto comms = wiki::core::detectCommunities(csr.node_count, csr.out_row_ptr, csr.out_col_idx, 42u);

    for (wiki::core::DocId u = 0u; u < node_count; ++u) {
        metas[u].in_degree = csr.in_row_ptr[u + 1u] - csr.in_row_ptr[u];
        metas[u].out_degree = csr.out_row_ptr[u + 1u] - csr.out_row_ptr[u];
        metas[u].pagerank_score = pr[u];
        metas[u].community_id = comms.community_ids[u];
        metas[u].structural_class = static_cast<std::uint8_t>(cls.classes[u]);
        if (cls.in_lcc[u] != 0u) {
            metas[u].flags |= wiki::core::NodeFlags::kInLargestComponent;
        }
    }

    wiki::core::LayoutParams lparams;
    lparams.iterations = 30u;
    lparams.seed = 42u;
    const auto coords = wiki::core::computeGlobalLayout(
        csr.node_count, csr.out_row_ptr, csr.out_col_idx, metas, lparams);
    const auto sorted_order =
        wiki::core::buildSortedTitleOrder(csr.node_count, title_offsets, title_blob);

    const auto checksum = wiki::core::writeGraphFile(
        out_dir / "graph.bin",
        wiki::core::GraphWriteInput{
            .node_count = csr.node_count,
            .edge_count = csr.edge_count,
            .out_row_ptr = csr.out_row_ptr,
            .out_col_idx = csr.out_col_idx,
            .in_row_ptr = csr.in_row_ptr,
            .in_col_idx = csr.in_col_idx,
            .node_meta = metas,
            .title_offsets = title_offsets,
            .title_blob = title_blob,
            .sorted_title_order = sorted_order,
        });
    REQUIRE(checksum.has_value());
    REQUIRE(wiki::core::writeLayoutFile(out_dir / "layout.bin", coords, *checksum, 1u).has_value());

    // Reload via MappedGraphStore + ArticleDatabase and verify end-to-end invariants
    wiki::storage::MappedGraphStore store;
    REQUIRE(store.load(out_dir).has_value());
    const auto& g = store.graph();
    CHECK(g.nodeCount() == 7u);
    CHECK(store.layout().coords.size() == 7u);

    const wiki::core::DocId atom_id = title_to_id.at("Atom");
    const wiki::core::DocId phys_id = title_to_id.at("Physics");
    const wiki::core::DocId disguised_id = title_to_id.at("Disguised Page");
    const wiki::core::DocId deadend_id = title_to_id.at("Footer DeadEnd");
    const wiki::core::DocId list_id = title_to_id.at("List of elements");
    const wiki::core::DocId disambig_id = title_to_id.at("Mercury (disambiguation)");
    const wiki::core::DocId island_id = title_to_id.at("Isolated Island");

    CHECK(g.hasEdge(phys_id, atom_id));  // via 2-hop redirect Quantum particle -> Atoms -> Atom
    CHECK(g.meta(atom_id).structuralClassEnum() == wiki::core::StructuralClass::Normal);
    CHECK(g.meta(disguised_id).structuralClassEnum() == wiki::core::StructuralClass::DisguisedDeadEnd);
    CHECK(g.meta(deadend_id).structuralClassEnum() == wiki::core::StructuralClass::DeadEnd);
    CHECK(g.meta(island_id).structuralClassEnum() == wiki::core::StructuralClass::DeadEndOrphan);
    CHECK(g.meta(list_id).isListPage());
    CHECK(g.meta(disambig_id).isDisambiguation());

    CHECK(g.meta(atom_id).primary_category_id == 3u);     // Science & Nature
    CHECK(g.meta(deadend_id).primary_category_id == 9u);  // Technology & Computing

    wiki::storage::ArticleDatabase reader;
    REQUIRE(reader.openReadOnly(out_dir / "articles.db").has_value());
    const auto phys_rec = reader.fetchArticle(phys_id);
    REQUIRE(phys_rec.has_value());
    CHECK(phys_rec->html_body.contains(std::format("doc://{}", atom_id)));
    CHECK_FALSE(phys_rec->html_body.contains("Isolated Island"));

    const auto fts_hits = reader.searchFullText("fundamental", 5);
    REQUIRE(fts_hits.has_value());
    REQUIRE(fts_hits->size() == 1u);
    CHECK((*fts_hits)[0].doc_id == atom_id);
    CHECK_FALSE((*fts_hits)[0].snippet.empty());

    const auto top_cats = reader.listTopCategories(10);
    REQUIRE(top_cats.has_value());
    CHECK_FALSE(top_cats->empty());

    const auto qphys_docs = reader.findArticlesByCategory("Quantum physics", 10);
    REQUIRE(qphys_docs.has_value());
    CHECK(qphys_docs->size() == 2u);
}

TEST_CASE("Wikitext converter strips multi-line File links and chained/mid-line templates", "[etl][wikitext]") {
    const std::unordered_map<std::string, wiki::core::DocId> lookup = {
        {"China", 1u},
        {"Taiwan", 2u},
    };
    const wiki::etl::RedirectResolver resolver{
        .resolve_target = [&](std::string_view title) -> wiki::core::DocId {
            const auto it = lookup.find(std::string(title));
            return (it != lookup.end()) ? it->second : wiki::core::kInvalidDocId;
        },
    };

    SECTION("Multi-line File/Image links with nested wikilinks are stripped cleanly") {
        constexpr std::string_view kRaw =
            "Lead sentence.\n"
            "[[File:Example map.png|thumb|300px|\n"
            "Caption referencing [[China]]\n"
            "]]\n"
            "Second paragraph.\n";
        const auto art = wiki::etl::convertSimpleWikiArticle("Test", kRaw, resolver);
        CHECK_FALSE(art.html_body.contains("[[File:"));
        CHECK_FALSE(art.html_body.contains("]]"));
        CHECK(art.html_body.contains("Lead sentence."));
        CHECK(art.html_body.contains("Second paragraph."));
    }

    SECTION("Chained leading template followed by multi-line Infobox renders cleanly") {
        constexpr std::string_view kRaw =
            "{{About|the PRC|the ROC|Taiwan}}{{Infobox country\n"
            "| conventional_long_name = People's Republic of China\n"
            "| capital = Beijing\n"
            "}}\n"
            "The '''People's Republic of China''' (PRC) is a country in East Asia.\n";
        const auto art = wiki::etl::convertSimpleWikiArticle(
            "People's Republic of China", kRaw, resolver);
        CHECK_FALSE(art.html_body.contains("{{Infobox"));
        CHECK(art.html_body.contains("<table class=\"infobox\">"));
        CHECK(art.html_body.contains("(PRC) is a country in East Asia."));
    }

    SECTION("Mid-line multi-line template is consumed without leaking braces") {
        constexpr std::string_view kRaw =
            "Between 40 and 31 BC.{{decadebox BC|4\n"
            "}}\n"
            "Next paragraph.\n";
        const auto art = wiki::etl::convertSimpleWikiArticle("40s BC", kRaw, resolver);
        CHECK_FALSE(art.html_body.contains("{{"));
        CHECK(art.html_body.contains("Between 40 and 31 BC."));
        CHECK(art.html_body.contains("Next paragraph."));
    }
}
