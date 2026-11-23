#include "ui/sidebar/control_sidebar.hpp"

#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QAbstractItemView>
#include <QAbstractTableModel>
#include <QAction>
#include <QButtonGroup>
#include <QCheckBox>
#include <QComboBox>
#include <QFont>
#include <QFrame>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QTabWidget>
#include <QTableView>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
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

class CollapsibleSection final : public QWidget {
public:
    CollapsibleSection(
        const QString& title,
        bool expanded,
        std::string_view fixed_icon_name = {},
        QWidget* parent = nullptr)
        : QWidget(parent),
          fixed_icon_name_(fixed_icon_name),
          expanded_(expanded) {
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(0, 2, 0, 2);
        root->setSpacing(4);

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
        body_layout_->setContentsMargins(4, 2, 2, 6);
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

    void setExpanded(bool expanded) {
        if (header_btn_ != nullptr && header_btn_->isChecked() != expanded) {
            header_btn_->setChecked(expanded);
        }
    }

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
                    return QString::number(meta.in_degree);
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
            return toQString(std::format(
                "{} | {} | {} | In: {} | Out: {} | PR: {:.3f}%",
                title,
                core::structuralClassName(meta.structuralClassEnum()),
                core::categoryName(meta.primary_category_id),
                meta.in_degree,
                meta.out_degree,
                static_cast<double>(meta.pagerank_score) * 100.0));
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

            // Default: kColInDegree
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

    // Async 1-10 hop wavefront state (guarded by monotonic generation).
    std::uint64_t hop_generation = 0u;
    std::uint64_t active_hop_generation = 0u;
    QFutureWatcher<core::HopWavefrontResult> hop_watcher;
    core::HopWavefrontResult last_hop_result;
    bool has_hop_result = false;

    ControlSidebar* owner = nullptr;
    QTabWidget* tabs = nullptr;
    std::vector<CollapsibleSection*> sections;

    // Tab 1: Search & Leaderboard
    QLineEdit* search_edit = nullptr;
    QAction* search_icon_action = nullptr;
    QPushButton* title_mode_btn = nullptr;
    QPushButton* fts_mode_btn = nullptr;
    QPushButton* search_exec_btn = nullptr;
    QLabel* search_status_label = nullptr;
    QListWidget* results_list = nullptr;
    theme::ThemedComboBox* leaderboard_cat_combo = nullptr;
    QTableView* leaderboard_view = nullptr;
    LeaderboardModel* leaderboard_model = nullptr;

    // Tab 2: Filters
    theme::ThemedComboBox* color_mode_combo = nullptr;
    theme::ThemedComboBox* sizing_mode_combo = nullptr;
    std::array<QCheckBox*, core::kStructuralClassCount> class_checks{};
    theme::ThemedComboBox* primary_cat_combo = nullptr;
    theme::ThemedComboBox* raw_cat_combo = nullptr;
    QPushButton* raw_cat_apply_btn = nullptr;
    QPushButton* raw_cat_clear_btn = nullptr;
    QLabel* raw_cat_status_label = nullptr;
    QLabel* dataset_stats_label = nullptr;

    // Tab 3: Paths & 1-10 Hop Explorer
    QLineEdit* path_start_edit = nullptr;
    QPushButton* path_use_start_btn = nullptr;
    QLineEdit* path_target_edit = nullptr;
    QPushButton* path_use_target_btn = nullptr;
    QCheckBox* exclude_disambig_cb = nullptr;
    QCheckBox* exclude_lists_cb = nullptr;
    QPushButton* find_path_btn = nullptr;
    QPushButton* clear_path_btn = nullptr;
    QLabel* path_result_label = nullptr;
    QListWidget* path_list = nullptr;

    QLabel* hop_source_label = nullptr;
    QPushButton* compute_hops_btn = nullptr;
    QTableWidget* hop_table = nullptr;
    QLabel* hop_articles_hdr = nullptr;
    QListWidget* hop_articles_list = nullptr;

    void buildUi() {
        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(6, 6, 6, 6);
        root->setSpacing(6);

        tabs = new QTabWidget(owner);
        tabs->setDocumentMode(false);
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
        applyThemeIcons();
    }

    QWidget* buildSearchTab(QWidget* parent) {
        auto* tab = new QWidget(parent);
        auto* layout = new QVBoxLayout(tab);
        layout->setContentsMargins(8, 8, 8, 8);
        layout->setSpacing(6);

        auto* search_row = new QHBoxLayout();
        search_row->setSpacing(4);
        search_edit = new QLineEdit(tab);
        search_edit->setPlaceholderText(QStringLiteral("Search articles..."));
        search_edit->setClearButtonEnabled(true);
        search_icon_action = search_edit->addAction(QIcon(), QLineEdit::LeadingPosition);
        search_row->addWidget(search_edit, 1);

        search_exec_btn = new QPushButton(QStringLiteral("Search"), tab);
        search_exec_btn->setToolTip(QStringLiteral("Execute search query"));
        search_row->addWidget(search_exec_btn);
        layout->addLayout(search_row);

        auto* mode_row = new QHBoxLayout();
        mode_row->setSpacing(4);
        auto* mode_group = new QButtonGroup(tab);
        mode_group->setExclusive(true);

        title_mode_btn = new QPushButton(QStringLiteral("Titles"), tab);
        title_mode_btn->setToolTip(QStringLiteral("Search article titles (prefix & substring)"));
        title_mode_btn->setCheckable(true);
        title_mode_btn->setChecked(true);

        fts_mode_btn = new QPushButton(QStringLiteral("Full Text"), tab);
        fts_mode_btn->setToolTip(QStringLiteral("Full-text search across article bodies (FTS5)"));
        fts_mode_btn->setCheckable(true);

        mode_group->addButton(title_mode_btn);
        mode_group->addButton(fts_mode_btn);
        mode_row->addWidget(title_mode_btn, 1);
        mode_row->addWidget(fts_mode_btn, 1);
        layout->addLayout(mode_row);

        search_status_label = new QLabel(tab);
        search_status_label->setProperty("secondary", true);
        search_status_label->setWordWrap(true);
        search_status_label->setVisible(false);
        layout->addWidget(search_status_label);

        results_list = new QListWidget(tab);
        results_list->setAlternatingRowColors(true);
        results_list->setMinimumHeight(110);
        results_list->setMaximumHeight(220);
        results_list->setVisible(false);
        layout->addWidget(results_list);

        auto* leaderboard_sec = new CollapsibleSection(
            QStringLiteral("Most Linked Leaderboard"), true, "trophy", tab);
        sections.push_back(leaderboard_sec);
        {
            auto* cat_row = new QHBoxLayout();
            cat_row->setSpacing(6);
            auto* cat_lbl = new QLabel(QStringLiteral("Category"), leaderboard_sec->bodyWidget());
            cat_lbl->setProperty("secondary", true);
            leaderboard_cat_combo = new theme::ThemedComboBox(leaderboard_sec->bodyWidget());
            leaderboard_cat_combo->addItem(QStringLiteral("All Categories"), -1);
            for (std::uint8_t c = 0u; c < static_cast<std::uint8_t>(core::kTopCategoryCount); ++c) {
                leaderboard_cat_combo->addItem(
                    toQString(core::categoryName(c)), static_cast<int>(c));
            }
            cat_row->addWidget(cat_lbl);
            cat_row->addWidget(leaderboard_cat_combo, 1);
            leaderboard_sec->bodyLayout()->addLayout(cat_row);

            leaderboard_model = new LeaderboardModel(tab);
            leaderboard_view = new QTableView(leaderboard_sec->bodyWidget());
            leaderboard_view->setModel(leaderboard_model);
            leaderboard_view->setAlternatingRowColors(true);
            leaderboard_view->setSelectionBehavior(QAbstractItemView::SelectRows);
            leaderboard_view->setSelectionMode(QAbstractItemView::SingleSelection);
            leaderboard_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
            leaderboard_view->setWordWrap(false);
            leaderboard_view->setTextElideMode(Qt::ElideRight);
            leaderboard_view->verticalHeader()->setVisible(false);
            leaderboard_view->verticalHeader()->setDefaultSectionSize(24);
            QHeaderView* header = leaderboard_view->horizontalHeader();
            header->setStretchLastSection(false);
            header->setMinimumSectionSize(36);
            header->setSectionResizeMode(kColTitle, QHeaderView::Stretch);
            header->setSectionResizeMode(kColInDegree, QHeaderView::Fixed);
            header->setSectionResizeMode(kColPageRank, QHeaderView::Fixed);
            header->resizeSection(kColInDegree, 54);
            header->resizeSection(kColPageRank, 58);
            leaderboard_view->setSortingEnabled(true);
            leaderboard_view->sortByColumn(kColInDegree, Qt::DescendingOrder);
            leaderboard_view->setMinimumHeight(180);
            leaderboard_sec->bodyLayout()->addWidget(leaderboard_view, 1);
        }
        layout->addWidget(leaderboard_sec, 1);

        QObject::connect(search_edit, &QLineEdit::textChanged, owner, [this](const QString&) {
            if (isTitleSearchMode()) {
                executeTitleSearch();
            } else if (search_edit->text().trimmed().isEmpty()) {
                results_list->clear();
                results_list->setVisible(false);
                search_status_label->setVisible(false);
            }
        });

        QObject::connect(search_edit, &QLineEdit::returnPressed, owner, [this]() {
            if (isTitleSearchMode()) {
                if (results_list->isVisible() && results_list->count() > 0) {
                    QListWidgetItem* item = results_list->currentItem();
                    if (item == nullptr) {
                        item = results_list->item(0);
                    }
                    openListWidgetItem(item);
                } else {
                    executeTitleSearch();
                }
            } else {
                executeFullTextSearch();
            }
        });

        QObject::connect(search_exec_btn, &QPushButton::clicked, owner, [this]() {
            if (isTitleSearchMode()) {
                executeTitleSearch();
            } else {
                executeFullTextSearch();
            }
        });

        QObject::connect(title_mode_btn, &QPushButton::toggled, owner, [this](bool checked) {
            if (checked) {
                search_edit->setPlaceholderText(QStringLiteral("Search articles by title..."));
                executeTitleSearch();
            } else {
                search_edit->setPlaceholderText(QStringLiteral("Full-text search (press Enter)..."));
                results_list->clear();
                results_list->setVisible(false);
                if (!search_edit->text().trimmed().isEmpty()) {
                    search_status_label->setText(
                        QStringLiteral("Press Enter or click Search to query FTS5 index."));
                    search_status_label->setVisible(true);
                } else {
                    search_status_label->setVisible(false);
                }
            }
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
        layout->setContentsMargins(8, 8, 8, 8);
        layout->setSpacing(6);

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
            new CollapsibleSection(QStringLiteral("Structural Classes"), true, {}, content);
        sections.push_back(struct_sec);
        {
            auto* preset_row = new QHBoxLayout();
            preset_row->setSpacing(4);
            auto* all_btn = new QPushButton(QStringLiteral("All"), struct_sec->bodyWidget());
            auto* main_btn = new QPushButton(QStringLiteral("Main"), struct_sec->bodyWidget());
            auto* anom_btn = new QPushButton(QStringLiteral("Anomalies"), struct_sec->bodyWidget());
            preset_row->addWidget(all_btn, 1);
            preset_row->addWidget(main_btn, 1);
            preset_row->addWidget(anom_btn, 1);
            struct_sec->bodyLayout()->addLayout(preset_row);

            for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
                auto* cb = new QCheckBox(struct_sec->bodyWidget());
                cb->setChecked(true);
                cb->setFont(mono_font);
                class_checks[i] = cb;
                struct_sec->bodyLayout()->addWidget(cb);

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
            new CollapsibleSection(QStringLiteral("Category Filter"), true, {}, content);
        sections.push_back(cat_sec);
        {
            auto* top_lbl = new QLabel(QStringLiteral("Top-Level Subject"), cat_sec->bodyWidget());
            top_lbl->setProperty("secondary", true);
            cat_sec->bodyLayout()->addWidget(top_lbl);

            primary_cat_combo = new theme::ThemedComboBox(cat_sec->bodyWidget());
            primary_cat_combo->addItem(QStringLiteral("All Categories"), -1);
            for (std::uint8_t c = 0u; c < static_cast<std::uint8_t>(core::kTopCategoryCount); ++c) {
                primary_cat_combo->addItem(toQString(core::categoryName(c)), static_cast<int>(c));
            }
            cat_sec->bodyLayout()->addWidget(primary_cat_combo);

            auto* raw_lbl =
                new QLabel(QStringLiteral("Raw SimpleWiki Category"), cat_sec->bodyWidget());
            raw_lbl->setProperty("secondary", true);
            cat_sec->bodyLayout()->addWidget(raw_lbl);

            raw_cat_combo = new theme::ThemedComboBox(cat_sec->bodyWidget());
            raw_cat_combo->setEditable(true);
            raw_cat_combo->setInsertPolicy(QComboBox::NoInsert);
            if (raw_cat_combo->lineEdit() != nullptr) {
                raw_cat_combo->lineEdit()->setPlaceholderText(
                    QStringLiteral("Select or type raw category..."));
                raw_cat_combo->lineEdit()->setClearButtonEnabled(true);
            }
            cat_sec->bodyLayout()->addWidget(raw_cat_combo);

            auto* btn_row = new QHBoxLayout();
            btn_row->setSpacing(4);
            raw_cat_apply_btn = new QPushButton(QStringLiteral("Apply"), cat_sec->bodyWidget());
            raw_cat_clear_btn = new QPushButton(QStringLiteral("Clear"), cat_sec->bodyWidget());
            btn_row->addWidget(raw_cat_apply_btn, 1);
            btn_row->addWidget(raw_cat_clear_btn, 1);
            cat_sec->bodyLayout()->addLayout(btn_row);

            raw_cat_status_label = new QLabel(cat_sec->bodyWidget());
            raw_cat_status_label->setProperty("secondary", true);
            raw_cat_status_label->setProperty("mono", true);
            raw_cat_status_label->setFont(mono_font);
            raw_cat_status_label->setWordWrap(true);
            raw_cat_status_label->setVisible(false);
            cat_sec->bodyLayout()->addWidget(raw_cat_status_label);
        }
        layout->addWidget(cat_sec);

        auto* stats_sec =
            new CollapsibleSection(QStringLiteral("Dataset Summary"), false, {}, content);
        sections.push_back(stats_sec);
        {
            auto* stats_card = new QFrame(stats_sec->bodyWidget());
            stats_card->setProperty("card", true);
            auto* stats_layout = new QVBoxLayout(stats_card);
            stats_layout->setContentsMargins(8, 8, 8, 8);
            stats_layout->setSpacing(4);

            dataset_stats_label = new QLabel(stats_card);
            dataset_stats_label->setProperty("mono", true);
            dataset_stats_label->setProperty("secondary", true);
            dataset_stats_label->setFont(mono_font);
            dataset_stats_label->setWordWrap(true);
            stats_layout->addWidget(dataset_stats_label);

            stats_sec->bodyLayout()->addWidget(stats_card);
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
        layout->setContentsMargins(8, 8, 8, 8);
        layout->setSpacing(6);

        const QFont mono_font(fonts.mono_family, 9);

        auto* path_sec =
            new CollapsibleSection(QStringLiteral("Pairwise Shortest Path"), true, "route", content);
        sections.push_back(path_sec);
        {
            auto* start_row = new QHBoxLayout();
            start_row->setSpacing(4);
            path_start_edit = new QLineEdit(path_sec->bodyWidget());
            path_start_edit->setPlaceholderText(QStringLiteral("Start article..."));
            path_start_edit->setClearButtonEnabled(true);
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
            path_target_edit->setClearButtonEnabled(true);
            path_use_target_btn =
                new QPushButton(QStringLiteral("Use Selected"), path_sec->bodyWidget());
            path_use_target_btn->setToolTip(QStringLiteral("Set Target to currently selected node"));
            target_row->addWidget(path_target_edit, 1);
            target_row->addWidget(path_use_target_btn);
            path_sec->bodyLayout()->addLayout(target_row);

            exclude_disambig_cb =
                new QCheckBox(QStringLiteral("Exclude Disambiguation"), path_sec->bodyWidget());
            exclude_lists_cb =
                new QCheckBox(QStringLiteral("Exclude Lists"), path_sec->bodyWidget());
            path_sec->bodyLayout()->addWidget(exclude_disambig_cb);
            path_sec->bodyLayout()->addWidget(exclude_lists_cb);

            auto* btn_row = new QHBoxLayout();
            btn_row->setSpacing(4);
            find_path_btn = new QPushButton(QStringLiteral("Find Path"), path_sec->bodyWidget());
            find_path_btn->setProperty("accent", true);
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
            QStringLiteral("1-10 Hop Separation Explorer"), true, "radar", content);
        sections.push_back(hop_sec);
        {
            hop_source_label = new QLabel(hop_sec->bodyWidget());
            hop_source_label->setProperty("secondary", true);
            hop_source_label->setWordWrap(true);
            hop_sec->bodyLayout()->addWidget(hop_source_label);

            compute_hops_btn = new QPushButton(
                QStringLiteral("Compute 1-10 Hops from Selected"), hop_sec->bodyWidget());
            hop_sec->bodyLayout()->addWidget(compute_hops_btn);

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
            hop_sec->bodyLayout()->addWidget(hop_table);

            hop_articles_hdr = new QLabel(hop_sec->bodyWidget());
            hop_articles_hdr->setProperty("secondary", true);
            hop_articles_hdr->setVisible(false);
            hop_sec->bodyLayout()->addWidget(hop_articles_hdr);

            hop_articles_list = new QListWidget(hop_sec->bodyWidget());
            hop_articles_list->setAlternatingRowColors(true);
            hop_articles_list->setUniformItemSizes(true);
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

    void applyThemeIcons() {
        const QColor fg = palette.text_primary;
        const QColor muted = palette.text_muted;
        const QColor secondary = palette.text_secondary;

        if (tabs != nullptr) {
            tabs->setTabIcon(
                kSearchTabIndex, theme::IconLoader::tintedIcon("search", fg, 15));
            tabs->setTabIcon(
                kFiltersTabIndex, theme::IconLoader::tintedIcon("sliders-horizontal", fg, 15));
            tabs->setTabIcon(
                kPathsTabIndex, theme::IconLoader::tintedIcon("route", fg, 15));
        }
        if (search_icon_action != nullptr) {
            search_icon_action->setIcon(theme::IconLoader::tintedIcon("search", muted, 15));
        }
        if (search_exec_btn != nullptr) {
            search_exec_btn->setIcon(theme::IconLoader::tintedIcon("search", fg, 14));
        }
        if (path_use_start_btn != nullptr) {
            path_use_start_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, 14));
        }
        if (path_use_target_btn != nullptr) {
            path_use_target_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, 14));
        }
        if (compute_hops_btn != nullptr) {
            compute_hops_btn->setIcon(theme::IconLoader::tintedIcon("radar", fg, 15));
        }
        for (CollapsibleSection* sec : sections) {
            if (sec != nullptr) {
                sec->setIconColor(secondary);
            }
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
    }

    [[nodiscard]] bool isTitleSearchMode() const noexcept {
        return title_mode_btn == nullptr || title_mode_btn->isChecked();
    }

    [[nodiscard]] bool hasLoadedGraph() const noexcept {
        return store != nullptr && store->isLoaded();
    }

    void executeTitleSearch() {
        const QString trimmed = search_edit->text().trimmed();
        results_list->clear();
        search_status_label->setVisible(false);

        if (trimmed.isEmpty() || !hasLoadedGraph() || search_ranker == nullptr) {
            results_list->setVisible(false);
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
            const std::string_view title = graph.title(doc_id);
            const auto& meta = graph.meta(doc_id);
            auto* item = new QListWidgetItem(toQString(title), results_list);
            item->setData(Qt::UserRole, static_cast<quint32>(doc_id));
            item->setData(
                Qt::ToolTipRole,
                toQString(std::format(
                    "{} | In: {} | Out: {} | {}",
                    title,
                    meta.in_degree,
                    meta.out_degree,
                    core::structuralClassName(meta.structuralClassEnum()))));
        }

        const bool any = results_list->count() > 0;
        results_list->setVisible(any);
        if (!any) {
            search_status_label->setText(QStringLiteral("No matching article titles."));
            search_status_label->setVisible(true);
        }
    }

    void executeFullTextSearch() {
        const QString trimmed = search_edit->text().trimmed();
        results_list->clear();
        results_list->setVisible(false);

        if (trimmed.isEmpty()) {
            search_status_label->setVisible(false);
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
                QStringLiteral("%1\nBM25: %2\n%3")
                    .arg(title)
                    .arg(hit.bm25_score, 0, 'f', 3)
                    .arg(snippet));
        }

        const int count = results_list->count();
        results_list->setVisible(count > 0);
        if (count == 0) {
            search_status_label->setText(QStringLiteral("No full-text matches found."));
            search_status_label->setVisible(true);
        } else {
            search_status_label->setText(
                QStringLiteral("Showing %1 full-text result(s).").arg(count));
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
            if (class_checks[i] == nullptr) {
                continue;
            }
            const auto cls = static_cast<core::StructuralClass>(i);
            const std::string label = std::format(
                "{:<22} {:>7}",
                core::structuralClassName(cls),
                class_counts[i]);
            class_checks[i]->setText(toQString(label));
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
        const std::string text = std::format(
            "Nodes:       {:>10}\n"
            "Edges:       {:>10}\n"
            "LCC Nodes:   {:>10} ({:.1f}%)\n"
            "Communities: {:>10}",
            n,
            graph.edgeCount(),
            lcc_count,
            lcc_pct,
            community_count);
        dataset_stats_label->setText(toQString(text));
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
                QStringLiteral("%1 (%2 articles)").arg(cat_name).arg(entry.article_count),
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

        raw_cat_status_label->setText(
            QStringLiteral("Highlighted %1 article(s) in '%2'.").arg(res->size()).arg(cat));
        raw_cat_status_label->setVisible(true);
        emit owner->highlightSubsetChanged(*res);
        emit owner->statusMessageRequested(
            QStringLiteral("Category '%1': %2 article(s) highlighted.").arg(cat).arg(res->size()),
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
                QStringLiteral("Could not resolve start article '%1'.").arg(start_text));
            path_result_label->setVisible(true);
            emit owner->shortestPathHighlighted({});
            return;
        }

        const core::DocId target_id = resolveArticleQuery(target_text, explicit_target_id);
        if (!store->graph().validDoc(target_id)) {
            path_result_label->setText(
                QStringLiteral("Could not resolve target article '%1'.").arg(target_text));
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
            QStringLiteral("Shortest path: %1 hop(s) (%2 -> %3)")
                .arg(res.distance)
                .arg(start_title, target_title));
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
            hop_table->item(row, 1)->setText(QString::number(level.total_count));
            hop_table->item(row, 2)->setText(toQString(std::format("{:.2f}%", pct)));
        }

        hop_articles_list->clear();
        hop_articles_list->setVisible(false);
        hop_articles_hdr->setVisible(false);

        emit owner->hopDistancesComputed(last_hop_result.distances);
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
            const auto& meta = graph.meta(doc_id);
            const std::string label =
                std::format("{}  (in: {})", graph.title(doc_id), meta.in_degree);
            auto* item = new QListWidgetItem(toQString(label), hop_articles_list);
            item->setData(Qt::UserRole, static_cast<quint32>(doc_id));
        }

        hop_articles_hdr->setText(
            QStringLiteral("Hop %1 Top Articles (%2 of %3)")
                .arg(level.depth)
                .arg(level.top_ranked.size())
                .arg(level.total_count));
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

    for (QCheckBox* cb : impl_->class_checks) {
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
    if (impl_->search_edit != nullptr) {
        const QSignalBlocker blocker(impl_->search_edit);
        impl_->search_edit->clear();
    }
    impl_->results_list->clear();
    impl_->results_list->setVisible(false);
    impl_->search_status_label->setVisible(false);

    impl_->clearShortestPath();
    impl_->resetHopTableRows();
    impl_->hop_articles_list->clear();
    impl_->hop_articles_list->setVisible(false);
    impl_->hop_articles_hdr->setVisible(false);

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
    if (impl_->color_mode_combo == nullptr) {
        return;
    }
    const QSignalBlocker blocker(impl_->color_mode_combo);
    const int idx = impl_->color_mode_combo->findData(static_cast<int>(mode));
    if (idx >= 0) {
        impl_->color_mode_combo->setCurrentIndex(idx);
    }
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

std::uint8_t ControlSidebar::structuralClassMask() const noexcept {
    return impl_->computeStructuralMask();
}

}  // namespace wiki::ui::sidebar
