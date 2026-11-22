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
    padding: 4px 8px;
}

QToolBar::separator {
    background-color: {{border}};
    width: 1px;
    margin: 4px 4px;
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
    padding: 5px 12px;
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

QComboBox {
    background-color: {{input_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 4px 24px 4px 8px;
}

QComboBox:hover {
    border: 1px solid {{border_strong}};
}

QComboBox:focus {
    border: 1px solid {{accent}};
}

QComboBox::drop-down {
    subcontrol-origin: padding;
    subcontrol-position: top right;
    width: 20px;
    border-left: 1px solid {{border}};
    background-color: {{panel_bg}};
    border-top-right-radius: 5px;
    border-bottom-right-radius: 5px;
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
    padding: 5px 8px;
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
    padding: 4px 6px;
}

QTreeView::item:hover {
    background-color: {{hover_bg}};
}

QTreeView::item:selected {
    background-color: {{selection_bg}};
    color: {{text_primary}};
}

QHeaderView::section {
    background-color: {{elevated_bg}};
    color: {{text_secondary}};
    border: none;
    border-bottom: 1px solid {{border}};
    border-right: 1px solid {{border}};
    padding: 4px 8px;
    font-weight: 600;
}

QTextBrowser {
    background-color: {{window_bg}};
    color: {{text_primary}};
    border: 1px solid {{border}};
    border-radius: 5px;
    padding: 8px;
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
    font-size: 15px;
    line-height: 1.62;
    color: {{text_primary}};
    background-color: {{window_bg}};
    margin: 18px 24px;
}

h1, h2, h3, h4 {
    font-family: "{{prose_font}}", "Segoe UI", sans-serif;
    color: {{text_primary}};
    font-weight: 600;
    margin-top: 1.25em;
    margin-bottom: 0.45em;
}

h1 {
    font-size: 1.75em;
    border-bottom: 1px solid {{border}};
    padding-bottom: 0.25em;
    margin-top: 0.2em;
}

h2 {
    font-size: 1.35em;
    border-bottom: 1px solid {{border}};
    padding-bottom: 0.2em;
}

h3 {
    font-size: 1.15em;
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
    color: {{reader_redlink}};
}

table.infobox {
    background-color: {{reader_infobox_bg}};
    border: 1px solid {{border}};
    border-collapse: collapse;
    margin: 6px 0px 14px 18px;
    padding: 6px;
    font-size: 13px;
    width: 270px;
}

table.infobox th,
table.infobox td {
    border: 1px solid {{border}};
    padding: 5px 8px;
    vertical-align: top;
    text-align: left;
}

table.infobox th {
    background-color: {{elevated_bg}};
    color: {{text_primary}};
    font-weight: 600;
}

table.wikitable {
    background-color: {{panel_bg}};
    border: 1px solid {{border}};
    border-collapse: collapse;
    margin: 12px 0px;
    font-size: 13.5px;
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

ThemePalette ThemePalette::coolArctic() {
    ThemePalette p;
    p.name = QStringLiteral("Cool Arctic");
    p.is_dark = false;

    p.window_bg = QColor("#ECEFF4");
    p.panel_bg = QColor("#E5E9F0");
    p.elevated_bg = QColor("#F4F6FA");
    p.input_bg = QColor("#F8FAFC");
    p.hover_bg = QColor("#D8DEE9");
    p.border = QColor("#CBD2DF");
    p.border_strong = QColor("#AEB8C8");

    p.text_primary = QColor("#2E3440");
    p.text_secondary = QColor("#4C566A");
    p.text_muted = QColor("#616E88");

    p.accent = QColor("#5E81AC");
    p.accent_hover = QColor("#4C6E96");
    p.selection_bg = QColor("#D5E0EE");
    p.badge_bg = QColor("#DCE2EC");
    p.reader_infobox_bg = QColor("#E5E9F0");
    p.reader_code_bg = QColor("#DFE5EE");
    p.reader_redlink = QColor("#BF616A");

    p.canvas_bg = QColor("#F3F5F9");
    p.node_default = QColor("#6A768C");
    p.node_selected = QColor("#2E3440");
    p.node_hover = QColor("#5E81AC");
    p.edge_outgoing = QColor("#5E81AC");
    p.edge_incoming = QColor("#4F8A6E");
    p.edge_mutual = QColor("#B8860B");
    p.edge_path = QColor("#BF616A");
    p.edge_race = QColor("#0D7680");

    p.category_colors = {{
        QColor("#6C7689"),  // Uncategorized
        QColor("#4F8A6E"),  // Geography & Places
        QColor("#5E81AC"),  // People & Biography
        QColor("#0D7680"),  // Science & Nature
        QColor("#B8860B"),  // History
        QColor("#8F6A9A"),  // Arts & Literature
        QColor("#AD5C7C"),  // Music
        QColor("#B56845"),  // Sports & Games
        QColor("#BF616A"),  // Society & Politics
        QColor("#43668E"),  // Technology & Computing
        QColor("#3F7659"),  // Mathematics & Logic
        QColor("#9E7324"),  // Philosophy & Religion
        QColor("#6C6E9E"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#5E81AC"),  // Normal
        QColor("#B8860B"),  // Orphan
        QColor("#BF616A"),  // DeadEnd
        QColor("#6C7689"),  // DeadEndOrphan
        QColor("#8F6A9A"),  // OrphanGroup
        QColor("#B56845"),  // DisguisedDeadEnd
        QColor("#78588A"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::warmAlabaster() {
    ThemePalette p;
    p.name = QStringLiteral("Warm Alabaster");
    p.is_dark = false;

    p.window_bg = QColor("#FAF4ED");
    p.panel_bg = QColor("#FFFDF9");
    p.elevated_bg = QColor("#FFFBF5");
    p.input_bg = QColor("#FFFFFF");
    p.hover_bg = QColor("#F0E8DF");
    p.border = QColor("#DFD5CA");
    p.border_strong = QColor("#C7BBB0");

    p.text_primary = QColor("#575279");
    p.text_secondary = QColor("#797593");
    p.text_muted = QColor("#908CA8");

    p.accent = QColor("#286983");
    p.accent_hover = QColor("#1D5267");
    p.selection_bg = QColor("#E5ECEF");
    p.badge_bg = QColor("#EFE7DE");
    p.reader_infobox_bg = QColor("#F6EFE7");
    p.reader_code_bg = QColor("#EFE8DF");
    p.reader_redlink = QColor("#B4637A");

    p.canvas_bg = QColor("#F4EDE8");
    p.node_default = QColor("#7E7996");
    p.node_selected = QColor("#413D5C");
    p.node_hover = QColor("#286983");
    p.edge_outgoing = QColor("#286983");
    p.edge_incoming = QColor("#56949F");
    p.edge_mutual = QColor("#EA9D34");
    p.edge_path = QColor("#B4637A");
    p.edge_race = QColor("#907AA9");

    p.category_colors = {{
        QColor("#847F9B"),  // Uncategorized
        QColor("#4B858F"),  // Geography & Places
        QColor("#286983"),  // People & Biography
        QColor("#3D7A6E"),  // Science & Nature
        QColor("#C67F1E"),  // History
        QColor("#907AA9"),  // Arts & Literature
        QColor("#B4637A"),  // Music
        QColor("#C46A4D"),  // Sports & Games
        QColor("#A94862"),  // Society & Politics
        QColor("#345F80"),  // Technology & Computing
        QColor("#3F7054"),  // Mathematics & Logic
        QColor("#AA6F2A"),  // Philosophy & Religion
        QColor("#7B6698"),  // Culture & Everyday Life
    }};

    p.structural_colors = {{
        QColor("#286983"),  // Normal
        QColor("#C67F1E"),  // Orphan
        QColor("#B4637A"),  // DeadEnd
        QColor("#847F9B"),  // DeadEndOrphan
        QColor("#907AA9"),  // OrphanGroup
        QColor("#C46A4D"),  // DisguisedDeadEnd
        QColor("#785E8F"),  // DisguisedDeadEndOrphan
    }};

    return p;
}

ThemePalette ThemePalette::fromBuiltIn(BuiltInTheme id) {
    switch (id) {
        case BuiltInTheme::ObsidianDark:
            return obsidianDark();
        case BuiltInTheme::CrispDaylight:
            return crispDaylight();
        case BuiltInTheme::CoolArctic:
            return coolArctic();
        case BuiltInTheme::WarmAlabaster:
            return warmAlabaster();
    }
    return obsidianDark();
}

std::array<ThemePalette, 4> ThemePalette::builtInThemes() {
    return {obsidianDark(), crispDaylight(), coolArctic(), warmAlabaster()};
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
                                     const QString& mono_font_family) const {
    const std::array<TemplateToken, 13> tokens = {{
        {"prose_font", sanitizeCssFontFamily(prose_font_family)},
        {"mono_font", sanitizeCssFontFamily(mono_font_family)},
        {"window_bg", formatHexColor(window_bg)},
        {"panel_bg", formatHexColor(panel_bg)},
        {"elevated_bg", formatHexColor(elevated_bg)},
        {"border", formatHexColor(border)},
        {"text_primary", formatHexColor(text_primary)},
        {"text_secondary", formatHexColor(text_secondary)},
        {"accent", formatHexColor(accent)},
        {"accent_hover", formatHexColor(accent_hover)},
        {"reader_infobox_bg", formatHexColor(reader_infobox_bg)},
        {"reader_code_bg", formatHexColor(reader_code_bg)},
        {"reader_redlink", formatHexColor(reader_redlink)},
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
