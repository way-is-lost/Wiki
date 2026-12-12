#include "ui/theme/icon_loader.hpp"

#include <QByteArray>
#include <QCoreApplication>
#include <QFile>
#include <QGuiApplication>
#include <QPainter>
#include <QPixmap>
#include <QRectF>
#include <QString>
#include <QSvgRenderer>
#include <QtResource>

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <string_view>

// Must remain in global namespace so Q_INIT_RESOURCE binds ::qInitResources_icons().
static void initBundledIconResourcesOnce() {
    static std::once_flag once;
    std::call_once(once, []() { Q_INIT_RESOURCE(icons); });
}

namespace wiki::ui::theme {

namespace {

[[nodiscard]] bool isValidIconName(std::string_view icon_name) noexcept {
    if (icon_name.empty()) {
        return false;
    }
    return std::ranges::all_of(icon_name, [](char ch) noexcept {
        const auto uch = static_cast<unsigned char>(ch);
        return std::isalnum(uch) != 0 || ch == '-' || ch == '_';
    });
}

[[nodiscard]] QString makeIconResourcePath(std::string_view icon_name) {
    if (!isValidIconName(icon_name)) {
        return {};
    }
    const QString clean_name = QString::fromUtf8(
        icon_name.data(), static_cast<qsizetype>(icon_name.size()));
    return QStringLiteral(":/icons/%1.svg").arg(clean_name);
}

[[nodiscard]] QPixmap renderSvgPixmap(QSvgRenderer& renderer, int logical_px, qreal dpr) {
    const int backing_px = std::max(1, static_cast<int>(logical_px * dpr));
    QPixmap pixmap(backing_px, backing_px);
    pixmap.fill(Qt::transparent);
    {
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing, true);
        renderer.render(
            &painter,
            QRectF(0.0, 0.0, static_cast<qreal>(backing_px), static_cast<qreal>(backing_px)));
    }
    pixmap.setDevicePixelRatio(dpr);
    return pixmap;
}

}  // namespace

bool IconLoader::hasIcon(std::string_view icon_name) noexcept {
    initBundledIconResourcesOnce();
    const QString path = makeIconResourcePath(icon_name);
    if (path.isEmpty()) {
        return false;
    }
    return QFile::exists(path);
}

QIcon IconLoader::tintedIcon(std::string_view icon_name, const QColor& color, int size_px) {
    initBundledIconResourcesOnce();
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return {};
    }
    if (size_px <= 0) {
        return {};
    }
    const QString path = makeIconResourcePath(icon_name);
    if (path.isEmpty()) {
        return {};
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }

    QByteArray svg_bytes = file.readAll();
    if (svg_bytes.isEmpty()) {
        return {};
    }

    if (!color.isValid()) {
        return {};
    }
    const QByteArray hex_rgb = color.name(QColor::HexRgb).toLatin1();
    svg_bytes.replace("currentColor", hex_rgb);

    QSvgRenderer renderer(svg_bytes);
    if (!renderer.isValid()) {
        return {};
    }

    const int clamped_px = std::clamp(size_px, 4, 256);
    QIcon icon;
    icon.addPixmap(renderSvgPixmap(renderer, clamped_px, 1.0));
    icon.addPixmap(renderSvgPixmap(renderer, clamped_px, 2.0));
    return icon;
}

QIcon IconLoader::appIcon(std::string_view icon_name) {
    initBundledIconResourcesOnce();
    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return {};
    }
    const QString path = makeIconResourcePath(icon_name);
    if (path.isEmpty()) {
        return {};
    }

    QSvgRenderer renderer(path);
    if (!renderer.isValid()) {
        return {};
    }

    constexpr std::array<int, 7> kIconSizes = {16, 24, 32, 48, 64, 128, 256};
    QIcon icon;
    for (const int size_px : kIconSizes) {
        icon.addPixmap(renderSvgPixmap(renderer, size_px, 1.0));
    }
    return icon;
}

}  // namespace wiki::ui::theme
