#include "ui/theme/font_loader.hpp"

#include <QCoreApplication>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QStringList>
#include <QtResource>

#include <array>
#include <expected>
#include <format>
#include <mutex>
#include <string>
#include <string_view>

// Must remain in global namespace so Q_INIT_RESOURCE binds ::qInitResources_fonts().
static void initBundledFontResourcesOnce() {
    static std::once_flag once;
    std::call_once(once, []() { Q_INIT_RESOURCE(fonts); });
}

namespace wiki::ui::theme {

namespace {

struct BundledFontSpec {
    const char* resource_path;
    const char* expected_family;
    bool is_mono;
};

constexpr std::array<BundledFontSpec, 7> kBundledFonts = {{
    {":/fonts/IBMPlexSans-Regular.ttf", "IBM Plex Sans", false},
    {":/fonts/IBMPlexSans-Medium.ttf", "IBM Plex Sans", false},
    {":/fonts/IBMPlexSans-SemiBold.ttf", "IBM Plex Sans", false},
    {":/fonts/IBMPlexSans-Bold.ttf", "IBM Plex Sans", false},
    {":/fonts/IBMPlexSans-Italic.ttf", "IBM Plex Sans", false},
    {":/fonts/IBMPlexMono-Regular.ttf", "IBM Plex Mono", true},
    {":/fonts/IBMPlexMono-Medium.ttf", "IBM Plex Mono", true},
}};

}  // namespace

std::expected<BundledFonts, std::string> FontLoader::loadBundledFonts() {
    initBundledFontResourcesOnce();

    if (qobject_cast<QGuiApplication*>(QCoreApplication::instance()) == nullptr) {
        return std::unexpected(
            "QGuiApplication must be initialized before registering bundled fonts");
    }

    BundledFonts resolved;

    for (const BundledFontSpec& spec : kBundledFonts) {
        const QString resource_path = QString::fromLatin1(spec.resource_path);
        const int font_id = QFontDatabase::addApplicationFont(resource_path);
        if (font_id < 0) {
            return std::unexpected(
                std::format("Failed to register bundled font resource '{}'", spec.resource_path));
        }

        const QStringList families = QFontDatabase::applicationFontFamilies(font_id);
        if (families.isEmpty()) {
            return std::unexpected(
                std::format("Bundled font '{}' yielded no font families", spec.resource_path));
        }

        const QString expected = QString::fromLatin1(spec.expected_family);
        if (!families.contains(expected)) {
            return std::unexpected(std::format(
                "Bundled font '{}' resolved unexpected family '{}' (expected '{}')",
                spec.resource_path,
                families.front().toStdString(),
                spec.expected_family));
        }

        if (spec.is_mono) {
            if (resolved.mono_family.isEmpty()) {
                resolved.mono_family = expected;
            }
        } else {
            if (resolved.sans_family.isEmpty()) {
                resolved.sans_family = expected;
            }
        }
    }

    if (resolved.sans_family.isEmpty() || resolved.mono_family.isEmpty()) {
        return std::unexpected("Failed to resolve both IBM Plex Sans and IBM Plex Mono families");
    }

    return resolved;
}

}  // namespace wiki::ui::theme
