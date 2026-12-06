#pragma once

#include "ui/graph/graph_viewport.hpp"
#include "ui/settings/app_settings.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <QDialog>
#include <QString>

#include <memory>

namespace wiki::ui::settings {

/**
 * @brief Non-blocking preferences dialog consolidating theme, graph rendering,
 *        canvas navigation, and dataset controls with live viewport updates.
 */
class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    explicit SettingsDialog(theme::BundledFonts fonts, QWidget* parent = nullptr);
    ~SettingsDialog() override;

    void syncPreferences(const AppPreferences& prefs);
    void setDatasetPath(const QString& path);
    void applyTheme(const theme::ThemePalette& palette);

signals:
    void builtInThemeSelected(int index);
    void loadCustomThemeRequested();
    void openDatasetRequested();
    void glowEnabledChanged(bool enabled);
    void glowIntensityChanged(float intensity);
    void nodeSizingModeChanged(wiki::ui::graph::NodeSizingMode mode);
    void nodeSizeScaleChanged(float scale);
    void degreeContrastChanged(float contrast);
    void showLabelsChanged(bool enabled);
    void showDetachedOrphansChanged(bool visible);
    void navigationModeChanged(wiki::ui::graph::NavigationMode mode);
    void resetDefaultsRequested();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui::settings
