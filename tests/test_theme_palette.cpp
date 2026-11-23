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

}  // namespace

TEST_CASE("Built-in themes match design tokens and polarity", "[theme]") {
    using wiki::ui::theme::BuiltInTheme;
    using wiki::ui::theme::ThemePalette;

    const auto themes = ThemePalette::builtInThemes();
    REQUIRE(themes.size() == 8);

    const auto& obsidian_dark = themes[0];
    CHECK(obsidian_dark.name == "Obsidian Dark");
    CHECK(obsidian_dark.is_dark);
    CHECK(obsidian_dark.window_bg == QColor("#0D1117"));
    CHECK(obsidian_dark.panel_bg == QColor("#161B22"));
    CHECK(obsidian_dark.canvas_bg == QColor("#090C10"));
    CHECK(obsidian_dark.accent == QColor("#58A6FF"));
    CHECK(obsidian_dark.edge_outgoing == QColor("#58A6FF"));
    CHECK(obsidian_dark.edge_incoming == QColor("#3FB950"));
    CHECK(obsidian_dark.edge_mutual == QColor("#D29922"));
    CHECK(obsidian_dark.edge_path == QColor("#F85149"));
    CHECK(obsidian_dark.edge_race == QColor("#39C5CF"));

    const auto& crisp_daylight = themes[1];
    CHECK(crisp_daylight.name == "Crisp Daylight");
    CHECK_FALSE(crisp_daylight.is_dark);
    CHECK(crisp_daylight.window_bg == QColor("#FFFFFF"));
    CHECK(crisp_daylight.panel_bg == QColor("#F6F8FA"));
    CHECK(crisp_daylight.canvas_bg == QColor("#F8F9FB"));
    CHECK(crisp_daylight.accent == QColor("#0969DA"));

    const auto& midnight_slate = themes[2];
    CHECK(midnight_slate.name == "Midnight Slate");
    CHECK(midnight_slate.is_dark);
    CHECK(midnight_slate.window_bg == QColor("#1A1B26"));
    CHECK(midnight_slate.panel_bg == QColor("#16161E"));
    CHECK(midnight_slate.elevated_bg == QColor("#24283B"));
    CHECK(midnight_slate.canvas_bg == QColor("#11121A"));
    CHECK(midnight_slate.border == QColor("#292E42"));
    CHECK(midnight_slate.text_primary == QColor("#C0CAF5"));
    CHECK(midnight_slate.text_secondary == QColor("#7982A9"));
    CHECK(midnight_slate.accent == QColor("#7AA2F7"));
    CHECK(midnight_slate.edge_outgoing == QColor("#7AA2F7"));
    CHECK(midnight_slate.edge_incoming == QColor("#73DACA"));
    CHECK(midnight_slate.edge_mutual == QColor("#E0AF68"));
    CHECK(midnight_slate.edge_path == QColor("#F7768E"));
    CHECK(midnight_slate.edge_race == QColor("#2AC3DE"));

    const auto& nord_polar = themes[3];
    CHECK(nord_polar.name == "Nord Polar");
    CHECK(nord_polar.is_dark);
    CHECK(nord_polar.window_bg == QColor("#2E3440"));
    CHECK(nord_polar.panel_bg == QColor("#242933"));
    CHECK(nord_polar.elevated_bg == QColor("#3B4252"));
    CHECK(nord_polar.canvas_bg == QColor("#1E222A"));
    CHECK(nord_polar.border == QColor("#434C5E"));
    CHECK(nord_polar.text_primary == QColor("#ECEFF4"));
    CHECK(nord_polar.text_secondary == QColor("#D8DEE9"));
    CHECK(nord_polar.accent == QColor("#88C0D0"));
    CHECK(nord_polar.edge_outgoing == QColor("#88C0D0"));
    CHECK(nord_polar.edge_incoming == QColor("#A3BE8C"));
    CHECK(nord_polar.edge_mutual == QColor("#EBCB8B"));
    CHECK(nord_polar.edge_path == QColor("#BF616A"));
    CHECK(nord_polar.edge_race == QColor("#81A1C1"));

    const auto& gruvbox_espresso = themes[4];
    CHECK(gruvbox_espresso.name == "Gruvbox Espresso");
    CHECK(gruvbox_espresso.is_dark);
    CHECK(gruvbox_espresso.window_bg == QColor("#1D2021"));
    CHECK(gruvbox_espresso.panel_bg == QColor("#282828"));
    CHECK(gruvbox_espresso.elevated_bg == QColor("#32302F"));
    CHECK(gruvbox_espresso.canvas_bg == QColor("#141617"));
    CHECK(gruvbox_espresso.border == QColor("#3C3836"));
    CHECK(gruvbox_espresso.text_primary == QColor("#EBDBB2"));
    CHECK(gruvbox_espresso.text_secondary == QColor("#BDAE93"));
    CHECK(gruvbox_espresso.accent == QColor("#83A598"));
    CHECK(gruvbox_espresso.edge_outgoing == QColor("#83A598"));
    CHECK(gruvbox_espresso.edge_incoming == QColor("#B8BB26"));
    CHECK(gruvbox_espresso.edge_mutual == QColor("#FABD2F"));
    CHECK(gruvbox_espresso.edge_path == QColor("#FB4934"));
    CHECK(gruvbox_espresso.edge_race == QColor("#8EC07C"));

    const auto& monokai_carbon = themes[5];
    CHECK(monokai_carbon.name == "Monokai Carbon");
    CHECK(monokai_carbon.is_dark);
    CHECK(monokai_carbon.window_bg == QColor("#1E1F1C"));
    CHECK(monokai_carbon.panel_bg == QColor("#272822"));
    CHECK(monokai_carbon.elevated_bg == QColor("#33342C"));
    CHECK(monokai_carbon.canvas_bg == QColor("#161714"));
    CHECK(monokai_carbon.border == QColor("#3E3D32"));
    CHECK(monokai_carbon.text_primary == QColor("#F8F8F2"));
    CHECK(monokai_carbon.text_secondary == QColor("#A6A596"));
    CHECK(monokai_carbon.accent == QColor("#66D9EF"));
    CHECK(monokai_carbon.edge_outgoing == QColor("#66D9EF"));
    CHECK(monokai_carbon.edge_incoming == QColor("#A6E22E"));
    CHECK(monokai_carbon.edge_mutual == QColor("#E6DB74"));
    CHECK(monokai_carbon.edge_path == QColor("#F92672"));
    CHECK(monokai_carbon.edge_race == QColor("#AE81FF"));

    const auto& solarized_paper = themes[6];
    CHECK(solarized_paper.name == "Solarized Paper");
    CHECK_FALSE(solarized_paper.is_dark);
    CHECK(solarized_paper.window_bg == QColor("#FDF6E3"));
    CHECK(solarized_paper.panel_bg == QColor("#EEE8D5"));
    CHECK(solarized_paper.elevated_bg == QColor("#F5EFDC"));
    CHECK(solarized_paper.canvas_bg == QColor("#F7F0DC"));
    CHECK(solarized_paper.border == QColor("#D3CBB8"));
    CHECK(solarized_paper.text_primary == QColor("#073642"));
    CHECK(solarized_paper.text_secondary == QColor("#586E75"));
    CHECK(solarized_paper.accent == QColor("#268BD2"));
    CHECK(solarized_paper.edge_outgoing == QColor("#268BD2"));
    CHECK(solarized_paper.edge_incoming == QColor("#859900"));
    CHECK(solarized_paper.edge_mutual == QColor("#B58900"));
    CHECK(solarized_paper.edge_path == QColor("#DC322F"));
    CHECK(solarized_paper.edge_race == QColor("#2AA198"));

    const auto& arctic_mist = themes[7];
    CHECK(arctic_mist.name == "Arctic Mist");
    CHECK_FALSE(arctic_mist.is_dark);
    CHECK(arctic_mist.window_bg == QColor("#F0F4F8"));
    CHECK(arctic_mist.panel_bg == QColor("#E6EDF5"));
    CHECK(arctic_mist.elevated_bg == QColor("#FFFFFF"));
    CHECK(arctic_mist.canvas_bg == QColor("#F7FAFD"));
    CHECK(arctic_mist.border == QColor("#CBD5E1"));
    CHECK(arctic_mist.text_primary == QColor("#1A202C"));
    CHECK(arctic_mist.text_secondary == QColor("#4A5568"));
    CHECK(arctic_mist.accent == QColor("#2B6CB0"));
    CHECK(arctic_mist.edge_outgoing == QColor("#2B6CB0"));
    CHECK(arctic_mist.edge_incoming == QColor("#2F855A"));
    CHECK(arctic_mist.edge_mutual == QColor("#B7791F"));
    CHECK(arctic_mist.edge_path == QColor("#C53030"));
    CHECK(arctic_mist.edge_race == QColor("#2C7A7B"));

    for (const auto& t : themes) {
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
        CHECK(qss.contains(QStringLiteral("QSplitter::handle")));
        CHECK(qss.contains(QStringLiteral("QToolBar")));
        CHECK(qss.contains(QStringLiteral("QToolButton")));
        CHECK(qss.contains(QStringLiteral("QToolButton[accordion=\"true\"]")));
        CHECK(qss.contains(QStringLiteral("QScrollArea")));
        CHECK(qss.contains(QStringLiteral("QLineEdit")));
        CHECK(qss.contains(QStringLiteral("QPushButton")));
        CHECK(qss.contains(QStringLiteral("QComboBox")));
        CHECK(qss.contains(QStringLiteral("QComboBox::drop-down")));
        CHECK(qss.contains(QStringLiteral("QComboBox::down-arrow")));
        CHECK(qss.contains(QStringLiteral("QCheckBox")));
        CHECK(qss.contains(QStringLiteral("QListView")));
        CHECK(qss.contains(QStringLiteral("QTreeView")));
        CHECK(qss.contains(QStringLiteral("QTextBrowser")));
        CHECK(qss.contains(QStringLiteral("QScrollBar")));
        CHECK(qss.contains(QStringLiteral("QLabel")));
        CHECK(qss.contains(QStringLiteral("QFrame")));
        CHECK(qss.contains(QStringLiteral("QStatusBar")));
        CHECK(qss.contains(QStringLiteral("QToolTip")));
        CHECK(qss.contains(theme.window_bg.name(QColor::HexRgb).toUpper()));
        CHECK(qss.contains(theme.accent.name(QColor::HexRgb).toUpper()));

        const QString css = theme.buildReaderCss(
            QStringLiteral("IBM Plex Sans"), QStringLiteral("IBM Plex Mono"));
        CHECK_FALSE(css.isEmpty());
        CHECK_FALSE(css.contains(QStringLiteral("{{")));
        CHECK_FALSE(css.contains(QStringLiteral("}}")));
        CHECK(css.contains(QStringLiteral("body")));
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

TEST_CASE("IconLoader loads and tints all 27 bundled Lucide SVG icons", "[theme][icons]") {
    (void)ensureOffscreenGuiApp();

    constexpr std::array<std::string_view, 27> kExpectedIcons = {{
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
    }};

    const QColor tint = wiki::ui::theme::ThemePalette::obsidianDark().accent;
    for (const std::string_view name : kExpectedIcons) {
        INFO("Icon: " << name);
        CHECK(wiki::ui::theme::IconLoader::hasIcon(name));
        const QIcon icon = wiki::ui::theme::IconLoader::tintedIcon(name, tint, 16);
        CHECK_FALSE(icon.isNull());

        const QPixmap pm1x = icon.pixmap(QSize(16, 16), 1.0);
        CHECK_FALSE(pm1x.isNull());
        CHECK(pm1x.size() == QSize(16, 16));

        const QPixmap pm2x = icon.pixmap(QSize(16, 16), 2.0);
        CHECK_FALSE(pm2x.isNull());
        CHECK(pm2x.size() == QSize(32, 32));
        CHECK_THAT(pm2x.devicePixelRatio(), Catch::Matchers::WithinAbs(2.0, 1e-6));

        const QImage img = pm1x.toImage();
        bool has_tinted_pixel = false;
        for (int y = 0; y < img.height() && !has_tinted_pixel; ++y) {
            for (int x = 0; x < img.width(); ++x) {
                const QColor px = img.pixelColor(x, y);
                if (px.alpha() > 0 && px.blue() > px.red()) {
                    has_tinted_pixel = true;
                    break;
                }
            }
        }
        CHECK(has_tinted_pixel);
    }

    CHECK_FALSE(wiki::ui::theme::IconLoader::hasIcon("nonexistent-icon"));
    CHECK_FALSE(wiki::ui::theme::IconLoader::hasIcon("../icons/panel-left"));
    CHECK(wiki::ui::theme::IconLoader::tintedIcon("nonexistent-icon", tint, 16).isNull());
    CHECK(wiki::ui::theme::IconLoader::tintedIcon("panel-left", tint, 0).isNull());
    CHECK(wiki::ui::theme::IconLoader::tintedIcon("panel-left", QColor(), 16).isNull());
}
