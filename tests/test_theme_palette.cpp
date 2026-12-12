#include "core/types.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <nlohmann/json.hpp>

#include <QCoreApplication>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QImage>
#include <QPalette>
#include <QPixmap>
#include <QSize>

#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <string_view>

namespace {

void checkRgbaInUnitRange(const std::array<float, 4>& rgba) {
    for (const float channel : rgba) {
        CHECK(std::isfinite(channel));
        CHECK(channel >= 0.0f);
        CHECK(channel <= 1.0f);
    }
}

void checkPalettesEqual(const wiki::ui::theme::ThemePalette& a,
                        const wiki::ui::theme::ThemePalette& b) {
    CHECK(a.name == b.name);
    CHECK(a.is_dark == b.is_dark);

    CHECK(a.window_bg == b.window_bg);
    CHECK(a.panel_bg == b.panel_bg);
    CHECK(a.elevated_bg == b.elevated_bg);
    CHECK(a.input_bg == b.input_bg);
    CHECK(a.hover_bg == b.hover_bg);
    CHECK(a.border == b.border);
    CHECK(a.border_strong == b.border_strong);

    CHECK(a.text_primary == b.text_primary);
    CHECK(a.text_secondary == b.text_secondary);
    CHECK(a.text_muted == b.text_muted);

    CHECK(a.accent == b.accent);
    CHECK(a.accent_hover == b.accent_hover);
    CHECK(a.selection_bg == b.selection_bg);
    CHECK(a.badge_bg == b.badge_bg);
    CHECK(a.reader_infobox_bg == b.reader_infobox_bg);
    CHECK(a.reader_code_bg == b.reader_code_bg);
    CHECK(a.reader_redlink == b.reader_redlink);

    CHECK(a.canvas_bg == b.canvas_bg);
    CHECK(a.node_default == b.node_default);
    CHECK(a.node_selected == b.node_selected);
    CHECK(a.node_hover == b.node_hover);
    CHECK(a.edge_outgoing == b.edge_outgoing);
    CHECK(a.edge_incoming == b.edge_incoming);
    CHECK(a.edge_mutual == b.edge_mutual);
    CHECK(a.edge_path == b.edge_path);
    CHECK(a.edge_race == b.edge_race);

    for (std::size_t i = 0; i < wiki::core::kTopCategoryCount; ++i) {
        CHECK(a.category_colors[i] == b.category_colors[i]);
    }
    for (std::size_t i = 0; i < wiki::core::kStructuralClassCount; ++i) {
        CHECK(a.structural_colors[i] == b.structural_colors[i]);
    }
}

QGuiApplication& ensureOffscreenGuiApp() {
    static int argc = 1;
    static char arg0[] = "test_theme_palette";
    static char* argv[] = {arg0, nullptr};
    static std::unique_ptr<QGuiApplication> app = []() {
        if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
            qputenv("QT_QPA_PLATFORM", "offscreen");
        }
        return std::make_unique<QGuiApplication>(argc, argv);
    }();
    return *app;
}

[[nodiscard]] QString extractQssRuleBody(const QString& qss, const QString& selector) {
    const qsizetype sel_idx = qss.indexOf(selector + QStringLiteral(" {"));
    if (sel_idx < 0) {
        return {};
    }
    const qsizetype open_idx = qss.indexOf(QChar('{'), sel_idx);
    const qsizetype close_idx = qss.indexOf(QChar('}'), open_idx + 1);
    if (open_idx < 0 || close_idx < 0) {
        return {};
    }
    return qss.mid(open_idx + 1, close_idx - open_idx - 1);
}

}  // namespace

TEST_CASE("Built-in themes match design tokens and polarity", "[theme]") {
    using wiki::ui::theme::BuiltInTheme;
    using wiki::ui::theme::ThemePalette;

    const auto themes = ThemePalette::builtInThemes();
    REQUIRE(themes.size() == wiki::ui::theme::kBuiltInThemeCount);
    REQUIRE(themes.size() == 12);

    const auto& obsidian_dark = themes[0];
    CHECK(obsidian_dark.name == "Obsidian Dark");
    CHECK(obsidian_dark.is_dark);
    CHECK(obsidian_dark.canvas_bg == QColor("#0E0F11"));
    CHECK(obsidian_dark.window_bg == QColor("#141518"));
    CHECK(obsidian_dark.panel_bg == QColor("#191B1F"));
    CHECK(obsidian_dark.elevated_bg == QColor("#22252A"));
    CHECK(obsidian_dark.input_bg == QColor("#111215"));
    CHECK(obsidian_dark.hover_bg == QColor("#282C33"));
    CHECK(obsidian_dark.border == QColor("#2A2D34"));
    CHECK(obsidian_dark.border_strong == QColor("#3D424D"));
    CHECK(obsidian_dark.text_primary == QColor("#EAECEF"));
    CHECK(obsidian_dark.text_secondary == QColor("#A3A8B2"));
    CHECK(obsidian_dark.text_muted == QColor("#6E7480"));
    CHECK(obsidian_dark.accent == QColor("#C98A4B"));
    CHECK(obsidian_dark.node_selected == QColor("#F5F3EE"));
    CHECK(obsidian_dark.edge_outgoing == QColor("#6C9BC4"));
    CHECK(obsidian_dark.edge_incoming == QColor("#6BA883"));
    CHECK(obsidian_dark.edge_mutual == QColor("#C98A4B"));
    CHECK(obsidian_dark.edge_path == QColor("#CC6B61"));
    CHECK(obsidian_dark.edge_race == QColor("#67ACA9"));

    const auto& crisp_daylight = themes[1];
    CHECK(crisp_daylight.name == "Crisp Daylight");
    CHECK_FALSE(crisp_daylight.is_dark);
    CHECK(crisp_daylight.canvas_bg == QColor("#F5F4F0"));
    CHECK(crisp_daylight.window_bg == QColor("#FAF9F6"));
    CHECK(crisp_daylight.panel_bg == QColor("#F0EFEA"));
    CHECK(crisp_daylight.elevated_bg == QColor("#FFFFFF"));
    CHECK(crisp_daylight.input_bg == QColor("#FFFFFF"));
    CHECK(crisp_daylight.hover_bg == QColor("#E6E4DD"));
    CHECK(crisp_daylight.border == QColor("#DCD9D0"));
    CHECK(crisp_daylight.border_strong == QColor("#BEB9AD"));
    CHECK(crisp_daylight.text_primary == QColor("#1C1E21"));
    CHECK(crisp_daylight.text_secondary == QColor("#525760"));
    CHECK(crisp_daylight.text_muted == QColor("#7C828C"));
    CHECK(crisp_daylight.accent == QColor("#24598F"));
    CHECK(crisp_daylight.node_selected == QColor("#16181C"));

    const auto& midnight_slate = themes[2];
    CHECK(midnight_slate.name == "Midnight Slate");
    CHECK(midnight_slate.is_dark);
    CHECK(midnight_slate.canvas_bg == QColor("#0C1017"));
    CHECK(midnight_slate.window_bg == QColor("#111620"));
    CHECK(midnight_slate.panel_bg == QColor("#161C28"));
    CHECK(midnight_slate.elevated_bg == QColor("#1E2636"));
    CHECK(midnight_slate.border == QColor("#263144"));
    CHECK(midnight_slate.text_primary == QColor("#E2E7F0"));
    CHECK(midnight_slate.accent == QColor("#6EA4D8"));
    CHECK(midnight_slate.node_selected == QColor("#F2F5FA"));

    const auto& nord_polar = themes[3];
    CHECK(nord_polar.name == "Nord Polar");
    CHECK(nord_polar.is_dark);
    CHECK(nord_polar.canvas_bg == QColor("#1C2026"));
    CHECK(nord_polar.window_bg == QColor("#232830"));
    CHECK(nord_polar.panel_bg == QColor("#282E38"));
    CHECK(nord_polar.elevated_bg == QColor("#323946"));
    CHECK(nord_polar.border == QColor("#3B4352"));
    CHECK(nord_polar.text_primary == QColor("#E6EAF0"));
    CHECK(nord_polar.accent == QColor("#7CB4BE"));
    CHECK(nord_polar.node_selected == QColor("#F2F4F7"));

    const auto& gruvbox_espresso = themes[4];
    CHECK(gruvbox_espresso.name == "Gruvbox Espresso");
    CHECK(gruvbox_espresso.is_dark);
    CHECK(gruvbox_espresso.canvas_bg == QColor("#151311"));
    CHECK(gruvbox_espresso.window_bg == QColor("#1C1916"));
    CHECK(gruvbox_espresso.panel_bg == QColor("#24201C"));
    CHECK(gruvbox_espresso.elevated_bg == QColor("#2E2924"));
    CHECK(gruvbox_espresso.border == QColor("#3D362F"));
    CHECK(gruvbox_espresso.text_primary == QColor("#EADCC6"));
    CHECK(gruvbox_espresso.accent == QColor("#D08752"));
    CHECK(gruvbox_espresso.node_selected == QColor("#F7EEDF"));

    const auto& monokai_carbon = themes[5];
    CHECK(monokai_carbon.name == "Monokai Carbon");
    CHECK(monokai_carbon.is_dark);
    CHECK(monokai_carbon.canvas_bg == QColor("#141513"));
    CHECK(monokai_carbon.window_bg == QColor("#1B1C19"));
    CHECK(monokai_carbon.panel_bg == QColor("#222420"));
    CHECK(monokai_carbon.elevated_bg == QColor("#2B2D28"));
    CHECK(monokai_carbon.border == QColor("#373A33"));
    CHECK(monokai_carbon.text_primary == QColor("#EFEFE9"));
    CHECK(monokai_carbon.accent == QColor("#89B87A"));
    CHECK(monokai_carbon.node_selected == QColor("#F7F7F2"));

    const auto& solarized_paper = themes[6];
    CHECK(solarized_paper.name == "Solarized Paper");
    CHECK_FALSE(solarized_paper.is_dark);
    CHECK(solarized_paper.canvas_bg == QColor("#F3ECD9"));
    CHECK(solarized_paper.window_bg == QColor("#F8F2E2"));
    CHECK(solarized_paper.panel_bg == QColor("#EDE5CE"));
    CHECK(solarized_paper.elevated_bg == QColor("#FBF7EC"));
    CHECK(solarized_paper.border == QColor("#D6CCB3"));
    CHECK(solarized_paper.text_primary == QColor("#1B353C"));
    CHECK(solarized_paper.accent == QColor("#1F6E8C"));
    CHECK(solarized_paper.node_selected == QColor("#14262B"));

    const auto& arctic_mist = themes[7];
    CHECK(arctic_mist.name == "Arctic Mist");
    CHECK_FALSE(arctic_mist.is_dark);
    CHECK(arctic_mist.canvas_bg == QColor("#EEF2F5"));
    CHECK(arctic_mist.window_bg == QColor("#F6F8FA"));
    CHECK(arctic_mist.panel_bg == QColor("#E8EEF3"));
    CHECK(arctic_mist.elevated_bg == QColor("#FFFFFF"));
    CHECK(arctic_mist.border == QColor("#CFD9E3"));
    CHECK(arctic_mist.text_primary == QColor("#1B2430"));
    CHECK(arctic_mist.accent == QColor("#2C628F"));
    CHECK(arctic_mist.node_selected == QColor("#131B24"));

    const auto& graphite_studio = themes[8];
    CHECK(graphite_studio.name == "Graphite Studio");
    CHECK(graphite_studio.is_dark);
    CHECK(graphite_studio.canvas_bg == QColor("#101216"));
    CHECK(graphite_studio.window_bg == QColor("#171A20"));
    CHECK(graphite_studio.panel_bg == QColor("#1C2027"));
    CHECK(graphite_studio.elevated_bg == QColor("#242933"));
    CHECK(graphite_studio.border == QColor("#2E3440"));
    CHECK(graphite_studio.text_primary == QColor("#EEF1F6"));
    CHECK(graphite_studio.accent == QColor("#4E9EEF"));
    CHECK(graphite_studio.node_selected == QColor("#F7F9FC"));

    const auto& inkwell_dusk = themes[9];
    CHECK(inkwell_dusk.name == "Inkwell Dusk");
    CHECK(inkwell_dusk.is_dark);
    CHECK(inkwell_dusk.canvas_bg == QColor("#13141C"));
    CHECK(inkwell_dusk.window_bg == QColor("#1B1D29"));
    CHECK(inkwell_dusk.panel_bg == QColor("#212433"));
    CHECK(inkwell_dusk.elevated_bg == QColor("#2A2E40"));
    CHECK(inkwell_dusk.border == QColor("#34394F"));
    CHECK(inkwell_dusk.text_primary == QColor("#ECEFF7"));
    CHECK(inkwell_dusk.accent == QColor("#E8A84C"));
    CHECK(inkwell_dusk.node_selected == QColor("#FAF6EE"));

    const auto& everforest_slate = themes[10];
    CHECK(everforest_slate.name == "Everforest Slate");
    CHECK(everforest_slate.is_dark);
    CHECK(everforest_slate.canvas_bg == QColor("#131715"));
    CHECK(everforest_slate.window_bg == QColor("#1C221F"));
    CHECK(everforest_slate.panel_bg == QColor("#222925"));
    CHECK(everforest_slate.elevated_bg == QColor("#2B332E"));
    CHECK(everforest_slate.border == QColor("#36403A"));
    CHECK(everforest_slate.text_primary == QColor("#ECE8DF"));
    CHECK(everforest_slate.accent == QColor("#5AC49A"));
    CHECK(everforest_slate.node_selected == QColor("#F8F5EC"));

    const auto& drafting_vellum = themes[11];
    CHECK(drafting_vellum.name == "Drafting Vellum");
    CHECK_FALSE(drafting_vellum.is_dark);
    CHECK(drafting_vellum.canvas_bg == QColor("#F2F0EA"));
    CHECK(drafting_vellum.window_bg == QColor("#F9F8F4"));
    CHECK(drafting_vellum.panel_bg == QColor("#EDEBE4"));
    CHECK(drafting_vellum.elevated_bg == QColor("#FFFFFF"));
    CHECK(drafting_vellum.border == QColor("#D5D1C6"));
    CHECK(drafting_vellum.text_primary == QColor("#181B22"));
    CHECK(drafting_vellum.accent == QColor("#1B62C2"));
    CHECK(drafting_vellum.node_selected == QColor("#12151C"));

    for (const auto& t : themes) {
        CHECK(t.selection_bg.isValid());
        CHECK(t.badge_bg.isValid());
        CHECK(t.reader_infobox_bg.isValid());
        CHECK(t.reader_code_bg.isValid());
        CHECK(t.reader_redlink.isValid());
        CHECK(t.node_default.isValid());
        CHECK(t.node_selected.isValid());
        CHECK(t.node_hover.isValid());
        if (t.is_dark) {
            CHECK(t.node_selected.lightnessF() > 0.85f);
        } else {
            CHECK(t.node_selected.lightnessF() < 0.20f);
        }
        for (const QColor& c : t.category_colors) {
            CHECK(c.isValid());
        }
        for (const QColor& c : t.structural_colors) {
            CHECK(c.isValid());
        }
    }

    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::ObsidianDark).name == "Obsidian Dark");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::CrispDaylight).name == "Crisp Daylight");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::MidnightSlate).name == "Midnight Slate");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::NordPolar).name == "Nord Polar");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::GruvboxEspresso).name == "Gruvbox Espresso");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::MonokaiCarbon).name == "Monokai Carbon");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::SolarizedPaper).name == "Solarized Paper");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::ArcticMist).name == "Arctic Mist");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::GraphiteStudio).name == "Graphite Studio");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::InkwellDusk).name == "Inkwell Dusk");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::EverforestSlate).name == "Everforest Slate");
    CHECK(ThemePalette::fromBuiltIn(BuiltInTheme::DraftingVellum).name == "Drafting Vellum");
}

TEST_CASE("ThemePalette JSON serialization round-trips and validates strictly", "[theme]") {
    for (const auto& theme : wiki::ui::theme::ThemePalette::builtInThemes()) {
        const std::string json_text = theme.toJsonString();
        const auto parsed = wiki::ui::theme::ThemePalette::fromJsonString(json_text);
        REQUIRE(parsed.has_value());
        checkPalettesEqual(theme, *parsed);
    }

    const std::string base_json_str = wiki::ui::theme::ThemePalette::obsidianDark().toJsonString();

    SECTION("Rejects malformed JSON and non-object JSON") {
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString("{not valid").has_value());
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString("[]").has_value());
    }

    SECTION("Rejects missing or empty name") {
        auto j = nlohmann::json::parse(base_json_str);
        j.erase("name");
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString(j.dump()).has_value());

        j["name"] = "";
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString(j.dump()).has_value());
    }

    SECTION("Rejects missing color key and invalid hex strings") {
        auto missing = nlohmann::json::parse(base_json_str);
        missing.erase("edge_race");
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString(missing.dump()).has_value());

        const char* bad_hexes[] = {"#123", "0D1117", "#ZZZZZZ", "red", "#0D1117FF", ""};
        for (const char* bad : bad_hexes) {
            auto invalid = nlohmann::json::parse(base_json_str);
            invalid["window_bg"] = bad;
            INFO("Bad hex: " << bad);
            CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString(invalid.dump()).has_value());
        }
    }

    SECTION("Rejects wrong array lengths for category_colors and structural_colors") {
        auto short_cats = nlohmann::json::parse(base_json_str);
        short_cats["category_colors"].erase(short_cats["category_colors"].begin());
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString(short_cats.dump()).has_value());

        auto short_struct = nlohmann::json::parse(base_json_str);
        short_struct["structural_colors"].erase(short_struct["structural_colors"].begin());
        CHECK_FALSE(wiki::ui::theme::ThemePalette::fromJsonString(short_struct.dump()).has_value());
    }
}

TEST_CASE("ThemePalette expands QSS, reader CSS, and GL uniforms cleanly", "[theme]") {
    for (const auto& theme : wiki::ui::theme::ThemePalette::builtInThemes()) {
        const QString qss = theme.buildApplicationQss(
            QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"));
        CHECK_FALSE(qss.isEmpty());
        CHECK_FALSE(qss.contains(QStringLiteral("{{")));
        CHECK_FALSE(qss.contains(QStringLiteral("}}")));
        CHECK(qss.contains(QStringLiteral("IBM Plex Sans")));
        CHECK(qss.contains(QStringLiteral("IBM Plex Mono")));
        CHECK(qss.contains(QStringLiteral("QMainWindow")));
        CHECK(qss.contains(QStringLiteral("QDialog")));
        CHECK(qss.contains(QStringLiteral("QDialogButtonBox")));
        CHECK(qss.contains(QStringLiteral("QSplitter::handle")));
        CHECK(qss.contains(QStringLiteral("QToolBar")));
        CHECK(qss.contains(QStringLiteral("QToolButton")));
        CHECK(qss.contains(QStringLiteral("QToolButton[shellToggle=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QFrame[segmented=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QToolButton[segment=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QPushButton[segment=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QToolButton[accordion=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QScrollArea")));
        CHECK(qss.contains(QStringLiteral("QLineEdit")));
        CHECK(qss.contains(QStringLiteral("QPushButton")));
        CHECK(qss.contains(QStringLiteral("QPushButton[accent=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QPushButton[destructive=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QComboBox")));
        CHECK(qss.contains(QStringLiteral("QComboBox::drop-down")));
        CHECK(qss.contains(QStringLiteral("QComboBox::down-arrow")));
        CHECK(qss.contains(QStringLiteral("QCheckBox")));
        CHECK(qss.contains(QStringLiteral("QSlider::groove:horizontal")));
        CHECK(qss.contains(QStringLiteral("QSlider::handle:horizontal")));
        CHECK(qss.contains(QStringLiteral("QListView")));
        CHECK(qss.contains(QStringLiteral("QTreeView")));
        CHECK(qss.contains(QStringLiteral("QTableView")));
        CHECK(qss.contains(QStringLiteral("QTabWidget::pane")));
        CHECK(qss.contains(QStringLiteral("QTabBar::tab:selected")));
        CHECK(qss.contains(QStringLiteral("QTabBar::scroller")));
        CHECK(qss.contains(QStringLiteral("QTabBar QToolButton")));
        CHECK(qss.contains(QStringLiteral("QTextBrowser")));
        CHECK(qss.contains(QStringLiteral("QScrollBar")));
        CHECK(qss.contains(QStringLiteral("QLabel")));
        CHECK(qss.contains(QStringLiteral("QFrame")));
        CHECK(qss.contains(QStringLiteral("QFrame[hud=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QMenu")));
        CHECK(qss.contains(QStringLiteral("QStatusBar")));
        CHECK(qss.contains(QStringLiteral("QToolTip")));
        CHECK(qss.contains(theme.window_bg.name(QColor::HexRgb).toUpper()));
        CHECK(qss.contains(theme.accent.name(QColor::HexRgb).toUpper()));

        // Verify border soup is eliminated on docked structural containers.
        for (const QString& container : {
                 QStringLiteral("QTabWidget::pane"),
                 QStringLiteral("QListView"),
                 QStringLiteral("QTreeView"),
                 QStringLiteral("QTableView"),
                 QStringLiteral("QTextBrowser"),
             }) {
            const QString body = extractQssRuleBody(qss, container);
            INFO("Container: " << container.toStdString());
            REQUIRE_FALSE(body.isEmpty());
            CHECK(body.contains(QStringLiteral("border: none;")));
            CHECK(body.contains(QStringLiteral("border-radius: 0px;")));
        }

        // Verify explicit selection legibility in both active and inactive states.
        CHECK(qss.contains(QStringLiteral("QTableView::item:selected")));
        CHECK(qss.contains(QStringLiteral("QTableView::item:selected:active")));
        CHECK(qss.contains(QStringLiteral("QTableView::item:selected:!active")));
        CHECK(qss.contains(QStringLiteral("QListView::item:selected")));
        CHECK(qss.contains(QStringLiteral("QListView::item:selected:active")));
        CHECK(qss.contains(QStringLiteral("QListView::item:selected:!active")));
        CHECK(qss.contains(QStringLiteral("QTreeView::item:selected")));
        CHECK(qss.contains(QStringLiteral("QTreeView::item:selected:active")));
        CHECK(qss.contains(QStringLiteral("QTreeView::item:selected:!active")));

        // Verify QPalette covers Active, Inactive, and Disabled across all standard roles.
        const QPalette pal = theme.buildApplicationPalette();
        for (const auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
            CHECK(pal.color(group, QPalette::Window) == theme.window_bg);
            CHECK(pal.color(group, QPalette::ToolTipBase) == theme.elevated_bg);
            CHECK(pal.color(group, QPalette::PlaceholderText) == theme.text_muted);
        }
        for (const auto group : {QPalette::Active, QPalette::Inactive}) {
            CHECK(pal.color(group, QPalette::WindowText) == theme.text_primary);
            CHECK(pal.color(group, QPalette::Base) == theme.input_bg);
            CHECK(pal.color(group, QPalette::AlternateBase) == theme.panel_bg);
            CHECK(pal.color(group, QPalette::ToolTipText) == theme.text_primary);
            CHECK(pal.color(group, QPalette::Text) == theme.text_primary);
            CHECK(pal.color(group, QPalette::Button) == theme.elevated_bg);
            CHECK(pal.color(group, QPalette::ButtonText) == theme.text_primary);
            CHECK(pal.color(group, QPalette::HighlightedText) == theme.text_primary);
            CHECK(pal.color(group, QPalette::Link) == theme.accent);
        }
        CHECK(pal.color(QPalette::Active, QPalette::Highlight) == theme.selection_bg);
        CHECK(pal.color(QPalette::Inactive, QPalette::Highlight) == theme.hover_bg);
        CHECK(pal.color(QPalette::Disabled, QPalette::WindowText) == theme.text_muted);
        CHECK(pal.color(QPalette::Disabled, QPalette::Base) == theme.panel_bg);
        CHECK(pal.color(QPalette::Disabled, QPalette::AlternateBase) == theme.window_bg);
        CHECK(pal.color(QPalette::Disabled, QPalette::ToolTipText) == theme.text_muted);
        CHECK(pal.color(QPalette::Disabled, QPalette::Text) == theme.text_muted);
        CHECK(pal.color(QPalette::Disabled, QPalette::Button) == theme.panel_bg);
        CHECK(pal.color(QPalette::Disabled, QPalette::ButtonText) == theme.text_muted);
        CHECK(pal.color(QPalette::Disabled, QPalette::Highlight) == theme.hover_bg);
        CHECK(pal.color(QPalette::Disabled, QPalette::HighlightedText) == theme.text_muted);
        CHECK(pal.color(QPalette::Disabled, QPalette::Link) == theme.text_muted);

        const QString css = theme.buildReaderCss(
            QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"));
        CHECK_FALSE(css.isEmpty());
        CHECK_FALSE(css.contains(QStringLiteral("{{")));
        CHECK_FALSE(css.contains(QStringLiteral("}}")));
        CHECK(css.contains(QStringLiteral("body")));
        CHECK(css.contains(QStringLiteral("line-height: 1.65;")));
        CHECK(css.contains(QStringLiteral(".article-wrap")));
        CHECK(css.contains(QStringLiteral("max-width: 720px;")));
        CHECK(css.contains(QStringLiteral(".infobox-toggle")));
        CHECK(css.contains(QStringLiteral("table.infobox")));
        CHECK(css.contains(QStringLiteral("width: 100%;")));
        CHECK(css.contains(QStringLiteral("width: 34%;")));
        CHECK(css.contains(QStringLiteral("table.wikitable")));
        CHECK(css.contains(QStringLiteral(".redlink")));
        CHECK(css.contains(QStringLiteral("blockquote")));
        CHECK(css.contains(QStringLiteral("code")));
        CHECK(css.contains(QStringLiteral("pre")));
        CHECK(css.contains(theme.text_muted.name(QColor::HexRgb).toUpper()));

        const auto uniforms = theme.packGlUniforms();
        CHECK_THAT(uniforms.params[0],
                   Catch::Matchers::WithinAbs(theme.is_dark ? 1.0f : 0.0f, 1e-6f));
        checkRgbaInUnitRange(uniforms.canvas_bg);
        checkRgbaInUnitRange(uniforms.node_default);
        checkRgbaInUnitRange(uniforms.node_selected);
        checkRgbaInUnitRange(uniforms.node_hover);
        checkRgbaInUnitRange(uniforms.edge_outgoing);
        checkRgbaInUnitRange(uniforms.edge_incoming);
        checkRgbaInUnitRange(uniforms.edge_mutual);
        checkRgbaInUnitRange(uniforms.edge_path);
        checkRgbaInUnitRange(uniforms.edge_race);
        CHECK_THAT(uniforms.canvas_bg[0],
                   Catch::Matchers::WithinAbs(theme.canvas_bg.redF(), 1e-5f));
        CHECK_THAT(uniforms.edge_outgoing[2],
                   Catch::Matchers::WithinAbs(theme.edge_outgoing.blueF(), 1e-5f));

        for (const auto& c : uniforms.categories) {
            checkRgbaInUnitRange(c);
        }
        for (const auto& s : uniforms.structural_classes) {
            checkRgbaInUnitRange(s);
        }
    }

    const auto& base = wiki::ui::theme::ThemePalette::obsidianDark();
    const QString css_80 =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 80);
    const QString css_100 =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 100);
    const QString css_140 =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 140);
    CHECK(css_80.contains(QStringLiteral("font-size: 10.8px;")));
    CHECK(css_100.contains(QStringLiteral("font-size: 13.5px;")));
    CHECK(css_140.contains(QStringLiteral("font-size: 18.9px;")));
    CHECK(css_80 != css_100);
    CHECK(css_100 != css_140);

    const QString css_low =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 40);
    const QString css_70 =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 70);
    const QString css_high =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 250);
    const QString css_180 =
        base.buildReaderCss(QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"), 180);
    CHECK(css_low == css_70);
    CHECK(css_high == css_180);
}

TEST_CASE("FontLoader registers all bundled IBM Plex TTF resources", "[theme][fonts]") {
    if (QCoreApplication::instance() == nullptr) {
        CHECK_FALSE(wiki::ui::theme::FontLoader::loadBundledFonts().has_value());
    }

    (void)ensureOffscreenGuiApp();
    const auto fonts = wiki::ui::theme::FontLoader::loadBundledFonts();
    REQUIRE(fonts.has_value());
    CHECK(fonts->sans_family == "IBM Plex Sans");
    CHECK(fonts->mono_family == "IBM Plex Mono");

    const QStringList all_families = QFontDatabase::families();
    CHECK(all_families.contains(fonts->sans_family));
    CHECK(all_families.contains(fonts->mono_family));
}

TEST_CASE("IconLoader loads and tints all 29 bundled Lucide SVG icons", "[theme][icons]") {
    (void)ensureOffscreenGuiApp();

    constexpr std::array<std::string_view, 29> kExpectedIcons = {{
        "panel-left",
        "panel-right",
        "folder-open",
        "palette",
        "maximize-2",
        "tag",
        "search",
        "zoom-in",
        "zoom-out",
        "rotate-ccw",
        "chevron-down",
        "chevron-right",
        "arrow-left",
        "arrow-right",
        "crosshair",
        "atom",
        "sliders-horizontal",
        "list-tree",
        "link-2",
        "route",
        "radar",
        "trophy",
        "orbit",
        "play",
        "square",
        "shuffle",
        "compass",
        "settings",
        "x",
    }};

    const QColor warm_tint = wiki::ui::theme::ThemePalette::obsidianDark().accent;
    const QColor cool_tint = wiki::ui::theme::ThemePalette::crispDaylight().accent;
    for (const std::string_view name : kExpectedIcons) {
        INFO("Icon: " << name);
        CHECK(wiki::ui::theme::IconLoader::hasIcon(name));
        const QIcon icon = wiki::ui::theme::IconLoader::tintedIcon(name, warm_tint, 16);
        CHECK_FALSE(icon.isNull());

        const QPixmap pm1x = icon.pixmap(QSize(16, 16), 1.0);
        CHECK_FALSE(pm1x.isNull());
        CHECK(pm1x.size() == QSize(16, 16));

        const QPixmap pm2x = icon.pixmap(QSize(16, 16), 2.0);
        CHECK_FALSE(pm2x.isNull());
        CHECK(pm2x.size() == QSize(32, 32));
        CHECK_THAT(pm2x.devicePixelRatio(), Catch::Matchers::WithinAbs(2.0, 1e-6));

        const QImage img = pm1x.toImage();
        bool has_warm_pixel = false;
        for (int y = 0; y < img.height() && !has_warm_pixel; ++y) {
            for (int x = 0; x < img.width(); ++x) {
                const QColor px = img.pixelColor(x, y);
                if (px.alpha() > 0 && px.red() > px.blue()) {
                    has_warm_pixel = true;
                    break;
                }
            }
        }
        CHECK(has_warm_pixel);

        const QIcon cool_icon = wiki::ui::theme::IconLoader::tintedIcon(name, cool_tint, 16);
        const QImage cool_img = cool_icon.pixmap(QSize(16, 16), 1.0).toImage();
        bool has_cool_pixel = false;
        for (int y = 0; y < cool_img.height() && !has_cool_pixel; ++y) {
            for (int x = 0; x < cool_img.width(); ++x) {
                const QColor px = cool_img.pixelColor(x, y);
                if (px.alpha() > 0 && px.blue() > px.red()) {
                    has_cool_pixel = true;
                    break;
                }
            }
        }
        CHECK(has_cool_pixel);
    }

    CHECK_FALSE(wiki::ui::theme::IconLoader::hasIcon("nonexistent-icon"));
    CHECK_FALSE(wiki::ui::theme::IconLoader::hasIcon("../icons/panel-left"));
    CHECK(wiki::ui::theme::IconLoader::tintedIcon("nonexistent-icon", warm_tint, 16).isNull());
    CHECK(wiki::ui::theme::IconLoader::tintedIcon("panel-left", warm_tint, 0).isNull());
    CHECK(wiki::ui::theme::IconLoader::tintedIcon("panel-left", QColor(), 16).isNull());
}

TEST_CASE("Application logo icon renders multi-resolution pixmaps", "[theme][icons]") {
    ensureOffscreenGuiApp();

    REQUIRE(wiki::ui::theme::IconLoader::hasIcon("app-logo"));
    const QIcon logo = wiki::ui::theme::IconLoader::appIcon("app-logo");
    REQUIRE_FALSE(logo.isNull());

    for (const int sz : {16, 32, 64, 128, 256}) {
        const QPixmap pm = logo.pixmap(QSize(sz, sz));
        CHECK_FALSE(pm.isNull());
        CHECK(pm.size() == QSize(sz, sz));
    }

    CHECK(wiki::ui::theme::IconLoader::appIcon("nonexistent-logo").isNull());
    CHECK(wiki::ui::theme::IconLoader::appIcon("../icons/app-logo").isNull());
}
