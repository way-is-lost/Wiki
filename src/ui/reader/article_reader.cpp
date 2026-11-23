#include "ui/reader/article_reader.hpp"

#include "core/csr_graph.hpp"
#include "ui/theme/icon_loader.hpp"

#include <nlohmann/json.hpp>

#include <QAbstractItemView>
#include <QAbstractListModel>
#include <QEvent>
#include <QFont>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QListView>
#include <QListWidget>
#include <QListWidgetItem>
#include <QModelIndex>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSize>
#include <QSplitter>
#include <QStringList>
#include <QTabWidget>
#include <QTextBrowser>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QVBoxLayout>
#include <QVariant>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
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
constexpr int kDefaultInspectorHeight = 190;
constexpr int kMinInspectorHeight = 110;
constexpr int kDefaultTocWidth = 175;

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

[[nodiscard]] QString formatStructuralClassDisplay(core::StructuralClass cls) {
    switch (cls) {
        case core::StructuralClass::Normal:
            return QStringLiteral("Normal");
        case core::StructuralClass::Orphan:
            return QStringLiteral("Orphan");
        case core::StructuralClass::DeadEnd:
            return QStringLiteral("Dead End");
        case core::StructuralClass::DeadEndOrphan:
            return QStringLiteral("Dead-End Orphan");
        case core::StructuralClass::OrphanGroup:
            return QStringLiteral("Orphan Group");
        case core::StructuralClass::DisguisedDeadEnd:
            return QStringLiteral("Disguised Dead End");
        case core::StructuralClass::DisguisedDeadEndOrphan:
            return QStringLiteral("Disguised Dead-End Orphan");
    }
    return QStringLiteral("Unknown");
}

[[nodiscard]] int readJsonInt(const nlohmann::json& obj, const char* key, int fallback) noexcept {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_number_integer()) {
        return it->get<int>();
    }
    return fallback;
}

[[nodiscard]] std::string readJsonString(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return {};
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

        if (role == Qt::DisplayRole || role == Qt::ToolTipRole) {
            const std::string_view neighbor_title = graph_->title(neighbor_id);
            const auto& neighbor_meta = graph_->meta(neighbor_id);
            const core::EdgeDirection edge_dir = graph_->classifyEdge(origin_id_, neighbor_id);
            const bool is_mutual = (edge_dir == core::EdgeDirection::Mutual);

            if (role == Qt::DisplayRole) {
                const char* dir_tag =
                    is_mutual ? "Mutual"
                              : (direction_ == NeighborDirection::Outgoing ? "Out" : "In");
                return toQString(std::format(
                    "{}  [{} | In: {}]", neighbor_title, dir_tag, neighbor_meta.in_degree));
            }
            return toQString(std::format(
                "{} | {} | In: {} | Out: {} | {}",
                neighbor_title,
                is_mutual ? "Mutual"
                          : (direction_ == NeighborDirection::Outgoing ? "Outgoing" : "Incoming"),
                neighbor_meta.in_degree,
                neighbor_meta.out_degree,
                core::structuralClassName(neighbor_meta.structuralClassEnum())));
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

}  // namespace

struct ArticleReader::Impl {
    ArticleReader* owner = nullptr;
    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();

    const storage::MappedGraphStore* store = nullptr;
    const storage::ArticleDatabase* db = nullptr;

    core::DocId current_doc_id = core::kInvalidDocId;
    QString current_raw_body_html;
    std::vector<core::DocId> nav_history;
    std::optional<std::size_t> history_idx;
    int zoom_percent = 100;
    bool race_mode_locked = false;
    int saved_inspector_height = kDefaultInspectorHeight;

    // Toolbar controls (Qt parented)
    QToolButton* back_btn = nullptr;
    QToolButton* forward_btn = nullptr;
    QToolButton* focus_graph_btn = nullptr;
    QToolButton* toc_toggle_btn = nullptr;
    QToolButton* inspector_toggle_btn = nullptr;
    QToolButton* zoom_out_btn = nullptr;
    QToolButton* zoom_reset_btn = nullptr;
    QToolButton* zoom_in_btn = nullptr;

    // Header labels (Qt parented)
    QLabel* title_label = nullptr;
    QWidget* meta_widget = nullptr;
    QLabel* category_badge = nullptr;
    QLabel* class_badge = nullptr;
    QLabel* meta_label = nullptr;

    // Reader splitters & content widgets (Qt parented)
    QSplitter* vertical_splitter = nullptr;
    QSplitter* horizontal_splitter = nullptr;
    QTreeWidget* toc_tree = nullptr;
    QTextBrowser* reader_browser = nullptr;

    // Bidirectional Link Inspector (Qt parented)
    QTabWidget* inspector_tabs = nullptr;
    QListView* outgoing_view = nullptr;
    QListView* incoming_view = nullptr;
    QListWidget* categories_list = nullptr;
    NeighborListModel* outgoing_model = nullptr;
    NeighborListModel* incoming_model = nullptr;

    void buildUi() {
        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(8, 6, 8, 8);
        root->setSpacing(6);

        auto* toolbar = new QHBoxLayout();
        toolbar->setContentsMargins(0, 0, 0, 0);
        toolbar->setSpacing(4);

        back_btn = makeIconToolButton(owner, QStringLiteral("Back"));
        forward_btn = makeIconToolButton(owner, QStringLiteral("Forward"));
        focus_graph_btn = makeIconToolButton(owner, QStringLiteral("Focus article on graph"));
        toc_toggle_btn = makeIconToolButton(
            owner, QStringLiteral("Toggle Table of Contents"), true, true);
        inspector_toggle_btn = makeIconToolButton(
            owner, QStringLiteral("Toggle Bidirectional Link Inspector"), true, false);

        zoom_out_btn = makeIconToolButton(owner, QStringLiteral("Zoom out (Ctrl+-)"));

        zoom_reset_btn = new QToolButton(owner);
        zoom_reset_btn->setToolTip(QStringLiteral("Reset zoom (Ctrl+0)"));
        zoom_reset_btn->setAutoRaise(true);
        zoom_reset_btn->setProperty("mono", true);
        zoom_reset_btn->setFont(QFont(fonts.mono_family, 9));
        zoom_reset_btn->setText(QStringLiteral("100%"));

        zoom_in_btn = makeIconToolButton(owner, QStringLiteral("Zoom in (Ctrl++)"));

        toolbar->addWidget(back_btn);
        toolbar->addWidget(forward_btn);
        toolbar->addWidget(focus_graph_btn);
        toolbar->addWidget(toc_toggle_btn);
        toolbar->addWidget(inspector_toggle_btn);
        toolbar->addStretch(1);
        toolbar->addWidget(zoom_out_btn);
        toolbar->addWidget(zoom_reset_btn);
        toolbar->addWidget(zoom_in_btn);
        root->addLayout(toolbar);

        auto* header_layout = new QVBoxLayout();
        header_layout->setContentsMargins(2, 2, 2, 2);
        header_layout->setSpacing(5);

        title_label = new QLabel(owner);
        title_label->setWordWrap(true);
        title_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        QFont title_font(fonts.sans_family, 14);
        title_font.setWeight(QFont::DemiBold);
        title_label->setFont(title_font);
        title_label->setStyleSheet(QStringLiteral("font-size: 18px; font-weight: 600;"));
        header_layout->addWidget(title_label);

        meta_widget = new QWidget(owner);
        auto* meta_layout = new QVBoxLayout(meta_widget);
        meta_layout->setContentsMargins(0, 0, 0, 0);
        meta_layout->setSpacing(4);

        auto* badge_row = new QHBoxLayout();
        badge_row->setContentsMargins(0, 0, 0, 0);
        badge_row->setSpacing(6);

        QFont badge_font(fonts.sans_family, 9);
        badge_font.setWeight(QFont::Medium);

        category_badge = new QLabel(meta_widget);
        category_badge->setProperty("badge", true);
        category_badge->setFont(badge_font);

        class_badge = new QLabel(meta_widget);
        class_badge->setProperty("badge", true);
        class_badge->setFont(badge_font);

        badge_row->addWidget(category_badge);
        badge_row->addWidget(class_badge);
        badge_row->addStretch(1);
        meta_layout->addLayout(badge_row);

        meta_label = new QLabel(meta_widget);
        meta_label->setWordWrap(true);
        meta_label->setProperty("secondary", true);
        meta_label->setProperty("mono", true);
        meta_label->setFont(QFont(fonts.mono_family, 9));
        meta_layout->addWidget(meta_label);

        meta_widget->setVisible(false);
        header_layout->addWidget(meta_widget);
        root->addLayout(header_layout);

        vertical_splitter = new QSplitter(Qt::Vertical, owner);
        vertical_splitter->setChildrenCollapsible(false);

        horizontal_splitter = new QSplitter(Qt::Horizontal, vertical_splitter);
        horizontal_splitter->setChildrenCollapsible(false);

        toc_tree = new QTreeWidget(horizontal_splitter);
        toc_tree->setHeaderHidden(true);
        toc_tree->setRootIsDecorated(true);
        toc_tree->setIndentation(14);
        toc_tree->setMinimumWidth(130);
        toc_tree->setMaximumWidth(300);
        toc_tree->setVisible(false);

        reader_browser = new QTextBrowser(horizontal_splitter);
        reader_browser->setOpenLinks(false);
        reader_browser->setOpenExternalLinks(false);
        reader_browser->viewport()->installEventFilter(new ReaderWheelZoomFilter(
            [this](int step_pct) { owner->setZoomPercent(zoom_percent + step_pct); },
            reader_browser));

        horizontal_splitter->addWidget(toc_tree);
        horizontal_splitter->addWidget(reader_browser);
        horizontal_splitter->setStretchFactor(0, 0);
        horizontal_splitter->setStretchFactor(1, 1);
        horizontal_splitter->setSizes({kDefaultTocWidth, 460});

        inspector_tabs = new QTabWidget(vertical_splitter);
        inspector_tabs->setMinimumHeight(kMinInspectorHeight);
        inspector_tabs->setVisible(false);

        outgoing_model = new NeighborListModel(NeighborDirection::Outgoing, inspector_tabs);
        incoming_model = new NeighborListModel(NeighborDirection::Incoming, inspector_tabs);

        outgoing_view = new QListView(inspector_tabs);
        outgoing_view->setModel(outgoing_model);
        outgoing_view->setUniformItemSizes(true);
        outgoing_view->setAlternatingRowColors(true);
        outgoing_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        outgoing_view->installEventFilter(new EnterKeyActivateFilter(
            [this]() { emitNeighborFromIndex(outgoing_model, outgoing_view->currentIndex()); },
            outgoing_view));

        incoming_view = new QListView(inspector_tabs);
        incoming_view->setModel(incoming_model);
        incoming_view->setUniformItemSizes(true);
        incoming_view->setAlternatingRowColors(true);
        incoming_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        incoming_view->installEventFilter(new EnterKeyActivateFilter(
            [this]() { emitNeighborFromIndex(incoming_model, incoming_view->currentIndex()); },
            incoming_view));

        categories_list = new QListWidget(inspector_tabs);
        categories_list->setUniformItemSizes(true);
        categories_list->setAlternatingRowColors(true);
        categories_list->installEventFilter(new EnterKeyActivateFilter(
            [this]() { emitCategoryFromItem(categories_list->currentItem()); },
            categories_list));

        inspector_tabs->addTab(outgoing_view, QStringLiteral("Outgoing (0)"));
        inspector_tabs->addTab(incoming_view, QStringLiteral("Referenced By (0)"));
        inspector_tabs->addTab(categories_list, QStringLiteral("Categories (0)"));

        vertical_splitter->addWidget(horizontal_splitter);
        vertical_splitter->addWidget(inspector_tabs);
        vertical_splitter->setStretchFactor(0, 1);
        vertical_splitter->setStretchFactor(1, 0);
        root->addWidget(vertical_splitter, 1);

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

        QObject::connect(toc_toggle_btn, &QToolButton::toggled, owner, [this](bool) {
            updateTocVisibility();
        });

        QObject::connect(inspector_toggle_btn, &QToolButton::toggled, owner, [this](bool checked) {
            setInspectorVisible(checked && !race_mode_locked);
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

        QObject::connect(
            reader_browser,
            &QTextBrowser::anchorClicked,
            owner,
            [this](const QUrl& url) { handleAnchorClicked(url); });

        QObject::connect(
            toc_tree,
            &QTreeWidget::itemClicked,
            owner,
            [this](QTreeWidgetItem* item, int) { scrollToTocItem(item); });

        QObject::connect(
            toc_tree,
            &QTreeWidget::itemActivated,
            owner,
            [this](QTreeWidgetItem* item, int) { scrollToTocItem(item); });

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

        QObject::connect(
            vertical_splitter,
            &QSplitter::splitterMoved,
            owner,
            [this](int, int) {
                if (inspector_tabs != nullptr && inspector_tabs->isVisible()) {
                    const QList<int> sizes = vertical_splitter->sizes();
                    if (sizes.size() == 2 && sizes[1] >= kMinInspectorHeight) {
                        saved_inspector_height = sizes[1];
                    }
                }
            });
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
    }

    void refreshIcons() {
        const QColor fg = palette.text_primary;
        back_btn->setIcon(theme::IconLoader::tintedIcon("arrow-left", fg, kToolbarIconPx));
        forward_btn->setIcon(theme::IconLoader::tintedIcon("arrow-right", fg, kToolbarIconPx));
        focus_graph_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, kToolbarIconPx));
        toc_toggle_btn->setIcon(theme::IconLoader::tintedIcon("list-tree", fg, kToolbarIconPx));
        inspector_toggle_btn->setIcon(theme::IconLoader::tintedIcon("link-2", fg, kToolbarIconPx));
        zoom_out_btn->setIcon(theme::IconLoader::tintedIcon("zoom-out", fg, kToolbarIconPx));
        zoom_in_btn->setIcon(theme::IconLoader::tintedIcon("zoom-in", fg, kToolbarIconPx));
    }

    void updateZoomControls() {
        zoom_reset_btn->setText(QStringLiteral("%1%").arg(zoom_percent));
        zoom_out_btn->setEnabled(zoom_percent > kMinZoomPercent);
        zoom_in_btn->setEnabled(zoom_percent < kMaxZoomPercent);
    }

    void reapplyHtmlPreservingScroll() {
        if (reader_browser == nullptr) {
            return;
        }
        QScrollBar* vbar = reader_browser->verticalScrollBar();
        const int scroll_val = (vbar != nullptr) ? vbar->value() : 0;
        reader_browser->setHtml(
            wrapReaderHtml(palette, fonts, current_raw_body_html, zoom_percent));
        if (vbar != nullptr) {
            vbar->setValue(scroll_val);
        }
    }

    void updateNavButtons() {
        const bool has_valid_doc =
            store != nullptr && store->isLoaded() && store->graph().validDoc(current_doc_id);
        back_btn->setEnabled(owner->canGoBack());
        forward_btn->setEnabled(owner->canGoForward());
        focus_graph_btn->setEnabled(!race_mode_locked && has_valid_doc);
    }

    void updateTocVisibility() {
        const bool should_show =
            toc_toggle_btn->isChecked() && toc_tree->topLevelItemCount() > 0;
        toc_tree->setVisible(should_show);
        if (should_show) {
            const QList<int> sizes = horizontal_splitter->sizes();
            if (sizes.size() == 2 && sizes[0] <= 0) {
                const int total = sizes[0] + sizes[1];
                if (total <= 0) {
                    horizontal_splitter->setSizes({kDefaultTocWidth, 460});
                } else {
                    const int toc_w = std::min(kDefaultTocWidth, std::max(130, total / 3));
                    horizontal_splitter->setSizes({toc_w, std::max(160, total - toc_w)});
                }
            }
        }
    }

    void setInspectorVisible(bool visible) {
        if (!visible) {
            if (inspector_tabs->isVisible()) {
                const QList<int> sizes = vertical_splitter->sizes();
                if (sizes.size() == 2 && sizes[1] >= kMinInspectorHeight) {
                    saved_inspector_height = sizes[1];
                }
            }
            inspector_tabs->setVisible(false);
            return;
        }

        inspector_tabs->setVisible(true);
        const QList<int> sizes = vertical_splitter->sizes();
        if (sizes.size() == 2 && sizes[1] <= 0) {
            const int total_h = sizes[0] + sizes[1];
            if (total_h <= 0) {
                vertical_splitter->setSizes({400, saved_inspector_height});
            } else {
                const int target_h = std::clamp(
                    saved_inspector_height,
                    kMinInspectorHeight,
                    std::max(kMinInspectorHeight, total_h / 2));
                vertical_splitter->setSizes({std::max(120, total_h - target_h), target_h});
            }
        }
    }

    void scrollToTocItem(QTreeWidgetItem* item) {
        if (item == nullptr || reader_browser == nullptr) {
            return;
        }
        const QString anchor_id = item->data(0, Qt::UserRole).toString();
        if (!anchor_id.isEmpty()) {
            reader_browser->scrollToAnchor(anchor_id);
        }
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

    void populateToc(const std::string& toc_json) {
        toc_tree->clear();
        if (toc_json.empty()) {
            updateTocVisibility();
            return;
        }

        const nlohmann::json parsed = nlohmann::json::parse(toc_json, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_array()) {
            updateTocVisibility();
            return;
        }

        struct StackEntry {
            int level = 2;
            QTreeWidgetItem* item = nullptr;
        };
        std::vector<StackEntry> stack;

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

            while (!stack.empty() && stack.back().level >= level) {
                stack.pop_back();
            }

            QTreeWidgetItem* item = stack.empty()
                                        ? new QTreeWidgetItem(toc_tree)
                                        : new QTreeWidgetItem(stack.back().item);
            const QString title_q = toQString(title_str);
            item->setText(0, title_q);
            item->setToolTip(0, title_q);
            item->setData(0, Qt::UserRole, toQString(id_str));

            stack.push_back(StackEntry{level, item});
        }

        toc_tree->expandAll();
        updateTocVisibility();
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

    void refreshInspectorTabTitles() {
        inspector_tabs->setTabText(
            0, QStringLiteral("Outgoing (%1)").arg(outgoing_model->rowCount()));
        inspector_tabs->setTabText(
            1, QStringLiteral("Referenced By (%1)").arg(incoming_model->rowCount()));
        inspector_tabs->setTabText(
            2, QStringLiteral("Categories (%1)").arg(categories_list->count()));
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
    showEmptyState();
}

void ArticleReader::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;
    impl_->refreshIcons();
    impl_->reapplyHtmlPreservingScroll();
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

    impl_->current_doc_id = doc_id;
    impl_->updateNavButtons();

    const std::string_view graph_title = graph.title(doc_id);
    const auto& meta = graph.meta(doc_id);
    impl_->title_label->setText(toQString(graph_title));
    impl_->category_badge->setText(toQString(core::categoryName(meta.primary_category_id)));
    impl_->class_badge->setText(formatStructuralClassDisplay(meta.structuralClassEnum()));
    impl_->meta_label->setText(toQString(std::format(
        "In {} | Out {} | PR {:.3f}% | Community {}",
        meta.in_degree,
        meta.out_degree,
        static_cast<double>(meta.pagerank_score) * 100.0,
        meta.community_id)));
    impl_->meta_widget->setVisible(true);

    impl_->outgoing_model->setOrigin(&graph, doc_id);
    impl_->incoming_model->setOrigin(&graph, doc_id);

    if (impl_->db != nullptr && impl_->db->isOpen()) {
        auto fetched = impl_->db->fetchArticle(doc_id);
        if (fetched) {
            if (!fetched->title.empty()) {
                impl_->title_label->setText(toQString(fetched->title));
            }
            impl_->current_raw_body_html = toQString(fetched->html_body);
            impl_->populateToc(fetched->toc_json);
            impl_->populateCategories(fetched->categories_json);
        } else {
            impl_->current_raw_body_html = QStringLiteral(
                "<p>Could not load article body for <strong>%1</strong>: %2</p>")
                                               .arg(toQString(graph_title).toHtmlEscaped(),
                                                    toQString(fetched.error()).toHtmlEscaped());
            impl_->populateToc({});
            impl_->populateCategories({});
        }
    } else {
        impl_->current_raw_body_html = QStringLiteral(
            "<p>Article database is not open. Graph neighborhood metadata for "
            "<strong>%1</strong> remains available in the Link Inspector.</p>")
                                           .arg(toQString(graph_title).toHtmlEscaped());
        impl_->populateToc({});
        impl_->populateCategories({});
    }

    impl_->refreshInspectorTabTitles();
    impl_->reader_browser->setHtml(wrapReaderHtml(
        impl_->palette, impl_->fonts, impl_->current_raw_body_html, impl_->zoom_percent));
    if (QScrollBar* vbar = impl_->reader_browser->verticalScrollBar()) {
        vbar->setValue(0);
    }
}

void ArticleReader::showEmptyState() {
    impl_->current_doc_id = core::kInvalidDocId;
    impl_->outgoing_model->clear();
    impl_->incoming_model->clear();
    impl_->toc_tree->clear();
    impl_->categories_list->clear();
    impl_->updateTocVisibility();
    impl_->refreshInspectorTabTitles();
    impl_->updateNavButtons();

    impl_->category_badge->clear();
    impl_->class_badge->clear();
    impl_->meta_label->clear();
    impl_->meta_widget->setVisible(false);

    if (impl_->store == nullptr || !impl_->store->isLoaded()) {
        impl_->title_label->setText(QStringLiteral("No Dataset Loaded"));
        impl_->current_raw_body_html = QStringLiteral(
            "<h2>SimpleWiki Network Explorer</h2>"
            "<p>No processed dataset is loaded yet. Open a directory containing "
            "<code>graph.bin</code>, <code>layout.bin</code>, and <code>articles.db</code> "
            "from the toolbar or launch with <code>--data-dir &lt;path&gt;</code>.</p>");
    } else {
        impl_->title_label->setText(QStringLiteral("Explore Articles"));
        impl_->current_raw_body_html = QStringLiteral(
            "<h2>Dataset Ready</h2>"
            "<p>Loaded <strong>%1</strong> articles and <strong>%2</strong> directed links.</p>"
            "<p>Select a node on the graph canvas or search in the sidebar to inspect an "
            "article.</p>")
                                           .arg(impl_->store->graph().nodeCount())
                                           .arg(impl_->store->graph().edgeCount());
    }

    impl_->reader_browser->setHtml(wrapReaderHtml(
        impl_->palette, impl_->fonts, impl_->current_raw_body_html, impl_->zoom_percent));
    if (QScrollBar* vbar = impl_->reader_browser->verticalScrollBar()) {
        vbar->setValue(0);
    }
}

void ArticleReader::setRaceModeLocked(bool locked) {
    if (impl_->race_mode_locked == locked) {
        return;
    }
    impl_->race_mode_locked = locked;

    if (locked) {
        impl_->inspector_toggle_btn->setEnabled(false);
        impl_->inspector_tabs->setEnabled(false);
        impl_->setInspectorVisible(false);
    } else {
        impl_->inspector_toggle_btn->setEnabled(true);
        impl_->inspector_tabs->setEnabled(true);
        impl_->setInspectorVisible(impl_->inspector_toggle_btn->isChecked());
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
    impl_->reapplyHtmlPreservingScroll();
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

}  // namespace wiki::ui::reader
