#include "ui/sidebar/control_sidebar.hpp"

#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/format_utils.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QAbstractItemView>
#include <QAbstractTableModel>
#include <QAction>
#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLayout>
#include <QLayoutItem>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPainter>
#include <QPushButton>
#include <QRect>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableView>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::ui::sidebar {

namespace {

constexpr int kSearchTabIndex = 0;
constexpr int kFiltersTabIndex = 1;
constexpr int kPathsTabIndex = 2;

constexpr int kColTitle = 0;
constexpr int kColInDegree = 1;
constexpr int kColPageRank = 2;

constexpr int kTitleDebounceMs = 35;
constexpr int kFullTextDebounceMs = 220;
constexpr int kSecondaryTextRole = Qt::UserRole + 1;

[[nodiscard]] QString toQString(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] QString normalizeSnippet(std::string_view raw) {
    std::string cleaned;
    cleaned.reserve(raw.size());
    bool pending_space = false;
    for (const char ch : raw) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!cleaned.empty()) {
                pending_space = true;
            }
        } else {
            if (pending_space) {
                cleaned.push_back(' ');
                pending_space = false;
            }
            cleaned.push_back(ch);
        }
    }
    return toQString(cleaned);
}

void configureCompactCombo(theme::ThemedComboBox* combo) {
    if (combo == nullptr) {
        return;
    }
    combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo->setMinimumContentsLength(10);
    combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

// Responsive wrapping layout for action rows so narrow sidebars wrap cleanly
// instead of clipping buttons on the right edge.
class WrapRowLayout final : public QLayout {
public:
    explicit WrapRowLayout(int stretch_item_index = -1, bool equal_stretch = false, QWidget* parent = nullptr)
        : QLayout(parent),
          stretch_item_index_(stretch_item_index),
          equal_stretch_(equal_stretch) {
        setContentsMargins(0, 0, 0, 0);
        setSpacing(4);
    }

    ~WrapRowLayout() override = default;

    void addItem(QLayoutItem* item) override {
        if (item != nullptr) {
            items_.emplace_back(item);
        }
    }

    [[nodiscard]] Qt::Orientations expandingDirections() const override {
        return {};
    }

    [[nodiscard]] bool hasHeightForWidth() const override {
        return true;
    }

    [[nodiscard]] int heightForWidth(int width) const override {
        return doLayout(QRect(0, 0, width, 0), true);
    }

    [[nodiscard]] int count() const override {
        return static_cast<int>(items_.size());
    }

    [[nodiscard]] QLayoutItem* itemAt(int index) const override {
        if (index < 0 || static_cast<std::size_t>(index) >= items_.size()) {
            return nullptr;
        }
        return items_[static_cast<std::size_t>(index)].get();
    }

    [[nodiscard]] QSize minimumSize() const override {
        QSize min_sz(0, 0);
        for (const auto& item : items_) {
            min_sz = min_sz.expandedTo(item->minimumSize());
        }
        const QMargins m = contentsMargins();
        min_sz += QSize(m.left() + m.right(), m.top() + m.bottom());
        return min_sz;
    }

    void setGeometry(const QRect& rect) override {
        QLayout::setGeometry(rect);
        (void)doLayout(rect, false);
    }

    [[nodiscard]] QSize sizeHint() const override {
        const QMargins m = contentsMargins();
        const int gap = std::max(0, spacing());
        int total_w = m.left() + m.right();
        int max_h = 0;
        for (std::size_t i = 0u; i < items_.size(); ++i) {
            const QSize hint = items_[i]->sizeHint();
            if (i > 0u) {
                total_w += gap;
            }
            total_w += hint.width();
            max_h = std::max(max_h, hint.height());
        }
        return QSize(total_w, max_h + m.top() + m.bottom());
    }

    [[nodiscard]] QLayoutItem* takeAt(int index) override {
        if (index < 0 || static_cast<std::size_t>(index) >= items_.size()) {
            return nullptr;
        }
        const auto pos = items_.begin() + static_cast<std::ptrdiff_t>(index);
        QLayoutItem* raw = pos->release();
        items_.erase(pos);
        return raw;
    }

private:
    int doLayout(const QRect& rect, bool test_only) const {
        const QMargins m = contentsMargins();
        const QRect eff = rect.adjusted(m.left(), m.top(), -m.right(), -m.bottom());
        const int gap = std::max(0, spacing());
        const int avail_w = std::max(1, eff.width());

        struct RowEntry {
            QLayoutItem* item = nullptr;
            int natural_w = 0;
            int natural_h = 0;
            bool is_stretch_target = false;
        };

        std::vector<std::vector<RowEntry>> rows;
        int current_w = 0;
        for (std::size_t i = 0u; i < items_.size(); ++i) {
            QLayoutItem* item = items_[i].get();
            const QSize hint = item->sizeHint();
            const int needed = rows.empty() || rows.back().empty() ? hint.width() : (current_w + gap + hint.width());
            if (rows.empty() || (!rows.back().empty() && needed > avail_w)) {
                rows.emplace_back();
                current_w = hint.width();
            } else {
                current_w = needed;
            }
            rows.back().push_back(RowEntry{
                .item = item,
                .natural_w = hint.width(),
                .natural_h = hint.height(),
                .is_stretch_target = (static_cast<int>(i) == stretch_item_index_),
            });
        }

        int y = eff.y();
        for (std::size_t r = 0u; r < rows.size(); ++r) {
            auto& row = rows[r];
            int row_h = 0;
            int natural_sum = 0;
            int stretch_pos = -1;
            for (std::size_t c = 0u; c < row.size(); ++c) {
                row_h = std::max(row_h, row[c].natural_h);
                natural_sum += row[c].natural_w;
                if (row[c].is_stretch_target) {
                    stretch_pos = static_cast<int>(c);
                }
            }
            if (!row.empty()) {
                natural_sum += gap * static_cast<int>(row.size() - 1u);
            }

            if (!test_only && !row.empty()) {
                const int extra = std::max(0, avail_w - natural_sum);
                int x = eff.x();
                const int count_i = static_cast<int>(row.size());
                const int per_item = (equal_stretch_ && stretch_pos < 0) ? (extra / count_i) : 0;
                const int rem = (equal_stretch_ && stretch_pos < 0) ? (extra % count_i) : 0;

                for (std::size_t c = 0u; c < row.size(); ++c) {
                    int w = std::min(row[c].natural_w, avail_w);
                    if (stretch_pos == static_cast<int>(c)) {
                        w += extra;
                    } else if (equal_stretch_ && stretch_pos < 0) {
                        w += per_item + (static_cast<int>(c) < rem ? 1 : 0);
                    }
                    row[c].item->setGeometry(QRect(x, y, w, row_h));
                    x += w + gap;
                }
            }
            y += row_h + gap;
        }

        const int content_h = rows.empty() ? 0 : (y - gap - eff.y());
        return content_h + m.top() + m.bottom();
    }

    std::vector<std::unique_ptr<QLayoutItem>> items_;
    int stretch_item_index_ = -1;
    bool equal_stretch_ = false;
};

// Delegate painting primary title left-elided and concise count right-aligned.
class TitleCountDelegate final : public QStyledItemDelegate {
public:
    explicit TitleCountDelegate(QObject* parent = nullptr) : QStyledItemDelegate(parent) {}

    void setColors(const QColor& primary, const QColor& secondary) noexcept {
        primary_color_ = primary;
        secondary_color_ = secondary;
    }

    void paint(QPainter* painter,
               const QStyleOptionViewItem& option,
               const QModelIndex& index) const override {
        const QString secondary = index.data(kSecondaryTextRole).toString();
        if (secondary.isEmpty()) {
            QStyledItemDelegate::paint(painter, option, index);
            return;
        }

        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        const QString title = opt.text;
        opt.text.clear();

        const QStyle* style = (opt.widget != nullptr) ? opt.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &opt, painter, opt.widget);

        const QRect text_rect = opt.rect.adjusted(10, 4, -10, -4);
        if (!text_rect.isValid()) {
            return;
        }

        painter->save();
        QFont sec_font = opt.font;
        if (sec_font.pointSizeF() > 1.0) {
            sec_font.setPointSizeF(std::max(8.0, sec_font.pointSizeF() - 1.0));
        }
        const QFontMetrics sec_fm(sec_font);
        const int sec_w = std::min(text_rect.width() / 2, sec_fm.horizontalAdvance(secondary) + 4);
        const QRect sec_rect(
            text_rect.right() - sec_w + 1, text_rect.top(), sec_w, text_rect.height());

        const QColor sec_col = secondary_color_.isValid()
                                   ? secondary_color_
                                   : opt.palette.color(QPalette::PlaceholderText);
        painter->setFont(sec_font);
        painter->setPen(sec_col);
        painter->drawText(sec_rect, Qt::AlignRight | Qt::AlignVCenter, secondary);

        const int title_max_w = std::max(16, text_rect.width() - sec_w - 10);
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
                                 const QModelIndex& index) const override {
        const QString secondary = index.data(kSecondaryTextRole).toString();
        if (secondary.isEmpty()) {
            return QStyledItemDelegate::sizeHint(option, index);
        }
        const QFontMetrics fm(option.font);
        return QSize(option.rect.width(), std::max(28, fm.height() + 10));
    }

private:
    QColor primary_color_;
    QColor secondary_color_;
};

class CollapsibleSection final : public QWidget {
public:
    CollapsibleSection(
        const QString& title,
        bool expanded,
        std::string_view fixed_icon_name = {},
        QWidget* parent = nullptr,
        bool with_top_divider = false)
        : QWidget(parent),
          fixed_icon_name_(fixed_icon_name),
          expanded_(expanded) {
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(0, with_top_divider ? 4 : 2, 0, 2);
        root->setSpacing(4);

        if (with_top_divider) {
            auto* divider = new QFrame(this);
            divider->setFrameShape(QFrame::HLine);
            divider->setFrameShadow(QFrame::Plain);
            divider->setFixedHeight(1);
            root->addWidget(divider);
        }

        header_btn_ = new QToolButton(this);
        header_btn_->setProperty("accordion", true);
        header_btn_->setText(title);
        header_btn_->setCheckable(true);
        header_btn_->setChecked(expanded_);
        header_btn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        header_btn_->setIconSize(QSize(14, 14));
        header_btn_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        root->addWidget(header_btn_);

        body_widget_ = new QWidget(this);
        body_layout_ = new QVBoxLayout(body_widget_);
        body_layout_->setContentsMargins(2, 2, 2, 6);
        body_layout_->setSpacing(6);
        body_widget_->setVisible(expanded_);
        root->addWidget(body_widget_);

        QObject::connect(header_btn_, &QToolButton::toggled, this, [this](bool on) {
            expanded_ = on;
            body_widget_->setVisible(on);
            updateIcon();
        });
    }

    [[nodiscard]] QVBoxLayout* bodyLayout() const noexcept { return body_layout_; }
    [[nodiscard]] QWidget* bodyWidget() const noexcept { return body_widget_; }

    void setIconColor(const QColor& color) {
        icon_color_ = color;
        updateIcon();
    }

private:
    void updateIcon() {
        if (header_btn_ == nullptr || !icon_color_.isValid()) {
            return;
        }
        const std::string_view icon_name = fixed_icon_name_.empty()
                                               ? (expanded_ ? "chevron-down" : "chevron-right")
                                               : fixed_icon_name_;
        header_btn_->setIcon(theme::IconLoader::tintedIcon(icon_name, icon_color_, 14));
    }

    QToolButton* header_btn_ = nullptr;
    QWidget* body_widget_ = nullptr;
    QVBoxLayout* body_layout_ = nullptr;
    std::string_view fixed_icon_name_;
    QColor icon_color_;
    bool expanded_ = true;
};

// Non-Q_OBJECT QAbstractTableModel backing the N-node Most Linked Leaderboard.
class LeaderboardModel final : public QAbstractTableModel {
public:
    explicit LeaderboardModel(QObject* parent = nullptr) : QAbstractTableModel(parent) {}

    void setGraph(const core::CsrGraph* graph) {
        beginResetModel();
        graph_ = graph;
        title_rank_.clear();
        visible_ids_.clear();

        if (graph_ != nullptr && graph_->nodeCount() > 0u) {
            const std::uint32_t n = graph_->nodeCount();
            const std::span<const core::DocId> sorted_order = graph_->sortedTitleOrder();
            if (sorted_order.size() == n) {
                title_rank_.assign(n, 0u);
                for (std::uint32_t rank = 0u; rank < n; ++rank) {
                    const core::DocId id = sorted_order[rank];
                    if (id < n) {
                        title_rank_[id] = rank;
                    }
                }
            }
            rebuildFilteredIds();
            applySort();
        }
        endResetModel();
    }

    void setCategoryFilter(int category_id) {
        if (category_filter_ == category_id) {
            return;
        }
        beginResetModel();
        category_filter_ = category_id;
        rebuildFilteredIds();
        applySort();
        endResetModel();
    }

    [[nodiscard]] core::DocId docIdAtRow(int row) const noexcept {
        if (row < 0 || static_cast<std::size_t>(row) >= visible_ids_.size()) {
            return core::kInvalidDocId;
        }
        return visible_ids_[static_cast<std::size_t>(row)];
    }

    int rowCount(const QModelIndex& parent = QModelIndex()) const override {
        if (parent.isValid()) {
            return 0;
        }
        return static_cast<int>(visible_ids_.size());
    }

    int columnCount(const QModelIndex& parent = QModelIndex()) const override {
        if (parent.isValid()) {
            return 0;
        }
        return 3;
    }

    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override {
        if (!index.isValid() || graph_ == nullptr) {
            return {};
        }
        const int row = index.row();
        if (row < 0 || static_cast<std::size_t>(row) >= visible_ids_.size()) {
            return {};
        }
        const core::DocId doc_id = visible_ids_[static_cast<std::size_t>(row)];
        if (!graph_->validDoc(doc_id)) {
            return {};
        }

        const auto& meta = graph_->meta(doc_id);
        const std::string_view title = graph_->title(doc_id);

        if (role == Qt::DisplayRole) {
            switch (index.column()) {
                case kColTitle:
                    return toQString(title);
                case kColInDegree:
                    return formatCompactCount(meta.in_degree);
                case kColPageRank:
                    return QString::number(
                               static_cast<double>(meta.pagerank_score) * 100.0, 'f', 2) +
                           QLatin1Char('%');
                default:
                    return {};
            }
        }
        if (role == Qt::TextAlignmentRole) {
            if (index.column() == kColInDegree || index.column() == kColPageRank) {
                return QVariant::fromValue(Qt::Alignment(Qt::AlignRight | Qt::AlignVCenter));
            }
            return QVariant::fromValue(Qt::Alignment(Qt::AlignLeft | Qt::AlignVCenter));
        }
        if (role == Qt::ToolTipRole) {
            return QStringLiteral("%1\n%2 - %3\n%4 incoming, %5 outgoing - %6% PageRank")
                .arg(toQString(title),
                     humanStructuralClassSingular(meta.structuralClassEnum()),
                     toQString(core::categoryName(meta.primary_category_id)),
                     formatWithCommas(meta.in_degree),
                     formatWithCommas(meta.out_degree),
                     QString::number(static_cast<double>(meta.pagerank_score) * 100.0, 'f', 3));
        }
        if (role == Qt::UserRole) {
            return static_cast<quint32>(doc_id);
        }
        return {};
    }

    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override {
        if (orientation != Qt::Horizontal) {
            return {};
        }
        if (role == Qt::DisplayRole) {
            switch (section) {
                case kColTitle:
                    return QStringLiteral("Article");
                case kColInDegree:
                    return QStringLiteral("Links");
                case kColPageRank:
                    return QStringLiteral("PR");
                default:
                    return {};
            }
        }
        if (role == Qt::TextAlignmentRole) {
            if (section == kColInDegree || section == kColPageRank) {
                return QVariant::fromValue(Qt::Alignment(Qt::AlignRight | Qt::AlignVCenter));
            }
            return QVariant::fromValue(Qt::Alignment(Qt::AlignLeft | Qt::AlignVCenter));
        }
        if (role == Qt::InitialSortOrderRole) {
            if (section == kColInDegree || section == kColPageRank) {
                return QVariant::fromValue(static_cast<int>(Qt::DescendingOrder));
            }
            return QVariant::fromValue(static_cast<int>(Qt::AscendingOrder));
        }
        return {};
    }

    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override {
        if (column < 0 || column > kColPageRank) {
            return;
        }
        beginResetModel();
        sort_column_ = column;
        sort_order_ = order;
        applySort();
        endResetModel();
    }

private:
    void rebuildFilteredIds() {
        visible_ids_.clear();
        if (graph_ == nullptr) {
            return;
        }
        const std::uint32_t n = graph_->nodeCount();
        visible_ids_.reserve(n);
        for (core::DocId id = 0u; id < n; ++id) {
            if (category_filter_ < 0 ||
                graph_->meta(id).primary_category_id == static_cast<std::uint8_t>(category_filter_)) {
                visible_ids_.push_back(id);
            }
        }
    }

    void applySort() {
        if (graph_ == nullptr || visible_ids_.empty()) {
            return;
        }
        const core::CsrGraph* g = graph_;
        const int col = sort_column_;
        const bool asc = (sort_order_ == Qt::AscendingOrder);
        const bool has_rank = (title_rank_.size() == g->nodeCount());

        std::ranges::sort(visible_ids_, [this, g, col, asc, has_rank](core::DocId a, core::DocId b) {
            if (col == kColTitle) {
                if (has_rank) {
                    const std::uint32_t ra = title_rank_[a];
                    const std::uint32_t rb = title_rank_[b];
                    if (ra != rb) {
                        return asc ? (ra < rb) : (ra > rb);
                    }
                } else {
                    const std::string_view ta = g->title(a);
                    const std::string_view tb = g->title(b);
                    if (ta != tb) {
                        return asc ? (ta < tb) : (ta > tb);
                    }
                }
                return asc ? (a < b) : (a > b);
            }

            const auto& ma = g->meta(a);
            const auto& mb = g->meta(b);

            if (col == kColPageRank) {
                if (ma.pagerank_score != mb.pagerank_score) {
                    return asc ? (ma.pagerank_score < mb.pagerank_score)
                               : (ma.pagerank_score > mb.pagerank_score);
                }
                if (ma.in_degree != mb.in_degree) {
                    return asc ? (ma.in_degree < mb.in_degree) : (ma.in_degree > mb.in_degree);
                }
                return a < b;
            }

            if (ma.in_degree != mb.in_degree) {
                return asc ? (ma.in_degree < mb.in_degree) : (ma.in_degree > mb.in_degree);
            }
            if (ma.pagerank_score != mb.pagerank_score) {
                return asc ? (ma.pagerank_score < mb.pagerank_score)
                           : (ma.pagerank_score > mb.pagerank_score);
            }
            return a < b;
        });
    }

    const core::CsrGraph* graph_ = nullptr;
    std::vector<std::uint32_t> title_rank_;
    std::vector<core::DocId> visible_ids_;
    int category_filter_ = -1;
    int sort_column_ = kColInDegree;
    Qt::SortOrder sort_order_ = Qt::DescendingOrder;
};

}  // namespace

struct ControlSidebar::Impl {
    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();

    const storage::MappedGraphStore* store = nullptr;
    const storage::ArticleDatabase* db = nullptr;
    std::unique_ptr<core::DefaultSearchRanker> search_ranker;

    std::array<std::uint32_t, core::kStructuralClassCount> class_counts{};
    std::uint32_t lcc_count = 0u;
    std::uint32_t community_count = 0u;
    core::DocId selected_doc_id = core::kInvalidDocId;

    // Explicit IDs captured via "Use Selected" (cleared when user edits text).
    core::DocId explicit_start_id = core::kInvalidDocId;
    core::DocId explicit_target_id = core::kInvalidDocId;

    // Preserved color mode prior to temporary HopDistance coloring.
    graph::ColorMode pre_hop_color_mode = graph::ColorMode::Community;

    // Async 1-10 hop wavefront state (guarded by monotonic generation).
    std::uint64_t hop_generation = 0u;
    std::uint64_t active_hop_generation = 0u;
    QFutureWatcher<core::HopWavefrontResult> hop_watcher;
    core::HopWavefrontResult last_hop_result;
    bool has_hop_result = false;

    ControlSidebar* owner = nullptr;
    QTabWidget* tabs = nullptr;
    std::vector<CollapsibleSection*> sections;

    // Tab 1: Unified Search & Leaderboard
    QLineEdit* search_edit = nullptr;
    QAction* search_icon_action = nullptr;
    QAction* search_clear_action = nullptr;
    QPushButton* title_mode_btn = nullptr;
    QPushButton* fts_mode_btn = nullptr;
    QTimer* search_debounce_timer = nullptr;
    bool search_pending = false;
    QStackedWidget* search_stack = nullptr;
    QLabel* search_status_label = nullptr;
    QListWidget* results_list = nullptr;
    TitleCountDelegate* results_delegate = nullptr;
    theme::ThemedComboBox* leaderboard_cat_combo = nullptr;
    QTableView* leaderboard_view = nullptr;
    theme::ThemedHeaderView* leaderboard_header = nullptr;
    LeaderboardModel* leaderboard_model = nullptr;

    // Tab 2: Filters
    theme::ThemedComboBox* color_mode_combo = nullptr;
    theme::ThemedComboBox* sizing_mode_combo = nullptr;
    std::array<theme::ThemedCheckBox*, core::kStructuralClassCount> class_checks{};
    std::array<QLabel*, core::kStructuralClassCount> class_count_labels{};
    theme::ThemedComboBox* primary_cat_combo = nullptr;
    theme::ThemedComboBox* raw_cat_combo = nullptr;
    QAction* raw_cat_clear_action = nullptr;
    QPushButton* raw_cat_apply_btn = nullptr;
    QPushButton* raw_cat_clear_btn = nullptr;
    QLabel* raw_cat_status_label = nullptr;
    QLabel* dataset_stats_label = nullptr;

    // Tab 3: Paths & 1-10 Hop Explorer
    QLineEdit* path_start_edit = nullptr;
    QAction* path_start_clear_action = nullptr;
    QPushButton* path_use_start_btn = nullptr;
    QLineEdit* path_target_edit = nullptr;
    QAction* path_target_clear_action = nullptr;
    QPushButton* path_use_target_btn = nullptr;
    theme::ThemedCheckBox* exclude_disambig_cb = nullptr;
    theme::ThemedCheckBox* exclude_lists_cb = nullptr;
    QPushButton* find_path_btn = nullptr;
    QPushButton* clear_path_btn = nullptr;
    QLabel* path_result_label = nullptr;
    QListWidget* path_list = nullptr;

    QLabel* hop_source_label = nullptr;
    QPushButton* compute_hops_btn = nullptr;
    QPushButton* clear_hops_btn = nullptr;
    QLabel* hop_idle_label = nullptr;
    QTableWidget* hop_table = nullptr;
    QLabel* hop_articles_hdr = nullptr;
    QListWidget* hop_articles_list = nullptr;
    TitleCountDelegate* hop_articles_delegate = nullptr;

    void buildUi() {
        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);

        tabs = new QTabWidget(owner);
        tabs->setDocumentMode(false);
        tabs->setUsesScrollButtons(true);
        tabs->addTab(buildSearchTab(tabs), QStringLiteral("Search"));
        tabs->addTab(buildFiltersTab(tabs), QStringLiteral("Filters"));
        tabs->addTab(buildPathsTab(tabs), QStringLiteral("Paths"));
        root->addWidget(tabs, 1);

        QObject::connect(
            &hop_watcher,
            &QFutureWatcher<core::HopWavefrontResult>::finished,
            owner,
            [this]() { onHopWavefrontFinished(); });

        updateClassCheckboxLabels();
        updateDatasetStats();
        updateSelectedControls();
        updateClearHopsAvailability();
        applyThemeIcons();
    }

    QWidget* buildSearchTab(QWidget* parent) {
        auto* tab = new QWidget(parent);
        auto* layout = new QVBoxLayout(tab);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);

        auto* top_controls = new QWidget(tab);
        auto* top_layout = new QVBoxLayout(top_controls);
        top_layout->setContentsMargins(10, 10, 10, 8);
        top_layout->setSpacing(7);

        search_edit = new QLineEdit(top_controls);
        search_edit->setPlaceholderText(QStringLiteral("Search articles by title..."));
        search_icon_action = search_edit->addAction(QIcon(), QLineEdit::LeadingPosition);
        search_clear_action = theme::installThemedClearAction(search_edit, owner);
        top_layout->addWidget(search_edit);

        auto* mode_frame = new QFrame(top_controls);
        mode_frame->setProperty("segmented", true);
        auto* mode_layout = new QHBoxLayout(mode_frame);
        mode_layout->setContentsMargins(0, 0, 0, 0);
        mode_layout->setSpacing(2);

        auto* mode_group = new QButtonGroup(mode_frame);
        mode_group->setExclusive(true);

        title_mode_btn = new QPushButton(QStringLiteral("Titles"), mode_frame);
        title_mode_btn->setProperty("segment", true);
        title_mode_btn->setToolTip(QStringLiteral("Search article titles (prefix and substring)"));
        title_mode_btn->setCheckable(true);
        title_mode_btn->setChecked(true);

        fts_mode_btn = new QPushButton(QStringLiteral("Full Text"), mode_frame);
        fts_mode_btn->setProperty("segment", true);
        fts_mode_btn->setToolTip(QStringLiteral("Full-text search across article bodies (FTS5)"));
        fts_mode_btn->setCheckable(true);

        mode_group->addButton(title_mode_btn);
        mode_group->addButton(fts_mode_btn);
        mode_layout->addWidget(title_mode_btn, 1);
        mode_layout->addWidget(fts_mode_btn, 1);
        top_layout->addWidget(mode_frame);
        layout->addWidget(top_controls);

        search_stack = new QStackedWidget(tab);

        // Page 0: Full-height Most Linked Leaderboard
        auto* leaderboard_page = new QWidget(search_stack);
        auto* lb_layout = new QVBoxLayout(leaderboard_page);
        lb_layout->setContentsMargins(0, 0, 0, 0);
        lb_layout->setSpacing(0);

        auto* cat_wrap = new QWidget(leaderboard_page);
        auto* cat_row = new QHBoxLayout(cat_wrap);
        cat_row->setContentsMargins(10, 0, 10, 8);
        cat_row->setSpacing(6);
        auto* cat_lbl = new QLabel(QStringLiteral("Most Linked"), cat_wrap);
        cat_lbl->setProperty("secondary", true);
        leaderboard_cat_combo = new theme::ThemedComboBox(cat_wrap);
        configureCompactCombo(leaderboard_cat_combo);
        leaderboard_cat_combo->addItem(QStringLiteral("All Categories"), -1);
        for (std::uint8_t c = 0u; c < static_cast<std::uint8_t>(core::kTopCategoryCount); ++c) {
            leaderboard_cat_combo->addItem(
                toQString(core::categoryName(c)), static_cast<int>(c));
        }
        cat_row->addWidget(cat_lbl);
        cat_row->addWidget(leaderboard_cat_combo, 1);
        lb_layout->addWidget(cat_wrap);

        auto* lb_divider = new QFrame(leaderboard_page);
        lb_divider->setFrameShape(QFrame::HLine);
        lb_divider->setFrameShadow(QFrame::Plain);
        lb_divider->setFixedHeight(1);
        lb_layout->addWidget(lb_divider);

        leaderboard_model = new LeaderboardModel(leaderboard_page);
        leaderboard_view = new QTableView(leaderboard_page);
        leaderboard_view->setModel(leaderboard_model);
        leaderboard_view->setShowGrid(false);
        leaderboard_view->setAlternatingRowColors(true);
        leaderboard_view->setSelectionBehavior(QAbstractItemView::SelectRows);
        leaderboard_view->setSelectionMode(QAbstractItemView::SingleSelection);
        leaderboard_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        leaderboard_view->setWordWrap(false);
        leaderboard_view->setTextElideMode(Qt::ElideRight);
        leaderboard_view->verticalHeader()->setVisible(false);
        leaderboard_view->verticalHeader()->setDefaultSectionSize(28);

        leaderboard_header = new theme::ThemedHeaderView(Qt::Horizontal, leaderboard_view);
        leaderboard_view->setHorizontalHeader(leaderboard_header);
        leaderboard_header->setSectionsClickable(true);
        leaderboard_header->setHighlightSections(false);
        leaderboard_header->setStretchLastSection(false);
        leaderboard_header->setMinimumSectionSize(36);
        leaderboard_header->setSectionResizeMode(kColTitle, QHeaderView::Stretch);
        leaderboard_header->setSectionResizeMode(kColInDegree, QHeaderView::Fixed);
        leaderboard_header->setSectionResizeMode(kColPageRank, QHeaderView::Fixed);
        updateLeaderboardColumnWidths();

        leaderboard_view->setSortingEnabled(true);
        leaderboard_view->sortByColumn(kColInDegree, Qt::DescendingOrder);
        lb_layout->addWidget(leaderboard_view, 1);
        search_stack->addWidget(leaderboard_page);

        // Page 1: Full-height Live Search Results
        auto* results_page = new QWidget(search_stack);
        auto* res_layout = new QVBoxLayout(results_page);
        res_layout->setContentsMargins(0, 0, 0, 0);
        res_layout->setSpacing(0);

        auto* res_divider = new QFrame(results_page);
        res_divider->setFrameShape(QFrame::HLine);
        res_divider->setFrameShadow(QFrame::Plain);
        res_divider->setFixedHeight(1);
        res_layout->addWidget(res_divider);

        search_status_label = new QLabel(results_page);
        search_status_label->setProperty("secondary", true);
        search_status_label->setWordWrap(true);
        search_status_label->setContentsMargins(10, 6, 10, 4);
        search_status_label->setVisible(false);
        res_layout->addWidget(search_status_label);

        results_list = new QListWidget(results_page);
        results_list->setAlternatingRowColors(true);
        results_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        results_delegate = new TitleCountDelegate(results_list);
        results_list->setItemDelegate(results_delegate);
        res_layout->addWidget(results_list, 1);
        search_stack->addWidget(results_page);

        search_stack->setCurrentIndex(0);
        layout->addWidget(search_stack, 1);

        search_debounce_timer = new QTimer(tab);
        search_debounce_timer->setSingleShot(true);

        QObject::connect(search_debounce_timer, &QTimer::timeout, owner, [this]() {
            search_pending = false;
            runActiveSearch();
        });

        QObject::connect(search_edit, &QLineEdit::textChanged, owner, [this](const QString&) {
            const QString trimmed = search_edit->text().trimmed();
            if (trimmed.isEmpty()) {
                search_debounce_timer->stop();
                search_pending = false;
                results_list->clear();
                search_status_label->clear();
                search_status_label->setVisible(false);
                search_stack->setCurrentIndex(0);
                return;
            }
            search_stack->setCurrentIndex(1);
            search_pending = true;
            search_debounce_timer->start(isTitleSearchMode() ? kTitleDebounceMs : kFullTextDebounceMs);
        });

        QObject::connect(search_edit, &QLineEdit::returnPressed, owner, [this]() {
            search_debounce_timer->stop();
            const QString trimmed = search_edit->text().trimmed();
            if (trimmed.isEmpty()) {
                search_pending = false;
                search_stack->setCurrentIndex(0);
                return;
            }
            search_stack->setCurrentIndex(1);
            if (isTitleSearchMode()) {
                if (search_pending || results_list->count() == 0) {
                    search_pending = false;
                    executeTitleSearch();
                } else {
                    QListWidgetItem* item = results_list->currentItem();
                    if (item == nullptr) {
                        item = results_list->item(0);
                    }
                    openListWidgetItem(item);
                }
            } else {
                if (search_pending || results_list->count() == 0) {
                    search_pending = false;
                    executeFullTextSearch();
                } else if (QListWidgetItem* item = results_list->currentItem(); item != nullptr) {
                    openListWidgetItem(item);
                } else {
                    executeFullTextSearch();
                }
            }
        });

        QObject::connect(title_mode_btn, &QPushButton::toggled, owner, [this](bool checked) {
            search_debounce_timer->stop();
            search_pending = false;
            search_edit->setPlaceholderText(
                checked ? QStringLiteral("Search articles by title...")
                        : QStringLiteral("Search full article text..."));
            if (search_edit->text().trimmed().isEmpty()) {
                results_list->clear();
                search_status_label->clear();
                search_status_label->setVisible(false);
                search_stack->setCurrentIndex(0);
                return;
            }
            search_stack->setCurrentIndex(1);
            runActiveSearch();
        });

        QObject::connect(
            results_list,
            &QListWidget::itemClicked,
            owner,
            [this](QListWidgetItem* item) { openListWidgetItem(item); });

        QObject::connect(
            results_list,
            &QListWidget::itemActivated,
            owner,
            [this](QListWidgetItem* item) { openListWidgetItem(item); });

        QObject::connect(
            leaderboard_cat_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx < 0 || leaderboard_model == nullptr) {
                    return;
                }
                const int cat_id = leaderboard_cat_combo->itemData(idx).toInt();
                leaderboard_model->setCategoryFilter(cat_id);
            });

        QObject::connect(
            leaderboard_view,
            &QTableView::clicked,
            owner,
            [this](const QModelIndex& index) { openLeaderboardIndex(index); });

        QObject::connect(
            leaderboard_view,
            &QTableView::activated,
            owner,
            [this](const QModelIndex& index) { openLeaderboardIndex(index); });

        return tab;
    }

    QWidget* buildFiltersTab(QWidget* parent) {
        auto* scroll_area = new QScrollArea(parent);
        scroll_area->setWidgetResizable(true);
        scroll_area->setFrameShape(QFrame::NoFrame);
        scroll_area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

        auto* content = new QWidget(scroll_area);
        auto* layout = new QVBoxLayout(content);
        layout->setContentsMargins(10, 8, 10, 10);
        layout->setSpacing(4);

        const QFont mono_font(fonts.mono_family, 9);

        auto* visual_sec =
            new CollapsibleSection(QStringLiteral("Visual Encoding"), true, {}, content);
        sections.push_back(visual_sec);
        {
            auto* color_row = new QHBoxLayout();
            color_row->setSpacing(6);
            auto* color_lbl = new QLabel(QStringLiteral("Color Mode"), visual_sec->bodyWidget());
            color_lbl->setProperty("secondary", true);
            color_mode_combo = new theme::ThemedComboBox(visual_sec->bodyWidget());
            configureCompactCombo(color_mode_combo);
            color_mode_combo->addItem(
                QStringLiteral("Community"),
                static_cast<int>(graph::ColorMode::Community));
            color_mode_combo->addItem(
                QStringLiteral("Category"),
                static_cast<int>(graph::ColorMode::Category));
            color_mode_combo->addItem(
                QStringLiteral("Structural Class"),
                static_cast<int>(graph::ColorMode::StructuralClass));
            color_mode_combo->addItem(
                QStringLiteral("Hop Distance"),
                static_cast<int>(graph::ColorMode::HopDistance));
            color_row->addWidget(color_lbl);
            color_row->addWidget(color_mode_combo, 1);
            visual_sec->bodyLayout()->addLayout(color_row);

            auto* size_row = new QHBoxLayout();
            size_row->setSpacing(6);
            auto* size_lbl = new QLabel(QStringLiteral("Node Sizing"), visual_sec->bodyWidget());
            size_lbl->setProperty("secondary", true);
            sizing_mode_combo = new theme::ThemedComboBox(visual_sec->bodyWidget());
            configureCompactCombo(sizing_mode_combo);
            sizing_mode_combo->addItem(
                QStringLiteral("Degree-Scaled"),
                static_cast<int>(graph::NodeSizingMode::DegreeScaled));
            sizing_mode_combo->addItem(
                QStringLiteral("Uniform"),
                static_cast<int>(graph::NodeSizingMode::Uniform));
            size_row->addWidget(size_lbl);
            size_row->addWidget(sizing_mode_combo, 1);
            visual_sec->bodyLayout()->addLayout(size_row);
        }
        layout->addWidget(visual_sec);

        auto* struct_sec =
            new CollapsibleSection(QStringLiteral("Structural Classes"), true, {}, content, true);
        sections.push_back(struct_sec);
        {
            auto* preset_row = new WrapRowLayout(-1, true);
            auto* all_btn = new QPushButton(QStringLiteral("All"), struct_sec->bodyWidget());
            auto* main_btn = new QPushButton(QStringLiteral("Main"), struct_sec->bodyWidget());
            auto* anom_btn = new QPushButton(QStringLiteral("Anomalies"), struct_sec->bodyWidget());
            all_btn->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Fixed);
            main_btn->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Fixed);
            anom_btn->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Fixed);
            preset_row->addWidget(all_btn);
            preset_row->addWidget(main_btn);
            preset_row->addWidget(anom_btn);
            struct_sec->bodyLayout()->addLayout(preset_row);

            for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
                const auto cls = static_cast<core::StructuralClass>(i);
                const QString tip = humanStructuralClassTooltip(cls);

                auto* row = new QHBoxLayout();
                row->setContentsMargins(0, 1, 0, 1);
                row->setSpacing(6);

                auto* cb = new theme::ThemedCheckBox(
                    humanStructuralClassName(cls), struct_sec->bodyWidget());
                cb->setChecked(true);
                cb->setToolTip(tip);
                cb->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Fixed);
                class_checks[i] = cb;

                auto* count_lbl = new QLabel(struct_sec->bodyWidget());
                count_lbl->setProperty("mono", true);
                count_lbl->setProperty("secondary", true);
                count_lbl->setFont(mono_font);
                count_lbl->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
                count_lbl->setToolTip(tip);
                count_lbl->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
                class_count_labels[i] = count_lbl;

                row->addWidget(cb, 1);
                row->addWidget(count_lbl, 0);
                struct_sec->bodyLayout()->addLayout(row);

                QObject::connect(cb, &QCheckBox::toggled, owner, [this](bool) {
                    emit owner->structuralMaskChanged(computeStructuralMask());
                });
            }

            QObject::connect(all_btn, &QPushButton::clicked, owner, [this]() {
                applyStructuralMaskPreset(0x7Fu);
            });
            QObject::connect(main_btn, &QPushButton::clicked, owner, [this]() {
                applyStructuralMaskPreset(0x01u);
            });
            QObject::connect(anom_btn, &QPushButton::clicked, owner, [this]() {
                applyStructuralMaskPreset(0x7Eu);
            });
        }
        layout->addWidget(struct_sec);

        auto* cat_sec =
            new CollapsibleSection(QStringLiteral("Category Filter"), true, {}, content, true);
        sections.push_back(cat_sec);
        {
            auto* top_lbl = new QLabel(QStringLiteral("Top-Level Subject"), cat_sec->bodyWidget());
            top_lbl->setProperty("caption", true);
            cat_sec->bodyLayout()->addWidget(top_lbl);

            primary_cat_combo = new theme::ThemedComboBox(cat_sec->bodyWidget());
            configureCompactCombo(primary_cat_combo);
            primary_cat_combo->addItem(QStringLiteral("All Categories"), -1);
            for (std::uint8_t c = 0u; c < static_cast<std::uint8_t>(core::kTopCategoryCount); ++c) {
                primary_cat_combo->addItem(toQString(core::categoryName(c)), static_cast<int>(c));
            }
            cat_sec->bodyLayout()->addWidget(primary_cat_combo);

            auto* raw_lbl =
                new QLabel(QStringLiteral("Raw SimpleWiki Category"), cat_sec->bodyWidget());
            raw_lbl->setProperty("caption", true);
            cat_sec->bodyLayout()->addWidget(raw_lbl);

            raw_cat_combo = new theme::ThemedComboBox(cat_sec->bodyWidget());
            configureCompactCombo(raw_cat_combo);
            raw_cat_combo->setEditable(true);
            raw_cat_combo->setInsertPolicy(QComboBox::NoInsert);
            if (raw_cat_combo->lineEdit() != nullptr) {
                raw_cat_combo->lineEdit()->setPlaceholderText(
                    QStringLiteral("Select or type raw category..."));
                raw_cat_clear_action =
                    theme::installThemedClearAction(raw_cat_combo->lineEdit(), owner);
            }
            cat_sec->bodyLayout()->addWidget(raw_cat_combo);

            auto* btn_row = new QHBoxLayout();
            btn_row->setSpacing(4);
            raw_cat_apply_btn = new QPushButton(QStringLiteral("Apply"), cat_sec->bodyWidget());
            raw_cat_clear_btn = new QPushButton(QStringLiteral("Clear"), cat_sec->bodyWidget());
            raw_cat_apply_btn->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Fixed);
            raw_cat_clear_btn->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Fixed);
            btn_row->addWidget(raw_cat_apply_btn, 1);
            btn_row->addWidget(raw_cat_clear_btn, 1);
            cat_sec->bodyLayout()->addLayout(btn_row);

            raw_cat_status_label = new QLabel(cat_sec->bodyWidget());
            raw_cat_status_label->setProperty("secondary", true);
            raw_cat_status_label->setWordWrap(true);
            raw_cat_status_label->setVisible(false);
            cat_sec->bodyLayout()->addWidget(raw_cat_status_label);
        }
        layout->addWidget(cat_sec);

        auto* stats_sec =
            new CollapsibleSection(QStringLiteral("Dataset Summary"), false, {}, content, true);
        sections.push_back(stats_sec);
        {
            dataset_stats_label = new QLabel(stats_sec->bodyWidget());
            dataset_stats_label->setProperty("mono", true);
            dataset_stats_label->setProperty("secondary", true);
            dataset_stats_label->setFont(mono_font);
            dataset_stats_label->setWordWrap(true);
            dataset_stats_label->setContentsMargins(4, 2, 4, 2);
            stats_sec->bodyLayout()->addWidget(dataset_stats_label);
        }
        layout->addWidget(stats_sec);

        layout->addStretch(1);
        scroll_area->setWidget(content);

        QObject::connect(
            color_mode_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx < 0) {
                    return;
                }
                const auto mode =
                    static_cast<graph::ColorMode>(color_mode_combo->itemData(idx).toInt());
                if (mode != graph::ColorMode::HopDistance) {
                    pre_hop_color_mode = mode;
                }
                updateClearHopsAvailability();
                emit owner->colorModeChanged(mode);
            });

        QObject::connect(
            sizing_mode_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx < 0) {
                    return;
                }
                const auto mode =
                    static_cast<graph::NodeSizingMode>(sizing_mode_combo->itemData(idx).toInt());
                emit owner->nodeSizingModeChanged(mode);
            });

        QObject::connect(
            primary_cat_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx < 0) {
                    return;
                }
                emit owner->primaryCategoryFilterChanged(primary_cat_combo->itemData(idx).toInt());
            });

        QObject::connect(
            raw_cat_apply_btn,
            &QPushButton::clicked,
            owner,
            [this]() { applyRawCategoryHighlight(); });

        if (raw_cat_combo->lineEdit() != nullptr) {
            QObject::connect(
                raw_cat_combo->lineEdit(),
                &QLineEdit::returnPressed,
                owner,
                [this]() { applyRawCategoryHighlight(); });
        }

        QObject::connect(
            raw_cat_clear_btn,
            &QPushButton::clicked,
            owner,
            [this]() { clearRawCategoryHighlight(); });

        return scroll_area;
    }

    QWidget* buildPathsTab(QWidget* parent) {
        auto* scroll_area = new QScrollArea(parent);
        scroll_area->setWidgetResizable(true);
        scroll_area->setFrameShape(QFrame::NoFrame);
        scroll_area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

        auto* content = new QWidget(scroll_area);
        auto* layout = new QVBoxLayout(content);
        layout->setContentsMargins(10, 8, 10, 10);
        layout->setSpacing(4);

        const QFont mono_font(fonts.mono_family, 9);

        auto* path_sec =
            new CollapsibleSection(QStringLiteral("Pairwise Shortest Path"), true, "route", content);
        sections.push_back(path_sec);
        {
            auto* start_row = new QHBoxLayout();
            start_row->setSpacing(4);
            path_start_edit = new QLineEdit(path_sec->bodyWidget());
            path_start_edit->setPlaceholderText(QStringLiteral("Start article..."));
            path_start_clear_action = theme::installThemedClearAction(path_start_edit, owner);
            path_use_start_btn =
                new QPushButton(QStringLiteral("Use Selected"), path_sec->bodyWidget());
            path_use_start_btn->setToolTip(QStringLiteral("Set Start to currently selected node"));
            start_row->addWidget(path_start_edit, 1);
            start_row->addWidget(path_use_start_btn);
            path_sec->bodyLayout()->addLayout(start_row);

            auto* target_row = new QHBoxLayout();
            target_row->setSpacing(4);
            path_target_edit = new QLineEdit(path_sec->bodyWidget());
            path_target_edit->setPlaceholderText(QStringLiteral("Target article..."));
            path_target_clear_action = theme::installThemedClearAction(path_target_edit, owner);
            path_use_target_btn =
                new QPushButton(QStringLiteral("Use Selected"), path_sec->bodyWidget());
            path_use_target_btn->setToolTip(QStringLiteral("Set Target to currently selected node"));
            target_row->addWidget(path_target_edit, 1);
            target_row->addWidget(path_use_target_btn);
            path_sec->bodyLayout()->addLayout(target_row);

            exclude_disambig_cb = new theme::ThemedCheckBox(
                QStringLiteral("Exclude disambiguation pages"), path_sec->bodyWidget());
            exclude_lists_cb = new theme::ThemedCheckBox(
                QStringLiteral("Exclude list pages"), path_sec->bodyWidget());
            path_sec->bodyLayout()->addWidget(exclude_disambig_cb);
            path_sec->bodyLayout()->addWidget(exclude_lists_cb);

            auto* btn_row = new QHBoxLayout();
            btn_row->setSpacing(4);
            find_path_btn = new QPushButton(QStringLiteral("Find Path"), path_sec->bodyWidget());
            clear_path_btn = new QPushButton(QStringLiteral("Clear"), path_sec->bodyWidget());
            btn_row->addWidget(find_path_btn, 1);
            btn_row->addWidget(clear_path_btn);
            path_sec->bodyLayout()->addLayout(btn_row);

            path_result_label = new QLabel(path_sec->bodyWidget());
            path_result_label->setWordWrap(true);
            path_result_label->setProperty("secondary", true);
            path_result_label->setVisible(false);
            path_sec->bodyLayout()->addWidget(path_result_label);

            path_list = new QListWidget(path_sec->bodyWidget());
            path_list->setAlternatingRowColors(true);
            path_list->setUniformItemSizes(true);
            path_list->setMinimumHeight(90);
            path_list->setMaximumHeight(180);
            path_list->setVisible(false);
            path_sec->bodyLayout()->addWidget(path_list);
        }
        layout->addWidget(path_sec);

        auto* hop_sec = new CollapsibleSection(
            QStringLiteral("1-10 Hop Separation Explorer"), true, "radar", content, true);
        sections.push_back(hop_sec);
        {
            hop_source_label = new QLabel(hop_sec->bodyWidget());
            hop_source_label->setProperty("secondary", true);
            hop_source_label->setWordWrap(true);
            hop_sec->bodyLayout()->addWidget(hop_source_label);

            auto* hop_btn_row = new WrapRowLayout(0, false);
            compute_hops_btn = new QPushButton(
                QStringLiteral("Compute 1-10 Hops from Selected"), hop_sec->bodyWidget());
            clear_hops_btn = new QPushButton(
                QStringLiteral("Clear Hops"), hop_sec->bodyWidget());
            clear_hops_btn->setToolTip(
                QStringLiteral("Clear hop distance overlay and restore previous graph coloring"));
            clear_hops_btn->setEnabled(false);
            hop_btn_row->addWidget(compute_hops_btn);
            hop_btn_row->addWidget(clear_hops_btn);
            hop_sec->bodyLayout()->addLayout(hop_btn_row);

            hop_idle_label = new QLabel(
                QStringLiteral("Select an article and compute separation shells (1-10 hops)."),
                hop_sec->bodyWidget());
            hop_idle_label->setProperty("secondary", true);
            hop_idle_label->setWordWrap(true);
            hop_sec->bodyLayout()->addWidget(hop_idle_label);

            hop_table = new QTableWidget(10, 3, hop_sec->bodyWidget());
            hop_table->setHorizontalHeaderLabels(
                {QStringLiteral("Hop"), QStringLiteral("Count"), QStringLiteral("% Corpus")});
            hop_table->verticalHeader()->setVisible(false);
            hop_table->verticalHeader()->setDefaultSectionSize(24);
            hop_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
            hop_table->setSelectionBehavior(QAbstractItemView::SelectRows);
            hop_table->setSelectionMode(QAbstractItemView::SingleSelection);
            hop_table->setAlternatingRowColors(true);
            hop_table->setFont(mono_font);
            hop_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
            hop_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
            hop_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
            hop_table->setMinimumHeight(248);
            hop_table->setMaximumHeight(260);
            resetHopTableRows();
            hop_table->setVisible(false);
            hop_sec->bodyLayout()->addWidget(hop_table);

            hop_articles_hdr = new QLabel(hop_sec->bodyWidget());
            hop_articles_hdr->setProperty("secondary", true);
            hop_articles_hdr->setVisible(false);
            hop_sec->bodyLayout()->addWidget(hop_articles_hdr);

            hop_articles_list = new QListWidget(hop_sec->bodyWidget());
            hop_articles_list->setAlternatingRowColors(true);
            hop_articles_list->setUniformItemSizes(true);
            hop_articles_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            hop_articles_delegate = new TitleCountDelegate(hop_articles_list);
            hop_articles_list->setItemDelegate(hop_articles_delegate);
            hop_articles_list->setMinimumHeight(120);
            hop_articles_list->setMaximumHeight(210);
            hop_articles_list->setVisible(false);
            hop_sec->bodyLayout()->addWidget(hop_articles_list);
        }
        layout->addWidget(hop_sec);

        layout->addStretch(1);
        scroll_area->setWidget(content);

        QObject::connect(path_start_edit, &QLineEdit::textChanged, owner, [this](const QString&) {
            explicit_start_id = core::kInvalidDocId;
        });
        QObject::connect(path_target_edit, &QLineEdit::textChanged, owner, [this](const QString&) {
            explicit_target_id = core::kInvalidDocId;
        });
        QObject::connect(path_use_start_btn, &QPushButton::clicked, owner, [this]() {
            useSelectedForInput(path_start_edit, explicit_start_id);
        });
        QObject::connect(path_use_target_btn, &QPushButton::clicked, owner, [this]() {
            useSelectedForInput(path_target_edit, explicit_target_id);
        });
        QObject::connect(path_start_edit, &QLineEdit::returnPressed, owner, [this]() {
            runShortestPath();
        });
        QObject::connect(path_target_edit, &QLineEdit::returnPressed, owner, [this]() {
            runShortestPath();
        });
        QObject::connect(find_path_btn, &QPushButton::clicked, owner, [this]() {
            runShortestPath();
        });
        QObject::connect(clear_path_btn, &QPushButton::clicked, owner, [this]() {
            clearShortestPath();
        });

        QObject::connect(
            path_list,
            &QListWidget::itemClicked,
            owner,
            [this](QListWidgetItem* item) { openListWidgetItem(item); });
        QObject::connect(
            path_list,
            &QListWidget::itemActivated,
            owner,
            [this](QListWidgetItem* item) { openListWidgetItem(item); });

        QObject::connect(compute_hops_btn, &QPushButton::clicked, owner, [this]() {
            startHopWavefrontJob();
        });
        QObject::connect(clear_hops_btn, &QPushButton::clicked, owner, [this]() {
            clearHops();
        });
        QObject::connect(
            hop_table,
            &QTableWidget::cellClicked,
            owner,
            [this](int row, int) { showHopLevelArticles(row); });
        QObject::connect(
            hop_articles_list,
            &QListWidget::itemClicked,
            owner,
            [this](QListWidgetItem* item) { openListWidgetItem(item); });
        QObject::connect(
            hop_articles_list,
            &QListWidget::itemActivated,
            owner,
            [this](QListWidgetItem* item) { openListWidgetItem(item); });

        return scroll_area;
    }

    void updateLeaderboardColumnWidths() {
        if (leaderboard_view == nullptr) {
            return;
        }
        QHeaderView* header = leaderboard_view->horizontalHeader();
        if (header == nullptr) {
            return;
        }
        const QFontMetrics cell_fm(leaderboard_view->font());
        const QFontMetrics hdr_fm(header->font());
        const int links_w = std::max(
            cell_fm.horizontalAdvance(QStringLiteral("999.9k")) + 18,
            hdr_fm.horizontalAdvance(QStringLiteral("Links")) + 36);
        const int pr_w = std::max(
            cell_fm.horizontalAdvance(QStringLiteral("100.00%")) + 18,
            hdr_fm.horizontalAdvance(QStringLiteral("PR")) + 36);
        header->resizeSection(kColInDegree, links_w);
        header->resizeSection(kColPageRank, pr_w);
    }

    void applyThemeIcons() {
        const QColor fg = palette.text_primary;
        const QColor muted = palette.text_muted;
        const QColor secondary = palette.text_secondary;
        const QColor check_fg = palette.is_dark ? palette.window_bg : palette.elevated_bg;

        if (search_icon_action != nullptr) {
            search_icon_action->setIcon(theme::IconLoader::tintedIcon("search", muted, 15));
        }
        const QIcon clear_icon = theme::IconLoader::tintedIcon("x", secondary, 13);
        for (QAction* clear_act : {search_clear_action,
                                   raw_cat_clear_action,
                                   path_start_clear_action,
                                   path_target_clear_action}) {
            if (clear_act != nullptr) {
                clear_act->setIcon(clear_icon);
            }
        }
        if (leaderboard_header != nullptr) {
            leaderboard_header->setSortIndicatorColors(palette.accent, secondary);
        }
        if (path_use_start_btn != nullptr) {
            path_use_start_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, 14));
        }
        if (path_use_target_btn != nullptr) {
            path_use_target_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, 14));
        }
        if (find_path_btn != nullptr) {
            find_path_btn->setIcon(theme::IconLoader::tintedIcon("route", fg, 14));
        }
        for (CollapsibleSection* sec : sections) {
            if (sec != nullptr) {
                sec->setIconColor(secondary);
            }
        }
        for (theme::ThemedCheckBox* cb : class_checks) {
            if (cb != nullptr) {
                cb->setCheckColors(check_fg, muted);
            }
        }
        if (exclude_disambig_cb != nullptr) {
            exclude_disambig_cb->setCheckColors(check_fg, muted);
        }
        if (exclude_lists_cb != nullptr) {
            exclude_lists_cb->setCheckColors(check_fg, muted);
        }
        if (results_delegate != nullptr) {
            results_delegate->setColors(fg, secondary);
        }
        if (hop_articles_delegate != nullptr) {
            hop_articles_delegate->setColors(fg, secondary);
        }

        const std::array<theme::ThemedComboBox*, 5> themed_combos = {
            leaderboard_cat_combo,
            color_mode_combo,
            sizing_mode_combo,
            primary_cat_combo,
            raw_cat_combo,
        };
        for (theme::ThemedComboBox* combo : themed_combos) {
            if (combo != nullptr) {
                combo->setArrowColors(secondary, muted);
            }
        }
        updateLeaderboardColumnWidths();
    }

    [[nodiscard]] bool isTitleSearchMode() const noexcept {
        return title_mode_btn == nullptr || title_mode_btn->isChecked();
    }

    [[nodiscard]] bool hasLoadedGraph() const noexcept {
        return store != nullptr && store->isLoaded();
    }

    void runActiveSearch() {
        if (isTitleSearchMode()) {
            executeTitleSearch();
        } else {
            executeFullTextSearch();
        }
    }

    void executeTitleSearch() {
        const QString trimmed = search_edit->text().trimmed();
        results_list->clear();
        search_status_label->setVisible(false);

        if (trimmed.isEmpty() || !hasLoadedGraph() || search_ranker == nullptr) {
            search_stack->setCurrentIndex(0);
            return;
        }

        results_list->setWordWrap(false);
        results_list->setUniformItemSizes(true);

        const auto& graph = store->graph();
        const std::vector<core::SearchMatch> matches =
            search_ranker->search(trimmed.toStdString(), 30u);

        for (const auto& match : matches) {
            const core::DocId doc_id = match.doc_id;
            if (!graph.validDoc(doc_id)) {
                continue;
            }
            const QString title_q = toQString(graph.title(doc_id));
            const auto& meta = graph.meta(doc_id);
            auto* item = new QListWidgetItem(title_q, results_list);
            item->setData(Qt::UserRole, static_cast<quint32>(doc_id));
            item->setData(
                kSecondaryTextRole,
                formatWithCommas(meta.in_degree) + QStringLiteral(" incoming"));
            item->setData(
                Qt::ToolTipRole,
                QStringLiteral("%1 - %2 incoming, %3 outgoing - %4")
                    .arg(title_q,
                         formatWithCommas(meta.in_degree),
                         formatWithCommas(meta.out_degree),
                         humanStructuralClassSingular(meta.structuralClassEnum())));
        }

        if (results_list->count() == 0) {
            search_status_label->setText(QStringLiteral("No matching article titles."));
            search_status_label->setVisible(true);
        }
    }

    void executeFullTextSearch() {
        const QString trimmed = search_edit->text().trimmed();
        results_list->clear();

        if (trimmed.isEmpty()) {
            search_status_label->setVisible(false);
            search_stack->setCurrentIndex(0);
            return;
        }
        if (db == nullptr || !db->isOpen()) {
            search_status_label->setText(QStringLiteral("Article database is not open."));
            search_status_label->setVisible(true);
            emit owner->statusMessageRequested(
                QStringLiteral("Full-text search unavailable: article database not open."), 3000);
            return;
        }

        const auto fts_res = db->searchFullText(trimmed.toStdString(), 30u);
        if (!fts_res) {
            const QString err = toQString(fts_res.error());
            search_status_label->setText(QStringLiteral("Full-text search failed: %1").arg(err));
            search_status_label->setVisible(true);
            emit owner->statusMessageRequested(err, 4000);
            return;
        }

        results_list->setUniformItemSizes(false);
        results_list->setWordWrap(true);

        for (const auto& hit : *fts_res) {
            if (hasLoadedGraph() && !store->graph().validDoc(hit.doc_id)) {
                continue;
            }
            const QString title = toQString(hit.title);
            const QString snippet = normalizeSnippet(hit.snippet);
            const QString display =
                snippet.isEmpty() ? title : QStringLiteral("%1\n%2").arg(title, snippet);
            auto* item = new QListWidgetItem(display, results_list);
            item->setData(Qt::UserRole, static_cast<quint32>(hit.doc_id));
            item->setData(
                Qt::ToolTipRole,
                QStringLiteral("%1\nRelevance: %2\n%3")
                    .arg(title)
                    .arg(hit.bm25_score, 0, 'f', 3)
                    .arg(snippet));
        }

        const int count = results_list->count();
        if (count == 0) {
            search_status_label->setText(QStringLiteral("No full-text matches found."));
            search_status_label->setVisible(true);
        } else {
            search_status_label->setText(
                QStringLiteral("Showing %1 full-text %2.")
                    .arg(count)
                    .arg(count == 1 ? QStringLiteral("match") : QStringLiteral("matches")));
            search_status_label->setVisible(true);
        }
    }

    void openListWidgetItem(QListWidgetItem* item) {
        if (item == nullptr || !hasLoadedGraph()) {
            return;
        }
        bool ok = false;
        const quint32 raw_id = item->data(Qt::UserRole).toUInt(&ok);
        if (!ok) {
            return;
        }
        const auto doc_id = static_cast<core::DocId>(raw_id);
        if (store->graph().validDoc(doc_id)) {
            emit owner->articleSelected(doc_id, true);
        }
    }

    void openLeaderboardIndex(const QModelIndex& index) {
        if (!index.isValid() || leaderboard_model == nullptr || !hasLoadedGraph()) {
            return;
        }
        const core::DocId doc_id = leaderboard_model->docIdAtRow(index.row());
        if (store->graph().validDoc(doc_id)) {
            emit owner->articleSelected(doc_id, true);
        }
    }

    [[nodiscard]] std::uint8_t computeStructuralMask() const noexcept {
        std::uint8_t mask = 0u;
        for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
            if (class_checks[i] != nullptr && class_checks[i]->isChecked()) {
                mask = static_cast<std::uint8_t>(mask | (1u << i));
            }
        }
        return mask;
    }

    void applyStructuralMaskPreset(std::uint8_t mask) {
        for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
            if (class_checks[i] != nullptr) {
                const QSignalBlocker blocker(class_checks[i]);
                const bool checked = ((static_cast<unsigned>(mask) >> i) & 1u) != 0u;
                class_checks[i]->setChecked(checked);
            }
        }
        emit owner->structuralMaskChanged(computeStructuralMask());
    }

    void updateClassCheckboxLabels() {
        for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
            if (class_count_labels[i] != nullptr) {
                class_count_labels[i]->setText(formatWithCommas(class_counts[i]));
            }
        }
    }

    void updateDatasetStats() {
        if (!hasLoadedGraph()) {
            dataset_stats_label->setText(QStringLiteral(
                "No dataset loaded.\n"
                "Open a directory containing graph.bin, layout.bin, and articles.db."));
            return;
        }

        const auto& graph = store->graph();
        const std::uint32_t n = graph.nodeCount();
        const double lcc_pct =
            (n > 0u) ? (100.0 * static_cast<double>(lcc_count) / static_cast<double>(n)) : 0.0;
        const QString text = QStringLiteral(
            "Articles:    %1\n"
            "Links:       %2\n"
            "Main graph:  %3 (%4%)\n"
            "Communities: %5")
                                 .arg(formatWithCommas(n),
                                      formatWithCommas(graph.edgeCount()),
                                      formatWithCommas(lcc_count),
                                      QString::number(lcc_pct, 'f', 1),
                                      formatWithCommas(community_count));
        dataset_stats_label->setText(text);
    }

    void populateRawCategories() {
        if (raw_cat_combo == nullptr) {
            return;
        }
        const QSignalBlocker blocker(raw_cat_combo);
        raw_cat_combo->clear();
        if (db == nullptr || !db->isOpen()) {
            return;
        }
        const auto cats = db->listTopCategories(200u);
        if (!cats) {
            return;
        }
        for (const auto& entry : *cats) {
            const QString cat_name = toQString(entry.name);
            raw_cat_combo->addItem(cat_name, cat_name);
            const int idx = raw_cat_combo->count() - 1;
            raw_cat_combo->setItemData(
                idx,
                QStringLiteral("%1 (%2 articles)")
                    .arg(cat_name, formatWithCommas(entry.article_count)),
                Qt::ToolTipRole);
        }
        raw_cat_combo->setCurrentIndex(-1);
        raw_cat_combo->clearEditText();
    }

    void applyRawCategoryHighlight() {
        if (raw_cat_combo == nullptr) {
            return;
        }
        const QString cat = raw_cat_combo->currentText().trimmed();
        if (cat.isEmpty()) {
            clearRawCategoryHighlight();
            return;
        }
        if (db == nullptr || !db->isOpen()) {
            raw_cat_status_label->setText(QStringLiteral("Article database is not open."));
            raw_cat_status_label->setVisible(true);
            return;
        }

        const auto res = db->findArticlesByCategory(cat.toStdString(), 1000u);
        if (!res) {
            raw_cat_status_label->setText(toQString(res.error()));
            raw_cat_status_label->setVisible(true);
            return;
        }

        const QString count_str = formatWithCommas(res->size());
        raw_cat_status_label->setText(
            QStringLiteral("Highlighted %1 %2 in \"%3\".")
                .arg(count_str,
                     res->size() == 1u ? QStringLiteral("article") : QStringLiteral("articles"),
                     cat));
        raw_cat_status_label->setVisible(true);
        emit owner->highlightSubsetChanged(*res);
        emit owner->statusMessageRequested(
            QStringLiteral("Category \"%1\": %2 articles highlighted.").arg(cat, count_str),
            3000);
    }

    void clearRawCategoryHighlight() {
        if (raw_cat_combo != nullptr) {
            const QSignalBlocker blocker(raw_cat_combo);
            raw_cat_combo->setCurrentIndex(-1);
            raw_cat_combo->clearEditText();
        }
        if (raw_cat_status_label != nullptr) {
            raw_cat_status_label->clear();
            raw_cat_status_label->setVisible(false);
        }
        emit owner->highlightSubsetChanged({});
    }

    void useSelectedForInput(QLineEdit* edit, core::DocId& explicit_slot) {
        if (edit == nullptr || !hasLoadedGraph() || !store->graph().validDoc(selected_doc_id)) {
            return;
        }
        const QSignalBlocker blocker(edit);
        edit->setText(toQString(store->graph().title(selected_doc_id)));
        explicit_slot = selected_doc_id;
    }

    [[nodiscard]] core::DocId resolveArticleQuery(
        const QString& input_text, core::DocId explicit_id) const {
        if (!hasLoadedGraph()) {
            return core::kInvalidDocId;
        }
        const auto& graph = store->graph();
        if (graph.validDoc(explicit_id)) {
            return explicit_id;
        }
        const QString trimmed = input_text.trimmed();
        if (trimmed.isEmpty() || search_ranker == nullptr) {
            return core::kInvalidDocId;
        }
        const std::string utf8 = trimmed.toStdString();
        const core::DocId exact = search_ranker->findExactTitle(utf8);
        if (graph.validDoc(exact)) {
            return exact;
        }
        const auto matches = search_ranker->search(utf8, 1u);
        if (!matches.empty() && graph.validDoc(matches.front().doc_id)) {
            return matches.front().doc_id;
        }
        return core::kInvalidDocId;
    }

    void runShortestPath() {
        path_list->clear();
        path_list->setVisible(false);

        if (!hasLoadedGraph()) {
            path_result_label->setText(QStringLiteral("No dataset loaded."));
            path_result_label->setVisible(true);
            emit owner->shortestPathHighlighted({});
            return;
        }

        const QString start_text = path_start_edit->text().trimmed();
        const QString target_text = path_target_edit->text().trimmed();
        if (start_text.isEmpty() || target_text.isEmpty()) {
            path_result_label->setText(QStringLiteral("Specify both Start and Target articles."));
            path_result_label->setVisible(true);
            emit owner->shortestPathHighlighted({});
            return;
        }

        const core::DocId start_id = resolveArticleQuery(start_text, explicit_start_id);
        if (!store->graph().validDoc(start_id)) {
            path_result_label->setText(
                QStringLiteral("Could not resolve start article \"%1\".").arg(start_text));
            path_result_label->setVisible(true);
            emit owner->shortestPathHighlighted({});
            return;
        }

        const core::DocId target_id = resolveArticleQuery(target_text, explicit_target_id);
        if (!store->graph().validDoc(target_id)) {
            path_result_label->setText(
                QStringLiteral("Could not resolve target article \"%1\".").arg(target_text));
            path_result_label->setVisible(true);
            emit owner->shortestPathHighlighted({});
            return;
        }

        core::PathFilter filter{};
        filter.exclude_disambiguation =
            exclude_disambig_cb != nullptr && exclude_disambig_cb->isChecked();
        filter.exclude_list_pages =
            exclude_lists_cb != nullptr && exclude_lists_cb->isChecked();

        const auto& graph = store->graph();
        const core::ShortestPathResult res =
            core::findShortestPath(graph, start_id, target_id, filter);

        if (!res.found) {
            path_result_label->setText(toQString(res.reason));
            path_result_label->setVisible(true);
            emit owner->shortestPathHighlighted({});
            emit owner->statusMessageRequested(toQString(res.reason), 4000);
            return;
        }

        const QString start_title = toQString(graph.title(start_id));
        const QString target_title = toQString(graph.title(target_id));
        path_result_label->setText(
            QStringLiteral("Shortest path: %1 %2 (%3 -> %4)")
                .arg(res.distance)
                .arg(res.distance == 1u ? QStringLiteral("hop") : QStringLiteral("hops"),
                     start_title,
                     target_title));
        path_result_label->setVisible(true);

        for (std::size_t step = 0u; step < res.path.size(); ++step) {
            const core::DocId id = res.path[step];
            const QString label = QStringLiteral("%1. %2").arg(step).arg(toQString(graph.title(id)));
            auto* item = new QListWidgetItem(label, path_list);
            item->setData(Qt::UserRole, static_cast<quint32>(id));
        }
        path_list->setVisible(!res.path.empty());
        emit owner->shortestPathHighlighted(res.path);
    }

    void clearShortestPath() {
        if (path_start_edit != nullptr) {
            const QSignalBlocker blocker(path_start_edit);
            path_start_edit->clear();
        }
        if (path_target_edit != nullptr) {
            const QSignalBlocker blocker(path_target_edit);
            path_target_edit->clear();
        }
        explicit_start_id = core::kInvalidDocId;
        explicit_target_id = core::kInvalidDocId;
        if (path_result_label != nullptr) {
            path_result_label->clear();
            path_result_label->setVisible(false);
        }
        if (path_list != nullptr) {
            path_list->clear();
            path_list->setVisible(false);
        }
        emit owner->shortestPathHighlighted({});
        emit owner->shortestPathCleared();
    }

    void resetHopTableRows() {
        if (hop_table == nullptr) {
            return;
        }
        for (int row = 0; row < 10; ++row) {
            auto* hop_item = new QTableWidgetItem(QStringLiteral("Hop %1").arg(row + 1));
            hop_item->setTextAlignment(Qt::AlignLeft | Qt::AlignVCenter);
            auto* count_item = new QTableWidgetItem(QStringLiteral("-"));
            count_item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            auto* pct_item = new QTableWidgetItem(QStringLiteral("-"));
            pct_item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
            hop_table->setItem(row, 0, hop_item);
            hop_table->setItem(row, 1, count_item);
            hop_table->setItem(row, 2, pct_item);
        }
    }

    void updateClearHopsAvailability() {
        if (clear_hops_btn == nullptr) {
            return;
        }
        bool in_hop_color_mode = false;
        if (color_mode_combo != nullptr) {
            in_hop_color_mode = static_cast<graph::ColorMode>(
                                    color_mode_combo->currentData().toInt()) ==
                                graph::ColorMode::HopDistance;
        }
        clear_hops_btn->setEnabled(has_hop_result || in_hop_color_mode);
    }

    void updateSelectedControls() {
        const bool has_sel = hasLoadedGraph() && store->graph().validDoc(selected_doc_id);
        if (path_use_start_btn != nullptr) {
            path_use_start_btn->setEnabled(has_sel);
        }
        if (path_use_target_btn != nullptr) {
            path_use_target_btn->setEnabled(has_sel);
        }
        if (compute_hops_btn != nullptr) {
            compute_hops_btn->setEnabled(has_sel);
        }
        if (hop_source_label != nullptr) {
            if (has_sel) {
                hop_source_label->setText(
                    QStringLiteral("Selected: %1")
                        .arg(toQString(store->graph().title(selected_doc_id))));
            } else {
                hop_source_label->setText(
                    QStringLiteral("Select a node to explore 1-10 hop reachability."));
            }
        }
    }

    void cancelPendingHopJob() {
        ++hop_generation;
        if (hop_watcher.isRunning()) {
            hop_watcher.waitForFinished();
        }
    }

    void startHopWavefrontJob() {
        if (!hasLoadedGraph() || !store->graph().validDoc(selected_doc_id)) {
            return;
        }
        cancelPendingHopJob();

        if (color_mode_combo != nullptr) {
            const auto current_mode =
                static_cast<graph::ColorMode>(color_mode_combo->currentData().toInt());
            if (current_mode != graph::ColorMode::HopDistance) {
                pre_hop_color_mode = current_mode;
            }
        }

        const storage::MappedGraphStore* target_store = store;
        const core::DocId source = selected_doc_id;
        active_hop_generation = hop_generation;

        hop_source_label->setText(
            QStringLiteral("Computing 1-10 hops from %1...")
                .arg(toQString(target_store->graph().title(source))));

        auto future = QtConcurrent::run([target_store, source]() {
            return core::computeHopWavefront(target_store->graph(), source, 200u);
        });
        hop_watcher.setFuture(future);
    }

    void onHopWavefrontFinished() {
        if (active_hop_generation != hop_generation || !hasLoadedGraph()) {
            return;
        }

        last_hop_result = hop_watcher.future().result();
        has_hop_result = true;

        const auto& graph = store->graph();
        const std::uint32_t total_nodes = graph.nodeCount();
        const QString source_title = graph.validDoc(last_hop_result.source)
                                         ? toQString(graph.title(last_hop_result.source))
                                         : QStringLiteral("(unknown)");
        hop_source_label->setText(QStringLiteral("Source: %1").arg(source_title));

        for (int row = 0; row < 10; ++row) {
            const auto& level = last_hop_result.levels[static_cast<std::size_t>(row)];
            const double pct =
                (total_nodes > 0u)
                    ? (100.0 * static_cast<double>(level.total_count) /
                       static_cast<double>(total_nodes))
                    : 0.0;
            hop_table->item(row, 1)->setText(formatWithCommas(level.total_count));
            hop_table->item(row, 2)->setText(QString::number(pct, 'f', 2) + QLatin1Char('%'));
        }

        if (hop_idle_label != nullptr) {
            hop_idle_label->setVisible(false);
        }
        hop_table->setVisible(true);
        hop_articles_list->clear();
        hop_articles_list->setVisible(false);
        hop_articles_hdr->setVisible(false);
        updateClearHopsAvailability();

        emit owner->hopDistancesComputed(last_hop_result.distances);
    }

    void clearHops() {
        cancelPendingHopJob();
        has_hop_result = false;
        last_hop_result = {};
        resetHopTableRows();

        if (hop_table != nullptr) {
            hop_table->clearSelection();
            hop_table->setVisible(false);
        }
        if (hop_idle_label != nullptr) {
            hop_idle_label->setVisible(true);
        }
        if (hop_articles_list != nullptr) {
            hop_articles_list->clear();
            hop_articles_list->setVisible(false);
        }
        if (hop_articles_hdr != nullptr) {
            hop_articles_hdr->clear();
            hop_articles_hdr->setVisible(false);
        }
        updateSelectedControls();

        if (color_mode_combo != nullptr) {
            const auto current_mode =
                static_cast<graph::ColorMode>(color_mode_combo->currentData().toInt());
            if (current_mode == graph::ColorMode::HopDistance) {
                const graph::ColorMode restore_mode =
                    (pre_hop_color_mode != graph::ColorMode::HopDistance)
                        ? pre_hop_color_mode
                        : graph::ColorMode::Community;
                const int restore_idx =
                    color_mode_combo->findData(static_cast<int>(restore_mode));
                if (restore_idx >= 0) {
                    const QSignalBlocker blocker(color_mode_combo);
                    color_mode_combo->setCurrentIndex(restore_idx);
                }
                emit owner->colorModeChanged(restore_mode);
            }
        }
        updateClearHopsAvailability();
        emit owner->highlightSubsetChanged({});
        emit owner->hopsCleared();
    }

    void showHopLevelArticles(int row) {
        if (!has_hop_result || !hasLoadedGraph() || row < 0 || row >= 10) {
            return;
        }
        const auto& level = last_hop_result.levels[static_cast<std::size_t>(row)];
        const auto& graph = store->graph();

        hop_articles_list->clear();
        for (const core::DocId doc_id : level.top_ranked) {
            if (!graph.validDoc(doc_id)) {
                continue;
            }
            const QString title_q = toQString(graph.title(doc_id));
            const auto& meta = graph.meta(doc_id);
            auto* item = new QListWidgetItem(title_q, hop_articles_list);
            item->setData(Qt::UserRole, static_cast<quint32>(doc_id));
            item->setData(
                kSecondaryTextRole,
                formatWithCommas(meta.in_degree) + QStringLiteral(" incoming"));
            item->setData(
                Qt::ToolTipRole,
                QStringLiteral("%1 - %2 incoming, %3 outgoing")
                    .arg(title_q,
                         formatWithCommas(meta.in_degree),
                         formatWithCommas(meta.out_degree)));
        }

        hop_articles_hdr->setText(
            QStringLiteral("Hop %1 Top Articles (%2 of %3)")
                .arg(level.depth)
                .arg(formatWithCommas(level.top_ranked.size()),
                     formatWithCommas(level.total_count)));
        hop_articles_hdr->setVisible(true);
        hop_articles_list->setVisible(!level.top_ranked.empty());

        emit owner->hopDistancesComputed(last_hop_result.distances);
    }
};

ControlSidebar::ControlSidebar(theme::BundledFonts fonts, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>()) {
    impl_->fonts = std::move(fonts);
    impl_->owner = this;
    impl_->buildUi();

    const QFontMetrics ui_fm(font());
    const QFontMetrics mono_fm(QFont(impl_->fonts.mono_family, 9));
    const int filters_w =
        ui_fm.horizontalAdvance(QStringLiteral("Disguised dead-end orphans")) +
        mono_fm.horizontalAdvance(QStringLiteral("999,999")) + 84;
    setMinimumWidth(std::max(270, filters_w));
}

ControlSidebar::~ControlSidebar() {
    if (impl_ != nullptr) {
        impl_->hop_watcher.disconnect();
        impl_->cancelPendingHopJob();
    }
}

void ControlSidebar::setDataset(
    const storage::MappedGraphStore* store,
    const storage::ArticleDatabase* db) {
    impl_->cancelPendingHopJob();

    impl_->store = store;
    impl_->db = db;
    impl_->selected_doc_id = core::kInvalidDocId;
    impl_->explicit_start_id = core::kInvalidDocId;
    impl_->explicit_target_id = core::kInvalidDocId;
    impl_->has_hop_result = false;
    impl_->last_hop_result = {};
    impl_->class_counts.fill(0u);
    impl_->lcc_count = 0u;
    impl_->community_count = 0u;

    if (store != nullptr && store->isLoaded()) {
        const auto& graph = store->graph();
        impl_->search_ranker = std::make_unique<core::DefaultSearchRanker>(graph);

        std::vector<std::uint8_t> seen_communities(65536u, 0u);
        std::uint32_t unique_comms = 0u;
        for (core::DocId id = 0u; id < graph.nodeCount(); ++id) {
            const auto& meta = graph.meta(id);
            const auto cls_idx = static_cast<std::size_t>(meta.structuralClassEnum());
            if (cls_idx < impl_->class_counts.size()) {
                ++impl_->class_counts[cls_idx];
            }
            if (meta.isInLargestComponent()) {
                ++impl_->lcc_count;
            }
            if (seen_communities[meta.community_id] == 0u) {
                seen_communities[meta.community_id] = 1u;
                ++unique_comms;
            }
        }
        impl_->community_count = unique_comms;
        impl_->leaderboard_model->setGraph(&graph);
    } else {
        impl_->search_ranker.reset();
        impl_->leaderboard_model->setGraph(nullptr);
    }

    for (theme::ThemedCheckBox* cb : impl_->class_checks) {
        if (cb != nullptr) {
            const QSignalBlocker blocker(cb);
            cb->setChecked(true);
        }
    }
    if (impl_->primary_cat_combo != nullptr) {
        const QSignalBlocker blocker(impl_->primary_cat_combo);
        impl_->primary_cat_combo->setCurrentIndex(0);
    }
    if (impl_->leaderboard_cat_combo != nullptr) {
        const QSignalBlocker blocker(impl_->leaderboard_cat_combo);
        impl_->leaderboard_cat_combo->setCurrentIndex(0);
    }
    if (impl_->leaderboard_model != nullptr) {
        impl_->leaderboard_model->setCategoryFilter(-1);
    }
    if (impl_->leaderboard_view != nullptr) {
        impl_->leaderboard_view->sortByColumn(kColInDegree, Qt::DescendingOrder);
    }

    impl_->populateRawCategories();
    if (impl_->raw_cat_status_label != nullptr) {
        impl_->raw_cat_status_label->clear();
        impl_->raw_cat_status_label->setVisible(false);
    }
    if (impl_->search_debounce_timer != nullptr) {
        impl_->search_debounce_timer->stop();
    }
    impl_->search_pending = false;
    if (impl_->search_edit != nullptr) {
        const QSignalBlocker blocker(impl_->search_edit);
        impl_->search_edit->clear();
    }
    impl_->results_list->clear();
    impl_->search_status_label->clear();
    impl_->search_status_label->setVisible(false);
    if (impl_->search_stack != nullptr) {
        impl_->search_stack->setCurrentIndex(0);
    }

    impl_->clearShortestPath();
    impl_->clearHops();

    impl_->updateClassCheckboxLabels();
    impl_->updateDatasetStats();
    impl_->updateSelectedControls();
}

void ControlSidebar::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;
    impl_->applyThemeIcons();
}

void ControlSidebar::setSelectedNode(core::DocId doc_id) {
    impl_->selected_doc_id = doc_id;
    impl_->updateSelectedControls();
}

void ControlSidebar::setRawCategoryFilter(const QString& raw_category) {
    if (impl_->tabs != nullptr) {
        impl_->tabs->setCurrentIndex(kFiltersTabIndex);
    }
    if (impl_->raw_cat_combo != nullptr) {
        const QSignalBlocker blocker(impl_->raw_cat_combo);
        const int idx = impl_->raw_cat_combo->findText(raw_category, Qt::MatchExactly);
        if (idx >= 0) {
            impl_->raw_cat_combo->setCurrentIndex(idx);
        } else {
            impl_->raw_cat_combo->setCurrentIndex(-1);
            impl_->raw_cat_combo->setEditText(raw_category);
        }
    }
    impl_->applyRawCategoryHighlight();
}

void ControlSidebar::syncColorMode(graph::ColorMode mode) {
    if (mode != graph::ColorMode::HopDistance) {
        impl_->pre_hop_color_mode = mode;
    }
    if (impl_->color_mode_combo != nullptr) {
        const QSignalBlocker blocker(impl_->color_mode_combo);
        const int idx = impl_->color_mode_combo->findData(static_cast<int>(mode));
        if (idx >= 0) {
            impl_->color_mode_combo->setCurrentIndex(idx);
        }
    }
    impl_->updateClearHopsAvailability();
}

void ControlSidebar::syncNodeSizingMode(graph::NodeSizingMode mode) {
    if (impl_->sizing_mode_combo == nullptr) {
        return;
    }
    const QSignalBlocker blocker(impl_->sizing_mode_combo);
    const int idx = impl_->sizing_mode_combo->findData(static_cast<int>(mode));
    if (idx >= 0) {
        impl_->sizing_mode_combo->setCurrentIndex(idx);
    }
}

void ControlSidebar::ensureStructuralClassChecked(core::StructuralClass cls) {
    const auto idx = static_cast<std::size_t>(cls);
    if (idx < impl_->class_checks.size() && impl_->class_checks[idx] != nullptr &&
        !impl_->class_checks[idx]->isChecked()) {
        impl_->class_checks[idx]->setChecked(true);
    }
}

void ControlSidebar::clearHops() {
    impl_->clearHops();
}

void ControlSidebar::clearShortestPath() {
    impl_->clearShortestPath();
}

std::uint8_t ControlSidebar::structuralClassMask() const noexcept {
    return impl_->computeStructuralMask();
}

}  // namespace wiki::ui::sidebar
