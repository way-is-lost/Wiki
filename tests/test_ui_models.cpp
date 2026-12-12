#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/format_utils.hpp"
#include "ui/graph/graph_viewport.hpp"
#include "ui/main_window.hpp"
#include "ui/race/race_panel.hpp"
#include "ui/reader/article_reader.hpp"
#include "ui/settings/app_settings.hpp"
#include "ui/settings/settings_dialog.hpp"
#include "ui/sidebar/control_sidebar.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHeaderView>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QMenu>
#include <QMouseEvent>
#include <QPixmap>
#include <QPoint>
#include <QPointF>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QStyleHints>
#include <QSurfaceFormat>
#include <QTabWidget>
#include <QTableView>
#include <QTableWidget>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view prefix) {
        static std::atomic<std::uint64_t> counter{0};
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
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

wiki::ui::theme::BundledFonts ensureUiTestAppAndFonts() {
    static ScopedTempDir settings_dir("wiki_ui_test_settings");
    static int argc = 1;
    static char arg0[] = "test_ui_models";
    static char* argv[] = {arg0, nullptr};
    static std::unique_ptr<QApplication> app = []() {
        if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        QSurfaceFormat format;
        format.setRenderableType(QSurfaceFormat::OpenGL);
        format.setVersion(3, 3);
        format.setProfile(QSurfaceFormat::CoreProfile);
        QSurfaceFormat::setDefaultFormat(format);

        auto created = std::make_unique<QApplication>(argc, argv);
        QCoreApplication::setOrganizationName(QStringLiteral("WikiExplorerTest"));
        QCoreApplication::setApplicationName(QStringLiteral("SimpleWikiTestSuite"));
        const QString ini_root = QString::fromStdU16String(settings_dir.path().u16string());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, ini_root);
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, ini_root);
        return created;
    }();
    (void)app;

    static const auto fonts = []() {
        auto loaded = wiki::ui::theme::FontLoader::loadBundledFonts();
        REQUIRE(loaded.has_value());
        return *loaded;
    }();
    return fonts;
}

void clearIsolatedSettings() {
    QSettings settings;
    settings.clear();
    settings.sync();
}

template <typename Pred>
bool waitUntil(Pred&& pred, int timeout_ms = 5000) {
    QElapsedTimer timer;
    timer.start();
    while (!pred()) {
        if (timer.elapsed() >= timeout_ms) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

template <typename WidgetT>
WidgetT* findButtonByText(QWidget& root, const QString& text) {
    for (WidgetT* btn : root.findChildren<WidgetT*>()) {
        if (btn->text() == text) {
            return btn;
        }
    }
    return nullptr;
}

QAbstractButton* findAnyButtonByText(QWidget& root, const QString& text) {
    for (QAbstractButton* btn : root.findChildren<QAbstractButton*>()) {
        if (btn->text() == text) {
            return btn;
        }
    }
    return nullptr;
}

QLineEdit* findLineEditByPlaceholder(QWidget& root, const QString& placeholder_part) {
    for (QLineEdit* edit : root.findChildren<QLineEdit*>()) {
        if (edit->placeholderText().contains(placeholder_part)) {
            return edit;
        }
    }
    return nullptr;
}

QComboBox* findComboContainingText(QWidget& root, const QString& item_text) {
    for (QComboBox* combo : root.findChildren<QComboBox*>()) {
        if (combo->findText(item_text) >= 0) {
            return combo;
        }
    }
    return nullptr;
}

bool documentHasAnchorHref(const QTextDocument* doc, const QString& href) {
    if (doc == nullptr) {
        return false;
    }
    for (QTextBlock block = doc->begin(); block.isValid(); block = block.next()) {
        for (auto it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment frag = it.fragment();
            if (frag.isValid() && frag.charFormat().anchorHref() == href) {
                return true;
            }
        }
    }
    return false;
}

struct TestDatasetFixture {
    wiki::storage::MappedGraphStore store;
    wiki::storage::ArticleDatabase db;
};

// Creates a 22-node dataset with:
// - 8 Normal LCC nodes (0..7) in a directed ring with in_degree >= 6 and out_degree >= 4
//   so RacePair generation succeeds deterministically on every seed.
// - DeadEnd (8..10), DisguisedDeadEnd (11), Orphan feeders (12..17),
//   isolated OrphanGroup (18<->19) for unreachable path tests,
//   DeadEndOrphan (20), DisguisedDeadEndOrphan (21).
TestDatasetFixture buildMiniDataset(const std::filesystem::path& dir) {
    constexpr std::uint32_t kNodes = 22u;
    wiki::core::CsrBuilder builder(kNodes);

    // Directed 8-cycle 0 -> 1 -> ... -> 7 -> 0 plus sink links to DeadEnds 8, 9, 10.
    for (wiki::core::DocId i = 0u; i < 8u; ++i) {
        builder.addRawEdge(i, (i + 1u) % 8u);
        builder.addRawEdge(i, 8u);
        builder.addRawEdge(i, 9u);
        builder.addRawEdge(i, 10u);
    }
    // Extra outgoing link from node 0 to DisguisedDeadEnd 11 (out_degree(0)=5, in_degree(0)=7).
    builder.addRawEdge(0u, 11u);
    builder.markHadRawLinks(11u);

    // Orphan feeders 12..16 link to all ring nodes 0..7.
    for (wiki::core::DocId feeder = 12u; feeder <= 16u; ++feeder) {
        for (wiki::core::DocId target = 0u; target < 8u; ++target) {
            builder.addRawEdge(feeder, target);
        }
    }
    // Feeder 17 links only to 0 and 1 so 0 & 1 have in_degree 7 while 2..7 have in_degree 6.
    builder.addRawEdge(17u, 0u);
    builder.addRawEdge(17u, 1u);

    // Isolated 2-node OrphanGroup (18 <-> 19), unreachable from node 0.
    builder.addRawEdge(18u, 19u);
    builder.addRawEdge(19u, 18u);

    // Node 21 had raw links before self-loop pruning.
    builder.markHadRawLinks(21u);

    const wiki::core::CsrBuildResult csr = builder.build();

    std::vector<wiki::core::NodeMeta> metas(kNodes);
    for (wiki::core::DocId u = 0u; u < kNodes; ++u) {
        metas[u].out_degree = csr.out_row_ptr[u + 1u] - csr.out_row_ptr[u];
        metas[u].in_degree = csr.in_row_ptr[u + 1u] - csr.in_row_ptr[u];
        metas[u].pagerank_score = 0.01f + 0.002f * static_cast<float>(kNodes - u);
        metas[u].community_id = static_cast<std::uint16_t>(u % 3u);
    }

    // Make node 2 highest PageRank (0.200) while nodes 8..10 have highest In-Degree (8).
    metas[2].pagerank_score = 0.200f;

    // Categories: 3 nodes in category 3 (Science & Nature), 2 in category 9 (Technology).
    metas[0].primary_category_id = 3u;
    metas[2].primary_category_id = 3u;
    metas[4].primary_category_id = 3u;
    metas[1].primary_category_id = 9u;
    metas[3].primary_category_id = 9u;
    metas[5].primary_category_id = 4u;
    metas[6].primary_category_id = 4u;
    metas[7].primary_category_id = 4u;
    metas[8].primary_category_id = 1u;
    metas[9].primary_category_id = 1u;
    metas[10].primary_category_id = 1u;

    for (wiki::core::DocId u = 0u; u < 8u; ++u) {
        metas[u].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Normal);
        metas[u].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;
    }
    for (wiki::core::DocId u = 8u; u <= 10u; ++u) {
        metas[u].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::DeadEnd);
        metas[u].flags = wiki::core::NodeFlags::kInLargestComponent;
    }
    metas[11].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::DisguisedDeadEnd);
    metas[11].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;
    for (wiki::core::DocId u = 12u; u <= 17u; ++u) {
        metas[u].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Orphan);
        metas[u].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;
    }
    metas[18].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::OrphanGroup);
    metas[19].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::OrphanGroup);
    metas[20].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::DeadEndOrphan);
    metas[21].structural_class =
        static_cast<std::uint8_t>(wiki::core::StructuralClass::DisguisedDeadEndOrphan);
    metas[21].flags = wiki::core::NodeFlags::kHadRawLinks;

    const std::array<std::string, kNodes> titles = {
        "Alpha Science",
        "Beta Computing",
        "Gamma Quantum",
        "Delta Algorithms",
        "Epsilon Biology",
        "Zeta History",
        "Eta Empire",
        "Theta Chronology",
        "Iota Atlas",
        "Kappa Continent",
        "Lambda Ocean",
        "Mu Redirected Stub",
        "Nu Feeder One",
        "Xi Feeder Two",
        "Omicron Feeder Three",
        "Pi Feeder Four",
        "Rho Feeder Five",
        "Sigma Feeder Six",
        "Island Alpha",
        "Island Beta",
        "Isolated Void",
        "Disguised Void",
    };

    std::vector<std::uint32_t> title_offsets;
    std::vector<char> title_blob;
    title_offsets.push_back(0u);
    for (const std::string& t : titles) {
        title_blob.insert(title_blob.end(), t.begin(), t.end());
        title_offsets.push_back(static_cast<std::uint32_t>(title_blob.size()));
    }
    const std::vector<wiki::core::DocId> sorted_order =
        wiki::core::buildSortedTitleOrder(kNodes, title_offsets, title_blob);

    std::vector<wiki::core::Vec2f> coords(kNodes);
    for (wiki::core::DocId u = 0u; u < kNodes; ++u) {
        coords[u] = wiki::core::Vec2f{
            static_cast<float>(u % 6u) * 2.0f - 5.0f,
            static_cast<float>(u / 6u) * 2.0f - 3.0f,
        };
    }

    wiki::core::GraphWriteInput g_in;
    g_in.node_count = csr.node_count;
    g_in.edge_count = csr.edge_count;
    g_in.out_row_ptr = csr.out_row_ptr;
    g_in.out_col_idx = csr.out_col_idx;
    g_in.in_row_ptr = csr.in_row_ptr;
    g_in.in_col_idx = csr.in_col_idx;
    g_in.node_meta = metas;
    g_in.title_offsets = title_offsets;
    g_in.title_blob = title_blob;
    g_in.sorted_title_order = sorted_order;

    const auto checksum = wiki::core::writeGraphFile(dir / "graph.bin", g_in);
    REQUIRE(checksum.has_value());
    REQUIRE(wiki::core::writeLayoutFile(dir / "layout.bin", coords, *checksum, 1u).has_value());

    {
        wiki::storage::ArticleDatabase writer;
        REQUIRE(writer.createAndOpen(dir / "articles.db").has_value());
        REQUIRE(writer.beginTransaction().has_value());

        for (wiki::core::DocId u = 0u; u < kNodes; ++u) {
            std::string toc_json = R"([{"level":2,"id":"summary","title":"Summary"}])";
            std::string cats_json = R"(["General Reference"])";
            std::vector<std::string> raw_cats = {"General Reference"};
            std::string html =
                "<h1>" + titles[u] + "</h1><h2 id=\"summary\">Summary</h2><p>Article body.</p>";
            std::string plain = titles[u] + " summary article body.";

            if (u == 0u) {
                toc_json =
                    R"([{"level":2,"id":"overview","title":"Overview"},)"
                    R"({"level":3,"id":"early_work","title":"Early Work"},)"
                    R"({"level":3,"id":"modern_theory","title":"Modern Theory"},)"
                    R"({"level":2,"id":"impact","title":"Impact"}])";
                cats_json = R"(["Quantum Physics","Natural Science"])";
                raw_cats = {"Quantum Physics", "Natural Science"};
                html =
                    "<h1>Alpha Science</h1>"
                    "<h2 id=\"overview\">Overview</h2>"
                    "<h3 id=\"early_work\">Early Work</h3>"
                    "<h3 id=\"modern_theory\">Modern Theory</h3>"
                    "<p>Explores <a href=\"doc://1\">Beta Computing</a> and quantum physics.</p>"
                    "<h2 id=\"impact\">Impact</h2>";
                plain = "Alpha Science explores quantum relativity and scientific methodology.";
            } else if (u == 2u) {
                cats_json = R"(["Quantum Physics","Natural Science"])";
                raw_cats = {"Quantum Physics", "Natural Science"};
                plain = "Gamma Quantum covers photon entanglement and quantum field theory.";
            }

            REQUIRE(writer.insertArticle({
                .doc_id = u,
                .title = titles[u],
                .html_body = html,
                .plain_text = plain,
                .toc_json = toc_json,
                .categories_json = cats_json,
                .raw_categories = raw_cats,
            }).has_value());
        }

        REQUIRE(writer.commitTransaction().has_value());
        REQUIRE(writer.writeTopCategories().has_value());
        REQUIRE(writer.rebuildFtsIndex().has_value());
        writer.close();
    }

    TestDatasetFixture out;
    REQUIRE(out.store.load(dir).has_value());
    REQUIRE(out.db.openReadOnly(dir / "articles.db").has_value());
    return out;
}

// Builds a dedicated 2-node fixture with high incoming count (31,565) in Geography & Places
// and noisy infobox markup to verify editorial formatting and infobox sanitization/collapse.
TestDatasetFixture buildEditorialInfoboxDataset(const std::filesystem::path& dir) {
    constexpr std::uint32_t kNodes = 2u;
    wiki::core::CsrBuilder builder(kNodes);
    builder.addRawEdge(0u, 1u);
    builder.addRawEdge(1u, 0u);
    const wiki::core::CsrBuildResult csr = builder.build();

    std::vector<wiki::core::NodeMeta> metas(kNodes);
    metas[0].in_degree = 31565u;
    metas[0].out_degree = 617u;
    metas[0].pagerank_score = 0.0066f;
    metas[0].community_id = 1u;
    metas[0].primary_category_id = 1u;  // Geography & Places
    metas[0].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Normal);
    metas[0].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;

    metas[1].in_degree = 1u;
    metas[1].out_degree = 1u;
    metas[1].pagerank_score = 0.001f;
    metas[1].community_id = 1u;
    metas[1].primary_category_id = 1u;
    metas[1].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Normal);
    metas[1].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;

    const std::array<std::string, kNodes> titles = {"United States", "North America"};
    std::vector<std::uint32_t> title_offsets{0u};
    std::vector<char> title_blob;
    for (const std::string& t : titles) {
        title_blob.insert(title_blob.end(), t.begin(), t.end());
        title_offsets.push_back(static_cast<std::uint32_t>(title_blob.size()));
    }
    const std::vector<wiki::core::DocId> sorted_order =
        wiki::core::buildSortedTitleOrder(kNodes, title_offsets, title_blob);

    const std::vector<wiki::core::Vec2f> coords = {{-1.0f, 0.0f}, {1.0f, 0.0f}};

    wiki::core::GraphWriteInput g_in;
    g_in.node_count = csr.node_count;
    g_in.edge_count = csr.edge_count;
    g_in.out_row_ptr = csr.out_row_ptr;
    g_in.out_col_idx = csr.out_col_idx;
    g_in.in_row_ptr = csr.in_row_ptr;
    g_in.in_col_idx = csr.in_col_idx;
    g_in.node_meta = metas;
    g_in.title_offsets = title_offsets;
    g_in.title_blob = title_blob;
    g_in.sorted_title_order = sorted_order;

    const auto checksum = wiki::core::writeGraphFile(dir / "graph.bin", g_in);
    REQUIRE(checksum.has_value());
    REQUIRE(wiki::core::writeLayoutFile(dir / "layout.bin", coords, *checksum, 1u).has_value());

    {
        wiki::storage::ArticleDatabase writer;
        REQUIRE(writer.createAndOpen(dir / "articles.db").has_value());
        REQUIRE(writer.beginTransaction().has_value());

        const std::string dirty_infobox_html =
            "<table class=\"infobox\">"
            "<tr><th>Ex image</th><td>Flag_of_the_United_States.svg.jpg</td></tr>"
            "<tr><th>Ex image cap</th><td>National Flag</td></tr>"
            "<tr><th>Seat wl</th><td>District of Columbia</td></tr>"
            "<tr><th>Motto</th><td>\"In God We Trust&quot<div style=\"display:inline-block;\"></div>&gt</td></tr>"
            "<tr><th>Capital</th><td>Washington, D.C.</td></tr>"
            "</table>"
            "<p>The United States of America is a federal republic in <a href=\"doc://1\">North America</a>.</p>"
            "<h2 id=\"history\">History</h2><p>Founded in 1776.</p>";

        const std::vector<std::string> cats0 = {"Countries in North America"};
        const std::vector<std::string> cats1 = {"Continents"};

        REQUIRE(writer.insertArticle({
            .doc_id = 0u,
            .title = titles[0],
            .html_body = dirty_infobox_html,
            .plain_text = "United States of America federal republic in North America.",
            .toc_json = R"([{"level":2,"id":"history","title":"History"}])",
            .categories_json = R"(["Countries in North America"])",
            .raw_categories = cats0,
        }).has_value());

        REQUIRE(writer.insertArticle({
            .doc_id = 1u,
            .title = titles[1],
            .html_body = "<p>Continent in the Northern Hemisphere.</p>",
            .plain_text = "North America continent.",
            .toc_json = "[]",
            .categories_json = R"(["Continents"])",
            .raw_categories = cats1,
        }).has_value());

        REQUIRE(writer.commitTransaction().has_value());
        REQUIRE(writer.writeTopCategories().has_value());
        REQUIRE(writer.rebuildFtsIndex().has_value());
        writer.close();
    }

    TestDatasetFixture out;
    REQUIRE(out.store.load(dir).has_value());
    REQUIRE(out.db.openReadOnly(dir / "articles.db").has_value());
    return out;
}

// Builds a 1051-node dataset where the 8 eligible Normal LCC nodes are DocIds 1043..1050
// so every race hop and doc://1050 link exercises Qt's numeric-host IPv4 QUrl normalization.
TestDatasetFixture buildDoc1050Dataset(const std::filesystem::path& dir) {
    constexpr std::uint32_t kNodes = 1051u;
    constexpr wiki::core::DocId kRingBase = 1043u;
    constexpr wiki::core::DocId kRingCount = 8u;
    wiki::core::CsrBuilder builder(kNodes);

    // Directed 8-cycle 1043 -> 1044 -> ... -> 1050 -> 1043 plus sink links to DeadEnds 8..10.
    for (wiki::core::DocId i = 0u; i < kRingCount; ++i) {
        const wiki::core::DocId u = kRingBase + i;
        const wiki::core::DocId next = kRingBase + ((i + 1u) % kRingCount);
        builder.addRawEdge(u, next);
        builder.addRawEdge(u, 8u);
        builder.addRawEdge(u, 9u);
        builder.addRawEdge(u, 10u);
    }
    // Node 0 also links directly to node 1050 for standalone ArticleReader click testing.
    builder.addRawEdge(0u, 1050u);

    // Orphan feeders 12..17 link to all ring nodes 1043..1050 (in_degree == 7 >= 6).
    for (wiki::core::DocId feeder = 12u; feeder <= 17u; ++feeder) {
        for (wiki::core::DocId target = kRingBase; target < kNodes; ++target) {
            builder.addRawEdge(feeder, target);
        }
    }

    const wiki::core::CsrBuildResult csr = builder.build();

    std::vector<wiki::core::NodeMeta> metas(kNodes);
    for (wiki::core::DocId u = 0u; u < kNodes; ++u) {
        metas[u].out_degree = csr.out_row_ptr[u + 1u] - csr.out_row_ptr[u];
        metas[u].in_degree = csr.in_row_ptr[u + 1u] - csr.in_row_ptr[u];
        metas[u].pagerank_score = 0.001f;
        metas[u].community_id = static_cast<std::uint16_t>(u % 3u);
        metas[u].primary_category_id = static_cast<std::uint8_t>((u % 5u) + 1u);
        metas[u].structural_class =
            static_cast<std::uint8_t>(wiki::core::StructuralClass::DeadEndOrphan);
    }

    metas[0].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Orphan);
    metas[0].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;
    for (wiki::core::DocId u = 8u; u <= 10u; ++u) {
        metas[u].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::DeadEnd);
        metas[u].flags = wiki::core::NodeFlags::kInLargestComponent;
    }
    for (wiki::core::DocId u = 12u; u <= 17u; ++u) {
        metas[u].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Orphan);
        metas[u].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;
    }
    for (wiki::core::DocId u = kRingBase; u < kNodes; ++u) {
        metas[u].structural_class = static_cast<std::uint8_t>(wiki::core::StructuralClass::Normal);
        metas[u].flags = wiki::core::NodeFlags::kInLargestComponent | wiki::core::NodeFlags::kHadRawLinks;
        metas[u].pagerank_score = 0.05f;
    }

    std::vector<std::string> titles;
    titles.reserve(kNodes);
    std::vector<std::uint32_t> title_offsets;
    title_offsets.reserve(kNodes + 1u);
    std::vector<char> title_blob;
    title_offsets.push_back(0u);
    for (wiki::core::DocId u = 0u; u < kNodes; ++u) {
        std::string title = "Article " + std::to_string(u);
        title_blob.insert(title_blob.end(), title.begin(), title.end());
        title_offsets.push_back(static_cast<std::uint32_t>(title_blob.size()));
        titles.push_back(std::move(title));
    }
    const std::vector<wiki::core::DocId> sorted_order =
        wiki::core::buildSortedTitleOrder(kNodes, title_offsets, title_blob);

    std::vector<wiki::core::Vec2f> coords(kNodes);
    for (wiki::core::DocId u = 0u; u < kNodes; ++u) {
        coords[u] = wiki::core::Vec2f{
            static_cast<float>(u % 32u) * 0.5f - 8.0f,
            static_cast<float>(u / 32u) * 0.5f - 8.0f,
        };
    }

    wiki::core::GraphWriteInput g_in;
    g_in.node_count = csr.node_count;
    g_in.edge_count = csr.edge_count;
    g_in.out_row_ptr = csr.out_row_ptr;
    g_in.out_col_idx = csr.out_col_idx;
    g_in.in_row_ptr = csr.in_row_ptr;
    g_in.in_col_idx = csr.in_col_idx;
    g_in.node_meta = metas;
    g_in.title_offsets = title_offsets;
    g_in.title_blob = title_blob;
    g_in.sorted_title_order = sorted_order;

    const auto checksum = wiki::core::writeGraphFile(dir / "graph.bin", g_in);
    REQUIRE(checksum.has_value());
    REQUIRE(wiki::core::writeLayoutFile(dir / "layout.bin", coords, *checksum, 1u).has_value());

    {
        wiki::storage::ArticleDatabase writer;
        REQUIRE(writer.createAndOpen(dir / "articles.db").has_value());
        REQUIRE(writer.beginTransaction().has_value());

        const std::vector<std::string> raw_cats = {"Science"};
        REQUIRE(writer.insertArticle({
            .doc_id = 0u,
            .title = titles[0],
            .html_body = "<h1>Article 0</h1><p>Jump to <a href=\"doc://1050\">Article 1050</a>.</p>",
            .plain_text = "Article 0 jump to Article 1050.",
            .toc_json = "[]",
            .categories_json = R"(["Science"])",
            .raw_categories = raw_cats,
        }).has_value());

        for (wiki::core::DocId i = 0u; i < kRingCount; ++i) {
            const wiki::core::DocId u = kRingBase + i;
            const wiki::core::DocId next = kRingBase + ((i + 1u) % kRingCount);
            const std::string next_str = std::to_string(next);
            const std::string html =
                "<h1>" + titles[u] + "</h1><p>Next hop: <a href=\"doc://" + next_str + "\">" +
                titles[next] + "</a>.</p>";
            const std::string plain = titles[u] + " next hop " + titles[next] + ".";
            REQUIRE(writer.insertArticle({
                .doc_id = u,
                .title = titles[u],
                .html_body = html,
                .plain_text = plain,
                .toc_json = "[]",
                .categories_json = R"(["Science"])",
                .raw_categories = raw_cats,
            }).has_value());
        }

        REQUIRE(writer.commitTransaction().has_value());
        REQUIRE(writer.writeTopCategories().has_value());
        REQUIRE(writer.rebuildFtsIndex().has_value());
        writer.close();
    }

    TestDatasetFixture out;
    REQUIRE(out.store.load(dir).has_value());
    REQUIRE(out.db.openReadOnly(dir / "articles.db").has_value());
    return out;
}

void clickRenderedHyperlink(
    QTextBrowser* browser, const QString& link_text, const QString& expected_href) {
    REQUIRE(browser != nullptr);
    QCoreApplication::processEvents();
    const QTextCursor found = browser->document()->find(link_text);
    REQUIRE_FALSE(found.isNull());

    QTextCursor probe = found;
    const int mid_pos = (found.selectionStart() + found.selectionEnd()) / 2;
    probe.setPosition(mid_pos);
    browser->setTextCursor(probe);
    browser->ensureCursorVisible();
    QCoreApplication::processEvents();

    const QPoint click_pt = browser->cursorRect(probe).center();
    REQUIRE(browser->anchorAt(click_pt) == expected_href);

    const QPointF local_pos(click_pt);
    const QPointF global_pos(browser->viewport()->mapToGlobal(click_pt));
    QMouseEvent press(
        QEvent::MouseButtonPress,
        local_pos,
        global_pos,
        Qt::LeftButton,
        Qt::LeftButton,
        Qt::NoModifier);
    QMouseEvent release(
        QEvent::MouseButtonRelease,
        local_pos,
        global_pos,
        Qt::LeftButton,
        Qt::NoButton,
        Qt::NoModifier);
    QCoreApplication::sendEvent(browser->viewport(), &press);
    QCoreApplication::sendEvent(browser->viewport(), &release);
    QCoreApplication::processEvents();
}

}  // namespace

TEST_CASE("ArticleReader displays editorial header, Outline menu, peer Connections view, and sanitized collapsible infobox", "[ui][reader]") {
    const auto fonts = ensureUiTestAppAndFonts();

    SECTION("Editorial metadata, Outline menu, Article/Connections switcher, history, zoom, and race lock") {
        ScopedTempDir tmp("wiki_ui_reader");
        auto fixture = buildMiniDataset(tmp.path());

        wiki::ui::reader::ArticleReader reader(fonts);
        reader.setDataset(&fixture.store, &fixture.db);
        reader.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());

        // Empty state hides secondary metadata and uses zero badge=true labels.
        bool saw_explore_title = false;
        bool saw_hidden_empty_meta = false;
        for (QLabel* lbl : reader.findChildren<QLabel*>()) {
            CHECK_FALSE(lbl->property("badge").toBool());
            if (lbl->text() == QStringLiteral("Explore Articles")) {
                saw_explore_title = true;
            }
            if (lbl->property("secondary").toBool()) {
                CHECK(lbl->text().isEmpty());
                CHECK_FALSE(lbl->isVisibleTo(&reader));
                saw_hidden_empty_meta = true;
            }
        }
        CHECK(saw_explore_title);
        CHECK(saw_hidden_empty_meta);
        CHECK(reader.findChild<QTreeWidget*>() == nullptr);

        reader.displayArticle(0u, true);
        CHECK(reader.currentDocId() == 0u);
        CHECK_FALSE(reader.canGoBack());
        CHECK_FALSE(reader.canGoForward());

        bool saw_editorial_meta = false;
        for (QLabel* lbl : reader.findChildren<QLabel*>()) {
            CHECK_FALSE(lbl->property("badge").toBool());
            const QString txt = lbl->text();
            CHECK_FALSE(txt.contains(QStringLiteral("In 7 | Out 5 | PR")));
            if (lbl->property("secondary").toBool() &&
                txt.contains(QStringLiteral("Science & Nature")) &&
                txt.contains(QStringLiteral("7 incoming"))) {
                saw_editorial_meta = true;
            }
        }
        CHECK(saw_editorial_meta);

        // On-demand Outline menu button populated with headings.
        QToolButton* outline_btn = nullptr;
        for (QToolButton* btn : reader.findChildren<QToolButton*>()) {
            if (btn->text() == QStringLiteral("Outline") ||
                btn->toolTip().contains(QStringLiteral("Outline"), Qt::CaseInsensitive)) {
                if (btn->menu() != nullptr) {
                    outline_btn = btn;
                    break;
                }
            }
        }
        REQUIRE(outline_btn != nullptr);
        REQUIRE(outline_btn->menu() != nullptr);
        CHECK(outline_btn->menu()->actions().size() >= 4);

        // Article | Connections segmented switcher driving a QStackedWidget.
        QAbstractButton* article_tab_btn = findAnyButtonByText(reader, QStringLiteral("Article"));
        QAbstractButton* connections_tab_btn =
            findAnyButtonByText(reader, QStringLiteral("Connections"));
        auto* view_stack = reader.findChild<QStackedWidget*>();
        REQUIRE(article_tab_btn != nullptr);
        REQUIRE(connections_tab_btn != nullptr);
        REQUIRE(view_stack != nullptr);
        CHECK(view_stack->count() >= 2);
        const int initial_idx = view_stack->currentIndex();

        connections_tab_btn->click();
        CHECK(view_stack->currentIndex() != initial_idx);

        // Outgoing(0) = 5, Incoming(0) = 7, and no raw bracketed "[Mutual | In:" telemetry.
        const auto list_views = reader.findChildren<QListView*>();
        REQUIRE(list_views.size() >= 2);
        std::vector<int> list_counts;
        for (QListView* lv : list_views) {
            if (lv->model() != nullptr) {
                list_counts.push_back(lv->model()->rowCount());
                for (int r = 0; r < lv->model()->rowCount(); ++r) {
                    const QString row_text =
                        lv->model()->index(r, 0).data(Qt::DisplayRole).toString();
                    CHECK_FALSE(row_text.contains(QStringLiteral("[Mutual | In:")));
                }
            }
        }
        CHECK(std::ranges::find(list_counts, 5) != list_counts.end());
        CHECK(std::ranges::find(list_counts, 7) != list_counts.end());

        article_tab_btn->click();
        CHECK(view_stack->currentIndex() == initial_idx);

        // Navigation history and zoom clamping
        reader.displayArticle(1u, true);
        reader.displayArticle(2u, true);
        CHECK(reader.currentDocId() == 2u);
        CHECK(reader.canGoBack());
        CHECK_FALSE(reader.canGoForward());

        reader.goBack();
        CHECK(reader.currentDocId() == 1u);
        CHECK(reader.canGoBack());
        CHECK(reader.canGoForward());

        reader.goBack();
        CHECK(reader.currentDocId() == 0u);
        CHECK_FALSE(reader.canGoBack());
        CHECK(reader.canGoForward());

        reader.goForward();
        CHECK(reader.currentDocId() == 1u);

        reader.setZoomPercent(140);
        CHECK(reader.zoomPercent() == 140);
        reader.setZoomPercent(40);
        CHECK(reader.zoomPercent() == 70);
        reader.setZoomPercent(260);
        CHECK(reader.zoomPercent() == 180);

        reader.setRaceModeLocked(true);
        CHECK(reader.isRaceModeLocked());
        CHECK(view_stack->currentIndex() == initial_idx);
        reader.setRaceModeLocked(false);
        CHECK_FALSE(reader.isRaceModeLocked());
    }

    SECTION("Editorial comma formatting and collapsible sanitized infobox via action://toggle-infobox") {
        ScopedTempDir tmp("wiki_ui_reader_infobox");
        auto fixture = buildEditorialInfoboxDataset(tmp.path());

        wiki::ui::reader::ArticleReader reader(fonts);
        reader.setDataset(&fixture.store, &fixture.db);
        reader.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());
        reader.resize(620, 720);
        reader.show();
        QCoreApplication::processEvents();

        reader.displayArticle(0u, true);
        QCoreApplication::processEvents();

        bool saw_geo_header = false;
        for (QLabel* lbl : reader.findChildren<QLabel*>()) {
            CHECK_FALSE(lbl->property("badge").toBool());
            const QString txt = lbl->text();
            if (lbl->property("secondary").toBool() &&
                txt.contains(QStringLiteral("Geography & Places")) &&
                txt.contains(QStringLiteral("31,565 incoming"))) {
                saw_geo_header = true;
            }
        }
        CHECK(saw_geo_header);

        auto* browser = reader.findChild<QTextBrowser*>();
        REQUIRE(browser != nullptr);
        CHECK(documentHasAnchorHref(
            browser->document(), QStringLiteral("action://toggle-infobox")));

        // Infobox is collapsed by default; lead paragraph comes first.
        const QString collapsed_plain = browser->toPlainText();
        CHECK(collapsed_plain.contains(QStringLiteral("federal republic")));
        CHECK_FALSE(collapsed_plain.contains(QStringLiteral("Washington, D.C.")));

        // Expand infobox via action://toggle-infobox and confirm sanitization.
        emit browser->anchorClicked(QUrl(QStringLiteral("action://toggle-infobox")));
        QCoreApplication::processEvents();

        const QString expanded_plain = browser->toPlainText();
        CHECK(expanded_plain.contains(QStringLiteral("Washington, D.C.")));
        CHECK_FALSE(expanded_plain.contains(QStringLiteral("&quot")));
        CHECK_FALSE(expanded_plain.contains(QStringLiteral("&gt")));
        CHECK_FALSE(expanded_plain.contains(QStringLiteral("Ex image")));
        CHECK_FALSE(expanded_plain.contains(QStringLiteral("Seat wl")));
        CHECK_FALSE(expanded_plain.contains(QStringLiteral(".jpg")));

        // Clicking again collapses back.
        emit browser->anchorClicked(QUrl(QStringLiteral("action://toggle-infobox")));
        QCoreApplication::processEvents();
        CHECK_FALSE(browser->toPlainText().contains(QStringLiteral("Washington, D.C.")));
    }

    SECTION("Inline Ctrl+F find bar highlights matches, steps prev/next, and clears cleanly") {
        ScopedTempDir tmp("wiki_ui_reader_find");
        auto fixture = buildMiniDataset(tmp.path());

        wiki::ui::reader::ArticleReader reader(fonts);
        reader.setDataset(&fixture.store, &fixture.db);
        reader.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());
        reader.resize(620, 720);
        reader.show();
        reader.displayArticle(0u, true);
        QCoreApplication::processEvents();

        CHECK_FALSE(reader.isFindBarVisible());
        reader.openFindBar();
        CHECK(reader.isFindBarVisible());

        auto* find_edit = findLineEditByPlaceholder(reader, QStringLiteral("Find in article"));
        auto* browser = reader.findChild<QTextBrowser*>();
        REQUIRE(find_edit != nullptr);
        REQUIRE(browser != nullptr);

        find_edit->setText(QStringLiteral("quantum"));
        QCoreApplication::processEvents();
        CHECK(browser->extraSelections().size() >= 1);

        // Theme switch preserves active find highlights.
        reader.applyTheme(wiki::ui::theme::ThemePalette::crispDaylight());
        CHECK(browser->extraSelections().size() >= 1);

        // Non-matching query yields zero selections.
        find_edit->setText(QStringLiteral("zzzz_no_such_term_zzzz"));
        QCoreApplication::processEvents();
        CHECK(browser->extraSelections().isEmpty());

        reader.closeFindBar();
        CHECK_FALSE(reader.isFindBarVisible());
        CHECK(browser->extraSelections().isEmpty());
    }
}

TEST_CASE("ControlSidebar unifies search/leaderboard stack, humanizes filters, and restores ColorMode on Clear Hops", "[ui][sidebar]") {
    const auto fonts = ensureUiTestAppAndFonts();
    ScopedTempDir tmp("wiki_ui_sidebar");
    auto fixture = buildMiniDataset(tmp.path());

    wiki::ui::sidebar::ControlSidebar sidebar(fonts);
    sidebar.setDataset(&fixture.store, &fixture.db);
    sidebar.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());

    // Unified QStackedWidget in Search tab switching between Leaderboard and Search results.
    auto* tabs = sidebar.findChild<QTabWidget*>();
    REQUIRE(tabs != nullptr);
    QWidget* search_tab = tabs->widget(0);
    REQUIRE(search_tab != nullptr);
    auto* search_stack = search_tab->findChild<QStackedWidget*>();
    REQUIRE(search_stack != nullptr);

    auto* search_edit = findLineEditByPlaceholder(sidebar, QStringLiteral("Search"));
    auto* fts_btn = findAnyButtonByText(sidebar, QStringLiteral("Full Text"));
    auto* title_btn = findAnyButtonByText(sidebar, QStringLiteral("Titles"));
    REQUIRE(search_edit != nullptr);
    REQUIRE(fts_btn != nullptr);
    REQUIRE(title_btn != nullptr);
    CHECK(findAnyButtonByText(sidebar, QStringLiteral("Search")) == nullptr);

    QTableView* leaderboard = nullptr;
    for (QTableView* view : sidebar.findChildren<QTableView*>()) {
        if (qobject_cast<QTableWidget*>(view) == nullptr) {
            leaderboard = view;
            break;
        }
    }
    REQUIRE(leaderboard != nullptr);
    REQUIRE(leaderboard->model() != nullptr);
    CHECK_FALSE(leaderboard->showGrid());
    CHECK(dynamic_cast<wiki::ui::theme::ThemedHeaderView*>(leaderboard->horizontalHeader()) !=
          nullptr);

    // Search input uses a custom themed trailing clear QAction instead of native Fusion clear button.
    CHECK_FALSE(search_edit->isClearButtonEnabled());
    QAction* search_clear_act = nullptr;
    for (QAction* act : search_edit->actions()) {
        if (act->toolTip() == QStringLiteral("Clear")) {
            search_clear_act = act;
            break;
        }
    }
    REQUIRE(search_clear_act != nullptr);
    CHECK_FALSE(search_clear_act->isVisible());

    auto* search_results = search_tab->findChild<QListWidget*>();
    REQUIRE(search_results != nullptr);

    // Empty query shows full-height Leaderboard page.
    CHECK(leaderboard->isAncestorOf(leaderboard));
    CHECK(search_stack->currentWidget()->findChild<QTableView*>() == leaderboard);

    search_edit->setText(QStringLiteral("Gamma"));
    CHECK(search_clear_act->isVisible());
    REQUIRE(waitUntil([&]() {
        return search_stack->currentWidget()->findChild<QListWidget*>() == search_results &&
               search_results->count() >= 1;
    }));
    CHECK(search_results->item(0)->text() == QStringLiteral("Gamma Quantum"));

    search_clear_act->trigger();
    CHECK(search_edit->text().isEmpty());
    CHECK_FALSE(search_clear_act->isVisible());

    fts_btn->click();
    search_edit->setText(QStringLiteral("entanglement"));
    emit search_edit->returnPressed();
    REQUIRE(waitUntil([&]() { return search_results->count() == 1; }));
    CHECK(search_results->item(0)->text().contains(QStringLiteral("Gamma Quantum")));
    CHECK(search_results->item(0)->text().contains(QStringLiteral("entanglement")));

    title_btn->click();
    search_edit->clear();
    REQUIRE(waitUntil([&]() {
        return search_stack->currentWidget()->findChild<QTableView*>() == leaderboard;
    }));

    std::vector<std::vector<wiki::core::DocId>> subset_emissions;
    QObject::connect(
        &sidebar,
        &wiki::ui::sidebar::ControlSidebar::highlightSubsetChanged,
        [&](const std::vector<wiki::core::DocId>& ids) { subset_emissions.push_back(ids); });
    sidebar.setRawCategoryFilter(QStringLiteral("Quantum Physics"));
    REQUIRE_FALSE(subset_emissions.empty());
    CHECK(subset_emissions.back() == std::vector<wiki::core::DocId>{0u, 2u});

    auto* color_combo = findComboContainingText(sidebar, QStringLiteral("Hop Distance"));
    REQUIRE(color_combo != nullptr);
    const int cat_mode_idx =
        color_combo->findData(static_cast<int>(wiki::ui::graph::ColorMode::Category));
    REQUIRE(cat_mode_idx >= 0);
    color_combo->setCurrentIndex(cat_mode_idx);
    CHECK(color_combo->currentData().toInt() == static_cast<int>(wiki::ui::graph::ColorMode::Category));

    // Humanized structural class ThemedCheckBox controls with zero camelCase leaks.
    std::vector<const wiki::ui::theme::ThemedCheckBox*> themed_checks;
    for (const QCheckBox* cb : sidebar.findChildren<QCheckBox*>()) {
        if (const auto* themed = dynamic_cast<const wiki::ui::theme::ThemedCheckBox*>(cb);
            themed != nullptr) {
            themed_checks.push_back(themed);
        }
    }
    CHECK(themed_checks.size() >= static_cast<std::size_t>(wiki::core::kStructuralClassCount));

    auto hasCheckboxLabel = [&](const QString& expected) {
        return std::ranges::any_of(themed_checks, [&](const wiki::ui::theme::ThemedCheckBox* cb) {
            return cb->text().contains(expected);
        });
    };
    CHECK(hasCheckboxLabel(QStringLiteral("Dead ends")));
    CHECK(hasCheckboxLabel(QStringLiteral("Dead-end orphans")));
    CHECK(hasCheckboxLabel(QStringLiteral("Orphan groups")));

    for (const QCheckBox* cb : sidebar.findChildren<QCheckBox*>()) {
        CHECK_FALSE(cb->text().contains(QStringLiteral("DeadEnd")));
        CHECK_FALSE(cb->text().contains(QStringLiteral("OrphanGroup")));
    }
    for (const QLabel* lbl : sidebar.findChildren<QLabel*>()) {
        CHECK_FALSE(lbl->text().contains(QStringLiteral("DeadEnd")));
        CHECK_FALSE(lbl->text().contains(QStringLiteral("OrphanGroup")));
    }

    CHECK(sidebar.structuralClassMask() == 0x7Fu);
    auto* main_btn = findButtonByText<QPushButton>(sidebar, QStringLiteral("Main"));
    auto* anom_btn = findButtonByText<QPushButton>(sidebar, QStringLiteral("Anomalies"));
    REQUIRE(main_btn != nullptr);
    REQUIRE(anom_btn != nullptr);

    main_btn->click();
    CHECK(sidebar.structuralClassMask() == 0x01u);
    anom_btn->click();
    CHECK(sidebar.structuralClassMask() == 0x7Eu);
    sidebar.ensureStructuralClassChecked(wiki::core::StructuralClass::Normal);
    CHECK(sidebar.structuralClassMask() == 0x7Fu);

    // Leaderboard QTableView over all N=22 nodes, sorting, category filter, and font-metrics columns
    CHECK(leaderboard->model()->rowCount() == 22);
    CHECK(leaderboard->model()->headerData(0, Qt::Horizontal, Qt::DisplayRole).toString() ==
          QStringLiteral("Article"));
    CHECK(leaderboard->model()->headerData(1, Qt::Horizontal, Qt::DisplayRole).toString() ==
          QStringLiteral("Links"));
    CHECK(leaderboard->model()->headerData(2, Qt::Horizontal, Qt::DisplayRole).toString() ==
          QStringLiteral("PR"));
    CHECK(leaderboard->horizontalHeader()->sectionResizeMode(0) == QHeaderView::Stretch);
    CHECK(leaderboard->horizontalHeader()->sectionResizeMode(1) == QHeaderView::Fixed);
    CHECK(leaderboard->horizontalHeader()->sectionResizeMode(2) == QHeaderView::Fixed);
    CHECK(leaderboard->horizontalHeader()->sectionSize(1) > 0);
    CHECK(leaderboard->horizontalHeader()->sectionSize(2) > 0);
    CHECK(leaderboard->horizontalHeader()->sectionSize(1) >=
          QFontMetrics(leaderboard->font()).horizontalAdvance(QStringLiteral("Links")));
    CHECK(leaderboard->textElideMode() == Qt::ElideRight);
    CHECK(wiki::ui::formatCompactCount(31565u) == QStringLiteral("31.6k"));
    CHECK(wiki::ui::formatCompactCount(1250000u) == QStringLiteral("1.25M"));

    leaderboard->sortByColumn(1, Qt::DescendingOrder);
    CHECK(leaderboard->model()->index(0, 1).data(Qt::DisplayRole).toString() == QStringLiteral("8"));

    leaderboard->sortByColumn(2, Qt::DescendingOrder);
    CHECK(leaderboard->model()->index(0, 0).data(Qt::DisplayRole).toString() ==
          QStringLiteral("Gamma Quantum"));
    CHECK(leaderboard->model()->index(0, 2).data(Qt::DisplayRole).toString() ==
          QStringLiteral("20.00%"));

    // Real mouse clicks on the custom ThemedHeaderView must trigger sorting.
    sidebar.resize(360, 900);
    sidebar.show();
    QCoreApplication::processEvents();
    QHeaderView* hdr = leaderboard->horizontalHeader();
    REQUIRE(hdr != nullptr);
    CHECK(hdr->sectionsClickable());
    auto clickHeaderSection = [hdr](int section) {
        const QPointF pos(
            static_cast<double>(hdr->sectionViewportPosition(section)) +
                static_cast<double>(hdr->sectionSize(section)) / 2.0,
            static_cast<double>(hdr->height()) / 2.0);
        const QPointF global_pos = hdr->viewport()->mapToGlobal(pos);
        QMouseEvent press(
            QEvent::MouseButtonPress, pos, global_pos, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(
            QEvent::MouseButtonRelease, pos, global_pos, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(hdr->viewport(), &press);
        QCoreApplication::sendEvent(hdr->viewport(), &release);
        QCoreApplication::processEvents();
    };
    clickHeaderSection(1);
    CHECK(hdr->sortIndicatorSection() == 1);
    CHECK(hdr->sortIndicatorOrder() == Qt::DescendingOrder);
    CHECK(leaderboard->model()->index(0, 1).data(Qt::DisplayRole).toString() == QStringLiteral("8"));
    clickHeaderSection(1);
    CHECK(hdr->sortIndicatorOrder() == Qt::AscendingOrder);
    leaderboard->sortByColumn(1, Qt::DescendingOrder);

    auto* leaderboard_cat = leaderboard->parentWidget()->findChild<QComboBox*>();
    REQUIRE(leaderboard_cat != nullptr);
    const int sci_idx = leaderboard_cat->findData(3);
    REQUIRE(sci_idx >= 0);
    leaderboard_cat->setCurrentIndex(sci_idx);
    CHECK(leaderboard->model()->rowCount() == 3);
    leaderboard_cat->setCurrentIndex(0);
    CHECK(leaderboard->model()->rowCount() == 22);

    // Shortest path reachable & unreachable UI states
    std::vector<std::vector<wiki::core::DocId>> emitted_paths;
    QObject::connect(
        &sidebar,
        &wiki::ui::sidebar::ControlSidebar::shortestPathHighlighted,
        [&](const std::vector<wiki::core::DocId>& path) { emitted_paths.push_back(path); });

    auto* start_edit = findLineEditByPlaceholder(sidebar, QStringLiteral("Start article"));
    auto* target_edit = findLineEditByPlaceholder(sidebar, QStringLiteral("Target article"));
    auto* find_path_btn = findButtonByText<QPushButton>(sidebar, QStringLiteral("Find Path"));
    REQUIRE(start_edit != nullptr);
    REQUIRE(target_edit != nullptr);
    REQUIRE(find_path_btn != nullptr);

    start_edit->setText(QStringLiteral("Alpha Science"));
    target_edit->setText(QStringLiteral("Delta Algorithms"));
    find_path_btn->click();

    REQUIRE_FALSE(emitted_paths.empty());
    CHECK(emitted_paths.back() == std::vector<wiki::core::DocId>{0u, 1u, 2u, 3u});

    // Unreachable OrphanGroup node 18 ("Island Alpha")
    target_edit->setText(QStringLiteral("Island Alpha"));
    find_path_btn->click();
    CHECK(emitted_paths.back().empty());

    bool saw_unreachable_reason = false;
    for (QLabel* lbl : sidebar.findChildren<QLabel*>()) {
        if (lbl->text().contains(QStringLiteral("No path exists"))) {
            saw_unreachable_reason = true;
            break;
        }
    }
    CHECK(saw_unreachable_reason);

    // Async 1-10 Hop wavefront and Clear Hops restoring pre-hop ColorMode (Category)
    std::vector<std::vector<std::uint8_t>> hop_emissions;
    std::size_t hops_cleared_count = 0u;
    QObject::connect(
        &sidebar,
        &wiki::ui::sidebar::ControlSidebar::hopDistancesComputed,
        [&](const std::vector<std::uint8_t>& distances) {
            hop_emissions.push_back(distances);
        });
    QObject::connect(
        &sidebar,
        &wiki::ui::sidebar::ControlSidebar::hopsCleared,
        [&]() { ++hops_cleared_count; });

    sidebar.setSelectedNode(0u);
    auto* compute_hops_btn =
        findButtonByText<QPushButton>(sidebar, QStringLiteral("Compute 1-10 Hops from Selected"));
    REQUIRE(compute_hops_btn != nullptr);
    REQUIRE(compute_hops_btn->isEnabled());
    compute_hops_btn->click();

    REQUIRE(waitUntil([&]() { return !hop_emissions.empty(); }, 5000));
    const auto& dists = hop_emissions.front();
    REQUIRE(dists.size() == 22u);
    CHECK(dists[0] == 0u);
    CHECK(dists[1] == 1u);
    CHECK(dists[2] == 2u);
    CHECK(dists[3] == 3u);
    CHECK(dists[7] == 7u);
    CHECK(dists[18] == 255u);

    auto* hop_table = sidebar.findChild<QTableWidget*>();
    REQUIRE(hop_table != nullptr);
    REQUIRE(hop_table->rowCount() == 10);
    CHECK(hop_table->item(0, 1)->text() == QStringLiteral("5"));
    CHECK(hop_table->item(1, 1)->text() == QStringLiteral("1"));

    const std::size_t before_click_count = hop_emissions.size();
    emit hop_table->cellClicked(0, 0);
    CHECK(hop_emissions.size() == before_click_count + 1u);

    sidebar.syncColorMode(wiki::ui::graph::ColorMode::HopDistance);
    CHECK(color_combo->currentData().toInt() ==
          static_cast<int>(wiki::ui::graph::ColorMode::HopDistance));

    if (auto* clear_hops_btn = findAnyButtonByText(sidebar, QStringLiteral("Clear Hops"));
        clear_hops_btn != nullptr) {
        clear_hops_btn->click();
    } else {
        sidebar.clearHops();
    }
    CHECK(hops_cleared_count >= 1u);
    CHECK(color_combo->currentData().toInt() ==
          static_cast<int>(wiki::ui::graph::ColorMode::Category));
}

TEST_CASE("ControlSidebar formats structural counts with thousands separators and compact leaderboard counts on 1051-node corpus", "[ui][sidebar]") {
    const auto fonts = ensureUiTestAppAndFonts();
    ScopedTempDir tmp("wiki_ui_sidebar_counts");
    auto fixture = buildDoc1050Dataset(tmp.path());

    wiki::ui::sidebar::ControlSidebar sidebar(fonts);
    sidebar.setDataset(&fixture.store, &fixture.db);

    bool saw_comma_count = false;
    for (const QLabel* lbl : sidebar.findChildren<QLabel*>()) {
        if (lbl->text().contains(QStringLiteral("1,033"))) {
            saw_comma_count = true;
            break;
        }
    }
    for (const QCheckBox* cb : sidebar.findChildren<QCheckBox*>()) {
        if (cb->text().contains(QStringLiteral("1,033"))) {
            saw_comma_count = true;
            break;
        }
    }
    CHECK(saw_comma_count);
}

TEST_CASE("RacePanel handles start, liveTrailUpdated, optimal win, and giveUp cleanly", "[ui][race]") {
    const auto fonts = ensureUiTestAppAndFonts();
    ScopedTempDir tmp("wiki_ui_race");
    auto fixture = buildMiniDataset(tmp.path());

    wiki::ui::race::RacePanel panel(fonts);
    panel.setDataset(&fixture.store);
    panel.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());

    std::vector<bool> active_events;
    std::vector<std::vector<wiki::core::DocId>> live_trails;
    std::size_t reveal_count = 0u;
    std::size_t clear_count = 0u;
    QObject::connect(
        &panel,
        &wiki::ui::race::RacePanel::raceActiveChanged,
        [&](bool active) { active_events.push_back(active); });
    QObject::connect(
        &panel,
        &wiki::ui::race::RacePanel::liveTrailUpdated,
        [&](const std::vector<wiki::core::DocId>& trail) { live_trails.push_back(trail); });
    QObject::connect(
        &panel,
        &wiki::ui::race::RacePanel::revealTrailsRequested,
        [&](const std::vector<wiki::core::DocId>&, const std::vector<wiki::core::DocId>&) {
            ++reveal_count;
        });
    QObject::connect(
        &panel,
        &wiki::ui::race::RacePanel::clearTrailsRequested,
        [&]() { ++clear_count; });

    REQUIRE(panel.startRaceWithSeed(42u));
    CHECK(panel.state() == wiki::ui::race::RaceState::Active);
    CHECK(panel.clickCount() == 0u);
    REQUIRE_FALSE(active_events.empty());
    CHECK(active_events.back());
    REQUIRE_FALSE(live_trails.empty());
    CHECK(live_trails.back() == std::vector<wiki::core::DocId>{panel.startNode()});

    const auto opt = panel.optimalPath();
    REQUIRE(opt.size() >= 4u);
    REQUIRE(opt.front() == panel.startNode());
    REQUIRE(opt.back() == panel.targetNode());
    REQUIRE(panel.parDistance() == opt.size() - 1u);

    for (std::size_t i = 1u; i < opt.size(); ++i) {
        panel.recordPlayerNavigation(opt[i]);
    }
    CHECK(panel.state() == wiki::ui::race::RaceState::Won);
    CHECK(panel.clickCount() == panel.parDistance());
    CHECK(panel.playerTrail() == opt);
    CHECK(live_trails.back() == opt);

    REQUIRE(panel.startRaceWithSeed(99u));
    CHECK(panel.state() == wiki::ui::race::RaceState::Active);
    panel.giveUpRace();
    CHECK(panel.state() == wiki::ui::race::RaceState::GaveUp);
    CHECK(reveal_count >= 1u);

    panel.resetRace();
    CHECK(panel.state() == wiki::ui::race::RaceState::Idle);
    CHECK(clear_count >= 1u);
}

TEST_CASE("RacePanel Guided/Purist modes, target lead clue, Warm/Cold radar, hints, backtrack, and Daily seed", "[ui][race]") {
    const auto fonts = ensureUiTestAppAndFonts();
    ScopedTempDir tmp("wiki_ui_race_improvements");
    auto fixture = buildMiniDataset(tmp.path());

    wiki::ui::race::RacePanel panel(fonts);
    panel.setDataset(&fixture.store, &fixture.db);
    panel.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());

    // Daily seed button populates today's ISO date and starts deterministically.
    auto* daily_btn = findButtonByText<QPushButton>(panel, QStringLiteral("Daily"));
    REQUIRE(daily_btn != nullptr);
    daily_btn->click();
    auto* seed_edit = findLineEditByPlaceholder(panel, QStringLiteral("Integer or text seed"));
    REQUIRE(seed_edit != nullptr);
    CHECK(seed_edit->text().size() == 10);

    // Guided mode (default): target lead clue, radar distance, hints, and backtrack.
    CHECK(panel.assistMode() == wiki::ui::race::RaceAssistMode::Guided);
    REQUIRE(panel.startRaceWithSeed(42u));
    CHECK_FALSE(panel.targetLeadClue().isEmpty());
    CHECK(panel.currentDistanceToTarget() == panel.parDistance());
    CHECK(panel.backtrackCount() == 0u);
    CHECK(panel.hintCount() == 0u);

    // Requesting a hint on a non-dead-end page succeeds and increments hintCount.
    CHECK(panel.requestHint());
    CHECK(panel.hintCount() == 1u);

    // Clicking into a DeadEnd (node 8) makes currentDistanceToTarget == 255 and hint does not waste count.
    const wiki::core::DocId start_node = panel.startNode();
    panel.recordPlayerNavigation(8u);
    CHECK(panel.clickCount() == 1u);
    CHECK(panel.currentDistanceToTarget() == 255u);
    CHECK_FALSE(panel.requestHint());
    CHECK(panel.hintCount() == 1u);

    // Backtracking escapes the dead end without adding a click or decrementing forward clicks.
    std::vector<std::uint32_t> reopened;
    QObject::connect(
        &panel,
        &wiki::ui::race::RacePanel::openArticleRequested,
        [&](std::uint32_t doc_id) { reopened.push_back(doc_id); });
    CHECK(panel.backtrackStep());
    CHECK(panel.backtrackCount() == 1u);
    CHECK(panel.clickCount() == 1u);
    REQUIRE(panel.playerTrail() == std::vector<wiki::core::DocId>{start_node});
    REQUIRE_FALSE(reopened.empty());
    CHECK(reopened.back() == start_node);

    // Purist mode refuses hints.
    panel.resetRace();
    panel.setAssistMode(wiki::ui::race::RaceAssistMode::Purist);
    CHECK(panel.assistMode() == wiki::ui::race::RaceAssistMode::Purist);
    REQUIRE(panel.startRaceWithSeed(42u));
    CHECK_FALSE(panel.requestHint());
    CHECK(panel.hintCount() == 0u);
}

TEST_CASE("AppPreferences persists settings round-trip in isolated QSettings", "[ui][settings]") {
    (void)ensureUiTestAppAndFonts();
    clearIsolatedSettings();

    wiki::ui::settings::AppPreferences saved;
    saved.theme_index = 4;
    saved.custom_theme_path = QStringLiteral("/tmp/custom_theme.json");
    saved.glow_enabled = false;
    saved.glow_intensity = 1.25f;
    saved.sizing_mode = wiki::ui::graph::NodeSizingMode::Uniform;
    saved.node_size_scale = 1.45f;
    saved.degree_contrast = 0.65f;
    saved.show_labels = false;
    saved.show_detached_orphans = false;
    saved.color_mode = wiki::ui::graph::ColorMode::HopDistance;  // Must not persist HopDistance
    saved.navigation_mode = wiki::ui::graph::NavigationMode::TrackpadPan;
    saved.left_sidebar_width = 370;
    saved.right_reader_width = 490;
    saved.left_sidebar_visible = false;
    saved.right_reader_visible = true;

    wiki::ui::settings::saveAppPreferences(saved);
    const auto loaded = wiki::ui::settings::loadAppPreferences();

    CHECK(loaded.theme_index == 4);

    saved.theme_index = static_cast<int>(wiki::ui::theme::kBuiltInThemeCount) - 1;
    wiki::ui::settings::saveAppPreferences(saved);
    const auto loaded_latest = wiki::ui::settings::loadAppPreferences();
    CHECK(loaded_latest.theme_index == static_cast<int>(wiki::ui::theme::kBuiltInThemeCount) - 1);
    CHECK(loaded.custom_theme_path == QStringLiteral("/tmp/custom_theme.json"));
    CHECK_FALSE(loaded.glow_enabled);
    CHECK_THAT(loaded.glow_intensity, Catch::Matchers::WithinAbs(1.25, 0.01));
    CHECK(loaded.sizing_mode == wiki::ui::graph::NodeSizingMode::Uniform);
    CHECK_THAT(loaded.node_size_scale, Catch::Matchers::WithinAbs(1.45, 0.01));
    CHECK_THAT(loaded.degree_contrast, Catch::Matchers::WithinAbs(0.65, 0.01));
    CHECK_FALSE(loaded.show_labels);
    CHECK_FALSE(loaded.show_detached_orphans);
    CHECK(loaded.color_mode == wiki::ui::graph::ColorMode::Community);
    CHECK(loaded.navigation_mode == wiki::ui::graph::NavigationMode::TrackpadPan);
    CHECK(loaded.left_sidebar_width == 370);
    CHECK(loaded.right_reader_width == 490);
    CHECK_FALSE(loaded.left_sidebar_visible);
    CHECK(loaded.right_reader_visible);

    clearIsolatedSettings();
}

TEST_CASE("MainWindow loads dataset, collapses reader by default, drives floating HUD, SettingsDialog, and GraphViewport accessors", "[ui][mainwindow]") {
    const auto fonts = ensureUiTestAppAndFonts();
    clearIsolatedSettings();

    ScopedTempDir tmp("wiki_ui_mainwindow");
    (void)buildMiniDataset(tmp.path());

    wiki::ui::MainWindow window(fonts);
    REQUIRE(window.loadDatasetDir(tmp.path()));

    for (const auto& palette : wiki::ui::theme::ThemePalette::builtInThemes()) {
        window.applyTheme(palette);
        CHECK((QApplication::palette().color(QPalette::Window).lightness() < 128) ==
              palette.is_dark);
        if (const auto* hints = QGuiApplication::styleHints();
            hints != nullptr && hints->colorScheme() != Qt::ColorScheme::Unknown) {
            const auto expected_scheme =
                palette.is_dark ? Qt::ColorScheme::Dark : Qt::ColorScheme::Light;
            CHECK(hints->colorScheme() == expected_scheme);
        }
    }

    auto* splitter = window.findChild<QSplitter*>();
    auto* left_stack = window.findChild<QStackedWidget*>();
    auto* sidebar = window.findChild<wiki::ui::sidebar::ControlSidebar*>();
    auto* race_panel = window.findChild<wiki::ui::race::RacePanel*>();
    auto* viewport = window.findChild<wiki::ui::graph::GraphViewport*>();
    auto* reader = window.findChild<wiki::ui::reader::ArticleReader*>();
    auto* toolbar = window.findChild<QToolBar*>();
    REQUIRE(splitter != nullptr);
    REQUIRE(left_stack != nullptr);
    REQUIRE(sidebar != nullptr);
    REQUIRE(race_panel != nullptr);
    REQUIRE(viewport != nullptr);
    REQUIRE(reader != nullptr);
    REQUIRE(toolbar != nullptr);

    // Slim top bar must not contain theme combo or viewport buttons directly.
    CHECK(toolbar->findChild<QComboBox*>() == nullptr);

    // Reader is collapsed by default.
    CHECK_FALSE(reader->isVisibleTo(&window));
    REQUIRE(splitter->sizes().size() == 3);
    CHECK(splitter->sizes()[2] == 0);

    // Selecting an article loads it into the reader without auto-opening the sidebar.
    emit sidebar->articleSelected(0u, true);
    CHECK_FALSE(reader->isVisibleTo(&window));
    CHECK(reader->currentDocId() == 0u);

    // Opening and closing the Article Reader manually via the toolbar toggle.
    auto* reader_toggle_btn = findButtonByText<QToolButton>(window, QStringLiteral("Article Reader"));
    REQUIRE(reader_toggle_btn != nullptr);
    reader_toggle_btn->click();
    CHECK(reader->isVisibleTo(&window));
    reader_toggle_btn->click();
    CHECK_FALSE(reader->isVisibleTo(&window));

    // Selecting another node (via ControlSidebar or GraphViewport) keeps it closed.
    emit viewport->nodeSelected(1u);
    CHECK_FALSE(reader->isVisibleTo(&window));
    CHECK(reader->currentDocId() == 1u);

    auto* explore_btn = findButtonByText<QToolButton>(window, QStringLiteral("Explore"));
    auto* race_btn = findButtonByText<QToolButton>(window, QStringLiteral("Wiki Race"));
    auto* settings_btn = findButtonByText<QToolButton>(window, QStringLiteral("Settings"));
    auto* global_btn = findButtonByText<QToolButton>(window, QStringLiteral("Global"));
    auto* ego_btn = findButtonByText<QToolButton>(window, QStringLiteral("Local Ego"));
    auto* spring_btn = findButtonByText<QToolButton>(window, QStringLiteral("Spring"));
    auto* labels_btn = findButtonByText<QToolButton>(window, QStringLiteral("Labels"));
    auto* reset_btn = findButtonByText<QToolButton>(window, QStringLiteral("Reset"));
    REQUIRE(explore_btn != nullptr);
    REQUIRE(race_btn != nullptr);
    REQUIRE(settings_btn != nullptr);
    REQUIRE(global_btn != nullptr);
    REQUIRE(ego_btn != nullptr);
    REQUIRE(spring_btn != nullptr);
    REQUIRE(labels_btn != nullptr);
    REQUIRE(reset_btn != nullptr);

    CHECK(left_stack->currentWidget() == sidebar);
    race_btn->click();
    CHECK(left_stack->currentWidget() == race_panel);
    explore_btn->click();
    CHECK(left_stack->currentWidget() == sidebar);

    CHECK(viewport->viewMode() == wiki::ui::graph::ViewMode::GlobalMap);
    CHECK(viewport->egoSpringEnabled());
    CHECK(spring_btn->isChecked());
    CHECK_FALSE(spring_btn->isEnabled());
    CHECK_FALSE(spring_btn->isVisibleTo(&window));

    // Clicking Local Ego without a selected node must stay in GlobalMap, keep Spring hidden,
    // show a status bar hint, and show a non-blocking inline notice banner (no modal popup).
    viewport->setSelectedNode(wiki::core::kInvalidDocId, false);
    ego_btn->click();
    CHECK(viewport->viewMode() == wiki::ui::graph::ViewMode::GlobalMap);
    CHECK(global_btn->isChecked());
    CHECK_FALSE(ego_btn->isChecked());
    CHECK_FALSE(spring_btn->isEnabled());
    CHECK_FALSE(spring_btn->isVisibleTo(&window));
    CHECK(window.statusBar()->currentMessage().contains(QStringLiteral("Select an article node")));
    QLabel* ego_notice_label = nullptr;
    for (QLabel* lbl : window.findChildren<QLabel*>()) {
        if (lbl->text().contains(QStringLiteral("Select an article to inspect Local Ego View"))) {
            ego_notice_label = lbl;
            break;
        }
    }
    REQUIRE(ego_notice_label != nullptr);
    CHECK(ego_notice_label->isVisibleTo(&window));
    auto* notice_dismiss_btn =
        findButtonByText<QToolButton>(*ego_notice_label->parentWidget(), QStringLiteral("Dismiss"));
    REQUIRE(notice_dismiss_btn != nullptr);
    notice_dismiss_btn->click();
    CHECK_FALSE(ego_notice_label->isVisibleTo(&window));

    // Select a node before activating Local Ego View.
    viewport->setSelectedNode(0u, false);
    ego_btn->click();
    CHECK(viewport->viewMode() == wiki::ui::graph::ViewMode::LocalEgo);
    CHECK(ego_btn->isChecked());
    CHECK(spring_btn->isVisibleTo(&window));
    CHECK(spring_btn->isEnabled());
    CHECK(spring_btn->isChecked());
    CHECK(viewport->egoSpringEnabled());

    spring_btn->click();
    CHECK_FALSE(spring_btn->isChecked());
    CHECK_FALSE(viewport->egoSpringEnabled());

    spring_btn->click();
    CHECK(spring_btn->isChecked());
    CHECK(viewport->egoSpringEnabled());

    global_btn->click();
    CHECK(viewport->viewMode() == wiki::ui::graph::ViewMode::GlobalMap);
    CHECK(global_btn->isChecked());
    CHECK_FALSE(ego_btn->isChecked());
    CHECK_FALSE(spring_btn->isEnabled());
    CHECK_FALSE(spring_btn->isVisibleTo(&window));

    // Labels & Reset View HUD buttons
    CHECK(viewport->showLabels());
    labels_btn->click();
    CHECK_FALSE(viewport->showLabels());
    labels_btn->click();
    CHECK(viewport->showLabels());
    reset_btn->click();

    // Analytical banner appears during Hop Distance and clears via Clear Hops
    sidebar->syncColorMode(wiki::ui::graph::ColorMode::Category);
    if (auto* color_combo = findComboContainingText(*sidebar, QStringLiteral("Hop Distance"))) {
        const int cat_idx =
            color_combo->findData(static_cast<int>(wiki::ui::graph::ColorMode::Category));
        color_combo->setCurrentIndex(cat_idx);
    }
    std::vector<std::uint8_t> mock_hops(22u, 255u);
    mock_hops[0] = 0u;
    mock_hops[1] = 1u;
    emit sidebar->hopDistancesComputed(mock_hops);
    CHECK(viewport->colorMode() == wiki::ui::graph::ColorMode::HopDistance);

    QLabel* hop_banner_label = nullptr;
    for (QLabel* lbl : window.findChildren<QLabel*>()) {
        if (lbl->text().contains(QStringLiteral("Hop Distance from Alpha Science"))) {
            hop_banner_label = lbl;
            break;
        }
    }
    REQUIRE(hop_banner_label != nullptr);
    CHECK(hop_banner_label->isVisibleTo(&window));

    auto* banner_reset_btn =
        findButtonByText<QToolButton>(*hop_banner_label->parentWidget(), QStringLiteral("Reset"));
    REQUIRE(banner_reset_btn != nullptr);
    banner_reset_btn->click();
    CHECK(viewport->colorMode() == wiki::ui::graph::ColorMode::Category);
    CHECK_FALSE(hop_banner_label->isVisibleTo(&window));

    // SettingsDialog opening & live viewport updates
    settings_btn->click();
    auto* dlg = window.findChild<wiki::ui::settings::SettingsDialog*>();
    REQUIRE(dlg != nullptr);
    CHECK(dlg->isVisible());

    const auto sliders = dlg->findChildren<QSlider*>();
    REQUIRE(sliders.size() == 3);
    QSlider* glow_slider = sliders[0];
    QSlider* scale_slider = sliders[1];
    QSlider* contrast_slider = sliders[2];

    glow_slider->setValue(125);
    CHECK_THAT(viewport->glowIntensity(), Catch::Matchers::WithinAbs(1.25, 0.01));
    scale_slider->setValue(140);
    CHECK_THAT(viewport->nodeSizeScale(), Catch::Matchers::WithinAbs(1.40, 0.01));
    contrast_slider->setValue(65);
    CHECK_THAT(viewport->degreeContrast(), Catch::Matchers::WithinAbs(0.65, 0.01));

    auto* glow_cb = findButtonByText<QCheckBox>(
        *dlg, QStringLiteral("Atmospheric cluster glow"));
    auto* orphans_cb = findButtonByText<QCheckBox>(
        *dlg, QStringLiteral("Show detached orphan islands"));
    REQUIRE(glow_cb != nullptr);
    REQUIRE(orphans_cb != nullptr);
    CHECK(dynamic_cast<wiki::ui::theme::ThemedCheckBox*>(glow_cb) != nullptr);
    CHECK(dynamic_cast<wiki::ui::theme::ThemedCheckBox*>(orphans_cb) != nullptr);

    glow_cb->click();
    CHECK_FALSE(viewport->glowEnabled());
    orphans_cb->click();
    CHECK_FALSE(viewport->showDetachedOrphans());

    auto* sizing_combo = findComboContainingText(*dlg, QStringLiteral("Uniform size"));
    auto* nav_combo = findComboContainingText(*dlg, QStringLiteral("Trackpad (2-finger scroll pans)"));
    auto* theme_combo = findComboContainingText(*dlg, QStringLiteral("Crisp Daylight"));
    REQUIRE(sizing_combo != nullptr);
    REQUIRE(nav_combo != nullptr);
    REQUIRE(theme_combo != nullptr);

    sizing_combo->setCurrentIndex(
        sizing_combo->findData(static_cast<int>(wiki::ui::graph::NodeSizingMode::Uniform)));
    CHECK(viewport->nodeSizingMode() == wiki::ui::graph::NodeSizingMode::Uniform);

    nav_combo->setCurrentIndex(
        nav_combo->findData(static_cast<int>(wiki::ui::graph::NavigationMode::TrackpadPan)));
    CHECK(viewport->navigationMode() == wiki::ui::graph::NavigationMode::TrackpadPan);

    theme_combo->setCurrentIndex(1);  // Crisp Daylight (light theme)
    CHECK(QApplication::palette().color(QPalette::Window).lightness() >= 128);
    if (const auto* hints = QGuiApplication::styleHints();
        hints != nullptr && hints->colorScheme() != Qt::ColorScheme::Unknown) {
        CHECK(hints->colorScheme() == Qt::ColorScheme::Light);
    }

    auto* restore_btn = findButtonByText<QPushButton>(*dlg, QStringLiteral("Restore Defaults"));
    REQUIRE(restore_btn != nullptr);
    restore_btn->click();

    CHECK(viewport->glowEnabled());
    CHECK_THAT(viewport->glowIntensity(), Catch::Matchers::WithinAbs(0.70, 0.01));
    CHECK(viewport->nodeSizingMode() == wiki::ui::graph::NodeSizingMode::DegreeScaled);
    CHECK_THAT(viewport->nodeSizeScale(), Catch::Matchers::WithinAbs(1.00, 0.01));
    CHECK_THAT(viewport->degreeContrast(), Catch::Matchers::WithinAbs(1.00, 0.01));
    CHECK(viewport->showDetachedOrphans());
    CHECK(viewport->navigationMode() == wiki::ui::graph::NavigationMode::Auto);

    clearIsolatedSettings();
}

TEST_CASE("ThemedComboBox and ThemedCheckBox render theme-aware glyphs cleanly", "[ui][theme]") {
    const auto fonts = ensureUiTestAppAndFonts();
    const auto palette = wiki::ui::theme::ThemePalette::obsidianDark();

    wiki::ui::theme::ThemedComboBox combo;
    combo.setStyleSheet(palette.buildApplicationQss(fonts.sans_family, fonts.mono_family));
    combo.addItems({QStringLiteral("Obsidian Dark"), QStringLiteral("Crisp Daylight")});
    combo.setArrowColors(palette.text_secondary, palette.text_muted);
    combo.resize(180, 32);

    const QPixmap enabled_pm = combo.grab();
    REQUIRE_FALSE(enabled_pm.isNull());
    CHECK(enabled_pm.size() == QSize(180, 32));

    const QImage enabled_img = enabled_pm.toImage();
    bool saw_chevron_pixel = false;
    for (int y = 6; y < enabled_img.height() - 6 && !saw_chevron_pixel; ++y) {
        for (int x = enabled_img.width() - 26; x < enabled_img.width() - 2; ++x) {
            const QColor px = enabled_img.pixelColor(x, y);
            if (px != palette.panel_bg && px != palette.border && px != palette.input_bg) {
                saw_chevron_pixel = true;
                break;
            }
        }
    }
    CHECK(saw_chevron_pixel);

    combo.setEnabled(false);
    const QPixmap disabled_pm = combo.grab();
    REQUIRE_FALSE(disabled_pm.isNull());
    CHECK(disabled_pm.toImage() != enabled_img);

    wiki::ui::theme::ThemedCheckBox check(QStringLiteral("Dead ends"));
    check.setStyleSheet(palette.buildApplicationQss(fonts.sans_family, fonts.mono_family));
    check.setCheckColors(palette.window_bg, palette.text_muted);
    check.setChecked(true);
    check.resize(140, 28);
    const QPixmap checked_pm = check.grab();
    REQUIRE_FALSE(checked_pm.isNull());
    check.setChecked(false);
    const QPixmap unchecked_pm = check.grab();
    REQUIRE_FALSE(unchecked_pm.isNull());
    CHECK(checked_pm.toImage() != unchecked_pm.toImage());
}

TEST_CASE("doc://1050 hyperlink navigation works end-to-end in ArticleReader and Wikipedia Race", "[ui][reader][race]") {
    const auto fonts = ensureUiTestAppAndFonts();
    clearIsolatedSettings();
    ScopedTempDir tmp("wiki_ui_doc1050");
    auto fixture = buildDoc1050Dataset(tmp.path());

    SECTION("Clicking rendered doc://1050 anchor in ArticleReader emits articleLinkActivated(1050)") {
        wiki::ui::reader::ArticleReader reader(fonts);
        reader.setDataset(&fixture.store, &fixture.db);
        reader.applyTheme(wiki::ui::theme::ThemePalette::obsidianDark());
        reader.resize(640, 480);
        reader.show();

        std::vector<std::uint32_t> activated;
        QObject::connect(
            &reader,
            &wiki::ui::reader::ArticleReader::articleLinkActivated,
            [&](std::uint32_t doc_id) { activated.push_back(doc_id); });

        reader.displayArticle(0u, true);
        auto* browser = reader.findChild<QTextBrowser*>();
        REQUIRE(browser != nullptr);

        clickRenderedHyperlink(browser, QStringLiteral("Article 1050"), QStringLiteral("doc://1050"));
        REQUIRE(activated.size() == 1u);
        CHECK(activated.front() == 1050u);

        // Verify alternative doc:// URL forms too.
        emit browser->anchorClicked(QUrl(QStringLiteral("doc://0")));
        emit browser->anchorClicked(QUrl(QStringLiteral("doc:///1050")));
        emit browser->anchorClicked(QUrl(QStringLiteral("doc:///id/1050")));
        emit browser->anchorClicked(QUrl(QStringLiteral("doc://id/1050")));
        REQUIRE(activated.size() == 5u);
        CHECK(activated[1] == 0u);
        CHECK(activated[2] == 1050u);
        CHECK(activated[3] == 1050u);
        CHECK(activated[4] == 1050u);
    }

    SECTION("Clicking doc:// links inside MainWindow completes and wins a Wikipedia Race through doc://1050") {
        wiki::ui::MainWindow window(fonts);
        REQUIRE(window.loadDatasetDir(tmp.path()));
        window.resize(1280, 800);
        window.show();
        QCoreApplication::processEvents();

        auto* race_panel = window.findChild<wiki::ui::race::RacePanel*>();
        auto* reader = window.findChild<wiki::ui::reader::ArticleReader*>();
        auto* viewport = window.findChild<wiki::ui::graph::GraphViewport*>();
        REQUIRE(race_panel != nullptr);
        REQUIRE(reader != nullptr);
        REQUIRE(viewport != nullptr);
        auto* browser = reader->findChild<QTextBrowser*>();
        REQUIRE(browser != nullptr);

        std::uint64_t chosen_seed = 0u;
        for (std::uint64_t seed = 1u; seed <= 100u; ++seed) {
            if (race_panel->startRaceWithSeed(seed)) {
                const auto& path = race_panel->optimalPath();
                if (std::ranges::find(path, 1050u) != path.end()) {
                    chosen_seed = seed;
                    break;
                }
            }
        }
        REQUIRE(chosen_seed > 0u);
        REQUIRE(race_panel->state() == wiki::ui::race::RaceState::Active);
        QCoreApplication::processEvents();

        const std::vector<wiki::core::DocId> opt = race_panel->optimalPath();
        REQUIRE(opt.size() >= 4u);
        CHECK(reader->isVisibleTo(&window));
        CHECK(reader->currentDocId() == opt.front());
        CHECK(viewport->selectedNode() == opt.front());

        for (std::size_t i = 1u; i < opt.size(); ++i) {
            const wiki::core::DocId next_id = opt[i];
            const QString link_text = QStringLiteral("Article %1").arg(next_id);
            const QString href = QStringLiteral("doc://%1").arg(next_id);
            clickRenderedHyperlink(browser, link_text, href);
            CHECK(reader->currentDocId() == next_id);
        }

        CHECK(race_panel->state() == wiki::ui::race::RaceState::Won);
        CHECK(race_panel->clickCount() == race_panel->parDistance());
        CHECK(race_panel->playerTrail() == opt);
    }

    clearIsolatedSettings();
}
