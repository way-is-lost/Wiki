#include "ui/main_window.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/icon_loader.hpp"

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QFont>
#include <QMessageBox>
#include <QString>
#include <QStringList>
#include <QStyleFactory>
#include <QSurfaceFormat>

#include <array>
#include <filesystem>
#include <iostream>
#include <optional>
#include <system_error>

namespace {

[[nodiscard]] bool hasCompleteDataset(const std::filesystem::path& dir) noexcept {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec) {
        return false;
    }
    return std::filesystem::is_regular_file(dir / "graph.bin", ec) && !ec &&
           std::filesystem::is_regular_file(dir / "layout.bin", ec) && !ec &&
           std::filesystem::is_regular_file(dir / "articles.db", ec) && !ec;
}

[[nodiscard]] std::optional<std::filesystem::path> detectDefaultDataDir() noexcept {
    const std::array<std::filesystem::path, 2> candidates = {
        std::filesystem::path("data") / "processed",
        std::filesystem::path("data") / "processed_10k",
    };
    for (const auto& candidate : candidates) {
        if (hasCompleteDataset(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

}  // namespace

int main(int argc, char* argv[]) {
    // OpenGL 3.3 Core profile must be configured before QApplication initialization.
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGL);
    format.setVersion(3, 3);
    format.setProfile(QSurfaceFormat::CoreProfile);
    format.setDepthBufferSize(24);
    format.setStencilBufferSize(8);
    format.setSamples(4);
    format.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    QSurfaceFormat::setDefaultFormat(format);

    QApplication app(argc, argv);
    QApplication::setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    QApplication::setEffectEnabled(Qt::UI_AnimateCombo, false);
    QApplication::setEffectEnabled(Qt::UI_FadeMenu, false);
    QApplication::setApplicationName(QStringLiteral("Wiki"));
    QApplication::setOrganizationName(QStringLiteral("WikiExplorer"));
    QApplication::setApplicationVersion(QStringLiteral("0.1.0"));
    QApplication::setWindowIcon(wiki::ui::theme::IconLoader::appIcon("app-logo"));

    auto fonts = wiki::ui::theme::FontLoader::loadBundledFonts();
    if (!fonts) {
        std::cerr << "Failed to load bundled fonts: " << fonts.error() << '\n';
        return 1;
    }
    QApplication::setFont(QFont(fonts->sans_family, 10));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Wiki"));
    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption data_dir_opt(
        QStringList{QStringLiteral("data-dir")},
        QStringLiteral("Directory containing graph.bin, layout.bin, and articles.db."),
        QStringLiteral("path"));
    parser.addOption(data_dir_opt);
    parser.process(app);

    wiki::ui::MainWindow window(*fonts);

    bool explicit_load_failed = false;
    QString explicit_arg;
    if (parser.isSet(data_dir_opt)) {
        explicit_arg = parser.value(data_dir_opt);
        const std::filesystem::path explicit_path(explicit_arg.toStdU16String());
        explicit_load_failed = !window.loadDatasetDir(explicit_path);
    } else if (const auto auto_dir = detectDefaultDataDir(); auto_dir.has_value()) {
        window.loadDatasetDir(*auto_dir);
    }

    window.show();

    if (explicit_load_failed) {
        QMessageBox::warning(
            &window,
            QStringLiteral("Failed to Load Dataset"),
            QStringLiteral("Could not load processed dataset from:\n%1").arg(explicit_arg));
    }

    return app.exec();
}
