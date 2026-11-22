#include "core/types.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <nlohmann/json.hpp>

#include <QCoreApplication>
#include <QFontDatabase>
#include <QGuiApplication>

#include <array>
#include <cmath>
#include <memory>
#include <string>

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
    const auto themes = wiki::ui::theme::ThemePalette::builtInThemes();
    REQUIRE(themes.size() == 4);

    const auto& obsidian_dark = themes[0];
    CHECK(obsidian_dark.name == "Obsidian Dark");
    CHECK(obsidian_dark.is_dark);
    CHECK(obsidian_dark.window_bg == QColor("#0D1117"));
    CHECK(obsidian_dark.panel_bg == QColor("#161B22"));
    CHECK(obsidian_dark.canvas_bg == QColor("#090C10"));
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

    const auto& cool_arctic = themes[2];
    CHECK(cool_arctic.name == "Cool Arctic");
    CHECK_FALSE(cool_arctic.is_dark);
    CHECK(cool_arctic.window_bg == QColor("#ECEFF4"));
    CHECK(cool_arctic.panel_bg == QColor("#E5E9F0"));
    CHECK(cool_arctic.canvas_bg == QColor("#F3F5F9"));

    const auto& warm_alabaster = themes[3];
    CHECK(warm_alabaster.name == "Warm Alabaster");
    CHECK_FALSE(warm_alabaster.is_dark);
    CHECK(warm_alabaster.window_bg == QColor("#FAF4ED"));
    CHECK(warm_alabaster.panel_bg == QColor("#FFFDF9"));
    CHECK(warm_alabaster.canvas_bg == QColor("#F4EDE8"));

    for (const auto& t : themes) {
        for (const QColor& c : t.category_colors) {
            CHECK(c.isValid());
        }
        for (const QColor& c : t.structural_colors) {
            CHECK(c.isValid());
        }
    }

    CHECK(wiki::ui::theme::ThemePalette::fromBuiltIn(
              wiki::ui::theme::BuiltInTheme::CoolArctic)
              .name == "Cool Arctic");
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
        CHECK(qss.contains(QStringLiteral("QLineEdit")));
        CHECK(qss.contains(QStringLiteral("QPushButton")));
        CHECK(qss.contains(QStringLiteral("QComboBox")));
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
        CHECK(css.contains(QStringLiteral("table.wikitable")));
        CHECK(css.contains(QStringLiteral(".redlink")));
        CHECK(css.contains(QStringLiteral("blockquote")));
        CHECK(css.contains(QStringLiteral("code")));
        CHECK(css.contains(QStringLiteral("pre")));
        CHECK(css.contains(theme.reader_redlink.name(QColor::HexRgb).toUpper()));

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
