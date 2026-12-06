#pragma once

#include "ui/graph/graph_viewport.hpp"

#include <QSettings>
#include <QString>

namespace wiki::ui::settings {

struct AppPreferences {
    int theme_index = 0;
    QString custom_theme_path;

    bool glow_enabled = true;
    float glow_intensity = 0.70f;

    graph::NodeSizingMode sizing_mode = graph::NodeSizingMode::DegreeScaled;
    float node_size_scale = 1.00f;
    float degree_contrast = 1.00f;

    bool show_labels = true;
    bool show_detached_orphans = true;
    graph::ColorMode color_mode = graph::ColorMode::Community;
    graph::NavigationMode navigation_mode = graph::NavigationMode::Auto;

    int left_sidebar_width = 0;
    int right_reader_width = 0;
    bool left_sidebar_visible = true;
    bool right_reader_visible = false;
};

[[nodiscard]] AppPreferences loadAppPreferences();
void saveAppPreferences(const AppPreferences& prefs);

[[nodiscard]] AppPreferences loadAppPreferencesFrom(QSettings& settings);
void saveAppPreferencesTo(QSettings& settings, const AppPreferences& prefs);

}  // namespace wiki::ui::settings
