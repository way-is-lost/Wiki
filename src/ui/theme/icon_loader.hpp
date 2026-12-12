#pragma once

#include <QColor>
#include <QIcon>

#include <string_view>

namespace wiki::ui::theme {

class IconLoader {
public:
    [[nodiscard]] static QIcon tintedIcon(
        std::string_view icon_name, const QColor& color, int size_px = 16);
    [[nodiscard]] static QIcon appIcon(std::string_view icon_name);
    [[nodiscard]] static bool hasIcon(std::string_view icon_name) noexcept;
};

}  // namespace wiki::ui::theme
