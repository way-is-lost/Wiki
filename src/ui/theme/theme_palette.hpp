#pragma once

#include "core/types.hpp"

#include <QColor>
#include <QPalette>
#include <QString>

#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <type_traits>

namespace wiki::ui::theme {

enum class BuiltInTheme : std::uint8_t {
    ObsidianDark = 0,
    CrispDaylight = 1,
    MidnightSlate = 2,
    NordPolar = 3,
    GruvboxEspresso = 4,
    MonokaiCarbon = 5,
    SolarizedPaper = 6,
    ArcticMist = 7,
    GraphiteStudio = 8,
    InkwellDusk = 9,
    EverforestSlate = 10,
    DraftingVellum = 11,
};

inline constexpr std::size_t kBuiltInThemeCount = 12u;

struct alignas(16) GlThemeUniformBlock {
    std::array<float, 4> canvas_bg{};
    std::array<float, 4> node_default{};
    std::array<float, 4> node_selected{};
    std::array<float, 4> node_hover{};
    std::array<float, 4> edge_outgoing{};
    std::array<float, 4> edge_incoming{};
    std::array<float, 4> edge_mutual{};
    std::array<float, 4> edge_path{};
    std::array<float, 4> edge_race{};
    // x = is_dark (1.0 or 0.0), y/z/w reserved for future uniform flags.
    std::array<float, 4> params{};
    std::array<std::array<float, 4>, core::kTopCategoryCount> categories{};
    std::array<std::array<float, 4>, core::kStructuralClassCount> structural_classes{};
};

static_assert(sizeof(GlThemeUniformBlock) == 480,
              "GlThemeUniformBlock must match GLSL std140 ThemeBlock size");
static_assert(std::is_trivially_copyable_v<GlThemeUniformBlock>);

struct ThemePalette {
    QString name;
    bool is_dark = true;

    // Application chrome & surfaces
    QColor window_bg;
    QColor panel_bg;
    QColor elevated_bg;
    QColor input_bg;
    QColor hover_bg;
    QColor border;
    QColor border_strong;

    // Typography
    QColor text_primary;
    QColor text_secondary;
    QColor text_muted;

    // Interactive accents & reader surfaces
    QColor accent;
    QColor accent_hover;
    QColor selection_bg;
    QColor badge_bg;
    QColor reader_infobox_bg;
    QColor reader_code_bg;
    QColor reader_redlink;

    // Graph canvas & edge encoding
    QColor canvas_bg;
    QColor node_default;
    QColor node_selected;
    QColor node_hover;
    QColor edge_outgoing;
    QColor edge_incoming;
    QColor edge_mutual;
    QColor edge_path;
    QColor edge_race;

    // Categorical and structural node palettes
    std::array<QColor, core::kTopCategoryCount> category_colors{};
    std::array<QColor, core::kStructuralClassCount> structural_colors{};

    [[nodiscard]] static ThemePalette obsidianDark();
    [[nodiscard]] static ThemePalette crispDaylight();
    [[nodiscard]] static ThemePalette midnightSlate();
    [[nodiscard]] static ThemePalette nordPolar();
    [[nodiscard]] static ThemePalette gruvboxEspresso();
    [[nodiscard]] static ThemePalette monokaiCarbon();
    [[nodiscard]] static ThemePalette solarizedPaper();
    [[nodiscard]] static ThemePalette arcticMist();
    [[nodiscard]] static ThemePalette graphiteStudio();
    [[nodiscard]] static ThemePalette inkwellDusk();
    [[nodiscard]] static ThemePalette everforestSlate();
    [[nodiscard]] static ThemePalette draftingVellum();
    [[nodiscard]] static ThemePalette fromBuiltIn(BuiltInTheme id);
    [[nodiscard]] static std::array<ThemePalette, kBuiltInThemeCount> builtInThemes();

    [[nodiscard]] std::string toJsonString() const;
    [[nodiscard]] static std::expected<ThemePalette, std::string> fromJsonString(
        std::string_view json_text);

    [[nodiscard]] QPalette buildApplicationPalette() const;
    [[nodiscard]] QString buildApplicationQss(
        const QString& ui_font_family, const QString& mono_font_family) const;
    [[nodiscard]] QString buildReaderCss(
        const QString& prose_font_family,
        const QString& mono_font_family,
        int zoom_percent = 100) const;
    [[nodiscard]] GlThemeUniformBlock packGlUniforms() const noexcept;
};

}  // namespace wiki::ui::theme
