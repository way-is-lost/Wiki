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
    font-family: "{{ui_font}}", "Segoe UI", sans-serif;
    font-size: 13px;
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QMainWindow {
    background-color: {{window_bg}};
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
    spacing: 6px;
    padding: 6px 10px;
}

QToolBar::separator {
    background-color: {{border}};
    width: 1px;
    margin: 5px 6px;
}

QLineEdit {
    background-color: {{input_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 6px 10px;
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QLineEdit:hover {
    border: 1px solid {{border_strong}};
}

QLineEdit:focus {
    border: 1px solid {{accent}};
    background-color: {{elevated_bg}};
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
    padding: 6px 12px;
    font-weight: 500;
}

QPushButton:hover {
    background-color: {{hover_bg}};
    border: 1px solid {{border_strong}};
}

QPushButton:pressed {
    background-color: {{selection_bg}};
    border: 1px solid {{accent}};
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
}

QPushButton[accent="true"]:hover {
    background-color: {{accent_hover}};
    border: 1px solid {{accent_hover}};
}

QToolButton {
    background-color: transparent;
    color: {{text_primary}};
    border: 1px solid transparent;
    border-radius: 5px;
    padding: 5px 8px;
}

QToolButton:hover {
    background-color: {{hover_bg}};
    border: 1px solid {{border}};
}

QToolButton:pressed {
    background-color: {{selection_bg}};
    border: 1px solid {{accent}};
}

QToolButton:checked {
    background-color: {{selection_bg}};
    color: {{text_primary}};
    border: 1px solid {{accent}};
}

QToolButton:disabled {
    background-color: transparent;
    color: {{text_muted}};
    border: 1px solid transparent;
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
    padding: 5px 28px 5px 10px;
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
    border-left: 1px solid {{border}};
    background-color: {{panel_bg}};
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

QComboBox QAbstractItemView {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    border: 1px solid {{border_strong}};
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
    outline: 0;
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

QListView {
    background-color: {{panel_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    outline: 0;
    alternate-background-color: {{window_bg}};
}

QListView::item {
    padding: 6px 10px;
    border-bottom: 1px solid {{subtle_divider}};
}

QListView::item:hover {
    background-color: {{hover_bg}};
}

QListView::item:selected {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QTreeView {
    background-color: {{panel_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    outline: 0;
    alternate-background-color: {{window_bg}};
}

QTreeView::item {
    padding: 5px 8px;
}

QTreeView::item:hover {
    background-color: {{hover_bg}};
}

QTreeView::item:selected {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QTableView {
    background-color: {{panel_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    gridline-color: {{subtle_divider}};
    alternate-background-color: {{window_bg}};
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
    outline: 0;
}

QTableView::item {
    padding: 4px 6px;
}

QTableView::item:hover {
    background-color: {{hover_bg}};
}

QTableCornerButton::section {
    background-color: {{elevated_bg}};
    border: none;
    border-bottom: 1px solid {{border}};
    border-right: 1px solid {{border}};
}

QTabWidget::pane {
    border: 1px solid {{border}};
    border-radius: 5px;
    background-color: {{panel_bg}};
    top: -1px;
}

QTabBar::tab {
    background-color: {{window_bg}};
    color: {{text_secondary}};
    border: 1px solid {{border}};
    border-bottom: none;
    border-top-left-radius: 5px;
    border-top-right-radius: 5px;
    padding: 6px 10px;
    margin-right: 3px;
}

QTabBar::tab:hover {
    background-color: {{hover_bg}};
    color: {{text_primary}};
}

QTabBar::tab:selected {
    background-color: {{panel_bg}};
    color: {{text_primary}};
    border-bottom: 2px solid {{accent}};
    font-weight: 600;
}

QHeaderView::section {
    background-color: {{elevated_bg}};
    color: {{text_secondary}};
    border: none;
    border-bottom: 1px solid {{border}};
    border-right: 1px solid {{border}};
    padding: 5px 6px;
    font-weight: 600;
}

QTextBrowser {
    background-color: {{window_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 10px 12px;
    selection-background-color: {{selection_bg}};
    selection-color: {{text_primary}};
}

QScrollBar:vertical {
    background-color: {{panel_bg}};
    width: 10px;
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
    background-color: {{panel_bg}};
    height: 10px;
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

QFrame {
    background-color: {{panel_bg}};
    border-color: {{border}};
}

QFrame[card="true"] {
    background-color: {{elevated_bg}};
    border: 1px solid {{border}};
    border-radius: 6px;
}

QFrame[frameShape="4"],
QFrame[frameShape="5"] {
    background-color: {{border}};
    color: {{border}};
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
    line-height: 1.58;
    color: {{text_primary}};
    background-color: {{window_bg}};
    margin: 14px 18px;
}

h1, h2, h3, h4 {
    font-family: "{{prose_font}}", "Segoe UI", sans-serif;
    color: {{text_primary}};
    font-weight: 600;
    margin-top: 1.25em;
    margin-bottom: 0.45em;
}

h1 {
    font-size: 1.55em;
    border-bottom: 1px solid {{border}};
    padding-bottom: 0.25em;
    margin-top: 0.2em;
}

h2 {
    font-size: 1.28em;
    border-bottom: 1px solid {{border}};
    padding-bottom: 0.2em;
}

h3 {
    font-size: 1.12em;
}

h4 {
    font-size: 1.02em;
    color: {{text_secondary}};
}

p {
    margin-top: 0.45em;
    margin-bottom: 0.85em;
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

table.infobox {
    background-color: {{reader_infobox_bg}};
    border: 1px solid {{border}};
    border-collapse: collapse;
    margin: 0px 0px 14px 0px;
    padding: 0px;
    font-size: {{infobox_font_px}};
    width: 100%;
}

table.infobox th,
table.infobox td {
    border: 1px solid {{border}};
    padding: 4px 8px;
    vertical-align: top;
    text-align: left;
}

table.infobox th {
    background-color: {{elevated_bg}};
    color: {{text_secondary}};
    font-weight: 600;
    width: 34%;
}

table.wikitable {
    background-color: {{panel_bg}};
    border: 1px solid {{border}};
    border-collapse: collapse;
    margin: 12px 0px;
    font-size: {{wikitable_font_px}};
}

table.wikitable th,
table.wikitable td {
    border: 1px solid {{border}};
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
    margin: 12px 0px;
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
    margin: 10px 0px;
    white-space: pre-wrap;
}

ul, ol {
    margin-top: 0.35em;
    margin-bottom: 0.85em;
    padding-left: 24px;
}

li {
    margin-bottom: 0.25em;
}

hr {
    border: none;
    border-top: 1px solid {{border}};
    margin: 16px 0px;
}
)css";

}  // namespace

ThemePalette ThemePalette::obsidianDark() {
    ThemePalette p;
    p.name = QStringLiteral("Obsidian Dark");
    p.is_dark = true;

    p.window_bg = QColor("#0D1117");
    p.panel_bg = QColor("#161B22");
    p.elevated_bg = QColor("#1C2128");
    p.input_bg = QColor("#0D1117");
    p.hover_bg = QColor("#21262D");
    p.border = QColor("#30363D");
    p.border_strong = QColor("#484F58");

    p.text_primary = QColor("#E6EDF3");
    p.text_secondary = QColor("#8B949E");
    p.text_muted = QColor("#6E7681");

    p.accent = QColor("#58A6FF");
    p.accent_hover = QColor("#79C0FF");
    p.selection_bg = QColor("#1F3A5F");
    p.badge_bg = QColor("#21262D");
    p.reader_infobox_bg = QColor("#161B22");
    p.reader_code_bg = QColor("#1B2028");
    p.reader_redlink = QColor("#F85149");

    p.canvas_bg = QColor("#090C10");
    p.node_default = QColor("#7D8590");
    p.node_selected = QColor("#F0F6FC");
    p.node_hover = QColor("#A5D6FF");
    p.edge_outgoing = QColor("#58A6FF");
    p.edge_incoming = QColor("#3FB950");
    p.edge_mutual = QColor("#D29922");
    p.edge_path = QColor("#F85149");
    p.edge_race = QColor("#39C5CF");

    p.category_colors = {{
        QColor("#6E7681"),  // Uncategorized
        QColor("#3FB950"),  // Geography & Places
        QColor("#58A6FF"),  // People & Biography
        QColor("#39C5CF"),  // Science & Nature
        QColor("#D29922"),  // History
        QColor("#BC8CFF"),  // Arts & Literature
        QColor("#F778BA"),  // Music
        QColor("#FF9B50"),  // Sports & Games
        QColor("#F85149"),  // Society & Politics
        QColor("#79C0FF"),  // Technology & Computing
        QColor("#56D364"),  // Mathematics & Logic
        QColor("#E3B341"),  // Philosophy & Religion
        QColor("#A5A2FF"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#58A6FF"),  // Normal
        QColor("#D29922"),  // Orphan
        QColor("#F85149"),  // DeadEnd
        QColor("#6E7681"),  // DeadEndOrphan
        QColor("#BC8CFF"),  // OrphanGroup
        QColor("#FF9B50"),  // DisguisedDeadEnd
        QColor("#A371F7"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::crispDaylight() {
    ThemePalette p;
    p.name = QStringLiteral("Crisp Daylight");
    p.is_dark = false;

    p.window_bg = QColor("#FFFFFF");
    p.panel_bg = QColor("#F6F8FA");
    p.elevated_bg = QColor("#FFFFFF");
    p.input_bg = QColor("#FFFFFF");
    p.hover_bg = QColor("#EAEFF4");
    p.border = QColor("#D0D7DE");
    p.border_strong = QColor("#AFB8C1");

    p.text_primary = QColor("#1F2328");
    p.text_secondary = QColor("#59636E");
    p.text_muted = QColor("#6E7781");

    p.accent = QColor("#0969DA");
    p.accent_hover = QColor("#0550AE");
    p.selection_bg = QColor("#DDF4FF");
    p.badge_bg = QColor("#EFF2F5");
    p.reader_infobox_bg = QColor("#F6F8FA");
    p.reader_code_bg = QColor("#EFF2F5");
    p.reader_redlink = QColor("#CF222E");

    p.canvas_bg = QColor("#F8F9FB");
    p.node_default = QColor("#656D76");
    p.node_selected = QColor("#1F2328");
    p.node_hover = QColor("#0969DA");
    p.edge_outgoing = QColor("#0969DA");
    p.edge_incoming = QColor("#1A7F37");
    p.edge_mutual = QColor("#9A6700");
    p.edge_path = QColor("#CF222E");
    p.edge_race = QColor("#0E7C86");

    p.category_colors = {{
        QColor("#6E7781"),  // Uncategorized
        QColor("#1A7F37"),  // Geography & Places
        QColor("#0969DA"),  // People & Biography
        QColor("#0E7C86"),  // Science & Nature
        QColor("#9A6700"),  // History
        QColor("#8250DF"),  // Arts & Literature
        QColor("#BF3989"),  // Music
        QColor("#BC4C00"),  // Sports & Games
        QColor("#CF222E"),  // Society & Politics
        QColor("#0550AE"),  // Technology & Computing
        QColor("#116329"),  // Mathematics & Logic
        QColor("#7D4E00"),  // Philosophy & Religion
        QColor("#5B4BBD"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#0969DA"),  // Normal
        QColor("#9A6700"),  // Orphan
        QColor("#CF222E"),  // DeadEnd
        QColor("#6E7781"),  // DeadEndOrphan
        QColor("#8250DF"),  // OrphanGroup
        QColor("#BC4C00"),  // DisguisedDeadEnd
        QColor("#6639BA"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::midnightSlate() {
    ThemePalette p;
    p.name = QStringLiteral("Midnight Slate");
    p.is_dark = true;

    p.window_bg = QColor("#1A1B26");
    p.panel_bg = QColor("#16161E");
    p.elevated_bg = QColor("#24283B");
    p.input_bg = QColor("#16161E");
    p.hover_bg = QColor("#292E42");
    p.border = QColor("#292E42");
    p.border_strong = QColor("#3B4261");

    p.text_primary = QColor("#C0CAF5");
    p.text_secondary = QColor("#7982A9");
    p.text_muted = QColor("#565F89");

    p.accent = QColor("#7AA2F7");
    p.accent_hover = QColor("#89B4FA");
    p.selection_bg = QColor("#283457");
    p.badge_bg = QColor("#24283B");
    p.reader_infobox_bg = QColor("#16161E");
    p.reader_code_bg = QColor("#1F2335");
    p.reader_redlink = QColor("#F7768E");

    p.canvas_bg = QColor("#11121A");
    p.node_default = QColor("#7982A9");
    p.node_selected = QColor("#ECEFF4");
    p.node_hover = QColor("#7DCFFF");
    p.edge_outgoing = QColor("#7AA2F7");
    p.edge_incoming = QColor("#73DACA");
    p.edge_mutual = QColor("#E0AF68");
    p.edge_path = QColor("#F7768E");
    p.edge_race = QColor("#2AC3DE");

    p.category_colors = {{
        QColor("#565F89"),  // Uncategorized
        QColor("#9ECE6A"),  // Geography & Places
        QColor("#7AA2F7"),  // People & Biography
        QColor("#73DACA"),  // Science & Nature
        QColor("#E0AF68"),  // History
        QColor("#BB9AF7"),  // Arts & Literature
        QColor("#F7768E"),  // Music
        QColor("#FF9E64"),  // Sports & Games
        QColor("#DB4B4B"),  // Society & Politics
        QColor("#7DCFFF"),  // Technology & Computing
        QColor("#2AC3DE"),  // Mathematics & Logic
        QColor("#FFC777"),  // Philosophy & Religion
        QColor("#9D7CD8"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#7AA2F7"),  // Normal
        QColor("#E0AF68"),  // Orphan
        QColor("#F7768E"),  // DeadEnd
        QColor("#565F89"),  // DeadEndOrphan
        QColor("#BB9AF7"),  // OrphanGroup
        QColor("#FF9E64"),  // DisguisedDeadEnd
        QColor("#9D7CD8"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::nordPolar() {
    ThemePalette p;
    p.name = QStringLiteral("Nord Polar");
    p.is_dark = true;

    p.window_bg = QColor("#2E3440");
    p.panel_bg = QColor("#242933");
    p.elevated_bg = QColor("#3B4252");
    p.input_bg = QColor("#242933");
    p.hover_bg = QColor("#3B4252");
    p.border = QColor("#434C5E");
    p.border_strong = QColor("#4C566A");

    p.text_primary = QColor("#ECEFF4");
    p.text_secondary = QColor("#D8DEE9");
    p.text_muted = QColor("#7B88A1");

    p.accent = QColor("#88C0D0");
    p.accent_hover = QColor("#8FBCBB");
    p.selection_bg = QColor("#3B4D63");
    p.badge_bg = QColor("#3B4252");
    p.reader_infobox_bg = QColor("#242933");
    p.reader_code_bg = QColor("#292E39");
    p.reader_redlink = QColor("#BF616A");

    p.canvas_bg = QColor("#1E222A");
    p.node_default = QColor("#8895AA");
    p.node_selected = QColor("#ECEFF4");
    p.node_hover = QColor("#8FBCBB");
    p.edge_outgoing = QColor("#88C0D0");
    p.edge_incoming = QColor("#A3BE8C");
    p.edge_mutual = QColor("#EBCB8B");
    p.edge_path = QColor("#BF616A");
    p.edge_race = QColor("#81A1C1");

    p.category_colors = {{
        QColor("#6C7A94"),  // Uncategorized
        QColor("#A3BE8C"),  // Geography & Places
        QColor("#88C0D0"),  // People & Biography
        QColor("#8FBCBB"),  // Science & Nature
        QColor("#EBCB8B"),  // History
        QColor("#B48EAD"),  // Arts & Literature
        QColor("#D0879F"),  // Music
        QColor("#D08770"),  // Sports & Games
        QColor("#BF616A"),  // Society & Politics
        QColor("#81A1C1"),  // Technology & Computing
        QColor("#7CA998"),  // Mathematics & Logic
        QColor("#DFB87A"),  // Philosophy & Religion
        QColor("#9E8FB2"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#88C0D0"),  // Normal
        QColor("#EBCB8B"),  // Orphan
        QColor("#BF616A"),  // DeadEnd
        QColor("#6C7A94"),  // DeadEndOrphan
        QColor("#B48EAD"),  // OrphanGroup
        QColor("#D08770"),  // DisguisedDeadEnd
        QColor("#81A1C1"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::gruvboxEspresso() {
    ThemePalette p;
    p.name = QStringLiteral("Gruvbox Espresso");
    p.is_dark = true;

    p.window_bg = QColor("#1D2021");
    p.panel_bg = QColor("#282828");
    p.elevated_bg = QColor("#32302F");
    p.input_bg = QColor("#1D2021");
    p.hover_bg = QColor("#3C3836");
    p.border = QColor("#3C3836");
    p.border_strong = QColor("#504945");

    p.text_primary = QColor("#EBDBB2");
    p.text_secondary = QColor("#BDAE93");
    p.text_muted = QColor("#928374");

    p.accent = QColor("#83A598");
    p.accent_hover = QColor("#8EC07C");
    p.selection_bg = QColor("#3C4C47");
    p.badge_bg = QColor("#32302F");
    p.reader_infobox_bg = QColor("#282828");
    p.reader_code_bg = QColor("#242424");
    p.reader_redlink = QColor("#FB4934");

    p.canvas_bg = QColor("#141617");
    p.node_default = QColor("#928374");
    p.node_selected = QColor("#FBF1C7");
    p.node_hover = QColor("#8EC07C");
    p.edge_outgoing = QColor("#83A598");
    p.edge_incoming = QColor("#B8BB26");
    p.edge_mutual = QColor("#FABD2F");
    p.edge_path = QColor("#FB4934");
    p.edge_race = QColor("#8EC07C");

    p.category_colors = {{
        QColor("#928374"),  // Uncategorized
        QColor("#B8BB26"),  // Geography & Places
        QColor("#83A598"),  // People & Biography
        QColor("#8EC07C"),  // Science & Nature
        QColor("#FABD2F"),  // History
        QColor("#D3869B"),  // Arts & Literature
        QColor("#E394B1"),  // Music
        QColor("#FE8019"),  // Sports & Games
        QColor("#FB4934"),  // Society & Politics
        QColor("#7FA2AC"),  // Technology & Computing
        QColor("#98971A"),  // Mathematics & Logic
        QColor("#D79921"),  // Philosophy & Religion
        QColor("#B16286"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#83A598"),  // Normal
        QColor("#FABD2F"),  // Orphan
        QColor("#FB4934"),  // DeadEnd
        QColor("#928374"),  // DeadEndOrphan
        QColor("#D3869B"),  // OrphanGroup
        QColor("#FE8019"),  // DisguisedDeadEnd
        QColor("#B16286"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::monokaiCarbon() {
    ThemePalette p;
    p.name = QStringLiteral("Monokai Carbon");
    p.is_dark = true;

    p.window_bg = QColor("#1E1F1C");
    p.panel_bg = QColor("#272822");
    p.elevated_bg = QColor("#33342C");
    p.input_bg = QColor("#1E1F1C");
    p.hover_bg = QColor("#3E3D32");
    p.border = QColor("#3E3D32");
    p.border_strong = QColor("#575648");

    p.text_primary = QColor("#F8F8F2");
    p.text_secondary = QColor("#A6A596");
    p.text_muted = QColor("#75715E");

    p.accent = QColor("#66D9EF");
    p.accent_hover = QColor("#82E3F5");
    p.selection_bg = QColor("#2B4852");
    p.badge_bg = QColor("#33342C");
    p.reader_infobox_bg = QColor("#272822");
    p.reader_code_bg = QColor("#22231E");
    p.reader_redlink = QColor("#F92672");

    p.canvas_bg = QColor("#161714");
    p.node_default = QColor("#8A8879");
    p.node_selected = QColor("#F8F8F2");
    p.node_hover = QColor("#66D9EF");
    p.edge_outgoing = QColor("#66D9EF");
    p.edge_incoming = QColor("#A6E22E");
    p.edge_mutual = QColor("#E6DB74");
    p.edge_path = QColor("#F92672");
    p.edge_race = QColor("#AE81FF");

    p.category_colors = {{
        QColor("#75715E"),  // Uncategorized
        QColor("#A6E22E"),  // Geography & Places
        QColor("#66D9EF"),  // People & Biography
        QColor("#5AD4B4"),  // Science & Nature
        QColor("#E6DB74"),  // History
        QColor("#AE81FF"),  // Arts & Literature
        QColor("#F92672"),  // Music
        QColor("#FD971F"),  // Sports & Games
        QColor("#FF6188"),  // Society & Politics
        QColor("#78DCE8"),  // Technology & Computing
        QColor("#A9DC76"),  // Mathematics & Logic
        QColor("#FFD866"),  // Philosophy & Religion
        QColor("#AB9DF2"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#66D9EF"),  // Normal
        QColor("#E6DB74"),  // Orphan
        QColor("#F92672"),  // DeadEnd
        QColor("#75715E"),  // DeadEndOrphan
        QColor("#AE81FF"),  // OrphanGroup
        QColor("#FD971F"),  // DisguisedDeadEnd
        QColor("#AB9DF2"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::solarizedPaper() {
    ThemePalette p;
    p.name = QStringLiteral("Solarized Paper");
    p.is_dark = false;

    p.window_bg = QColor("#FDF6E3");
    p.panel_bg = QColor("#EEE8D5");
    p.elevated_bg = QColor("#F5EFDC");
    p.input_bg = QColor("#FDF6E3");
    p.hover_bg = QColor("#E5DEC9");
    p.border = QColor("#D3CBB8");
    p.border_strong = QColor("#B5AE99");

    p.text_primary = QColor("#073642");
    p.text_secondary = QColor("#586E75");
    p.text_muted = QColor("#657B83");

    p.accent = QColor("#268BD2");
    p.accent_hover = QColor("#1D70AB");
    p.selection_bg = QColor("#D4E4ED");
    p.badge_bg = QColor("#E6DFCB");
    p.reader_infobox_bg = QColor("#EEE8D5");
    p.reader_code_bg = QColor("#EAE3CF");
    p.reader_redlink = QColor("#DC322F");

    p.canvas_bg = QColor("#F7F0DC");
    p.node_default = QColor("#657B83");
    p.node_selected = QColor("#002B36");
    p.node_hover = QColor("#268BD2");
    p.edge_outgoing = QColor("#268BD2");
    p.edge_incoming = QColor("#859900");
    p.edge_mutual = QColor("#B58900");
    p.edge_path = QColor("#DC322F");
    p.edge_race = QColor("#2AA198");

    p.category_colors = {{
        QColor("#839496"),  // Uncategorized
        QColor("#859900"),  // Geography & Places
        QColor("#268BD2"),  // People & Biography
        QColor("#2AA198"),  // Science & Nature
        QColor("#B58900"),  // History
        QColor("#6C71C4"),  // Arts & Literature
        QColor("#D33682"),  // Music
        QColor("#CB4B16"),  // Sports & Games
        QColor("#DC322F"),  // Society & Politics
        QColor("#1D70AB"),  // Technology & Computing
        QColor("#5E7A00"),  // Mathematics & Logic
        QColor("#996E00"),  // Philosophy & Religion
        QColor("#8F51A8"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#268BD2"),  // Normal
        QColor("#B58900"),  // Orphan
        QColor("#DC322F"),  // DeadEnd
        QColor("#839496"),  // DeadEndOrphan
        QColor("#6C71C4"),  // OrphanGroup
        QColor("#CB4B16"),  // DisguisedDeadEnd
        QColor("#D33682"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::arcticMist() {
    ThemePalette p;
    p.name = QStringLiteral("Arctic Mist");
    p.is_dark = false;

    p.window_bg = QColor("#F0F4F8");
    p.panel_bg = QColor("#E6EDF5");
    p.elevated_bg = QColor("#FFFFFF");
    p.input_bg = QColor("#FFFFFF");
    p.hover_bg = QColor("#DCE5F0");
    p.border = QColor("#CBD5E1");
    p.border_strong = QColor("#94A3B8");

    p.text_primary = QColor("#1A202C");
    p.text_secondary = QColor("#4A5568");
    p.text_muted = QColor("#64748B");

    p.accent = QColor("#2B6CB0");
    p.accent_hover = QColor("#2C5282");
    p.selection_bg = QColor("#D5E4F7");
    p.badge_bg = QColor("#E2E8F0");
    p.reader_infobox_bg = QColor("#E6EDF5");
    p.reader_code_bg = QColor("#E2E8F0");
    p.reader_redlink = QColor("#C53030");

    p.canvas_bg = QColor("#F7FAFD");
    p.node_default = QColor("#64748B");
    p.node_selected = QColor("#1A202C");
    p.node_hover = QColor("#2B6CB0");
    p.edge_outgoing = QColor("#2B6CB0");
    p.edge_incoming = QColor("#2F855A");
    p.edge_mutual = QColor("#B7791F");
    p.edge_path = QColor("#C53030");
    p.edge_race = QColor("#2C7A7B");

    p.category_colors = {{
        QColor("#64748B"),  // Uncategorized
        QColor("#2F855A"),  // Geography & Places
        QColor("#2B6CB0"),  // People & Biography
        QColor("#2C7A7B"),  // Science & Nature
        QColor("#B7791F"),  // History
        QColor("#6B46C1"),  // Arts & Literature
        QColor("#B83280"),  // Music
        QColor("#C05621"),  // Sports & Games
        QColor("#C53030"),  // Society & Politics
        QColor("#2C5282"),  // Technology & Computing
        QColor("#276749"),  // Mathematics & Logic
        QColor("#975A16"),  // Philosophy & Religion
        QColor("#553C9A"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#2B6CB0"),  // Normal
        QColor("#B7791F"),  // Orphan
        QColor("#C53030"),  // DeadEnd
        QColor("#64748B"),  // DeadEndOrphan
        QColor("#6B46C1"),  // OrphanGroup
        QColor("#C05621"),  // DisguisedDeadEnd
        QColor("#B83280"),  // DisguisedDeadEndOrphan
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
    }
    return obsidianDark();
}

std::array<ThemePalette, 8> ThemePalette::builtInThemes() {
    return {
        obsidianDark(),
        crispDaylight(),
        midnightSlate(),
        nordPolar(),
        gruvboxEspresso(),
        monokaiCarbon(),
        solarizedPaper(),
        arcticMist(),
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

QString ThemePalette::buildApplicationQss(const QString& ui_font_family,
                                          const QString& mono_font_family) const {
    // Choose readable foreground color over solid accent buttons based on theme polarity.
    const QColor accent_fg = is_dark ? window_bg : elevated_bg;

    const std::array<TemplateToken, 20> tokens = {{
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

    const std::array<TemplateToken, 16> tokens = {{
        {"prose_font", sanitizeCssFontFamily(prose_font_family)},
        {"mono_font", sanitizeCssFontFamily(mono_font_family)},
        {"body_font_px", std::format("{:.1f}px", 13.5 * scale)},
        {"infobox_font_px", std::format("{:.1f}px", 12.0 * scale)},
        {"wikitable_font_px", std::format("{:.1f}px", 12.5 * scale)},
        {"window_bg", formatHexColor(window_bg)},
        {"panel_bg", formatHexColor(panel_bg)},
        {"elevated_bg", formatHexColor(elevated_bg)},
        {"border", formatHexColor(border)},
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
