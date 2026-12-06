#pragma once

#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <QMainWindow>

#include <filesystem>
#include <memory>

class QCloseEvent;
class QShowEvent;

namespace wiki::ui {

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(theme::BundledFonts fonts, QWidget* parent = nullptr);
    ~MainWindow() override;

    bool loadDatasetDir(const std::filesystem::path& data_dir);
    void applyTheme(const theme::ThemePalette& palette);

protected:
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui
