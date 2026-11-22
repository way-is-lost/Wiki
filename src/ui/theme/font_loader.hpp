#pragma once

#include <QString>

#include <expected>
#include <string>

namespace wiki::ui::theme {

struct BundledFonts {
    QString sans_family;
    QString mono_family;
};

class FontLoader {
public:
    // Registers all bundled IBM Plex Sans and IBM Plex Mono TTFs from Qt resources.
    [[nodiscard]] static std::expected<BundledFonts, std::string> loadBundledFonts();
};

}  // namespace wiki::ui::theme
