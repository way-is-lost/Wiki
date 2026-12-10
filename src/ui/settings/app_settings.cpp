#include "ui/settings/app_settings.hpp"
#include "ui/theme/theme_palette.hpp"

#include <algorithm>

namespace wiki::ui::settings {

namespace {

constexpr int kBuiltInThemeMax = static_cast<int>(theme::kBuiltInThemeCount) - 1;

[[nodiscard]] float clampGlowIntensity(float value) noexcept {
    return std::clamp(value, 0.0f, 1.50f);
}

[[nodiscard]] float clampNodeSizeScale(float value) noexcept {
    return std::clamp(value, 0.60f, 1.80f);
}

[[nodiscard]] float clampDegreeContrast(float value) noexcept {
    return std::clamp(value, 0.35f, 1.80f);
}

[[nodiscard]] graph::ColorMode sanitizeColorMode(int raw) noexcept {
    switch (raw) {
        case static_cast<int>(graph::ColorMode::Community):
            return graph::ColorMode::Community;
        case static_cast<int>(graph::ColorMode::Category):
            return graph::ColorMode::Category;
        case static_cast<int>(graph::ColorMode::StructuralClass):
            return graph::ColorMode::StructuralClass;
        default:
            return graph::ColorMode::Community;
    }
}

[[nodiscard]] graph::NodeSizingMode sanitizeSizingMode(int raw) noexcept {
    return (raw == static_cast<int>(graph::NodeSizingMode::Uniform))
               ? graph::NodeSizingMode::Uniform
               : graph::NodeSizingMode::DegreeScaled;
}

[[nodiscard]] graph::NavigationMode sanitizeNavigationMode(int raw) noexcept {
    switch (raw) {
        case static_cast<int>(graph::NavigationMode::TrackpadPan):
            return graph::NavigationMode::TrackpadPan;
        case static_cast<int>(graph::NavigationMode::MouseWheelZoom):
            return graph::NavigationMode::MouseWheelZoom;
        default:
            return graph::NavigationMode::Auto;
    }
}

}  // namespace

AppPreferences loadAppPreferences() {
    QSettings settings;
    return loadAppPreferencesFrom(settings);
}

void saveAppPreferences(const AppPreferences& prefs) {
    QSettings settings;
    saveAppPreferencesTo(settings, prefs);
}

AppPreferences loadAppPreferencesFrom(QSettings& settings) {
    AppPreferences prefs{};
    prefs.theme_index =
        std::clamp(settings.value(QStringLiteral("appearance/theme_index"), 0).toInt(),
                   0,
                   kBuiltInThemeMax);
    prefs.custom_theme_path =
        settings.value(QStringLiteral("appearance/custom_theme_path"), QString()).toString();

    prefs.glow_enabled =
        settings.value(QStringLiteral("graph/glow_enabled"), true).toBool();
    prefs.glow_intensity = clampGlowIntensity(
        settings.value(QStringLiteral("graph/glow_intensity"), 0.70).toFloat());

    prefs.sizing_mode = sanitizeSizingMode(
        settings.value(QStringLiteral("graph/sizing_mode"),
                       static_cast<int>(graph::NodeSizingMode::DegreeScaled))
            .toInt());
    prefs.node_size_scale = clampNodeSizeScale(
        settings.value(QStringLiteral("graph/node_size_scale"), 1.00).toFloat());
    prefs.degree_contrast = clampDegreeContrast(
        settings.value(QStringLiteral("graph/degree_contrast"), 1.00).toFloat());

    prefs.show_labels =
        settings.value(QStringLiteral("graph/show_labels"), true).toBool();
    prefs.show_detached_orphans =
        settings.value(QStringLiteral("graph/show_detached_orphans"), true).toBool();
    prefs.color_mode = sanitizeColorMode(
        settings.value(QStringLiteral("graph/color_mode"),
                       static_cast<int>(graph::ColorMode::Community))
            .toInt());
    prefs.navigation_mode = sanitizeNavigationMode(
        settings.value(QStringLiteral("navigation/mode"),
                       static_cast<int>(graph::NavigationMode::Auto))
            .toInt());

    prefs.left_sidebar_width = std::max(
        0, settings.value(QStringLiteral("layout/left_sidebar_width"), 0).toInt());
    prefs.right_reader_width = std::max(
        0, settings.value(QStringLiteral("layout/right_reader_width"), 0).toInt());
    prefs.left_sidebar_visible =
        settings.value(QStringLiteral("layout/left_sidebar_visible"), true).toBool();
    prefs.right_reader_visible =
        settings.value(QStringLiteral("layout/right_reader_visible"), false).toBool();

    return prefs;
}

void saveAppPreferencesTo(QSettings& settings, const AppPreferences& prefs) {
    settings.setValue(QStringLiteral("appearance/theme_index"),
                      std::clamp(prefs.theme_index, 0, kBuiltInThemeMax));
    settings.setValue(QStringLiteral("appearance/custom_theme_path"), prefs.custom_theme_path);

    settings.setValue(QStringLiteral("graph/glow_enabled"), prefs.glow_enabled);
    settings.setValue(QStringLiteral("graph/glow_intensity"),
                      static_cast<double>(clampGlowIntensity(prefs.glow_intensity)));

    settings.setValue(QStringLiteral("graph/sizing_mode"), static_cast<int>(prefs.sizing_mode));
    settings.setValue(QStringLiteral("graph/node_size_scale"),
                      static_cast<double>(clampNodeSizeScale(prefs.node_size_scale)));
    settings.setValue(QStringLiteral("graph/degree_contrast"),
                      static_cast<double>(clampDegreeContrast(prefs.degree_contrast)));

    settings.setValue(QStringLiteral("graph/show_labels"), prefs.show_labels);
    settings.setValue(QStringLiteral("graph/show_detached_orphans"), prefs.show_detached_orphans);

    const graph::ColorMode persisted_color =
        (prefs.color_mode == graph::ColorMode::HopDistance)
            ? graph::ColorMode::Community
            : prefs.color_mode;
    settings.setValue(QStringLiteral("graph/color_mode"), static_cast<int>(persisted_color));
    settings.setValue(QStringLiteral("navigation/mode"), static_cast<int>(prefs.navigation_mode));

    settings.setValue(QStringLiteral("layout/left_sidebar_width"),
                      std::max(0, prefs.left_sidebar_width));
    settings.setValue(QStringLiteral("layout/right_reader_width"),
                      std::max(0, prefs.right_reader_width));
    settings.setValue(QStringLiteral("layout/left_sidebar_visible"), prefs.left_sidebar_visible);
    settings.setValue(QStringLiteral("layout/right_reader_visible"), prefs.right_reader_visible);
    settings.sync();
}

}  // namespace wiki::ui::settings
