#include "ui/theme/theme_palette.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <expected>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace wiki::ui::theme {

namespace {

struct ColorFieldDescriptor {
    std::string_view key;
    QColor ThemePalette::* member;
};

constexpr std::array<ColorFieldDescriptor, 26> kColorFields = {{
    {"window_bg", &ThemePalette::window_bg},
    {"panel_bg", &ThemePalette::panel_bg},
    {"elevated_bg", &ThemePalette::elevated_bg},
    {"input_bg", &ThemePalette::input_bg},
    {"hover_bg", &ThemePalette::hover_bg},
    {"border", &ThemePalette::border},
    {"border_strong", &ThemePalette::border_strong},
    {"text_primary", &ThemePalette::text_primary},
    {"text_secondary", &ThemePalette::text_secondary},
    {"text_muted", &ThemePalette::text_muted},
    {"accent", &ThemePalette::accent},
    {"accent_hover", &ThemePalette::accent_hover},
    {"selection_bg", &ThemePalette::selection_bg},
    {"badge_bg", &ThemePalette::badge_bg},
    {"reader_infobox_bg", &ThemePalette::reader_infobox_bg},
    {"reader_code_bg", &ThemePalette::reader_code_bg},
    {"reader_redlink", &ThemePalette::reader_redlink},
    {"canvas_bg", &ThemePalette::canvas_bg},
    {"node_default", &ThemePalette::node_default},
    {"node_selected", &ThemePalette::node_selected},
    {"node_hover", &ThemePalette::node_hover},
    {"edge_outgoing", &ThemePalette::edge_outgoing},
    {"edge_incoming", &ThemePalette::edge_incoming},
    {"edge_mutual", &ThemePalette::edge_mutual},
    {"edge_path", &ThemePalette::edge_path},
    {"edge_race", &ThemePalette::edge_race},
}};

[[nodiscard]] std::string formatHexColor(const QColor& color) {
    const QColor rgb = color.toRgb();
    return std::format("#{:02X}{:02X}{:02X}", rgb.red(), rgb.green(), rgb.blue());
}

[[nodiscard]] std::string formatRgbaColor(const QColor& color, double alpha_override = -1.0) {
    const QColor rgb = color.toRgb();
    const double alpha = (alpha_override >= 0.0)
                             ? std::clamp(alpha_override, 0.0, 1.0)
                             : static_cast<double>(rgb.alphaF());
    return std::format("rgba({}, {}, {}, {:.3f})", rgb.red(), rgb.green(), rgb.blue(), alpha);
}

[[nodiscard]] std::expected<QColor, std::string> parseStrictHexColor(
    std::string_view hex, std::string_view field_name) {
    if (hex.size() != 7 || hex[0] != '#') {
        return std::unexpected(
            std::format("Color field '{}' must be '#RRGGBB', got '{}'", field_name, hex));
    }
    for (std::size_t i = 1; i < hex.size(); ++i) {
        if (std::isxdigit(static_cast<unsigned char>(hex[i])) == 0) {
            return std::unexpected(
                std::format("Color field '{}' contains non-hex characters: '{}'", field_name, hex));
        }
    }

    std::uint32_t packed_rgb = 0;
    const auto [ptr, ec] = std::from_chars(hex.data() + 1, hex.data() + hex.size(), packed_rgb, 16);
    if (ec != std::errc{} || ptr != hex.data() + hex.size()) {
        return std::unexpected(
            std::format("Failed to parse hex color for '{}': '{}'", field_name, hex));
    }

    const int r = static_cast<int>((packed_rgb >> 16u) & 0xFFu);
    const int g = static_cast<int>((packed_rgb >> 8u) & 0xFFu);
    const int b = static_cast<int>(packed_rgb & 0xFFu);
    return QColor(r, g, b);
}

[[nodiscard]] std::array<float, 4> toNormalizedRgba(const QColor& color) noexcept {
    const QColor rgb = color.toRgb();
    return {rgb.redF(), rgb.greenF(), rgb.blueF(), rgb.alphaF()};
}

[[nodiscard]] std::string sanitizeCssFontFamily(const QString& family) {
    QString clean = family.trimmed();
    clean.replace('"', '\'');
    if (clean.isEmpty()) {
        clean = QStringLiteral("sans-serif");
    }
    return clean.toStdString();
}

struct TemplateToken {
    std::string_view key;
    std::string value;
};

[[nodiscard]] QString expandTemplate(std::string_view tmpl,
                                     std::span<const TemplateToken> tokens) {
    std::string out;
    out.reserve(tmpl.size() + 512);

    std::size_t cursor = 0;
    while (cursor < tmpl.size()) {
        const std::size_t open_pos = tmpl.find("{{", cursor);
        if (open_pos == std::string_view::npos) {
            out.append(tmpl.substr(cursor));
            break;
        }
        out.append(tmpl.substr(cursor, open_pos - cursor));

        const std::size_t close_pos = tmpl.find("}}", open_pos + 2);
        if (close_pos == std::string_view::npos) {
            out.append(tmpl.substr(open_pos));
            break;
        }

        const std::string_view key = tmpl.substr(open_pos + 2, close_pos - (open_pos + 2));
        const auto it = std::ranges::find_if(
            tokens, [key](const TemplateToken& tok) { return tok.key == key; });
        if (it != tokens.end()) {
            out.append(it->value);
        } else {
            out.append(tmpl.substr(open_pos, close_pos + 2 - open_pos));
        }
        cursor = close_pos + 2;
    }

    return QString::fromStdString(out);
}

constexpr std::string_view kApplicationQssTemplate = R"qss(
QWidget {
    background-color: {{window_bg}};
    color: {{text_primary}};
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QMainWindow,
QDialog {
    background-color: {{window_bg}};
    color: {{text_primary}};
}

QDialogButtonBox {
    background-color: transparent;
}

QSplitter::handle {
    background-color: {{border}};
    width: 1px;
    height: 1px;
}

QSplitter::handle:hover {
    background-color: {{accent}};
}

QToolBar {
    background-color: {{panel_bg}};
    border: none;
    border-bottom: 1px solid {{border}};
    spacing: 8px;
    padding: 6px 10px;
}

QToolBar::separator {
    background-color: {{border}};
    width: 1px;
    margin: 4px 6px;
}

QLineEdit {
    background-color: {{input_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 5px 9px;
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QLineEdit:hover {
    border: 1px solid {{border_strong}};
}

QLineEdit:focus {
    border: 1px solid {{accent}};
}

QLineEdit:disabled {
    background-color: {{panel_bg}};
    color: {{text_muted}};
    border: 1px solid {{border}};
}

QLineEdit[mono="true"] {
    font-family: "{{mono_font}}", monospace;
}

QPushButton {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 5px 11px;
    font-weight: 500;
}

QPushButton:hover {
    background-color: {{hover_bg}};
    border: 1px solid {{border_strong}};
}

QPushButton:pressed {
    background-color: {{selection_bg}};
    border: 1px solid {{border_strong}};
}

QPushButton:checked {
    background-color: {{selection_bg}};
    color: {{text_primary}};
    border: 1px solid {{accent}};
}

QPushButton:disabled {
    background-color: {{panel_bg}};
    color: {{text_muted}};
    border: 1px solid {{border}};
}

QPushButton[accent="true"] {
    background-color: {{accent}};
    color: {{accent_text}};
    border: 1px solid {{accent}};
    font-weight: 600;
    padding: 5px 13px;
}

QPushButton[accent="true"]:hover {
    background-color: {{accent_hover}};
    border: 1px solid {{accent_hover}};
}

QPushButton[accent="true"]:pressed {
    background-color: {{accent}};
    border: 1px solid {{accent}};
}

QPushButton[accent="true"]:disabled {
    background-color: {{hover_bg}};
    color: {{text_muted}};
    border: 1px solid {{border}};
}

QPushButton[destructive="true"] {
    background-color: transparent;
    color: {{text_secondary}};
    border: 1px solid {{border}};
}

QPushButton[destructive="true"]:hover,
QPushButton[destructive="true"]:pressed {
    background-color: {{destructive_hover_bg}};
    color: {{edge_path}};
    border: 1px solid {{edge_path}};
}

QToolButton {
    background-color: transparent;
    color: {{text_secondary}};
    border: 1px solid transparent;
    border-radius: 5px;
    padding: 5px 8px;
}

QToolButton:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
    border: 1px solid transparent;
}

QToolButton:pressed {
    background-color: {{selection_bg}};
    color: {{text_primary}};
    border: 1px solid transparent;
}

QToolButton:checked {
    background-color: {{selection_bg}};
    color: {{text_primary}};
    border: 1px solid {{border_strong}};
}

QToolButton:disabled {
    background-color: transparent;
    color: {{text_muted}};
    border: 1px solid transparent;
}

QToolButton[plainMenu="true"]::menu-indicator {
    image: none;
    width: 0px;
}

QToolButton[shellToggle="true"] {
    background-color: transparent;
    color: {{text_secondary}};
    border: 1px solid transparent;
    border-radius: 5px;
    padding: 4px 6px;
    min-width: 24px;
    min-height: 24px;
}

QToolButton[shellToggle="true"]:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
    border: 1px solid transparent;
}

QToolButton[shellToggle="true"]:checked {
    background-color: transparent;
    color: {{text_primary}};
    border: 1px solid transparent;
}

QToolButton[shellToggle="true"]:checked:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
    border: 1px solid transparent;
}

QFrame[segmented="true"] {
    background-color: {{segmented_track_bg}};
    border: 1px solid {{border}};
    border-radius: 6px;
    padding: 2px;
}

QToolButton[segment="true"],
QPushButton[segment="true"] {
    background-color: transparent;
    color: {{text_secondary}};
    border: 1px solid transparent;
    border-radius: 4px;
    padding: 3px 10px;
    font-weight: 500;
}

QToolButton[segment="true"]:hover,
QPushButton[segment="true"]:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
    border: 1px solid transparent;
}

QToolButton[segment="true"]:checked,
QPushButton[segment="true"]:checked {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    font-weight: 600;
}

QToolButton[accordion="true"] {
    background-color: transparent;
    color: {{text_secondary}};
    border: none;
    border-radius: 4px;
    padding: 6px 6px;
    font-weight: 600;
    text-align: left;
}

QToolButton[accordion="true"]:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
    border: none;
}

QToolButton[accordion="true"]:checked {
    background-color: transparent;
    color: {{text_primary}};
    border: none;
}

QScrollArea {
    background-color: transparent;
    border: none;
}

QScrollArea > QWidget,
QScrollArea > QWidget > QWidget {
    background-color: transparent;
}

QComboBox {
    background-color: {{input_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 5px 28px 5px 9px;
}

QComboBox:hover {
    border: 1px solid {{border_strong}};
}

QComboBox:focus {
    border: 1px solid {{accent}};
}

QComboBox:disabled {
    background-color: {{panel_bg}};
    color: {{text_muted}};
    border: 1px solid {{border}};
}

QComboBox::drop-down {
    subcontrol-origin: padding;
    subcontrol-position: top right;
    width: 24px;
    border: none;
    background-color: transparent;
    border-top-right-radius: 4px;
    border-bottom-right-radius: 4px;
}

QComboBox::down-arrow {
    image: none;
    width: 0px;
    height: 0px;
}

QComboBox QLineEdit {
    border: none;
    padding: 0px;
    margin: 0px;
    background-color: transparent;
}

QComboBoxPrivateContainer {
    background-color: {{elevated_bg}};
    border: none;
}

QComboBox QAbstractItemView {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border_strong}};
    border-radius: 0px;
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
    outline: 0;
    padding: 2px;
}

QComboBox QAbstractItemView::item {
    padding: 5px 8px;
    border-radius: 3px;
}

QComboBox QAbstractItemView::item:selected {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QCheckBox {
    background-color: transparent;
    color: {{text_primary}};
    spacing: 6px;
}

QCheckBox:disabled {
    color: {{text_muted}};
}

QCheckBox::indicator {
    width: 14px;
    height: 14px;
    border-radius: 3px;
    border: 1px solid {{border_strong}};
    background-color: {{input_bg}};
}

QCheckBox::indicator:hover {
    border: 1px solid {{accent}};
}

QCheckBox::indicator:checked {
    background-color: {{accent}};
    border: 1px solid {{accent}};
}

QCheckBox::indicator:disabled {
    background-color: {{panel_bg}};
    border: 1px solid {{border}};
}

QSlider {
    background-color: transparent;
}

QSlider::groove:horizontal {
    background-color: {{border}};
    height: 4px;
    border-radius: 2px;
}

QSlider::sub-page:horizontal {
    background-color: {{accent}};
    height: 4px;
    border-radius: 2px;
}

QSlider::add-page:horizontal {
    background-color: {{border}};
    height: 4px;
    border-radius: 2px;
}

QSlider::handle:horizontal {
    background-color: {{elevated_bg}};
    border: 2px solid {{accent}};
    width: 12px;
    height: 12px;
    margin: -6px 0px;
    border-radius: 8px;
}

QSlider::handle:horizontal:hover {
    background-color: {{accent}};
    border: 2px solid {{accent_hover}};
}

QSlider::handle:horizontal:disabled {
    background-color: {{panel_bg}};
    border: 2px solid {{border_strong}};
}

QListView {
    background-color: {{window_bg}};
    color: {{text_primary}};
    border: none;
    border-radius: 0px;
    outline: 0;
    alternate-background-color: {{panel_bg}};
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QListView::item {
    padding: 6px 10px;
    border-bottom: 1px solid {{subtle_divider}};
}

QListView::item:hover {
    background-color: {{hover_bg}};
}

QListView::item:selected,
QListView::item:selected:active {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QListView::item:selected:!active {
    background-color: {{hover_bg}};
    color: {{text_primary}};
}

QTreeView {
    background-color: {{window_bg}};
    color: {{text_primary}};
    border: none;
    border-radius: 0px;
    outline: 0;
    alternate-background-color: {{panel_bg}};
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QTreeView::item {
    padding: 5px 8px;
}

QTreeView::item:hover {
    background-color: {{hover_bg}};
}

QTreeView::item:selected,
QTreeView::item:selected:active {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QTreeView::item:selected:!active {
    background-color: {{hover_bg}};
    color: {{text_primary}};
}

QTableView {
    background-color: {{window_bg}};
    color: {{text_primary}};
    border: none;
    border-radius: 0px;
    gridline-color: {{subtle_divider}};
    alternate-background-color: {{panel_bg}};
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
    outline: 0;
}

QTableView::item {
    padding: 4px 8px;
}

QTableView::item:hover {
    background-color: {{hover_bg}};
}

QTableView::item:selected,
QTableView::item:selected:active {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QTableView::item:selected:!active {
    background-color: {{hover_bg}};
    color: {{text_primary}};
}

QTableCornerButton::section {
    background-color: {{window_bg}};
    border: none;
    border-bottom: 1px solid {{border}};
    border-right: 1px solid {{subtle_divider}};
}

QTabWidget::pane {
    border: none;
    border-top: 1px solid {{border}};
    border-radius: 0px;
    background-color: {{window_bg}};
    top: 0px;
}

QTabWidget::tab-bar {
    left: 6px;
}

QTabBar {
    background-color: {{window_bg}};
    border: none;
}

QTabBar::tab {
    background-color: transparent;
    color: {{text_secondary}};
    border: none;
    border-bottom: 2px solid transparent;
    border-radius: 0px;
    padding: 8px 12px;
    margin-right: 2px;
}

QTabBar::tab:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
}

QTabBar::tab:selected {
    background-color: transparent;
    color: {{text_primary}};
    border-bottom: 2px solid {{accent}};
    font-weight: 600;
}

QTabBar::scroller {
    width: 28px;
}

QTabBar QToolButton {
    background-color: {{window_bg}};
    color: {{text_secondary}};
    border: none;
    border-radius: 0px;
    padding: 0px;
}

QTabBar QToolButton:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
}

QHeaderView::section {
    background-color: {{window_bg}};
    color: {{text_secondary}};
    border: none;
    border-bottom: 1px solid {{border}};
    border-right: none;
    padding: 5px 8px;
    font-weight: 600;
}

QTextBrowser {
    background-color: {{window_bg}};
    color: {{text_primary}};
    border: none;
    border-radius: 0px;
    padding: 0px;
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QScrollBar:vertical {
    background-color: transparent;
    width: 9px;
    margin: 0px;
    border: none;
}

QScrollBar::handle:vertical {
    background-color: {{border_strong}};
    min-height: 24px;
    border-radius: 4px;
    margin: 2px;
}

QScrollBar::handle:vertical:hover {
    background-color: {{text_muted}};
}

QScrollBar::add-line:vertical,
QScrollBar::sub-line:vertical,
QScrollBar::add-page:vertical,
QScrollBar::sub-page:vertical {
    background: none;
    height: 0px;
    border: none;
}

QScrollBar:horizontal {
    background-color: transparent;
    height: 9px;
    margin: 0px;
    border: none;
}

QScrollBar::handle:horizontal {
    background-color: {{border_strong}};
    min-width: 24px;
    border-radius: 4px;
    margin: 2px;
}

QScrollBar::handle:horizontal:hover {
    background-color: {{text_muted}};
}

QScrollBar::add-line:horizontal,
QScrollBar::sub-line:horizontal,
QScrollBar::add-page:horizontal,
QScrollBar::sub-page:horizontal {
    background: none;
    width: 0px;
    border: none;
}

QFrame {
    background-color: transparent;
    border-color: {{border}};
}

QFrame[card="true"] {
    background-color: {{elevated_bg}};
    border: 1px solid {{border}};
    border-radius: 6px;
}

QFrame[hud="true"] {
    background-color: {{hud_bg}};
    border: 1px solid {{border}};
    border-radius: 8px;
}

QFrame[hud="true"] QLabel {
    background-color: transparent;
}

QFrame[hud="true"] QFrame[segmented="true"] {
    background-color: transparent;
    border: none;
    padding: 0px;
}

QFrame[hud="true"] QToolButton {
    padding: 4px 9px;
}

QFrame[hud="true"] QToolButton:checked {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
}

QFrame[hud="true"] QToolButton:checked:hover {
    background-color: {{hover_bg}};
    border: 1px solid {{border_strong}};
}

QFrame[frameShape="4"],
QFrame[frameShape="5"] {
    background-color: {{border}};
    color: {{border}};
}

QLabel {
    background-color: transparent;
    color: {{text_primary}};
}

QLabel[secondary="true"] {
    color: {{text_secondary}};
}

QLabel[muted="true"] {
    color: {{text_muted}};
}

QLabel[mono="true"] {
    font-family: "{{mono_font}}", monospace;
}

QLabel[badge="true"] {
    background-color: {{badge_bg}};
    color: {{text_secondary}};
    border: 1px solid {{border}};
    border-radius: 4px;
    padding: 2px 6px;
}

QLabel[caption="true"] {
    color: {{text_muted}};
    font-size: 11px;
    font-weight: 600;
}

QLabel[role="title"] {
    font-size: 20px;
    font-weight: 600;
    color: {{text_primary}};
}

QLabel[role="heading"] {
    font-size: 16px;
    font-weight: 600;
    color: {{text_primary}};
}

QMenu {
    font-family: "{{ui_font}}", "Segoe UI", sans-serif;
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border_strong}};
    border-radius: 6px;
    padding: 4px;
}

QMenu::item {
    padding: 6px 12px;
    border-radius: 4px;
}

QMenu::item:selected {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QMenu::separator {
    height: 1px;
    background-color: {{border}};
    margin: 4px 8px;
}

QStatusBar {
    background-color: {{panel_bg}};
    color: {{text_secondary}};
    border-top: 1px solid {{border}};
    font-family: "{{mono_font}}", monospace;
    font-size: 12px;
}

QStatusBar::item {
    border: none;
}

QToolTip {
    font-family: "{{ui_font}}", "Segoe UI", sans-serif;
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border_strong}};
    padding: 4px 7px;
    border-radius: 4px;
}
)qss";

constexpr std::string_view kReaderCssTemplate = R"css(
body {
    font-family: "{{prose_font}}", "Segoe UI", sans-serif;
    font-size: {{body_font_px}};
    line-height: 1.65;
    color: {{text_primary}};
    background-color: {{window_bg}};
    margin: 12px 16px 20px 16px;
}

.article-wrap {
    max-width: 720px;
    margin: 0px auto;
}

h1, h2, h3, h4 {
    font-family: "{{prose_font}}", "Segoe UI", sans-serif;
    color: {{text_primary}};
    font-weight: 600;
    margin-top: 1.35em;
    margin-bottom: 0.45em;
}

h1 {
    font-size: 1.55em;
    border-bottom: 1px solid {{border}};
    padding-bottom: 0.25em;
    margin-top: 0.2em;
}

h2 {
    font-size: 1.26em;
    border-bottom: 1px solid {{border}};
    padding-bottom: 0.18em;
}

h3 {
    font-size: 1.10em;
}

h4 {
    font-size: 1.00em;
    color: {{text_secondary}};
}

p {
    margin-top: 0.45em;
    margin-bottom: 0.90em;
}

a {
    color: {{accent}};
    text-decoration: none;
}

a:hover {
    color: {{accent_hover}};
    text-decoration: underline;
}

a.redlink,
.redlink {
    color: {{text_muted}};
}

.infobox-toggle {
    display: inline-block;
    color: {{text_secondary}};
    font-size: 0.90em;
    font-weight: 500;
    text-decoration: none;
    margin: 4px 0px 10px 0px;
    padding: 2px 0px;
    border-bottom: 1px solid {{border_strong}};
}

.infobox-toggle:hover {
    color: {{accent}};
    border-bottom: 1px solid {{accent}};
    text-decoration: none;
}

table.infobox {
    background-color: {{reader_infobox_bg}};
    border: none;
    border-top: 1px solid {{border}};
    border-bottom: 1px solid {{border}};
    border-collapse: collapse;
    margin: 8px 0px 16px 0px;
    padding: 0px;
    font-size: {{infobox_font_px}};
    width: 100%;
}

table.infobox th,
table.infobox td {
    border: none;
    border-bottom: 1px solid {{border}};
    padding: 6px 10px;
    vertical-align: top;
    text-align: left;
}

table.infobox th {
    background-color: transparent;
    color: {{text_secondary}};
    font-weight: 600;
    width: 34%;
}

table.wikitable {
    background-color: {{panel_bg}};
    border: none;
    border-top: 1px solid {{border}};
    border-bottom: 1px solid {{border}};
    border-collapse: collapse;
    margin: 14px 0px;
    font-size: {{wikitable_font_px}};
}

table.wikitable th,
table.wikitable td {
    border: none;
    border-bottom: 1px solid {{border}};
    padding: 6px 10px;
    text-align: left;
}

table.wikitable th {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    font-weight: 600;
}

blockquote {
    border-left: 3px solid {{accent}};
    background-color: {{panel_bg}};
    color: {{text_secondary}};
    margin: 14px 0px;
    padding: 8px 14px;
}

code {
    font-family: "{{mono_font}}", monospace;
    font-size: 0.90em;
    background-color: {{reader_code_bg}};
    color: {{text_primary}};
    padding: 1px 4px;
    border-radius: 3px;
}

pre {
    font-family: "{{mono_font}}", monospace;
    font-size: 0.88em;
    background-color: {{reader_code_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 10px 12px;
    margin: 12px 0px;
    white-space: pre-wrap;
}

ul, ol {
    margin-top: 0.40em;
    margin-bottom: 0.90em;
    padding-left: 24px;
}

li {
    margin-bottom: 0.30em;
}

hr {
    border: none;
    border-top: 1px solid {{border}};
    margin: 18px 0px;
}
)css";

}  // namespace

ThemePalette ThemePalette::obsidianDark() {
    ThemePalette p;
    p.name = QStringLiteral("Obsidian Dark");
    p.is_dark = true;

    p.window_bg = QColor("#141518");
    p.panel_bg = QColor("#191B1F");
    p.elevated_bg = QColor("#22252A");
    p.input_bg = QColor("#111215");
    p.hover_bg = QColor("#282C33");
    p.border = QColor("#2A2D34");
    p.border_strong = QColor("#3D424D");

    p.text_primary = QColor("#EAECEF");
    p.text_secondary = QColor("#A3A8B2");
    p.text_muted = QColor("#6E7480");

    p.accent = QColor("#C98A4B");
    p.accent_hover = QColor("#D89C5F");
    p.selection_bg = QColor("#352B21");
    p.badge_bg = QColor("#23262C");
    p.reader_infobox_bg = QColor("#17191D");
    p.reader_code_bg = QColor("#1C1E23");
    p.reader_redlink = QColor("#C76A63");

    p.canvas_bg = QColor("#0E0F11");
    p.node_default = QColor("#7A808C");
    p.node_selected = QColor("#F5F3EE");
    p.node_hover = QColor("#E2AE73");
    p.edge_outgoing = QColor("#6C9BC4");
    p.edge_incoming = QColor("#6BA883");
    p.edge_mutual = QColor("#C98A4B");
    p.edge_path = QColor("#CC6B61");
    p.edge_race = QColor("#67ACA9");

    p.category_colors = {{
        QColor("#6C727E"),  // Uncategorized
        QColor("#6BA37E"),  // Geography & Places
        QColor("#6A96BE"),  // People & Biography
        QColor("#5FA3A0"),  // Science & Nature
        QColor("#C99252"),  // History
        QColor("#9D7EB8"),  // Arts & Literature
        QColor("#BA758F"),  // Music
        QColor("#C7805A"),  // Sports & Games
        QColor("#C26B68"),  // Society & Politics
        QColor("#768FC2"),  // Technology & Computing
        QColor("#7CA86B"),  // Mathematics & Logic
        QColor("#B59B5E"),  // Philosophy & Religion
        QColor("#8F82B8"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#6A96BE"),  // Normal
        QColor("#C99252"),  // Orphan
        QColor("#C26B68"),  // DeadEnd
        QColor("#565B66"),  // DeadEndOrphan
        QColor("#9D7EB8"),  // OrphanGroup
        QColor("#C7805A"),  // DisguisedDeadEnd
        QColor("#7E7299"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::crispDaylight() {
    ThemePalette p;
    p.name = QStringLiteral("Crisp Daylight");
    p.is_dark = false;

    p.window_bg = QColor("#FAF9F6");
    p.panel_bg = QColor("#F0EFEA");
    p.elevated_bg = QColor("#FFFFFF");
    p.input_bg = QColor("#FFFFFF");
    p.hover_bg = QColor("#E6E4DD");
    p.border = QColor("#DCD9D0");
    p.border_strong = QColor("#BEB9AD");

    p.text_primary = QColor("#1C1E21");
    p.text_secondary = QColor("#525760");
    p.text_muted = QColor("#7C828C");

    p.accent = QColor("#24598F");
    p.accent_hover = QColor("#1B4570");
    p.selection_bg = QColor("#D8E4F0");
    p.badge_bg = QColor("#E8E6DF");
    p.reader_infobox_bg = QColor("#F2F0EA");
    p.reader_code_bg = QColor("#ECEAE3");
    p.reader_redlink = QColor("#A93D3B");

    p.canvas_bg = QColor("#F5F4F0");
    p.node_default = QColor("#696E78");
    p.node_selected = QColor("#16181C");
    p.node_hover = QColor("#24598F");
    p.edge_outgoing = QColor("#24598F");
    p.edge_incoming = QColor("#2B7053");
    p.edge_mutual = QColor("#9C661F");
    p.edge_path = QColor("#AD3A38");
    p.edge_race = QColor("#1D7378");

    p.category_colors = {{
        QColor("#868A92"),  // Uncategorized
        QColor("#2E7A56"),  // Geography & Places
        QColor("#2B6299"),  // People & Biography
        QColor("#25777D"),  // Science & Nature
        QColor("#A66D24"),  // History
        QColor("#6C4E99"),  // Arts & Literature
        QColor("#A14266"),  // Music
        QColor("#B5582B"),  // Sports & Games
        QColor("#AA3B3E"),  // Society & Politics
        QColor("#3B5F9E"),  // Technology & Computing
        QColor("#4A7A32"),  // Mathematics & Logic
        QColor("#8A6C26"),  // Philosophy & Religion
        QColor("#5A5499"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#2B6299"),  // Normal
        QColor("#A66D24"),  // Orphan
        QColor("#AA3B3E"),  // DeadEnd
        QColor("#A3A6AD"),  // DeadEndOrphan
        QColor("#6C4E99"),  // OrphanGroup
        QColor("#B5582B"),  // DisguisedDeadEnd
        QColor("#7D6E94"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::midnightSlate() {
    ThemePalette p;
    p.name = QStringLiteral("Midnight Slate");
    p.is_dark = true;

    p.window_bg = QColor("#111620");
    p.panel_bg = QColor("#161C28");
    p.elevated_bg = QColor("#1E2636");
    p.input_bg = QColor("#0E131C");
    p.hover_bg = QColor("#242D3F");
    p.border = QColor("#263144");
    p.border_strong = QColor("#36455E");

    p.text_primary = QColor("#E2E7F0");
    p.text_secondary = QColor("#9AA5B8");
    p.text_muted = QColor("#65728A");

    p.accent = QColor("#6EA4D8");
    p.accent_hover = QColor("#84B5E3");
    p.selection_bg = QColor("#20324B");
    p.badge_bg = QColor("#1D2535");
    p.reader_infobox_bg = QColor("#141A25");
    p.reader_code_bg = QColor("#19202E");
    p.reader_redlink = QColor("#C96D79");

    p.canvas_bg = QColor("#0C1017");
    p.node_default = QColor("#728099");
    p.node_selected = QColor("#F2F5FA");
    p.node_hover = QColor("#8AC4F2");
    p.edge_outgoing = QColor("#6EA4D8");
    p.edge_incoming = QColor("#68AD9B");
    p.edge_mutual = QColor("#CCA062");
    p.edge_path = QColor("#CC6A75");
    p.edge_race = QColor("#67B4C9");

    p.category_colors = {{
        QColor("#647087"),  // Uncategorized
        QColor("#6BA88C"),  // Geography & Places
        QColor("#6EA4D8"),  // People & Biography
        QColor("#62AEAF"),  // Science & Nature
        QColor("#CFA263"),  // History
        QColor("#9D86C9"),  // Arts & Literature
        QColor("#C27A9A"),  // Music
        QColor("#CA8462"),  // Sports & Games
        QColor("#C76B75"),  // Society & Politics
        QColor("#7E97D4"),  // Technology & Computing
        QColor("#7AAD7A"),  // Mathematics & Logic
        QColor("#BA9B62"),  // Philosophy & Religion
        QColor("#8E86C2"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#6EA4D8"),  // Normal
        QColor("#CFA263"),  // Orphan
        QColor("#C76B75"),  // DeadEnd
        QColor("#4E5A70"),  // DeadEndOrphan
        QColor("#9D86C9"),  // OrphanGroup
        QColor("#CA8462"),  // DisguisedDeadEnd
        QColor("#7C749E"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::nordPolar() {
    ThemePalette p;
    p.name = QStringLiteral("Nord Polar");
    p.is_dark = true;

    p.window_bg = QColor("#232830");
    p.panel_bg = QColor("#282E38");
    p.elevated_bg = QColor("#323946");
    p.input_bg = QColor("#1F242B");
    p.hover_bg = QColor("#363E4B");
    p.border = QColor("#3B4352");
    p.border_strong = QColor("#4B5568");

    p.text_primary = QColor("#E6EAF0");
    p.text_secondary = QColor("#A8B2C2");
    p.text_muted = QColor("#747F91");

    p.accent = QColor("#7CB4BE");
    p.accent_hover = QColor("#90C3CC");
    p.selection_bg = QColor("#2D3F49");
    p.badge_bg = QColor("#303744");
    p.reader_infobox_bg = QColor("#262C35");
    p.reader_code_bg = QColor("#2C323D");
    p.reader_redlink = QColor("#C07078");

    p.canvas_bg = QColor("#1C2026");
    p.node_default = QColor("#7E899B");
    p.node_selected = QColor("#F2F4F7");
    p.node_hover = QColor("#96CBD3");
    p.edge_outgoing = QColor("#7CB4BE");
    p.edge_incoming = QColor("#8DB089");
    p.edge_mutual = QColor("#D4B475");
    p.edge_path = QColor("#BF6B72");
    p.edge_race = QColor("#7CA0C2");

    p.category_colors = {{
        QColor("#6E7889"),  // Uncategorized
        QColor("#8AAE87"),  // Geography & Places
        QColor("#7FA1C2"),  // People & Biography
        QColor("#7CB4BE"),  // Science & Nature
        QColor("#D1B173"),  // History
        QColor("#A38AA8"),  // Arts & Literature
        QColor("#BD8093"),  // Music
        QColor("#C78A6E"),  // Sports & Games
        QColor("#BF6B72"),  // Society & Politics
        QColor("#8296BC"),  // Technology & Computing
        QColor("#7CA694"),  // Mathematics & Logic
        QColor("#BD9F6E"),  // Philosophy & Religion
        QColor("#928CAD"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#7CB4BE"),  // Normal
        QColor("#D1B173"),  // Orphan
        QColor("#BF6B72"),  // DeadEnd
        QColor("#5C6575"),  // DeadEndOrphan
        QColor("#A38AA8"),  // OrphanGroup
        QColor("#C78A6E"),  // DisguisedDeadEnd
        QColor("#847D9C"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::gruvboxEspresso() {
    ThemePalette p;
    p.name = QStringLiteral("Gruvbox Espresso");
    p.is_dark = true;

    p.window_bg = QColor("#1C1916");
    p.panel_bg = QColor("#24201C");
    p.elevated_bg = QColor("#2E2924");
    p.input_bg = QColor("#181512");
    p.hover_bg = QColor("#36302A");
    p.border = QColor("#3D362F");
    p.border_strong = QColor("#52493F");

    p.text_primary = QColor("#EADCC6");
    p.text_secondary = QColor("#B8AA95");
    p.text_muted = QColor("#827566");

    p.accent = QColor("#D08752");
    p.accent_hover = QColor("#DD9B6A");
    p.selection_bg = QColor("#443225");
    p.badge_bg = QColor("#2F2A24");
    p.reader_infobox_bg = QColor("#211D19");
    p.reader_code_bg = QColor("#28231F");
    p.reader_redlink = QColor("#C9685D");

    p.canvas_bg = QColor("#151311");
    p.node_default = QColor("#8E8070");
    p.node_selected = QColor("#F7EEDF");
    p.node_hover = QColor("#E2AA73");
    p.edge_outgoing = QColor("#7FA198");
    p.edge_incoming = QColor("#9AA86B");
    p.edge_mutual = QColor("#D9A757");
    p.edge_path = QColor("#C7675C");
    p.edge_race = QColor("#D08752");

    p.category_colors = {{
        QColor("#7D7164"),  // Uncategorized
        QColor("#95A668"),  // Geography & Places
        QColor("#7C9EA1"),  // People & Biography
        QColor("#7CA894"),  // Science & Nature
        QColor("#D6A656"),  // History
        QColor("#B5849A"),  // Arts & Literature
        QColor("#C47B89"),  // Music
        QColor("#D08752"),  // Sports & Games
        QColor("#C7665B"),  // Society & Politics
        QColor("#7E8FA6"),  // Technology & Computing
        QColor("#8AA15E"),  // Mathematics & Logic
        QColor("#C29755"),  // Philosophy & Religion
        QColor("#A37E9C"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#7C9EA1"),  // Normal
        QColor("#D6A656"),  // Orphan
        QColor("#C7665B"),  // DeadEnd
        QColor("#695F54"),  // DeadEndOrphan
        QColor("#B5849A"),  // OrphanGroup
        QColor("#D08752"),  // DisguisedDeadEnd
        QColor("#8F7586"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::monokaiCarbon() {
    ThemePalette p;
    p.name = QStringLiteral("Monokai Carbon");
    p.is_dark = true;

    p.window_bg = QColor("#1B1C19");
    p.panel_bg = QColor("#222420");
    p.elevated_bg = QColor("#2B2D28");
    p.input_bg = QColor("#171815");
    p.hover_bg = QColor("#32352E");
    p.border = QColor("#373A33");
    p.border_strong = QColor("#4B4F45");

    p.text_primary = QColor("#EFEFE9");
    p.text_secondary = QColor("#A9ABA0");
    p.text_muted = QColor("#73766B");

    p.accent = QColor("#89B87A");
    p.accent_hover = QColor("#9CC68E");
    p.selection_bg = QColor("#2E3B2B");
    p.badge_bg = QColor("#2B2E28");
    p.reader_infobox_bg = QColor("#1F211D");
    p.reader_code_bg = QColor("#262823");
    p.reader_redlink = QColor("#CC6D7E");

    p.canvas_bg = QColor("#141513");
    p.node_default = QColor("#82857A");
    p.node_selected = QColor("#F7F7F2");
    p.node_hover = QColor("#A9CF9C");
    p.edge_outgoing = QColor("#77ACB5");
    p.edge_incoming = QColor("#89B87A");
    p.edge_mutual = QColor("#CFB46B");
    p.edge_path = QColor("#CC6B7B");
    p.edge_race = QColor("#9B8CC2");

    p.category_colors = {{
        QColor("#72756A"),  // Uncategorized
        QColor("#89B87A"),  // Geography & Places
        QColor("#77A5BA"),  // People & Biography
        QColor("#6CB0A4"),  // Science & Nature
        QColor("#CCB16A"),  // History
        QColor("#9D8AC2"),  // Arts & Literature
        QColor("#C4798D"),  // Music
        QColor("#CC8E60"),  // Sports & Games
        QColor("#C76A79"),  // Society & Politics
        QColor("#7E97BA"),  // Technology & Computing
        QColor("#96B56E"),  // Mathematics & Logic
        QColor("#BCA166"),  // Philosophy & Religion
        QColor("#8F88B8"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#77A5BA"),  // Normal
        QColor("#CCB16A"),  // Orphan
        QColor("#C76A79"),  // DeadEnd
        QColor("#5E6157"),  // DeadEndOrphan
        QColor("#9D8AC2"),  // OrphanGroup
        QColor("#CC8E60"),  // DisguisedDeadEnd
        QColor("#847A99"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::solarizedPaper() {
    ThemePalette p;
    p.name = QStringLiteral("Solarized Paper");
    p.is_dark = false;

    p.window_bg = QColor("#F8F2E2");
    p.panel_bg = QColor("#EDE5CE");
    p.elevated_bg = QColor("#FBF7EC");
    p.input_bg = QColor("#FBF7EC");
    p.hover_bg = QColor("#E4DABF");
    p.border = QColor("#D6CCB3");
    p.border_strong = QColor("#B9AE92");

    p.text_primary = QColor("#1B353C");
    p.text_secondary = QColor("#4E656B");
    p.text_muted = QColor("#77898D");

    p.accent = QColor("#1F6E8C");
    p.accent_hover = QColor("#175770");
    p.selection_bg = QColor("#D4E1DE");
    p.badge_bg = QColor("#E5DCC4");
    p.reader_infobox_bg = QColor("#EFE7D1");
    p.reader_code_bg = QColor("#E8DFC7");
    p.reader_redlink = QColor("#A93D38");

    p.canvas_bg = QColor("#F3ECD9");
    p.node_default = QColor("#697B7F");
    p.node_selected = QColor("#14262B");
    p.node_hover = QColor("#1F6E8C");
    p.edge_outgoing = QColor("#1F6E8C");
    p.edge_incoming = QColor("#4D7530");
    p.edge_mutual = QColor("#9C6E19");
    p.edge_path = QColor("#AD3C36");
    p.edge_race = QColor("#237872");

    p.category_colors = {{
        QColor("#869191"),  // Uncategorized
        QColor("#4B783C"),  // Geography & Places
        QColor("#246D8F"),  // People & Biography
        QColor("#267B75"),  // Science & Nature
        QColor("#A1701D"),  // History
        QColor("#665694"),  // Arts & Literature
        QColor("#9E466C"),  // Music
        QColor("#B05A2B"),  // Sports & Games
        QColor("#AA3E38"),  // Society & Politics
        QColor("#36638A"),  // Technology & Computing
        QColor("#5B7A2C"),  // Mathematics & Logic
        QColor("#8A6A29"),  // Philosophy & Religion
        QColor("#75578C"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#246D8F"),  // Normal
        QColor("#A1701D"),  // Orphan
        QColor("#AA3E38"),  // DeadEnd
        QColor("#9FA29A"),  // DeadEndOrphan
        QColor("#665694"),  // OrphanGroup
        QColor("#B05A2B"),  // DisguisedDeadEnd
        QColor("#7B6E8A"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::arcticMist() {
    ThemePalette p;
    p.name = QStringLiteral("Arctic Mist");
    p.is_dark = false;

    p.window_bg = QColor("#F6F8FA");
    p.panel_bg = QColor("#E8EEF3");
    p.elevated_bg = QColor("#FFFFFF");
    p.input_bg = QColor("#FFFFFF");
    p.hover_bg = QColor("#DCE4EC");
    p.border = QColor("#CFD9E3");
    p.border_strong = QColor("#ACBAC8");

    p.text_primary = QColor("#1B2430");
    p.text_secondary = QColor("#4F5D6E");
    p.text_muted = QColor("#788696");

    p.accent = QColor("#2C628F");
    p.accent_hover = QColor("#214D73");
    p.selection_bg = QColor("#D5E2EE");
    p.badge_bg = QColor("#DFE7EE");
    p.reader_infobox_bg = QColor("#EBF0F5");
    p.reader_code_bg = QColor("#E4EBF2");
    p.reader_redlink = QColor("#A83B40");

    p.canvas_bg = QColor("#EEF2F5");
    p.node_default = QColor("#69788A");
    p.node_selected = QColor("#131B24");
    p.node_hover = QColor("#2C628F");
    p.edge_outgoing = QColor("#2C628F");
    p.edge_incoming = QColor("#2F7558");
    p.edge_mutual = QColor("#9C6A24");
    p.edge_path = QColor("#AA3B42");
    p.edge_race = QColor("#28757E");

    p.category_colors = {{
        QColor("#84909D"),  // Uncategorized
        QColor("#32785A"),  // Geography & Places
        QColor("#2C628F"),  // People & Biography
        QColor("#2A7880"),  // Science & Nature
        QColor("#9E6E27"),  // History
        QColor("#655296"),  // Arts & Literature
        QColor("#9C486F"),  // Music
        QColor("#AF5B33"),  // Sports & Games
        QColor("#A83B42"),  // Society & Politics
        QColor("#3B5F96"),  // Technology & Computing
        QColor("#487846"),  // Mathematics & Logic
        QColor("#856B2D"),  // Philosophy & Religion
        QColor("#5A5D99"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#2C628F"),  // Normal
        QColor("#9E6E27"),  // Orphan
        QColor("#A83B42"),  // DeadEnd
        QColor("#A3AEBA"),  // DeadEndOrphan
        QColor("#655296"),  // OrphanGroup
        QColor("#AF5B33"),  // DisguisedDeadEnd
        QColor("#787094"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::graphiteStudio() {
    ThemePalette p;
    p.name = QStringLiteral("Graphite Studio");
    p.is_dark = true;

    p.window_bg = QColor("#171A20");
    p.panel_bg = QColor("#1C2027");
    p.elevated_bg = QColor("#242933");
    p.input_bg = QColor("#13161B");
    p.hover_bg = QColor("#2B313D");
    p.border = QColor("#2E3440");
    p.border_strong = QColor("#434C5E");

    p.text_primary = QColor("#EEF1F6");
    p.text_secondary = QColor("#A8B1C2");
    p.text_muted = QColor("#737D91");

    p.accent = QColor("#4E9EEF");
    p.accent_hover = QColor("#6BB1F5");
    p.selection_bg = QColor("#233852");
    p.badge_bg = QColor("#252B36");
    p.reader_infobox_bg = QColor("#1A1E25");
    p.reader_code_bg = QColor("#20252E");
    p.reader_redlink = QColor("#E56B6F");

    p.canvas_bg = QColor("#101216");
    p.node_default = QColor("#9AA6BA");
    p.node_selected = QColor("#F7F9FC");
    p.node_hover = QColor("#F5C962");
    p.edge_outgoing = QColor("#54A8F5");
    p.edge_incoming = QColor("#46C28E");
    p.edge_mutual = QColor("#EAB049");
    p.edge_path = QColor("#ED6663");
    p.edge_race = QColor("#3AC2C9");

    p.category_colors = {{
        QColor("#8490A4"),  // Uncategorized
        QColor("#42C484"),  // Geography & Places
        QColor("#4D9EEB"),  // People & Biography
        QColor("#2EC4B6"),  // Science & Nature
        QColor("#EAB049"),  // History
        QColor("#A57CEB"),  // Arts & Literature
        QColor("#E870A4"),  // Music
        QColor("#EB844A"),  // Sports & Games
        QColor("#E86169"),  // Society & Politics
        QColor("#6D89E8"),  // Technology & Computing
        QColor("#8BC94B"),  // Mathematics & Logic
        QColor("#DFC14B"),  // Philosophy & Religion
        QColor("#CC78DC"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#4D9EEB"),  // Normal
        QColor("#EAB049"),  // Orphan
        QColor("#E86169"),  // DeadEnd
        QColor("#6B768A"),  // DeadEndOrphan
        QColor("#A57CEB"),  // OrphanGroup
        QColor("#EB844A"),  // DisguisedDeadEnd
        QColor("#9D8AC4"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::inkwellDusk() {
    ThemePalette p;
    p.name = QStringLiteral("Inkwell Dusk");
    p.is_dark = true;

    p.window_bg = QColor("#1B1D29");
    p.panel_bg = QColor("#212433");
    p.elevated_bg = QColor("#2A2E40");
    p.input_bg = QColor("#161822");
    p.hover_bg = QColor("#32374D");
    p.border = QColor("#34394F");
    p.border_strong = QColor("#4B5270");

    p.text_primary = QColor("#ECEFF7");
    p.text_secondary = QColor("#AEB5CC");
    p.text_muted = QColor("#7A829E");

    p.accent = QColor("#E8A84C");
    p.accent_hover = QColor("#F2BA68");
    p.selection_bg = QColor("#3A3548");
    p.badge_bg = QColor("#292D3F");
    p.reader_infobox_bg = QColor("#1E212E");
    p.reader_code_bg = QColor("#242838");
    p.reader_redlink = QColor("#E86C7A");

    p.canvas_bg = QColor("#13141C");
    p.node_default = QColor("#9EA6C2");
    p.node_selected = QColor("#FAF6EE");
    p.node_hover = QColor("#F2BC63");
    p.edge_outgoing = QColor("#64A2F0");
    p.edge_incoming = QColor("#52C78E");
    p.edge_mutual = QColor("#E8A84C");
    p.edge_path = QColor("#EB6877");
    p.edge_race = QColor("#4DC7C7");

    p.category_colors = {{
        QColor("#8A92AE"),  // Uncategorized
        QColor("#52C78E"),  // Geography & Places
        QColor("#64A2F0"),  // People & Biography
        QColor("#42C4BD"),  // Science & Nature
        QColor("#EEB24D"),  // History
        QColor("#AE84EB"),  // Arts & Literature
        QColor("#EC76A8"),  // Music
        QColor("#ED8A54"),  // Sports & Games
        QColor("#EB6574"),  // Society & Politics
        QColor("#7E93EE"),  // Technology & Computing
        QColor("#96CA5A"),  // Mathematics & Logic
        QColor("#E2C85B"),  // Philosophy & Religion
        QColor("#D282DC"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#64A2F0"),  // Normal
        QColor("#EEB24D"),  // Orphan
        QColor("#EB6574"),  // DeadEnd
        QColor("#727A96"),  // DeadEndOrphan
        QColor("#AE84EB"),  // OrphanGroup
        QColor("#ED8A54"),  // DisguisedDeadEnd
        QColor("#A38EC4"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::everforestSlate() {
    ThemePalette p;
    p.name = QStringLiteral("Everforest Slate");
    p.is_dark = true;

    p.window_bg = QColor("#1C221F");
    p.panel_bg = QColor("#222925");
    p.elevated_bg = QColor("#2B332E");
    p.input_bg = QColor("#171C19");
    p.hover_bg = QColor("#333D37");
    p.border = QColor("#36403A");
    p.border_strong = QColor("#4B5850");

    p.text_primary = QColor("#ECE8DF");
    p.text_secondary = QColor("#B3B5A8");
    p.text_muted = QColor("#7F8578");

    p.accent = QColor("#5AC49A");
    p.accent_hover = QColor("#74D1AC");
    p.selection_bg = QColor("#283E35");
    p.badge_bg = QColor("#2A322D");
    p.reader_infobox_bg = QColor("#1F2622");
    p.reader_code_bg = QColor("#252D28");
    p.reader_redlink = QColor("#E56F68");

    p.canvas_bg = QColor("#131715");
    p.node_default = QColor("#9DA89E");
    p.node_selected = QColor("#F8F5EC");
    p.node_hover = QColor("#F2BE5C");
    p.edge_outgoing = QColor("#5BA8E8");
    p.edge_incoming = QColor("#5AC49A");
    p.edge_mutual = QColor("#EBB352");
    p.edge_path = QColor("#E86B63");
    p.edge_race = QColor("#4CC4BA");

    p.category_colors = {{
        QColor("#8B968C"),  // Uncategorized
        QColor("#52C98A"),  // Geography & Places
        QColor("#5BA8E8"),  // People & Biography
        QColor("#3DC4B6"),  // Science & Nature
        QColor("#EEB54E"),  // History
        QColor("#AD82E8"),  // Arts & Literature
        QColor("#E8769E"),  // Music
        QColor("#EC864B"),  // Sports & Games
        QColor("#E86464"),  // Society & Politics
        QColor("#7794EC"),  // Technology & Computing
        QColor("#96C955"),  // Mathematics & Logic
        QColor("#DFC452"),  // Philosophy & Religion
        QColor("#CE7ED6"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#5BA8E8"),  // Normal
        QColor("#EEB54E"),  // Orphan
        QColor("#E86464"),  // DeadEnd
        QColor("#717C73"),  // DeadEndOrphan
        QColor("#AD82E8"),  // OrphanGroup
        QColor("#EC864B"),  // DisguisedDeadEnd
        QColor("#9B88B8"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::draftingVellum() {
    ThemePalette p;
    p.name = QStringLiteral("Drafting Vellum");
    p.is_dark = false;

    p.window_bg = QColor("#F9F8F4");
    p.panel_bg = QColor("#EDEBE4");
    p.elevated_bg = QColor("#FFFFFF");
    p.input_bg = QColor("#FFFFFF");
    p.hover_bg = QColor("#E3E0D7");
    p.border = QColor("#D5D1C6");
    p.border_strong = QColor("#B3AEA0");

    p.text_primary = QColor("#181B22");
    p.text_secondary = QColor("#4A505E");
    p.text_muted = QColor("#747B8A");

    p.accent = QColor("#1B62C2");
    p.accent_hover = QColor("#144D9C");
    p.selection_bg = QColor("#D2E2F7");
    p.badge_bg = QColor("#E5E2D9");
    p.reader_infobox_bg = QColor("#F1EFE8");
    p.reader_code_bg = QColor("#EAE7DF");
    p.reader_redlink = QColor("#C23038");

    p.canvas_bg = QColor("#F2F0EA");
    p.node_default = QColor("#5C6475");
    p.node_selected = QColor("#12151C");
    p.node_hover = QColor("#C96D08");
    p.edge_outgoing = QColor("#1B66C9");
    p.edge_incoming = QColor("#147D52");
    p.edge_mutual = QColor("#B06A0C");
    p.edge_path = QColor("#C42938");
    p.edge_race = QColor("#0C7A82");

    p.category_colors = {{
        QColor("#767E8F"),  // Uncategorized
        QColor("#147D52"),  // Geography & Places
        QColor("#1B66C9"),  // People & Biography
        QColor("#0C7A82"),  // Science & Nature
        QColor("#B06A0C"),  // History
        QColor("#6C3EC2"),  // Arts & Literature
        QColor("#BC2F72"),  // Music
        QColor("#C44E18"),  // Sports & Games
        QColor("#C42938"),  // Society & Politics
        QColor("#3754C4"),  // Technology & Computing
        QColor("#417A18"),  // Mathematics & Logic
        QColor("#8F6B0E"),  // Philosophy & Religion
        QColor("#9335A8"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#1B66C9"),  // Normal
        QColor("#B06A0C"),  // Orphan
        QColor("#C42938"),  // DeadEnd
        QColor("#8C93A1"),  // DeadEndOrphan
        QColor("#6C3EC2"),  // OrphanGroup
        QColor("#C44E18"),  // DisguisedDeadEnd
        QColor("#7E64A3"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::fromBuiltIn(BuiltInTheme id) {
    switch (id) {
        case BuiltInTheme::ObsidianDark:
            return obsidianDark();
        case BuiltInTheme::CrispDaylight:
            return crispDaylight();
        case BuiltInTheme::MidnightSlate:
            return midnightSlate();
        case BuiltInTheme::NordPolar:
            return nordPolar();
        case BuiltInTheme::GruvboxEspresso:
            return gruvboxEspresso();
        case BuiltInTheme::MonokaiCarbon:
            return monokaiCarbon();
        case BuiltInTheme::SolarizedPaper:
            return solarizedPaper();
        case BuiltInTheme::ArcticMist:
            return arcticMist();
        case BuiltInTheme::GraphiteStudio:
            return graphiteStudio();
        case BuiltInTheme::InkwellDusk:
            return inkwellDusk();
        case BuiltInTheme::EverforestSlate:
            return everforestSlate();
        case BuiltInTheme::DraftingVellum:
            return draftingVellum();
    }
    return obsidianDark();
}

std::array<ThemePalette, kBuiltInThemeCount> ThemePalette::builtInThemes() {
    return {
        obsidianDark(),
        crispDaylight(),
        midnightSlate(),
        nordPolar(),
        gruvboxEspresso(),
        monokaiCarbon(),
        solarizedPaper(),
        arcticMist(),
        graphiteStudio(),
        inkwellDusk(),
        everforestSlate(),
        draftingVellum(),
    };
}

std::string ThemePalette::toJsonString() const {
    nlohmann::json root = nlohmann::json::object();
    root["name"] = name.toStdString();
    root["is_dark"] = is_dark;

    for (const auto& desc : kColorFields) {
        root[std::string(desc.key)] = formatHexColor(this->*(desc.member));
    }

    nlohmann::json categories_arr = nlohmann::json::array();
    for (const QColor& c : category_colors) {
        categories_arr.push_back(formatHexColor(c));
    }
    root["category_colors"] = std::move(categories_arr);

    nlohmann::json structural_arr = nlohmann::json::array();
    for (const QColor& c : structural_colors) {
        structural_arr.push_back(formatHexColor(c));
    }
    root["structural_colors"] = std::move(structural_arr);

    return root.dump(2);
}

std::expected<ThemePalette, std::string> ThemePalette::fromJsonString(std::string_view json_text) {
    const nlohmann::json root = nlohmann::json::parse(json_text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return std::unexpected("Theme JSON must be a valid JSON object");
    }

    const auto name_it = root.find("name");
    if (name_it == root.end() || !name_it->is_string()) {
        return std::unexpected("Theme JSON is missing required string field 'name'");
    }
    const std::string name_str = name_it->get<std::string>();
    if (name_str.empty()) {
        return std::unexpected("Theme JSON field 'name' must not be empty");
    }

    const auto dark_it = root.find("is_dark");
    if (dark_it == root.end() || !dark_it->is_boolean()) {
        return std::unexpected("Theme JSON is missing required boolean field 'is_dark'");
    }

    ThemePalette palette;
    palette.name = QString::fromStdString(name_str);
    palette.is_dark = dark_it->get<bool>();

    for (const auto& desc : kColorFields) {
        const auto it = root.find(std::string(desc.key));
        if (it == root.end() || !it->is_string()) {
            return std::unexpected(
                std::format("Theme JSON is missing required hex string field '{}'", desc.key));
        }
        auto parsed = parseStrictHexColor(it->get_ref<const std::string&>(), desc.key);
        if (!parsed) {
            return std::unexpected(std::move(parsed.error()));
        }
        palette.*(desc.member) = *parsed;
    }

    const auto cat_it = root.find("category_colors");
    if (cat_it == root.end() || !cat_it->is_array() ||
        cat_it->size() != core::kTopCategoryCount) {
        return std::unexpected(std::format(
            "Theme JSON field 'category_colors' must be an array of {} '#RRGGBB' strings",
            core::kTopCategoryCount));
    }
    for (std::size_t i = 0; i < core::kTopCategoryCount; ++i) {
        const auto& elem = (*cat_it)[i];
        if (!elem.is_string()) {
            return std::unexpected(
                std::format("Theme JSON 'category_colors[{}]' must be a hex string", i));
        }
        auto parsed = parseStrictHexColor(
            elem.get_ref<const std::string&>(), std::format("category_colors[{}]", i));
        if (!parsed) {
            return std::unexpected(std::move(parsed.error()));
        }
        palette.category_colors[i] = *parsed;
    }

    const auto struct_it = root.find("structural_colors");
    if (struct_it == root.end() || !struct_it->is_array() ||
        struct_it->size() != core::kStructuralClassCount) {
        return std::unexpected(std::format(
            "Theme JSON field 'structural_colors' must be an array of {} '#RRGGBB' strings",
            core::kStructuralClassCount));
    }
    for (std::size_t i = 0; i < core::kStructuralClassCount; ++i) {
        const auto& elem = (*struct_it)[i];
        if (!elem.is_string()) {
            return std::unexpected(
                std::format("Theme JSON 'structural_colors[{}]' must be a hex string", i));
        }
        auto parsed = parseStrictHexColor(
            elem.get_ref<const std::string&>(), std::format("structural_colors[{}]", i));
        if (!parsed) {
            return std::unexpected(std::move(parsed.error()));
        }
        palette.structural_colors[i] = *parsed;
    }

    return palette;
}

QPalette ThemePalette::buildApplicationPalette() const {
    QPalette pal;
    auto set_role = [&pal](QPalette::ColorRole role,
                           const QColor& active,
                           const QColor& inactive,
                           const QColor& disabled) {
        pal.setColor(QPalette::Active, role, active);
        pal.setColor(QPalette::Inactive, role, inactive);
        pal.setColor(QPalette::Disabled, role, disabled);
    };

    set_role(QPalette::Window, window_bg, window_bg, window_bg);
    set_role(QPalette::WindowText, text_primary, text_primary, text_muted);
    set_role(QPalette::Base, input_bg, input_bg, panel_bg);
    set_role(QPalette::AlternateBase, panel_bg, panel_bg, window_bg);
    set_role(QPalette::ToolTipBase, elevated_bg, elevated_bg, elevated_bg);
    set_role(QPalette::ToolTipText, text_primary, text_primary, text_muted);
    set_role(QPalette::Text, text_primary, text_primary, text_muted);
    set_role(QPalette::Button, elevated_bg, elevated_bg, panel_bg);
    set_role(QPalette::ButtonText, text_primary, text_primary, text_muted);
    set_role(QPalette::Highlight, selection_bg, hover_bg, hover_bg);
    set_role(QPalette::HighlightedText, text_primary, text_primary, text_muted);
    set_role(QPalette::Link, accent, accent, text_muted);
    set_role(QPalette::LinkVisited, accent_hover, accent_hover, text_muted);
    set_role(QPalette::PlaceholderText, text_muted, text_muted, text_muted);
    set_role(QPalette::BrightText, elevated_bg, elevated_bg, text_muted);
    set_role(QPalette::Light, elevated_bg, elevated_bg, panel_bg);
    set_role(QPalette::Midlight, hover_bg, hover_bg, panel_bg);
    set_role(QPalette::Mid, border, border, border);
    set_role(QPalette::Dark, border_strong, border_strong, border);
    set_role(QPalette::Shadow, canvas_bg, canvas_bg, canvas_bg);

    return pal;
}

QString ThemePalette::buildApplicationQss(const QString& ui_font_family,
                                          const QString& mono_font_family) const {
    // Choose readable foreground color over solid accent buttons based on theme polarity.
    const QColor accent_fg = is_dark ? window_bg : elevated_bg;
    const QColor segmented_track = is_dark ? input_bg : hover_bg;

    const std::array<TemplateToken, 24> tokens = {{
        {"ui_font", sanitizeCssFontFamily(ui_font_family)},
        {"mono_font", sanitizeCssFontFamily(mono_font_family)},
        {"window_bg", formatHexColor(window_bg)},
        {"panel_bg", formatHexColor(panel_bg)},
        {"elevated_bg", formatHexColor(elevated_bg)},
        {"input_bg", formatHexColor(input_bg)},
        {"hover_bg", formatHexColor(hover_bg)},
        {"border", formatHexColor(border)},
        {"border_strong", formatHexColor(border_strong)},
        {"text_primary", formatHexColor(text_primary)},
        {"text_secondary", formatHexColor(text_secondary)},
        {"text_muted", formatHexColor(text_muted)},
        {"accent", formatHexColor(accent)},
        {"accent_hover", formatHexColor(accent_hover)},
        {"accent_text", formatHexColor(accent_fg)},
        {"selection_bg", formatHexColor(selection_bg)},
        {"badge_bg", formatHexColor(badge_bg)},
        {"subtle_divider", formatRgbaColor(border, 0.35)},
        {"hud_bg", formatRgbaColor(panel_bg, 0.88)},
        {"segmented_track_bg", formatHexColor(segmented_track)},
        {"destructive_hover_bg", formatRgbaColor(edge_path, 0.14)},
        {"edge_path", formatHexColor(edge_path)},
        {"reader_infobox_bg", formatHexColor(reader_infobox_bg)},
        {"reader_code_bg", formatHexColor(reader_code_bg)},
    }};

    return expandTemplate(kApplicationQssTemplate, tokens);
}

QString ThemePalette::buildReaderCss(const QString& prose_font_family,
                                     const QString& mono_font_family,
                                     int zoom_percent) const {
    const int clamped_zoom = std::clamp(zoom_percent, 70, 180);
    const double scale = static_cast<double>(clamped_zoom) / 100.0;

    const std::array<TemplateToken, 17> tokens = {{
        {"prose_font", sanitizeCssFontFamily(prose_font_family)},
        {"mono_font", sanitizeCssFontFamily(mono_font_family)},
        {"body_font_px", std::format("{:.1f}px", 13.5 * scale)},
        {"infobox_font_px", std::format("{:.1f}px", 12.0 * scale)},
        {"wikitable_font_px", std::format("{:.1f}px", 12.5 * scale)},
        {"window_bg", formatHexColor(window_bg)},
        {"panel_bg", formatHexColor(panel_bg)},
        {"elevated_bg", formatHexColor(elevated_bg)},
        {"border", formatHexColor(border)},
        {"border_strong", formatHexColor(border_strong)},
        {"text_primary", formatHexColor(text_primary)},
        {"text_secondary", formatHexColor(text_secondary)},
        {"text_muted", formatHexColor(text_muted)},
        {"accent", formatHexColor(accent)},
        {"accent_hover", formatHexColor(accent_hover)},
        {"reader_infobox_bg", formatHexColor(reader_infobox_bg)},
        {"reader_code_bg", formatHexColor(reader_code_bg)},
    }};

    return expandTemplate(kReaderCssTemplate, tokens);
}

GlThemeUniformBlock ThemePalette::packGlUniforms() const noexcept {
    GlThemeUniformBlock block{};
    block.canvas_bg = toNormalizedRgba(canvas_bg);
    block.node_default = toNormalizedRgba(node_default);
    block.node_selected = toNormalizedRgba(node_selected);
    block.node_hover = toNormalizedRgba(node_hover);
    block.edge_outgoing = toNormalizedRgba(edge_outgoing);
    block.edge_incoming = toNormalizedRgba(edge_incoming);
    block.edge_mutual = toNormalizedRgba(edge_mutual);
    block.edge_path = toNormalizedRgba(edge_path);
    block.edge_race = toNormalizedRgba(edge_race);
    block.params = {is_dark ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};

    for (std::size_t i = 0; i < core::kTopCategoryCount; ++i) {
        block.categories[i] = toNormalizedRgba(category_colors[i]);
    }
    for (std::size_t i = 0; i < core::kStructuralClassCount; ++i) {
        block.structural_classes[i] = toNormalizedRgba(structural_colors[i]);
    }

    return block;
}

}  // namespace wiki::ui::theme
