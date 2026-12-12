#include "ui/reader/article_reader.hpp"

#include "core/csr_graph.hpp"
#include "ui/format_utils.hpp"
#include "ui/theme/icon_loader.hpp"

#include <nlohmann/json.hpp>

#include <QAbstractItemView>
#include <QAbstractListModel>
#include <QAction>
#include <QApplication>
#include <QButtonGroup>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLayout>
#include <QLayoutItem>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMenu>
#include <QModelIndex>
#include <QPainter>
#include <QPushButton>
#include <QRect>
#include <QRegularExpression>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QStringList>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTextBrowser>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QVariant>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::ui::reader {

namespace {

constexpr int kMinZoomPercent = 70;
constexpr int kMaxZoomPercent = 180;
constexpr int kZoomStepPercent = 10;
constexpr int kToolbarIconPx = 15;
constexpr int kSecondaryTextRole = Qt::UserRole + 1;

[[nodiscard]] QString toQString(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] bool isAllAsciiDigits(const QString& text) noexcept {
    if (text.isEmpty()) {
        return false;
    }
    for (const QChar ch : text) {
        if (ch < QLatin1Char('0') || ch > QLatin1Char('9')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::uint32_t> parseDocIdFromUrl(const QUrl& url) {
    if (url.scheme().compare(QStringLiteral("doc"), Qt::CaseInsensitive) != 0) {
        return std::nullopt;
    }

    QString candidate = url.host().trimmed();
    if (candidate.isEmpty() ||
        candidate.compare(QStringLiteral("id"), Qt::CaseInsensitive) == 0) {
        candidate = url.path().trimmed();
        while (candidate.startsWith(QLatin1Char('/'))) {
            candidate.remove(0, 1);
        }
        if (candidate.startsWith(QStringLiteral("id/"), Qt::CaseInsensitive)) {
            candidate.remove(0, 3);
        }
    }

    if (candidate.isEmpty()) {
        return std::nullopt;
    }

    if (isAllAsciiDigits(candidate)) {
        bool ok = false;
        const quint32 raw_id = candidate.toUInt(&ok, 10);
        return ok ? std::optional<std::uint32_t>{static_cast<std::uint32_t>(raw_id)}
                  : std::nullopt;
    }

    // Qt's QUrl normalizes numeric hosts like "doc://1050" to an IPv4 dotted quad ("0.0.4.26").
    const QStringList parts = candidate.split(QLatin1Char('.'), Qt::KeepEmptyParts);
    if (parts.size() != 4) {
        return std::nullopt;
    }

    std::array<std::uint32_t, 4> octets{};
    for (qsizetype i = 0; i < 4; ++i) {
        const QString& part = parts[i];
        if (!isAllAsciiDigits(part)) {
            return std::nullopt;
        }
        bool ok = false;
        const quint32 octet = part.toUInt(&ok, 10);
        if (!ok || octet > 255u) {
            return std::nullopt;
        }
        octets[static_cast<std::size_t>(i)] = static_cast<std::uint32_t>(octet);
    }

    return (octets[0] << 24u) | (octets[1] << 16u) | (octets[2] << 8u) | octets[3];
}

[[nodiscard]] std::string readJsonString(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return {};
}

[[nodiscard]] int readJsonInt(const nlohmann::json& obj, const char* key, int fallback) noexcept {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_number_integer()) {
        return it->get<int>();
    }
    return fallback;
}

[[nodiscard]] QString wrapReaderHtml(
    const theme::ThemePalette& palette,
    const theme::BundledFonts& fonts,
    const QString& body_html,
    int zoom_percent) {
    const QString css =
        palette.buildReaderCss(fonts.sans_family, fonts.mono_family, zoom_percent);
    return QStringLiteral("<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>") +
           css + QStringLiteral("</style></head><body>") + body_html +
           QStringLiteral("</body></html>");
}

// ---------------------------------------------------------------------------
// Infobox Sanitization & Lead-First Collapsible Disclosure
// ---------------------------------------------------------------------------

[[nodiscard]] QString decodeCommonEntities(QString text) {
    static const QRegularExpression re_unterm_quot(
        QStringLiteral("&quot(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_amp(
        QStringLiteral("&amp(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_lt(
        QStringLiteral("&lt(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_gt(
        QStringLiteral("&gt(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_nbsp(
        QStringLiteral("&nbsp(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);

    text.replace(re_unterm_quot, QStringLiteral("\""));
    text.replace(re_unterm_amp, QStringLiteral("&"));
    text.replace(re_unterm_lt, QStringLiteral("<"));
    text.replace(re_unterm_gt, QStringLiteral(">"));
    text.replace(re_unterm_nbsp, QStringLiteral(" "));

    text.replace(QStringLiteral("&quot;"), QStringLiteral("\""), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&apos;"), QStringLiteral("'"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&#39;"), QStringLiteral("'"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&#x27;"), QStringLiteral("'"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&nbsp;"), QStringLiteral(" "), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&lt;"), QStringLiteral("<"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&gt;"), QStringLiteral(">"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&amp;"), QStringLiteral("&"), Qt::CaseInsensitive);
    return text;
}

[[nodiscard]] QString stripHtmlTagsToPlainText(QString html) {
    static const QRegularExpression re_tag(QStringLiteral("<[^>]*>"));
    static const QRegularExpression re_ws(QStringLiteral("\\s+"));
    html.replace(QStringLiteral("<br/>"), QStringLiteral(" "), Qt::CaseInsensitive);
    html.replace(QStringLiteral("<br />"), QStringLiteral(" "), Qt::CaseInsensitive);
    html.replace(QStringLiteral("<br>"), QStringLiteral(" "), Qt::CaseInsensitive);
    html.remove(re_tag);
    html = decodeCommonEntities(std::move(html));
    html.replace(re_ws, QStringLiteral(" "));
    return html.trimmed();
}

[[nodiscard]] QString stripFragmentsOutsideTags(const QString& html) {
    static const QRegularExpression re_frag(
        QStringLiteral("(?<=[^\\s&])#[A-Za-z][A-Za-z0-9_.:-]*"));
    QString out;
    out.reserve(html.size());

    qsizetype pos = 0;
    while (pos < html.size()) {
        const qsizetype lt = html.indexOf(QLatin1Char('<'), pos);
        if (lt < 0) {
            QString segment = html.mid(pos);
            segment.remove(re_frag);
            out.append(segment);
            break;
        }
        if (lt > pos) {
            QString segment = html.mid(pos, lt - pos);
            segment.remove(re_frag);
            out.append(segment);
        }
        const qsizetype gt = html.indexOf(QLatin1Char('>'), lt);
        if (gt < 0) {
            out.append(html.mid(lt));
            break;
        }
        out.append(html.mid(lt, gt - lt + 1));
        pos = gt + 1;
    }
    return out;
}

[[nodiscard]] QString cleanInfoboxCellHtml(QString cell_html) {
    static const QRegularExpression re_escaped_block_tags(
        QStringLiteral("&lt;/?(?:div|span|font|center)\\b[^<>]*?(?:&gt;?|(?=$|\\s|&lt;))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_raw_div(
        QStringLiteral("</?div\\b[^>]*>"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_raw_span(
        QStringLiteral("</?span\\b[^>]*>"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_quot(
        QStringLiteral("&quot(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_amp(
        QStringLiteral("&amp(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_nbsp(
        QStringLiteral("&nbsp(?![A-Za-z0-9#;])"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_gt_edge(
        QStringLiteral("(?:^|\\s)&gt(?![A-Za-z0-9#;])|\\s*&gt(?![A-Za-z0-9#;])$"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_unterm_lt_edge(
        QStringLiteral("(?:^|\\s)&lt(?![A-Za-z0-9#;])|\\s*&lt(?![A-Za-z0-9#;])$"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_multi_br(
        QStringLiteral("(?:<br\\s*/?>\\s*){2,}"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_edge_br(
        QStringLiteral("^(?:<br\\s*/?>|\\s|,)+|(?:<br\\s*/?>|\\s|,)+$"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression re_multi_space(QStringLiteral("[ \\t\\r\\n]+"));

    cell_html.remove(re_escaped_block_tags);
    cell_html.replace(re_raw_div, QStringLiteral(" "));
    cell_html.remove(re_raw_span);

    cell_html.replace(re_unterm_quot, QStringLiteral("&quot;"));
    cell_html.replace(re_unterm_amp, QStringLiteral("&amp;"));
    cell_html.replace(re_unterm_nbsp, QStringLiteral(" "));
    cell_html.remove(re_unterm_gt_edge);
    cell_html.remove(re_unterm_lt_edge);

    cell_html = stripFragmentsOutsideTags(cell_html);
    cell_html.replace(re_multi_space, QStringLiteral(" "));
    cell_html.replace(re_multi_br, QStringLiteral("<br/>"));
    cell_html.remove(re_edge_br);
    return cell_html.trimmed();
}

[[nodiscard]] bool isNoiseInfoboxKey(const QString& key_plain) {
    QString norm = key_plain.toLower();
    norm.replace(QLatin1Char('_'), QLatin1Char(' '));
    static const QRegularExpression re_ws(QStringLiteral("\\s+"));
    norm.replace(re_ws, QStringLiteral(" "));
    norm = norm.trimmed();
    if (norm.isEmpty()) {
        return true;
    }

    static const std::array<QString, 27> kExactNoiseKeys = {{
        QStringLiteral("ex image"),
        QStringLiteral("ex image cap"),
        QStringLiteral("image"),
        QStringLiteral("image cap"),
        QStringLiteral("image caption"),
        QStringLiteral("image size"),
        QStringLiteral("imagesize"),
        QStringLiteral("flag"),
        QStringLiteral("flag alt"),
        QStringLiteral("flag border"),
        QStringLiteral("flag caption"),
        QStringLiteral("flag size"),
        QStringLiteral("map"),
        QStringLiteral("map alt"),
        QStringLiteral("map caption"),
        QStringLiteral("map size"),
        QStringLiteral("pushpin map"),
        QStringLiteral("pushpin map caption"),
        QStringLiteral("pushpin label position"),
        QStringLiteral("symbol type article"),
        QStringLiteral("city type"),
        QStringLiteral("logo"),
        QStringLiteral("logo caption"),
        QStringLiteral("alt"),
        QStringLiteral("caption"),
        QStringLiteral("embed"),
        QStringLiteral("module"),
    }};

    for (const QString& k : kExactNoiseKeys) {
        if (norm == k) {
            return true;
        }
    }

    return norm.startsWith(QStringLiteral("ex image")) ||
           norm.startsWith(QStringLiteral("image ")) ||
           norm.startsWith(QStringLiteral("map ")) ||
           norm.startsWith(QStringLiteral("pushpin ")) ||
           norm.startsWith(QStringLiteral("flag ")) ||
           norm.endsWith(QStringLiteral(" style")) ||
           norm.endsWith(QStringLiteral(" image")) ||
           norm.endsWith(QStringLiteral(" image cap")) ||
           norm.endsWith(QStringLiteral(" image caption")) ||
           norm.endsWith(QStringLiteral(" image size"));
}

[[nodiscard]] bool isNoiseInfoboxValue(const QString& val_plain) {
    if (val_plain.isEmpty()) {
        return true;
    }
    const QString lower = val_plain.trimmed().toLower();
    if (lower.startsWith(QStringLiteral("file:")) ||
        lower.startsWith(QStringLiteral("image:"))) {
        return true;
    }
    static const std::array<QString, 11> kMediaExts = {{
        QStringLiteral(".jpg"),
        QStringLiteral(".jpeg"),
        QStringLiteral(".png"),
        QStringLiteral(".svg"),
        QStringLiteral(".gif"),
        QStringLiteral(".webp"),
        QStringLiteral(".tif"),
        QStringLiteral(".tiff"),
        QStringLiteral(".ogg"),
        QStringLiteral(".ogv"),
        QStringLiteral(".webm"),
    }};
    for (const QString& ext : kMediaExts) {
        if (lower.endsWith(ext)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] QString humanizeInfoboxKey(const QString& key_plain) {
    QString norm = key_plain.trimmed();
    norm.replace(QLatin1Char('_'), QLatin1Char(' '));
    static const QRegularExpression re_ws(QStringLiteral("\\s+"));
    norm.replace(re_ws, QStringLiteral(" "));
    norm = norm.trimmed();
    if (norm.isEmpty()) {
        return {};
    }

    static const QRegularExpression re_trailing_digits(QStringLiteral("([A-Za-z])\\d{1,2}$"));
    norm.replace(re_trailing_digits, QStringLiteral("\\1"));
    norm = norm.trimmed();

    const QString lower = norm.toLower();
    struct KeyAlias {
        const char* raw;
        const char* label;
    };
    static constexpr std::array<KeyAlias, 22> kAliases = {{
        {"seat wl", "County seat"},
        {"largest city wl", "Largest city"},
        {"pop", "Population"},
        {"census yr", "Census year"},
        {"area total sq mi", "Total area (sq mi)"},
        {"area total km2", "Total area (sq km)"},
        {"area land sq mi", "Land area (sq mi)"},
        {"area land km2", "Land area (sq km)"},
        {"area water sq mi", "Water area (sq mi)"},
        {"area water km2", "Water area (sq km)"},
        {"density sq mi", "Density (per sq mi)"},
        {"population density sq mi", "Density (per sq mi)"},
        {"density km2", "Density (per sq km)"},
        {"population density km2", "Density (per sq km)"},
        {"gdp nominal", "GDP (nominal)"},
        {"gdp ppp", "GDP (PPP)"},
        {"iso code", "ISO code"},
        {"utc offset", "UTC offset"},
        {"utc offset dst", "UTC offset (DST)"},
        {"cctld", "Internet TLD"},
        {"timezone", "Time zone"},
        {"elevation ft", "Elevation (ft)"},
    }};

    for (const KeyAlias& alias : kAliases) {
        if (lower == QLatin1String(alias.raw)) {
            return QString::fromLatin1(alias.label);
        }
    }

    if (lower.endsWith(QStringLiteral(" wl")) && norm.size() > 3) {
        norm.chop(3);
        norm = norm.trimmed();
    }
    if (!norm.isEmpty()) {
        norm[0] = norm[0].toUpper();
    }
    return norm;
}

[[nodiscard]] std::optional<std::pair<qsizetype, qsizetype>> findFirstInfoboxSpan(
    const QString& html) {
    static const QRegularExpression re_infobox_open(
        QStringLiteral("<table\\b[^>]*\\bclass\\s*=\\s*\"[^\"]*\\binfobox\\b[^\"]*\"[^>]*>"),
        QRegularExpression::CaseInsensitiveOption);

    const QRegularExpressionMatch match = re_infobox_open.match(html);
    if (!match.hasMatch()) {
        return std::nullopt;
    }

    const qsizetype start = match.capturedStart();
    qsizetype cursor = match.capturedEnd();
    int depth = 1;

    static const QRegularExpression re_table_tag(
        QStringLiteral("<(/?)table\\b[^>]*>"), QRegularExpression::CaseInsensitiveOption);

    while (depth > 0 && cursor < html.size()) {
        const QRegularExpressionMatch tag_match = re_table_tag.match(html, cursor);
        if (!tag_match.hasMatch()) {
            return std::nullopt;
        }
        if (tag_match.captured(1).isEmpty()) {
            ++depth;
        } else {
            --depth;
        }
        cursor = tag_match.capturedEnd();
    }

    if (depth != 0) {
        return std::nullopt;
    }
    return std::pair<qsizetype, qsizetype>{start, cursor};
}

[[nodiscard]] QString sanitizeInfoboxRows(
    const QString& infobox_html, int& out_data_row_count) {
    out_data_row_count = 0;

    static const QRegularExpression re_tr(
        QStringLiteral("<tr\\b([^>]*)>(.*?)</tr>"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression re_th(
        QStringLiteral("<th\\b([^>]*)>(.*?)</th>"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression re_td(
        QStringLiteral("<td\\b([^>]*)>(.*?)</td>"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);

    QString cleaned_rows;
    auto it = re_tr.globalMatch(infobox_html);
    while (it.hasNext()) {
        const QRegularExpressionMatch tr_m = it.next();
        const QString tr_attrs = tr_m.captured(1);
        const QString tr_body = tr_m.captured(2);

        const QRegularExpressionMatch th_m = re_th.match(tr_body);
        const QRegularExpressionMatch td_m = re_td.match(tr_body);
        const bool has_th = th_m.hasMatch();
        const bool has_td = td_m.hasMatch();

        if (tr_attrs.contains(QStringLiteral("infobox-header"), Qt::CaseInsensitive) ||
            (has_th && !has_td)) {
            if (!has_th) {
                continue;
            }
            const QString hdr_html = cleanInfoboxCellHtml(th_m.captured(2));
            if (stripHtmlTagsToPlainText(hdr_html).isEmpty()) {
                continue;
            }
            cleaned_rows.append(
                QStringLiteral("<tr class=\"infobox-header\"><th colspan=\"2\">%1</th></tr>")
                    .arg(hdr_html));
            continue;
        }

        if (has_th && has_td) {
            const QString key_plain = stripHtmlTagsToPlainText(th_m.captured(2));
            if (isNoiseInfoboxKey(key_plain)) {
                continue;
            }
            const QString val_html = cleanInfoboxCellHtml(td_m.captured(2));
            const QString val_plain = stripHtmlTagsToPlainText(val_html);
            if (isNoiseInfoboxValue(val_plain)) {
                continue;
            }
            const QString nice_key = humanizeInfoboxKey(key_plain);
            if (nice_key.isEmpty()) {
                continue;
            }
            cleaned_rows.append(
                QStringLiteral("<tr><th>%1</th><td>%2</td></tr>")
                    .arg(nice_key.toHtmlEscaped(), val_html));
            ++out_data_row_count;
            continue;
        }

        if (has_td) {
            const QString val_html = cleanInfoboxCellHtml(td_m.captured(2));
            const QString val_plain = stripHtmlTagsToPlainText(val_html);
            if (isNoiseInfoboxValue(val_plain)) {
                continue;
            }
            cleaned_rows.append(
                QStringLiteral("<tr><td colspan=\"2\">%1</td></tr>").arg(val_html));
            ++out_data_row_count;
        }
    }

    return cleaned_rows;
}

[[nodiscard]] QString prepareArticleHtmlForReader(
    const QString& raw_html, bool infobox_expanded) {
    const auto span = findFirstInfoboxSpan(raw_html);
    if (!span.has_value()) {
        return raw_html;
    }

    const QString infobox_raw = raw_html.mid(span->first, span->second - span->first);
    int data_row_count = 0;
    const QString cleaned_rows = sanitizeInfoboxRows(infobox_raw, data_row_count);
    const QString remaining_html = raw_html.left(span->first) + raw_html.mid(span->second);

    if (data_row_count <= 0) {
        return remaining_html;
    }

    const QString toggle_text =
        infobox_expanded
            ? QStringLiteral("Hide article facts")
            : QStringLiteral("Show article facts (%1)").arg(data_row_count);

    QString disclosure_block = QStringLiteral(
        "<div class=\"infobox-toggle-wrap\">"
        "<a class=\"infobox-toggle\" href=\"action://toggle-infobox\">%1</a>"
        "</div>")
                                   .arg(toggle_text.toHtmlEscaped());
    if (infobox_expanded) {
        disclosure_block.append(
            QStringLiteral("<table class=\"infobox\">%1</table>").arg(cleaned_rows));
    }

    const qsizetype first_heading = [&remaining_html]() {
        static const QRegularExpression re_sub_heading(
            QStringLiteral("<h[2-6]\\b"), QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch m = re_sub_heading.match(remaining_html);
        return m.hasMatch() ? m.capturedStart() : qsizetype{-1};
    }();

    const qsizetype first_p_close =
        remaining_html.indexOf(QStringLiteral("</p>"), 0, Qt::CaseInsensitive);
    if (first_p_close >= 0 && (first_heading < 0 || first_p_close < first_heading)) {
        const qsizetype insert_pos = first_p_close + 4;
        return remaining_html.left(insert_pos) + disclosure_block +
               remaining_html.mid(insert_pos);
    }

    if (first_heading >= 0) {
        return remaining_html.left(first_heading) + disclosure_block +
               remaining_html.mid(first_heading);
    }

    const qsizetype first_h1_close =
        remaining_html.indexOf(QStringLiteral("</h1>"), 0, Qt::CaseInsensitive);
    if (first_h1_close >= 0) {
        const qsizetype insert_pos = first_h1_close + 5;
        return remaining_html.left(insert_pos) + disclosure_block +
               remaining_html.mid(insert_pos);
    }

    return disclosure_block + remaining_html;
}

// ---------------------------------------------------------------------------
// Toolbar Layout & Widgets
// ---------------------------------------------------------------------------

// Responsive wrapping toolbar layout that places left groups and right zoom
// controls on one row when wide enough, or wraps cleanly when narrowed.
[[nodiscard]] QToolButton* makeIconToolButton(
    QWidget* parent, const QString& tooltip, bool checkable = false, bool checked = false) {
    auto* btn = new QToolButton(parent);
    btn->setToolTip(tooltip);
    btn->setCheckable(checkable);
    if (checkable) {
        btn->setChecked(checked);
    }
    btn->setAutoRaise(true);
    btn->setToolButtonStyle(Qt::ToolButtonIconOnly);
    btn->setIconSize(QSize(kToolbarIconPx, kToolbarIconPx));
    return btn;
}

enum class NeighborDirection : std::uint8_t {
    Outgoing = 0,
    Incoming = 1,
};

// Lightweight non-Q_OBJECT list model exposing CsrGraph CSR spans in O(1) without copying.
class NeighborListModel final : public QAbstractListModel {
public:
    explicit NeighborListModel(NeighborDirection direction, QObject* parent = nullptr)
        : QAbstractListModel(parent), direction_(direction) {}

    void setOrigin(const core::CsrGraph* graph, core::DocId origin_id) {
        beginResetModel();
        graph_ = graph;
        origin_id_ = origin_id;
        if (graph_ != nullptr && graph_->validDoc(origin_id_)) {
            neighbors_ = (direction_ == NeighborDirection::Outgoing)
                             ? graph_->outNeighbors(origin_id_)
                             : graph_->inNeighbors(origin_id_);
        } else {
            neighbors_ = {};
        }
        endResetModel();
    }

    void clear() {
        beginResetModel();
        graph_ = nullptr;
        origin_id_ = core::kInvalidDocId;
        neighbors_ = {};
        endResetModel();
    }

    [[nodiscard]] int rowCount(const QModelIndex& parent = QModelIndex()) const override {
        if (parent.isValid()) {
            return 0;
        }
        constexpr std::size_t kMaxRows = static_cast<std::size_t>(std::numeric_limits<int>::max());
        return static_cast<int>(std::min(neighbors_.size(), kMaxRows));
    }

    [[nodiscard]] QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override {
        if (!index.isValid() || index.column() != 0 || graph_ == nullptr) {
            return {};
        }
        const int row = index.row();
        if (row < 0 || static_cast<std::size_t>(row) >= neighbors_.size()) {
            return {};
        }
        const core::DocId neighbor_id = neighbors_[static_cast<std::size_t>(row)];
        if (!graph_->validDoc(neighbor_id)) {
            return {};
        }

        if (role == Qt::UserRole) {
            return static_cast<quint32>(neighbor_id);
        }

        if (role == Qt::DisplayRole || role == kSecondaryTextRole || role == Qt::ToolTipRole) {
            const QString neighbor_title = toQString(graph_->title(neighbor_id));
            const auto& neighbor_meta = graph_->meta(neighbor_id);
            const core::EdgeDirection edge_dir = graph_->classifyEdge(origin_id_, neighbor_id);
            const bool is_mutual = (edge_dir == core::EdgeDirection::Mutual);

            if (role == Qt::DisplayRole) {
                return neighbor_title;
            }
            if (role == kSecondaryTextRole) {
                const QString compact_in = formatCompactCount(neighbor_meta.in_degree);
                if (is_mutual) {
                    return QStringLiteral("Mutual, %1 in").arg(compact_in);
                }
                return (direction_ == NeighborDirection::Outgoing)
                           ? QStringLiteral("Out, %1").arg(compact_in)
                           : QStringLiteral("In, %1").arg(compact_in);
            }

            const QString rel_text =
                is_mutual ? QStringLiteral("Mutual link")
                          : (direction_ == NeighborDirection::Outgoing
                                 ? QStringLiteral("Outgoing link")
                                 : QStringLiteral("Incoming link"));
            return QStringLiteral("%1 - %2 - %3 incoming, %4 outgoing - %5")
                .arg(neighbor_title,
                     rel_text,
                     formatWithCommas(neighbor_meta.in_degree),
                     formatWithCommas(neighbor_meta.out_degree),
                     humanStructuralClassSingular(neighbor_meta.structuralClassEnum()));
        }

        return {};
    }

    [[nodiscard]] core::DocId docIdAt(const QModelIndex& index) const noexcept {
        if (!index.isValid() || graph_ == nullptr) {
            return core::kInvalidDocId;
        }
        const int row = index.row();
        if (row < 0 || static_cast<std::size_t>(row) >= neighbors_.size()) {
            return core::kInvalidDocId;
        }
        return neighbors_[static_cast<std::size_t>(row)];
    }

private:
    NeighborDirection direction_;
    const core::CsrGraph* graph_ = nullptr;
    core::DocId origin_id_ = core::kInvalidDocId;
    std::span<const core::DocId> neighbors_{};
};

// Delegate painting clean editorial Connections rows: left-elided title and
// right-aligned relationship + compact incoming count.
class ConnectionRowDelegate final : public QStyledItemDelegate {
public:
    explicit ConnectionRowDelegate(QObject* parent = nullptr) : QStyledItemDelegate(parent) {}

    void setColors(const QColor& primary, const QColor& secondary) noexcept {
        primary_color_ = primary;
        secondary_color_ = secondary;
    }

    void paint(QPainter* painter,
               const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);

        const QString title = opt.text;
        const QString secondary = index.data(kSecondaryTextRole).toString();
        opt.text.clear();

        const QStyle* style = (opt.widget != nullptr) ? opt.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);

        const QRect text_rect = opt.rect.adjusted(10, 4, -10, -4);
        if (!text_rect.isValid()) {
            return;
        }

        painter->save();
        int sec_w = 0;
        if (!secondary.isEmpty()) {
            QFont sec_font = opt.font;
            if (sec_font.pointSizeF() > 1.0) {
                sec_font.setPointSizeF(std::max(8.0, sec_font.pointSizeF() - 1.0));
            }
            const QFontMetrics sec_fm(sec_font);
            sec_w = std::min(text_rect.width() / 2, sec_fm.horizontalAdvance(secondary) + 4);
            const QRect sec_rect(
                text_rect.right() - sec_w + 1, text_rect.top(), sec_w, text_rect.height());
            const QColor sec_col = secondary_color_.isValid()
                                       ? secondary_color_
                                       : opt.palette.color(QPalette::PlaceholderText);
            painter->setFont(sec_font);
            painter->setPen(sec_col);
            painter->drawText(sec_rect, Qt::AlignRight | Qt::AlignVCenter, secondary);
        }

        const int title_max_w =
            (sec_w > 0) ? std::max(16, text_rect.width() - sec_w - 10) : text_rect.width();
        const QRect title_rect(text_rect.left(), text_rect.top(), title_max_w, text_rect.height());
        const QFontMetrics title_fm(opt.font);
        const QString elided_title = title_fm.elidedText(title, Qt::ElideRight, title_rect.width());
        const QColor pri_col = primary_color_.isValid()
                                   ? primary_color_
                                   : opt.palette.color(QPalette::Text);
        painter->setFont(opt.font);
        painter->setPen(pri_col);
        painter->drawText(title_rect, Qt::AlignLeft | Qt::AlignVCenter, elided_title);
        painter->restore();
    }

    [[nodiscard]] QSize sizeHint(const QStyleOptionViewItem& option,
                                 const QModelIndex&) const override {
        const QFontMetrics fm(option.font);
        return QSize(option.rect.width(), std::max(30, fm.height() + 12));
    }

private:
    QColor primary_color_;
    QColor secondary_color_;
};

class ReaderWheelZoomFilter final : public QObject {
public:
    ReaderWheelZoomFilter(std::function<void(int)> on_zoom_step, QObject* parent)
        : QObject(parent), on_zoom_step_(std::move(on_zoom_step)) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event != nullptr && event->type() == QEvent::Wheel) {
            auto* wheel = static_cast<QWheelEvent*>(event);
            if ((wheel->modifiers() & Qt::ControlModifier) != 0) {
                const int delta_y = wheel->angleDelta().y();
                if (delta_y != 0 && on_zoom_step_) {
                    on_zoom_step_(delta_y > 0 ? kZoomStepPercent : -kZoomStepPercent);
                    wheel->accept();
                    return true;
                }
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void(int)> on_zoom_step_;
};

class EnterKeyActivateFilter final : public QObject {
public:
    EnterKeyActivateFilter(std::function<void()> on_activate, QObject* parent)
        : QObject(parent), on_activate_(std::move(on_activate)) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event != nullptr && event->type() == QEvent::KeyPress) {
            const auto* key_event = static_cast<QKeyEvent*>(event);
            if (key_event->key() == Qt::Key_Return || key_event->key() == Qt::Key_Enter) {
                if (on_activate_) {
                    on_activate_();
                }
                return true;
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void()> on_activate_;
};

class FindBarKeyFilter final : public QObject {
public:
    FindBarKeyFilter(
        std::function<void()> on_next,
        std::function<void()> on_prev,
        std::function<void()> on_close,
        QObject* parent)
        : QObject(parent),
          on_next_(std::move(on_next)),
          on_prev_(std::move(on_prev)),
          on_close_(std::move(on_close)) {}

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event != nullptr && event->type() == QEvent::KeyPress) {
            const auto* key_event = static_cast<QKeyEvent*>(event);
            if (key_event->key() == Qt::Key_Escape) {
                if (on_close_) {
                    on_close_();
                }
                return true;
            }
            if (key_event->key() == Qt::Key_Return || key_event->key() == Qt::Key_Enter) {
                const bool shift_held = (key_event->modifiers() & Qt::ShiftModifier) != 0;
                if (shift_held) {
                    if (on_prev_) {
                        on_prev_();
                    }
                } else {
                    if (on_next_) {
                        on_next_();
                    }
                }
                return true;
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void()> on_next_;
    std::function<void()> on_prev_;
    std::function<void()> on_close_;
};

}  // namespace

struct ArticleReader::Impl {
    ArticleReader* owner = nullptr;
    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();

    const storage::MappedGraphStore* store = nullptr;
    const storage::ArticleDatabase* db = nullptr;

    core::DocId current_doc_id = core::kInvalidDocId;
    QString current_raw_body_html;
    bool infobox_expanded = false;
    std::vector<core::DocId> nav_history;
    std::optional<std::size_t> history_idx;
    int zoom_percent = 100;
    bool race_mode_locked = false;

    // Toolbar controls (Qt parented)
    QToolButton* back_btn = nullptr;
    QToolButton* forward_btn = nullptr;
    QToolButton* focus_graph_btn = nullptr;
    QPushButton* article_view_btn = nullptr;
    QPushButton* connections_view_btn = nullptr;
    QToolButton* find_btn = nullptr;
    QToolButton* outline_btn = nullptr;
    QMenu* outline_menu = nullptr;
    QToolButton* zoom_out_btn = nullptr;
    QToolButton* zoom_reset_btn = nullptr;
    QToolButton* zoom_in_btn = nullptr;

    // Editorial header labels (Qt parented)
    QLabel* title_label = nullptr;
    QLabel* meta_label = nullptr;

    // Peer content stack (Qt parented)
    QStackedWidget* content_stack = nullptr;
    QFrame* find_bar = nullptr;
    QFrame* find_divider = nullptr;
    QLineEdit* find_edit = nullptr;
    QLabel* find_count_label = nullptr;
    QToolButton* find_prev_btn = nullptr;
    QToolButton* find_next_btn = nullptr;
    QToolButton* find_close_btn = nullptr;
    QTextBrowser* reader_browser = nullptr;

    std::vector<QTextCursor> find_matches;
    int find_match_index = -1;

    // Connections peer page (Qt parented)
    QTabWidget* connections_tabs = nullptr;
    QListView* outgoing_view = nullptr;
    QListView* incoming_view = nullptr;
    QListWidget* categories_list = nullptr;
    NeighborListModel* outgoing_model = nullptr;
    NeighborListModel* incoming_model = nullptr;
    ConnectionRowDelegate* outgoing_delegate = nullptr;
    ConnectionRowDelegate* incoming_delegate = nullptr;

    void buildUi() {
        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        auto* top_chrome = new QWidget(owner);
        auto* top_chrome_layout = new QVBoxLayout(top_chrome);
        top_chrome_layout->setContentsMargins(10, 8, 10, 10);
        top_chrome_layout->setSpacing(8);

        // Row 1: compact single-row action bar (nav left, outline + zoom right)
        auto* toolbar_layout = new QHBoxLayout();
        toolbar_layout->setContentsMargins(0, 0, 0, 0);
        toolbar_layout->setSpacing(2);

        auto* nav_group = new QWidget(owner);
        auto* nav_layout = new QHBoxLayout(nav_group);
        nav_layout->setContentsMargins(0, 0, 0, 0);
        nav_layout->setSpacing(2);
        back_btn = makeIconToolButton(nav_group, QStringLiteral("Back"));
        forward_btn = makeIconToolButton(nav_group, QStringLiteral("Forward"));
        focus_graph_btn = makeIconToolButton(nav_group, QStringLiteral("Focus article on graph"));
        nav_layout->addWidget(back_btn);
        nav_layout->addWidget(forward_btn);
        nav_layout->addWidget(focus_graph_btn);
        toolbar_layout->addWidget(nav_group);

        toolbar_layout->addStretch(1);

        find_btn = makeIconToolButton(
            owner, QStringLiteral("Find in article (Ctrl+F)"), true, false);
        toolbar_layout->addWidget(find_btn);

        outline_btn = new QToolButton(owner);
        outline_btn->setText(QStringLiteral("Outline"));
        outline_btn->setToolTip(QStringLiteral("Outline - jump to article section"));
        outline_btn->setPopupMode(QToolButton::InstantPopup);
        outline_btn->setToolButtonStyle(Qt::ToolButtonIconOnly);
        outline_btn->setProperty("plainMenu", true);
        outline_btn->setAutoRaise(true);
        outline_btn->setIconSize(QSize(kToolbarIconPx, kToolbarIconPx));
        outline_btn->setEnabled(false);
        outline_menu = new QMenu(outline_btn);
        outline_btn->setMenu(outline_menu);
        toolbar_layout->addWidget(outline_btn);

        auto* zoom_group = new QWidget(owner);
        auto* zoom_layout = new QHBoxLayout(zoom_group);
        zoom_layout->setContentsMargins(0, 0, 0, 0);
        zoom_layout->setSpacing(2);
        zoom_out_btn = makeIconToolButton(zoom_group, QStringLiteral("Zoom out (Ctrl+-)"));

        zoom_reset_btn = new QToolButton(zoom_group);
        zoom_reset_btn->setToolTip(QStringLiteral("Reset zoom (Ctrl+0)"));
        zoom_reset_btn->setAutoRaise(true);
        zoom_reset_btn->setProperty("mono", true);
        zoom_reset_btn->setFont(QFont(fonts.mono_family, 9));
        zoom_reset_btn->setText(QStringLiteral("100%"));

        zoom_in_btn = makeIconToolButton(zoom_group, QStringLiteral("Zoom in (Ctrl++)"));
        zoom_layout->addWidget(zoom_out_btn);
        zoom_layout->addWidget(zoom_reset_btn);
        zoom_layout->addWidget(zoom_in_btn);
        toolbar_layout->addWidget(zoom_group);

        top_chrome_layout->addLayout(toolbar_layout);

        // Row 2: editorial title and metadata
        auto* header_layout = new QVBoxLayout();
        header_layout->setContentsMargins(2, 0, 2, 0);
        header_layout->setSpacing(3);

        title_label = new QLabel(owner);
        title_label->setWordWrap(true);
        title_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        title_label->setProperty("role", QStringLiteral("title"));
        header_layout->addWidget(title_label);

        meta_label = new QLabel(owner);
        meta_label->setWordWrap(true);
        meta_label->setProperty("secondary", true);
        meta_label->setFont(QFont(fonts.sans_family, 9));
        meta_label->setVisible(false);
        header_layout->addWidget(meta_label);

        top_chrome_layout->addLayout(header_layout);

        // Row 3: full-width Article | Connections segmented switcher
        auto* view_switch_frame = new QFrame(owner);
        view_switch_frame->setProperty("segmented", true);
        auto* switch_layout = new QHBoxLayout(view_switch_frame);
        switch_layout->setContentsMargins(0, 0, 0, 0);
        switch_layout->setSpacing(2);

        auto* view_group = new QButtonGroup(view_switch_frame);
        view_group->setExclusive(true);

        article_view_btn = new QPushButton(QStringLiteral("Article"), view_switch_frame);
        article_view_btn->setProperty("segment", true);
        article_view_btn->setCheckable(true);
        article_view_btn->setChecked(true);

        connections_view_btn = new QPushButton(QStringLiteral("Connections"), view_switch_frame);
        connections_view_btn->setProperty("segment", true);
        connections_view_btn->setCheckable(true);

        view_group->addButton(article_view_btn);
        view_group->addButton(connections_view_btn);
        switch_layout->addWidget(article_view_btn, 1);
        switch_layout->addWidget(connections_view_btn, 1);
        top_chrome_layout->addWidget(view_switch_frame);

        root->addWidget(top_chrome);

        auto* header_divider = new QFrame(owner);
        header_divider->setFrameShape(QFrame::HLine);
        header_divider->setFrameShadow(QFrame::Plain);
        header_divider->setFixedHeight(1);
        root->addWidget(header_divider);

        content_stack = new QStackedWidget(owner);

        // Page 0: Full-width Article Prose with inline Ctrl+F Find Bar
        auto* article_page = new QWidget(content_stack);
        auto* article_page_layout = new QVBoxLayout(article_page);
        article_page_layout->setContentsMargins(0, 0, 0, 0);
        article_page_layout->setSpacing(0);

        find_bar = new QFrame(article_page);
        auto* find_layout = new QHBoxLayout(find_bar);
        find_layout->setContentsMargins(8, 4, 8, 4);
        find_layout->setSpacing(4);

        find_edit = new QLineEdit(find_bar);
        find_edit->setPlaceholderText(QStringLiteral("Find in article..."));
        find_edit->installEventFilter(new FindBarKeyFilter(
            [this]() { stepFindMatch(1); },
            [this]() { stepFindMatch(-1); },
            [this]() { owner->closeFindBar(); },
            find_edit));

        find_count_label = new QLabel(find_bar);
        find_count_label->setProperty("mono", true);
        find_count_label->setProperty("muted", true);
        find_count_label->setFont(QFont(fonts.mono_family, 9));

        find_prev_btn = makeIconToolButton(find_bar, QStringLiteral("Previous match (Shift+Enter)"));
        find_prev_btn->setEnabled(false);
        find_next_btn = makeIconToolButton(find_bar, QStringLiteral("Next match (Enter)"));
        find_next_btn->setEnabled(false);
        find_close_btn = makeIconToolButton(find_bar, QStringLiteral("Close find bar (Esc)"));

        find_layout->addWidget(find_edit, 1);
        find_layout->addWidget(find_count_label);
        find_layout->addWidget(find_prev_btn);
        find_layout->addWidget(find_next_btn);
        find_layout->addWidget(find_close_btn);
        find_bar->setVisible(false);

        find_divider = new QFrame(article_page);
        find_divider->setFrameShape(QFrame::HLine);
        find_divider->setFrameShadow(QFrame::Plain);
        find_divider->setFixedHeight(1);
        find_divider->setVisible(false);

        reader_browser = new QTextBrowser(article_page);
        reader_browser->setOpenLinks(false);
        reader_browser->setOpenExternalLinks(false);
        reader_browser->viewport()->installEventFilter(new ReaderWheelZoomFilter(
            [this](int step_pct) { owner->setZoomPercent(zoom_percent + step_pct); },
            reader_browser));

        article_page_layout->addWidget(find_bar);
        article_page_layout->addWidget(find_divider);
        article_page_layout->addWidget(reader_browser, 1);
        content_stack->addWidget(article_page);

        // Page 1: Connections Peer View
        connections_tabs = new QTabWidget(content_stack);

        outgoing_model = new NeighborListModel(NeighborDirection::Outgoing, connections_tabs);
        incoming_model = new NeighborListModel(NeighborDirection::Incoming, connections_tabs);

        outgoing_view = new QListView(connections_tabs);
        outgoing_view->setModel(outgoing_model);
        outgoing_view->setUniformItemSizes(true);
        outgoing_view->setAlternatingRowColors(true);
        outgoing_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        outgoing_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        outgoing_delegate = new ConnectionRowDelegate(outgoing_view);
        outgoing_view->setItemDelegate(outgoing_delegate);
        outgoing_view->installEventFilter(new EnterKeyActivateFilter(
            [this]() { emitNeighborFromIndex(outgoing_model, outgoing_view->currentIndex()); },
            outgoing_view));

        incoming_view = new QListView(connections_tabs);
        incoming_view->setModel(incoming_model);
        incoming_view->setUniformItemSizes(true);
        incoming_view->setAlternatingRowColors(true);
        incoming_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        incoming_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        incoming_delegate = new ConnectionRowDelegate(incoming_view);
        incoming_view->setItemDelegate(incoming_delegate);
        incoming_view->installEventFilter(new EnterKeyActivateFilter(
            [this]() { emitNeighborFromIndex(incoming_model, incoming_view->currentIndex()); },
            incoming_view));

        categories_list = new QListWidget(connections_tabs);
        categories_list->setUniformItemSizes(true);
        categories_list->setAlternatingRowColors(true);
        categories_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        categories_list->installEventFilter(new EnterKeyActivateFilter(
            [this]() { emitCategoryFromItem(categories_list->currentItem()); },
            categories_list));

        connections_tabs->addTab(outgoing_view, QStringLiteral("Outgoing (0)"));
        connections_tabs->addTab(incoming_view, QStringLiteral("Referenced By (0)"));
        connections_tabs->addTab(categories_list, QStringLiteral("Categories (0)"));
        content_stack->addWidget(connections_tabs);

        content_stack->setCurrentIndex(0);
        root->addWidget(content_stack, 1);

        connectSignals();
        installZoomShortcuts();
    }

    void connectSignals() {
        QObject::connect(back_btn, &QToolButton::clicked, owner, [this]() { owner->goBack(); });
        QObject::connect(forward_btn, &QToolButton::clicked, owner, [this]() { owner->goForward(); });

        QObject::connect(focus_graph_btn, &QToolButton::clicked, owner, [this]() {
            if (!race_mode_locked && store != nullptr && store->isLoaded() &&
                store->graph().validDoc(current_doc_id)) {
                emit owner->focusNodeRequested(static_cast<std::uint32_t>(current_doc_id));
            }
        });

        QObject::connect(article_view_btn, &QPushButton::toggled, owner, [this](bool checked) {
            if (checked && content_stack != nullptr) {
                content_stack->setCurrentIndex(0);
            }
        });

        QObject::connect(connections_view_btn, &QPushButton::toggled, owner, [this](bool checked) {
            if (checked && !race_mode_locked && content_stack != nullptr) {
                content_stack->setCurrentIndex(1);
            }
        });

        QObject::connect(zoom_out_btn, &QToolButton::clicked, owner, [this]() {
            owner->setZoomPercent(zoom_percent - kZoomStepPercent);
        });
        QObject::connect(zoom_reset_btn, &QToolButton::clicked, owner, [this]() {
            owner->setZoomPercent(100);
        });
        QObject::connect(zoom_in_btn, &QToolButton::clicked, owner, [this]() {
            owner->setZoomPercent(zoom_percent + kZoomStepPercent);
        });

        QObject::connect(find_btn, &QToolButton::toggled, owner, [this](bool checked) {
            if (checked) {
                owner->openFindBar();
            } else {
                owner->closeFindBar();
            }
        });
        QObject::connect(find_edit, &QLineEdit::textChanged, owner, [this](const QString&) {
            updateFindHighlights(true);
        });
        QObject::connect(find_prev_btn, &QToolButton::clicked, owner, [this]() {
            stepFindMatch(-1);
        });
        QObject::connect(find_next_btn, &QToolButton::clicked, owner, [this]() {
            stepFindMatch(1);
        });
        QObject::connect(find_close_btn, &QToolButton::clicked, owner, [this]() {
            owner->closeFindBar();
        });

        QObject::connect(
            reader_browser,
            &QTextBrowser::anchorClicked,
            owner,
            [this](const QUrl& url) { handleAnchorClicked(url); });

        QObject::connect(
            outgoing_view,
            &QListView::clicked,
            owner,
            [this](const QModelIndex& idx) { emitNeighborFromIndex(outgoing_model, idx); });

        QObject::connect(
            incoming_view,
            &QListView::clicked,
            owner,
            [this](const QModelIndex& idx) { emitNeighborFromIndex(incoming_model, idx); });

        QObject::connect(
            categories_list,
            &QListWidget::itemClicked,
            owner,
            [this](QListWidgetItem* item) { emitCategoryFromItem(item); });
    }

    void installZoomShortcuts() {
        auto addShortcut = [this](const QKeySequence& seq, const std::function<void()>& fn) {
            auto* sc = new QShortcut(seq, owner);
            sc->setContext(Qt::WidgetWithChildrenShortcut);
            QObject::connect(sc, &QShortcut::activated, owner, fn);
        };

        const QKeySequence zoom_in_std(QKeySequence::ZoomIn);
        const QKeySequence ctrl_plus(Qt::CTRL | Qt::Key_Plus);
        const QKeySequence ctrl_equal(Qt::CTRL | Qt::Key_Equal);

        auto zoomInFn = [this]() { owner->setZoomPercent(zoom_percent + kZoomStepPercent); };
        addShortcut(zoom_in_std, zoomInFn);
        if (ctrl_plus != zoom_in_std) {
            addShortcut(ctrl_plus, zoomInFn);
        }
        if (ctrl_equal != zoom_in_std && ctrl_equal != ctrl_plus) {
            addShortcut(ctrl_equal, zoomInFn);
        }

        const QKeySequence zoom_out_std(QKeySequence::ZoomOut);
        const QKeySequence ctrl_minus(Qt::CTRL | Qt::Key_Minus);
        auto zoomOutFn = [this]() { owner->setZoomPercent(zoom_percent - kZoomStepPercent); };
        addShortcut(zoom_out_std, zoomOutFn);
        if (ctrl_minus != zoom_out_std) {
            addShortcut(ctrl_minus, zoomOutFn);
        }

        addShortcut(
            QKeySequence(Qt::CTRL | Qt::Key_0),
            [this]() { owner->setZoomPercent(100); });

        addShortcut(
            QKeySequence(QKeySequence::Find),
            [this]() { owner->openFindBar(); });
        addShortcut(
            QKeySequence(Qt::Key_F3),
            [this]() {
                if (find_bar != nullptr && find_bar->isVisible()) {
                    stepFindMatch(1);
                }
            });
        addShortcut(
            QKeySequence(Qt::SHIFT | Qt::Key_F3),
            [this]() {
                if (find_bar != nullptr && find_bar->isVisible()) {
                    stepFindMatch(-1);
                }
            });
    }

    void updateFindHighlights(bool reset_index) {
        find_matches.clear();
        if (reader_browser == nullptr || find_bar == nullptr || find_edit == nullptr) {
            return;
        }
        const QString query = find_edit->text();
        if (!find_bar->isVisible() || query.isEmpty()) {
            find_match_index = -1;
            reader_browser->setExtraSelections({});
            if (find_count_label != nullptr) {
                find_count_label->clear();
            }
            if (find_prev_btn != nullptr) {
                find_prev_btn->setEnabled(false);
            }
            if (find_next_btn != nullptr) {
                find_next_btn->setEnabled(false);
            }
            return;
        }

        constexpr std::size_t kMaxFindMatches = 2000u;
        QTextDocument* doc = reader_browser->document();
        QTextCursor cursor(doc);
        while (find_matches.size() < kMaxFindMatches) {
            cursor = doc->find(query, cursor);
            if (cursor.isNull()) {
                break;
            }
            find_matches.push_back(cursor);
        }

        const int total = static_cast<int>(find_matches.size());
        if (total == 0) {
            find_match_index = -1;
        } else if (reset_index || find_match_index < 0 || find_match_index >= total) {
            find_match_index = 0;
        }

        applyFindSelections(total > 0);
    }

    void stepFindMatch(int delta) {
        if (find_matches.empty()) {
            return;
        }
        const int total = static_cast<int>(find_matches.size());
        if (find_match_index < 0 || find_match_index >= total) {
            find_match_index = 0;
        } else {
            find_match_index = (find_match_index + delta + total) % total;
        }
        applyFindSelections(true);
    }

    void applyFindSelections(bool scroll_to_active) {
        if (reader_browser == nullptr) {
            return;
        }
        const int total = static_cast<int>(find_matches.size());
        QList<QTextEdit::ExtraSelection> selections;
        selections.reserve(total);

        QTextCharFormat other_fmt;
        other_fmt.setBackground(palette.selection_bg);
        other_fmt.setForeground(palette.text_primary);

        QTextCharFormat active_fmt;
        active_fmt.setBackground(palette.accent);
        active_fmt.setForeground(palette.is_dark ? palette.window_bg : palette.elevated_bg);

        for (int i = 0; i < total; ++i) {
            QTextEdit::ExtraSelection sel;
            sel.cursor = find_matches[static_cast<std::size_t>(i)];
            sel.format = (i == find_match_index) ? active_fmt : other_fmt;
            selections.push_back(sel);
        }
        reader_browser->setExtraSelections(selections);

        if (find_count_label != nullptr) {
            if (total == 0) {
                find_count_label->setText(QStringLiteral("0 / 0"));
            } else {
                find_count_label->setText(
                    QStringLiteral("%1 / %2").arg(find_match_index + 1).arg(total));
            }
        }
        const bool has_matches = (total > 0);
        if (find_prev_btn != nullptr) {
            find_prev_btn->setEnabled(has_matches);
        }
        if (find_next_btn != nullptr) {
            find_next_btn->setEnabled(has_matches);
        }
        if (scroll_to_active && find_match_index >= 0 && find_match_index < total) {
            reader_browser->setTextCursor(find_matches[static_cast<std::size_t>(find_match_index)]);
            reader_browser->ensureCursorVisible();
        }
    }

    void refreshIcons() {
        const QColor fg = palette.text_primary;
        const QColor sec = palette.text_secondary;
        back_btn->setIcon(theme::IconLoader::tintedIcon("arrow-left", fg, kToolbarIconPx));
        forward_btn->setIcon(theme::IconLoader::tintedIcon("arrow-right", fg, kToolbarIconPx));
        focus_graph_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, kToolbarIconPx));
        if (find_btn != nullptr) {
            find_btn->setIcon(theme::IconLoader::tintedIcon("search", fg, kToolbarIconPx));
        }
        if (find_prev_btn != nullptr) {
            find_prev_btn->setIcon(theme::IconLoader::tintedIcon("arrow-left", fg, 14));
        }
        if (find_next_btn != nullptr) {
            find_next_btn->setIcon(theme::IconLoader::tintedIcon("arrow-right", fg, 14));
        }
        if (find_close_btn != nullptr) {
            find_close_btn->setIcon(theme::IconLoader::tintedIcon("x", sec, 14));
        }
        outline_btn->setIcon(theme::IconLoader::tintedIcon("list-tree", fg, 14));
        zoom_out_btn->setIcon(theme::IconLoader::tintedIcon("zoom-out", fg, kToolbarIconPx));
        zoom_in_btn->setIcon(theme::IconLoader::tintedIcon("zoom-in", fg, kToolbarIconPx));

        if (outgoing_delegate != nullptr) {
            outgoing_delegate->setColors(fg, sec);
        }
        if (incoming_delegate != nullptr) {
            incoming_delegate->setColors(fg, sec);
        }
        if (outgoing_view != nullptr && outgoing_view->viewport() != nullptr) {
            outgoing_view->viewport()->update();
        }
        if (incoming_view != nullptr && incoming_view->viewport() != nullptr) {
            incoming_view->viewport()->update();
        }
    }

    void updateZoomControls() {
        zoom_reset_btn->setText(QStringLiteral("%1%").arg(zoom_percent));
        zoom_out_btn->setEnabled(zoom_percent > kMinZoomPercent);
        zoom_in_btn->setEnabled(zoom_percent < kMaxZoomPercent);
    }

    void renderCurrentDocument(bool preserve_scroll) {
        if (reader_browser == nullptr) {
            return;
        }
        QScrollBar* vbar = reader_browser->verticalScrollBar();
        const int scroll_val = (preserve_scroll && vbar != nullptr) ? vbar->value() : 0;
        const QString prepared_body =
            prepareArticleHtmlForReader(current_raw_body_html, infobox_expanded);
        reader_browser->setHtml(
            wrapReaderHtml(palette, fonts, prepared_body, zoom_percent));
        if (vbar != nullptr) {
            vbar->setValue(preserve_scroll ? scroll_val : 0);
        }
        if (find_bar != nullptr && find_bar->isVisible() && find_edit != nullptr &&
            !find_edit->text().isEmpty()) {
            updateFindHighlights(false);
        }
    }

    void updateNavButtons() {
        const bool has_valid_doc =
            store != nullptr && store->isLoaded() && store->graph().validDoc(current_doc_id);
        back_btn->setEnabled(owner->canGoBack());
        forward_btn->setEnabled(owner->canGoForward());
        focus_graph_btn->setEnabled(!race_mode_locked && has_valid_doc);
    }

    void emitNeighborFromIndex(const NeighborListModel* model, const QModelIndex& idx) {
        if (model == nullptr || store == nullptr || !store->isLoaded()) {
            return;
        }
        const core::DocId neighbor_id = model->docIdAt(idx);
        if (store->graph().validDoc(neighbor_id)) {
            emit owner->articleLinkActivated(static_cast<std::uint32_t>(neighbor_id));
        }
    }

    void emitCategoryFromItem(const QListWidgetItem* item) {
        if (item == nullptr) {
            return;
        }
        const QString cat_name = item->text();
        if (!cat_name.isEmpty()) {
            emit owner->rawCategorySelected(cat_name);
        }
    }

    void handleAnchorClicked(const QUrl& url) {
        if (url.scheme().compare(QStringLiteral("action"), Qt::CaseInsensitive) == 0 &&
            (url.host().compare(QStringLiteral("toggle-infobox"), Qt::CaseInsensitive) == 0 ||
             url.path().contains(QStringLiteral("toggle-infobox"), Qt::CaseInsensitive))) {
            infobox_expanded = !infobox_expanded;
            renderCurrentDocument(true);
            return;
        }

        if (url.scheme().compare(QStringLiteral("doc"), Qt::CaseInsensitive) == 0) {
            if (const std::optional<std::uint32_t> parsed_id = parseDocIdFromUrl(url);
                parsed_id.has_value() && store != nullptr && store->isLoaded()) {
                const auto target_id = static_cast<core::DocId>(*parsed_id);
                if (store->graph().validDoc(target_id)) {
                    emit owner->articleLinkActivated(static_cast<std::uint32_t>(target_id));
                    return;
                }
            }
            emit owner->statusMessageRequested(
                QStringLiteral("Linked article ID is not present in loaded graph."), 3000);
            return;
        }

        if (url.scheme().isEmpty() && !url.fragment().isEmpty()) {
            reader_browser->scrollToAnchor(url.fragment());
            return;
        }

        emit owner->statusMessageRequested(
            QStringLiteral("External or unresolved link: %1").arg(url.toString()), 3000);
    }

    void populateOutlineMenu(const std::string& toc_json) {
        if (outline_menu == nullptr || outline_btn == nullptr) {
            return;
        }
        outline_menu->clear();
        if (toc_json.empty()) {
            outline_btn->setEnabled(false);
            return;
        }

        const nlohmann::json parsed = nlohmann::json::parse(toc_json, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_array()) {
            outline_btn->setEnabled(false);
            return;
        }

        for (const auto& entry : parsed) {
            if (!entry.is_object()) {
                continue;
            }
            const int level = std::clamp(readJsonInt(entry, "level", 2), 1, 6);
            const std::string id_str = readJsonString(entry, "id");
            const std::string title_str = readJsonString(entry, "title");
            if (title_str.empty()) {
                continue;
            }

            const int indent_levels = std::max(0, level - 2);
            const QString prefix(static_cast<qsizetype>(indent_levels * 2), QLatin1Char(' '));
            const QString title_q = toQString(title_str);
            QAction* act = outline_menu->addAction(prefix + title_q);
            const QString anchor_q = toQString(id_str);
            QObject::connect(act, &QAction::triggered, owner, [this, anchor_q]() {
                if (article_view_btn != nullptr) {
                    article_view_btn->setChecked(true);
                }
                if (content_stack != nullptr) {
                    content_stack->setCurrentIndex(0);
                }
                if (reader_browser != nullptr && !anchor_q.isEmpty()) {
                    reader_browser->scrollToAnchor(anchor_q);
                }
            });
        }

        outline_btn->setEnabled(!outline_menu->isEmpty());
    }

    void populateCategories(const std::string& categories_json) {
        categories_list->clear();
        if (categories_json.empty()) {
            return;
        }

        const nlohmann::json parsed = nlohmann::json::parse(categories_json, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_array()) {
            return;
        }

        for (const auto& elem : parsed) {
            if (!elem.is_string()) {
                continue;
            }
            const std::string& cat = elem.get_ref<const std::string&>();
            if (cat.empty()) {
                continue;
            }
            const QString cat_q = toQString(cat);
            auto* item = new QListWidgetItem(cat_q, categories_list);
            item->setToolTip(cat_q);
        }
    }

    void refreshConnectionsTabTitles() {
        connections_tabs->setTabText(
            0, QStringLiteral("Outgoing (%1)")
                   .arg(formatWithCommas(
                       static_cast<std::uint64_t>(std::max(0, outgoing_model->rowCount())))));
        connections_tabs->setTabText(
            1,
            QStringLiteral("Referenced By (%1)")
                .arg(formatWithCommas(
                    static_cast<std::uint64_t>(std::max(0, incoming_model->rowCount())))));
        connections_tabs->setTabText(
            2, QStringLiteral("Categories (%1)")
                   .arg(formatWithCommas(
                       static_cast<std::uint64_t>(std::max(0, categories_list->count())))));
    }
};

ArticleReader::ArticleReader(theme::BundledFonts fonts, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    impl_->fonts = std::move(fonts);
    impl_->buildUi();
    impl_->refreshIcons();
    impl_->updateZoomControls();
    showEmptyState();
}

ArticleReader::~ArticleReader() = default;

void ArticleReader::setDataset(const storage::MappedGraphStore* store,
                               const storage::ArticleDatabase* db) {
    impl_->store = store;
    impl_->db = db;
    impl_->nav_history.clear();
    impl_->history_idx.reset();
    impl_->current_doc_id = core::kInvalidDocId;
    impl_->infobox_expanded = false;
    showEmptyState();
}

void ArticleReader::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;
    impl_->refreshIcons();
    impl_->renderCurrentDocument(true);
}

void ArticleReader::displayArticle(core::DocId doc_id, bool push_history) {
    if (impl_->store == nullptr || !impl_->store->isLoaded()) {
        return;
    }
    const auto& graph = impl_->store->graph();
    if (!graph.validDoc(doc_id)) {
        return;
    }

    if (push_history) {
        if (!impl_->history_idx.has_value()) {
            impl_->nav_history.clear();
            impl_->nav_history.push_back(doc_id);
            impl_->history_idx = 0u;
        } else if (impl_->nav_history[*impl_->history_idx] != doc_id) {
            impl_->nav_history.resize(*impl_->history_idx + 1u);
            impl_->nav_history.push_back(doc_id);
            impl_->history_idx = impl_->nav_history.size() - 1u;
        }
    }

    if (doc_id != impl_->current_doc_id) {
        impl_->infobox_expanded = false;
    }
    impl_->current_doc_id = doc_id;
    impl_->updateNavButtons();

    const std::string_view graph_title = graph.title(doc_id);
    const auto& meta = graph.meta(doc_id);
    impl_->title_label->setText(toQString(graph_title));

    QString meta_line = QStringLiteral("%1 - %2 incoming, %3 outgoing - Community %4")
                            .arg(toQString(core::categoryName(meta.primary_category_id)),
                                 formatWithCommas(meta.in_degree),
                                 formatWithCommas(meta.out_degree))
                            .arg(meta.community_id);
    const core::StructuralClass cls = meta.structuralClassEnum();
    if (cls != core::StructuralClass::Normal) {
        meta_line.append(QStringLiteral(" - %1").arg(humanStructuralClassSingular(cls)));
    }
    impl_->meta_label->setText(meta_line);
    impl_->meta_label->setToolTip(
        QStringLiteral("PageRank: %1%")
            .arg(static_cast<double>(meta.pagerank_score) * 100.0, 0, 'f', 3));
    impl_->meta_label->setVisible(true);

    impl_->outgoing_model->setOrigin(&graph, doc_id);
    impl_->incoming_model->setOrigin(&graph, doc_id);

    if (impl_->db != nullptr && impl_->db->isOpen()) {
        auto fetched = impl_->db->fetchArticle(doc_id);
        if (fetched) {
            if (!fetched->title.empty()) {
                impl_->title_label->setText(toQString(fetched->title));
            }
            impl_->current_raw_body_html = toQString(fetched->html_body);
            impl_->populateOutlineMenu(fetched->toc_json);
            impl_->populateCategories(fetched->categories_json);
        } else {
            impl_->current_raw_body_html = QStringLiteral(
                "<p>Could not load article body for <strong>%1</strong>: %2</p>")
                                               .arg(toQString(graph_title).toHtmlEscaped(),
                                                    toQString(fetched.error()).toHtmlEscaped());
            impl_->populateOutlineMenu({});
            impl_->populateCategories({});
        }
    } else {
        impl_->current_raw_body_html = QStringLiteral(
            "<p>Article database is not open. Graph neighborhood metadata for "
            "<strong>%1</strong> remains available in Connections.</p>")
                                           .arg(toQString(graph_title).toHtmlEscaped());
        impl_->populateOutlineMenu({});
        impl_->populateCategories({});
    }

    impl_->refreshConnectionsTabTitles();
    impl_->renderCurrentDocument(false);
}

void ArticleReader::showEmptyState() {
    impl_->current_doc_id = core::kInvalidDocId;
    impl_->infobox_expanded = false;
    impl_->outgoing_model->clear();
    impl_->incoming_model->clear();
    impl_->populateOutlineMenu({});
    impl_->categories_list->clear();
    impl_->refreshConnectionsTabTitles();
    impl_->updateNavButtons();
    if (impl_->find_edit != nullptr) {
        impl_->find_edit->clear();
    }
    closeFindBar();

    if (impl_->article_view_btn != nullptr) {
        impl_->article_view_btn->setChecked(true);
    }
    if (impl_->content_stack != nullptr) {
        impl_->content_stack->setCurrentIndex(0);
    }

    impl_->meta_label->clear();
    impl_->meta_label->setToolTip(QString());
    impl_->meta_label->setVisible(false);

    if (impl_->store == nullptr || !impl_->store->isLoaded()) {
        impl_->title_label->setText(QStringLiteral("No Dataset Loaded"));
        impl_->current_raw_body_html = QStringLiteral(
            "<h2>SimpleWiki Network Explorer</h2>"
            "<p>No processed dataset is loaded yet. Open a directory containing "
            "<code>graph.bin</code>, <code>layout.bin</code>, and <code>articles.db</code> "
            "from Settings or launch with <code>--data-dir &lt;path&gt;</code>.</p>");
    } else {
        impl_->title_label->setText(QStringLiteral("Explore Articles"));
        impl_->current_raw_body_html = QStringLiteral(
            "<h2>Dataset Ready</h2>"
            "<p>Loaded <strong>%1</strong> articles and <strong>%2</strong> directed links.</p>"
            "<p>Select a node on the graph canvas or search in the sidebar to inspect an "
            "article.</p>")
                                           .arg(formatWithCommas(impl_->store->graph().nodeCount()),
                                                formatWithCommas(impl_->store->graph().edgeCount()));
    }

    impl_->renderCurrentDocument(false);
}

void ArticleReader::setRaceModeLocked(bool locked) {
    if (impl_->race_mode_locked == locked) {
        return;
    }
    impl_->race_mode_locked = locked;

    if (impl_->connections_view_btn != nullptr) {
        impl_->connections_view_btn->setEnabled(!locked);
    }
    if (impl_->connections_tabs != nullptr) {
        impl_->connections_tabs->setEnabled(!locked);
    }
    if (locked) {
        if (impl_->article_view_btn != nullptr) {
            impl_->article_view_btn->setChecked(true);
        }
        if (impl_->content_stack != nullptr) {
            impl_->content_stack->setCurrentIndex(0);
        }
    }

    impl_->updateNavButtons();
}

void ArticleReader::setZoomPercent(int percent) {
    const int clamped = std::clamp(percent, kMinZoomPercent, kMaxZoomPercent);
    if (clamped == impl_->zoom_percent) {
        return;
    }
    impl_->zoom_percent = clamped;
    impl_->updateZoomControls();
    impl_->renderCurrentDocument(true);
}

void ArticleReader::goBack() {
    if (!canGoBack()) {
        return;
    }
    --(*impl_->history_idx);
    displayArticle(impl_->nav_history[*impl_->history_idx], false);
}

void ArticleReader::goForward() {
    if (!canGoForward()) {
        return;
    }
    ++(*impl_->history_idx);
    displayArticle(impl_->nav_history[*impl_->history_idx], false);
}

void ArticleReader::openFindBar() {
    if (impl_->find_bar == nullptr || impl_->find_edit == nullptr) {
        return;
    }
    if (impl_->article_view_btn != nullptr) {
        impl_->article_view_btn->setChecked(true);
    }
    if (impl_->content_stack != nullptr) {
        impl_->content_stack->setCurrentIndex(0);
    }
    impl_->find_bar->setVisible(true);
    if (impl_->find_divider != nullptr) {
        impl_->find_divider->setVisible(true);
    }
    if (impl_->find_btn != nullptr) {
        const QSignalBlocker blocker(impl_->find_btn);
        impl_->find_btn->setChecked(true);
    }
    impl_->find_edit->setFocus();
    impl_->find_edit->selectAll();
    impl_->updateFindHighlights(false);
}

void ArticleReader::closeFindBar() {
    if (impl_->find_bar == nullptr) {
        return;
    }
    impl_->find_bar->setVisible(false);
    if (impl_->find_divider != nullptr) {
        impl_->find_divider->setVisible(false);
    }
    if (impl_->find_btn != nullptr) {
        const QSignalBlocker blocker(impl_->find_btn);
        impl_->find_btn->setChecked(false);
    }
    impl_->find_matches.clear();
    impl_->find_match_index = -1;
    if (impl_->reader_browser != nullptr) {
        impl_->reader_browser->setExtraSelections({});
        impl_->reader_browser->setFocus();
    }
    if (impl_->find_count_label != nullptr) {
        impl_->find_count_label->clear();
    }
    if (impl_->find_prev_btn != nullptr) {
        impl_->find_prev_btn->setEnabled(false);
    }
    if (impl_->find_next_btn != nullptr) {
        impl_->find_next_btn->setEnabled(false);
    }
}

int ArticleReader::zoomPercent() const noexcept {
    return impl_->zoom_percent;
}

core::DocId ArticleReader::currentDocId() const noexcept {
    return impl_->current_doc_id;
}

bool ArticleReader::canGoBack() const noexcept {
    return !impl_->race_mode_locked && impl_->history_idx.has_value() && *impl_->history_idx > 0u;
}

bool ArticleReader::canGoForward() const noexcept {
    return !impl_->race_mode_locked && impl_->history_idx.has_value() &&
           (*impl_->history_idx + 1u) < impl_->nav_history.size();
}

bool ArticleReader::isRaceModeLocked() const noexcept {
    return impl_->race_mode_locked;
}

bool ArticleReader::isFindBarVisible() const noexcept {
    return impl_->find_bar != nullptr && impl_->find_bar->isVisible();
}

}  // namespace wiki::ui::reader
