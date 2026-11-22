#include "ui/main_window.hpp"

#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/graph/graph_viewport.hpp"
#include "ui/theme/icon_loader.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QSplitter>
#include <QStatusBar>
#include <QString>
#include <QTextBrowser>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QWidget>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::ui {

namespace {

constexpr int kBuiltInThemeCount = 8;
constexpr int kMinReaderZoomPct = 70;
constexpr int kMaxReaderZoomPct = 180;
constexpr int kReaderZoomStepPct = 10;

[[nodiscard]] QString toQString(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] QString pathToQString(const std::filesystem::path& path) {
    const std::u16string u16 = path.u16string();
    return QString::fromUtf16(u16.data(), static_cast<qsizetype>(u16.size()));
}

[[nodiscard]] std::filesystem::path qStringToPath(const QString& text) {
    return std::filesystem::path(text.toStdU16String());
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

class CollapsibleSection final : public QWidget {
public:
    CollapsibleSection(const QString& title, bool expanded, QWidget* parent = nullptr)
        : QWidget(parent), expanded_(expanded) {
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

    void setIconColor(const QColor& color) {
        icon_color_ = color;
        updateIcon();
    }

private:
    void updateIcon() {
        if (header_btn_ == nullptr || !icon_color_.isValid()) {
            return;
        }
        const std::string_view icon_name = expanded_ ? "chevron-down" : "chevron-right";
        header_btn_->setIcon(theme::IconLoader::tintedIcon(icon_name, icon_color_, 14));
    }

    QToolButton* header_btn_ = nullptr;
    QWidget* body_widget_ = nullptr;
    QVBoxLayout* body_layout_ = nullptr;
    QColor icon_color_;
    bool expanded_ = true;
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
                    on_zoom_step_(delta_y > 0 ? kReaderZoomStepPct : -kReaderZoomStepPct);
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
    btn->setIconSize(QSize(16, 16));
    return btn;
}

}  // namespace

struct MainWindow::Impl {
    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();

    storage::MappedGraphStore store;
    storage::ArticleDatabase db;
    std::filesystem::path data_dir;
    std::unique_ptr<core::DefaultSearchRanker> search_ranker;
    std::vector<core::DocId> top_hub_ids;

    std::array<std::uint32_t, core::kStructuralClassCount> class_counts{};
    std::uint32_t lcc_count = 0u;
    std::uint32_t community_count = 0u;
    core::DocId current_doc_id = core::kInvalidDocId;
    QString current_raw_body_html;

    std::vector<core::DocId> nav_history;
    std::optional<std::size_t> history_index;
    int reader_zoom_pct = 100;

    int saved_left_width = 270;
    int saved_right_width = 400;

    // Splitter & panes (Qt parented)
    QSplitter* splitter = nullptr;

    // Toolbar controls (Qt parented)
    QToolButton* toggle_left_btn = nullptr;
    QToolButton* toggle_right_btn = nullptr;
    QComboBox* theme_combo = nullptr;
    QToolButton* load_theme_btn = nullptr;
    QToolButton* open_dataset_btn = nullptr;
    QToolButton* reset_view_btn = nullptr;
    QToolButton* labels_btn = nullptr;
    QLabel* mode_badge = nullptr;

    // Left pane controls (Qt parented)
    QLineEdit* search_edit = nullptr;
    QAction* search_icon_action = nullptr;
    QLabel* search_results_hdr = nullptr;
    QListWidget* results_list = nullptr;
    QListWidget* hubs_list = nullptr;
    QComboBox* color_mode_combo = nullptr;
    QComboBox* sizing_mode_combo = nullptr;
    std::array<QCheckBox*, core::kStructuralClassCount> class_checks{};
    QLabel* dataset_stats_label = nullptr;
    std::vector<CollapsibleSection*> sections;

    // Center pane controls (Qt parented)
    graph::GraphViewport* viewport = nullptr;
    QLabel* overlay_label = nullptr;

    // Right pane controls (Qt parented)
    QToolButton* back_btn = nullptr;
    QToolButton* forward_btn = nullptr;
    QToolButton* focus_graph_btn = nullptr;
    QToolButton* zoom_out_btn = nullptr;
    QToolButton* zoom_reset_btn = nullptr;
    QToolButton* zoom_in_btn = nullptr;
    QLabel* article_title_label = nullptr;
    QLabel* article_meta_label = nullptr;
    QTextBrowser* reader_browser = nullptr;

    MainWindow* owner = nullptr;

    void buildUi() {
        owner->setWindowTitle(QStringLiteral("SimpleWiki Network Explorer"));
        owner->resize(1440, 900);

        buildToolbar();

        splitter = new QSplitter(Qt::Horizontal, owner);
        splitter->setChildrenCollapsible(true);
        splitter->addWidget(buildLeftPane(splitter));
        splitter->addWidget(buildCenterPane(splitter));
        splitter->addWidget(buildRightPane(splitter));
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setStretchFactor(2, 0);
        splitter->setSizes({saved_left_width, 770, saved_right_width});

        QObject::connect(
            splitter,
            &QSplitter::splitterMoved,
            owner,
            [this](int, int) { syncSidebarTogglesFromSplitter(); });

        owner->setCentralWidget(splitter);
        owner->statusBar()->showMessage(QStringLiteral("Ready"));

        if (viewport != nullptr) {
            viewport->setLabelFontFamily(fonts.sans_family);
        }

        installReaderShortcuts();
        updateClassCheckboxLabels();
        updateDatasetStats();
        updateOverlayLegend();
        updateReaderNavButtons();
        updateReaderZoomUi();
        refreshThemeIcons();
        showEmptyReaderState();
    }

    void buildToolbar() {
        auto* toolbar = new QToolBar(QStringLiteral("Main Toolbar"), owner);
        toolbar->setMovable(false);
        toolbar->setFloatable(false);
        owner->addToolBar(Qt::TopToolBarArea, toolbar);

        toggle_left_btn = makeIconToolButton(
            toolbar, QStringLiteral("Toggle left sidebar (Ctrl+B)"), true, true);
        toggle_left_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_B));
        toolbar->addWidget(toggle_left_btn);

        toggle_right_btn = makeIconToolButton(
            toolbar, QStringLiteral("Toggle article reader (Ctrl+\\)"), true, true);
        toggle_right_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Backslash));
        toolbar->addWidget(toggle_right_btn);

        toolbar->addSeparator();

        theme_combo = new QComboBox(toolbar);
        for (const auto& built_in : theme::ThemePalette::builtInThemes()) {
            theme_combo->addItem(built_in.name);
        }
        toolbar->addWidget(theme_combo);

        load_theme_btn = makeIconToolButton(
            toolbar, QStringLiteral("Load custom JSON theme..."));
        toolbar->addWidget(load_theme_btn);

        toolbar->addSeparator();

        open_dataset_btn = makeIconToolButton(
            toolbar, QStringLiteral("Open dataset directory..."));
        toolbar->addWidget(open_dataset_btn);

        reset_view_btn = makeIconToolButton(
            toolbar, QStringLiteral("Reset graph view"));
        toolbar->addWidget(reset_view_btn);

        labels_btn = makeIconToolButton(
            toolbar, QStringLiteral("Toggle hub labels"), true, true);
        toolbar->addWidget(labels_btn);

        auto* spacer = new QWidget(toolbar);
        spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        toolbar->addWidget(spacer);

        mode_badge = new QLabel(QStringLiteral("Explore"), toolbar);
        mode_badge->setProperty("badge", true);
        mode_badge->setProperty("mono", true);
        toolbar->addWidget(mode_badge);

        QObject::connect(toggle_left_btn, &QToolButton::toggled, owner, [this](bool visible) {
            setLeftSidebarVisible(visible);
        });

        QObject::connect(toggle_right_btn, &QToolButton::toggled, owner, [this](bool visible) {
            setRightSidebarVisible(visible);
        });

        QObject::connect(
            theme_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx >= 0 && idx < kBuiltInThemeCount) {
                    const auto built_in = static_cast<theme::BuiltInTheme>(idx);
                    owner->applyTheme(theme::ThemePalette::fromBuiltIn(built_in));
                }
            });

        QObject::connect(load_theme_btn, &QToolButton::clicked, owner, [this]() {
            const QString file_path = QFileDialog::getOpenFileName(
                owner,
                QStringLiteral("Load JSON Theme"),
                QString(),
                QStringLiteral("JSON Theme Files (*.json);;All Files (*)"));
            if (file_path.isEmpty()) {
                return;
            }
            QFile file(file_path);
            if (!file.open(QIODevice::ReadOnly)) {
                QMessageBox::warning(
                    owner,
                    QStringLiteral("Failed to Open Theme"),
                    QStringLiteral("Could not open '%1': %2")
                        .arg(file_path, file.errorString()));
                return;
            }
            const QByteArray bytes = file.readAll();
            const std::string_view json_view(
                bytes.constData(), static_cast<std::size_t>(bytes.size()));
            auto parsed = theme::ThemePalette::fromJsonString(json_view);
            if (!parsed) {
                QMessageBox::warning(
                    owner,
                    QStringLiteral("Invalid Theme JSON"),
                    toQString(parsed.error()));
                return;
            }
            owner->applyTheme(*parsed);
        });

        QObject::connect(open_dataset_btn, &QToolButton::clicked, owner, [this]() {
            const QString start_dir =
                data_dir.empty() ? QStringLiteral(".") : pathToQString(data_dir);
            const QString dir_path = QFileDialog::getExistingDirectory(
                owner, QStringLiteral("Open Processed Dataset Directory"), start_dir);
            if (dir_path.isEmpty()) {
                return;
            }
            owner->loadDatasetDir(qStringToPath(dir_path));
        });

        QObject::connect(reset_view_btn, &QToolButton::clicked, owner, [this]() {
            if (viewport != nullptr) {
                viewport->resetView();
            }
        });

        QObject::connect(labels_btn, &QToolButton::toggled, owner, [this](bool enabled) {
            if (viewport != nullptr) {
                viewport->setShowLabels(enabled);
            }
        });
    }

    QWidget* buildLeftPane(QWidget* parent) {
        auto* pane = new QWidget(parent);
        pane->setMinimumWidth(200);
        auto* layout = new QVBoxLayout(pane);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(8);

        search_edit = new QLineEdit(pane);
        search_edit->setPlaceholderText(QStringLiteral("Search articles..."));
        search_edit->setClearButtonEnabled(true);
        search_icon_action = search_edit->addAction(QIcon(), QLineEdit::LeadingPosition);
        layout->addWidget(search_edit);

        QFont hdr_font = pane->font();
        hdr_font.setWeight(QFont::DemiBold);

        search_results_hdr = new QLabel(QStringLiteral("Search Results"), pane);
        search_results_hdr->setFont(hdr_font);
        search_results_hdr->setProperty("secondary", true);
        search_results_hdr->setVisible(false);
        layout->addWidget(search_results_hdr);

        results_list = new QListWidget(pane);
        results_list->setAlternatingRowColors(true);
        results_list->setUniformItemSizes(true);
        results_list->setMinimumHeight(130);
        results_list->setMaximumHeight(240);
        results_list->setVisible(false);
        layout->addWidget(results_list);

        auto* scroll_area = new QScrollArea(pane);
        scroll_area->setWidgetResizable(true);
        scroll_area->setFrameShape(QFrame::NoFrame);
        scroll_area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

        auto* scroll_content = new QWidget(scroll_area);
        auto* scroll_layout = new QVBoxLayout(scroll_content);
        scroll_layout->setContentsMargins(0, 0, 2, 0);
        scroll_layout->setSpacing(4);

        sections.clear();

        auto* visual_sec =
            new CollapsibleSection(QStringLiteral("Visual Encoding"), true, scroll_content);
        sections.push_back(visual_sec);
        {
            auto* color_row = new QHBoxLayout();
            color_row->setSpacing(6);
            auto* color_lbl = new QLabel(QStringLiteral("Color"), visual_sec->bodyWidget());
            color_lbl->setProperty("secondary", true);
            color_mode_combo = new QComboBox(visual_sec->bodyWidget());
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
            auto* size_lbl = new QLabel(QStringLiteral("Sizing"), visual_sec->bodyWidget());
            size_lbl->setProperty("secondary", true);
            sizing_mode_combo = new QComboBox(visual_sec->bodyWidget());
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
        scroll_layout->addWidget(visual_sec);

        const QFont mono_font(fonts.mono_family, 9);

        auto* filter_sec =
            new CollapsibleSection(QStringLiteral("Structural Classes"), true, scroll_content);
        sections.push_back(filter_sec);
        {
            const QString mono_style =
                QStringLiteral("font-family: \"%1\", monospace; font-size: 11px;")
                    .arg(fonts.mono_family);
            for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
                auto* cb = new QCheckBox(filter_sec->bodyWidget());
                cb->setChecked(true);
                cb->setFont(mono_font);
                cb->setStyleSheet(mono_style);
                class_checks[i] = cb;
                filter_sec->bodyLayout()->addWidget(cb);

                QObject::connect(cb, &QCheckBox::toggled, owner, [this](bool) {
                    applyStructuralMaskFromCheckboxes();
                });
            }
        }
        scroll_layout->addWidget(filter_sec);

        auto* hubs_sec =
            new CollapsibleSection(QStringLiteral("Most Linked Hubs"), false, scroll_content);
        sections.push_back(hubs_sec);
        {
            hubs_list = new QListWidget(hubs_sec->bodyWidget());
            hubs_list->setAlternatingRowColors(true);
            hubs_list->setUniformItemSizes(true);
            hubs_list->setMinimumHeight(180);
            hubs_list->setMaximumHeight(280);
            hubs_sec->bodyLayout()->addWidget(hubs_list);
        }
        scroll_layout->addWidget(hubs_sec);

        auto* stats_sec =
            new CollapsibleSection(QStringLiteral("Dataset Summary"), false, scroll_content);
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
        scroll_layout->addWidget(stats_sec);

        scroll_layout->addStretch(1);
        scroll_area->setWidget(scroll_content);
        layout->addWidget(scroll_area, 1);

        QObject::connect(
            search_edit,
            &QLineEdit::textChanged,
            owner,
            [this](const QString& text) { refreshSearchResults(text); });

        QObject::connect(search_edit, &QLineEdit::returnPressed, owner, [this]() {
            if (results_list->isVisible() && results_list->count() > 0) {
                QListWidgetItem* item = results_list->currentItem();
                if (item == nullptr) {
                    item = results_list->item(0);
                }
                openListItem(item);
            }
        });

        QObject::connect(
            results_list,
            &QListWidget::itemClicked,
            owner,
            [this](QListWidgetItem* item) { openListItem(item); });

        QObject::connect(
            results_list,
            &QListWidget::itemActivated,
            owner,
            [this](QListWidgetItem* item) { openListItem(item); });

        QObject::connect(
            hubs_list,
            &QListWidget::itemClicked,
            owner,
            [this](QListWidgetItem* item) { openListItem(item); });

        QObject::connect(
            hubs_list,
            &QListWidget::itemActivated,
            owner,
            [this](QListWidgetItem* item) { openListItem(item); });

        QObject::connect(
            color_mode_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx < 0 || viewport == nullptr) {
                    return;
                }
                const auto mode =
                    static_cast<graph::ColorMode>(color_mode_combo->itemData(idx).toInt());
                viewport->setColorMode(mode);
                if (mode == graph::ColorMode::HopDistance) {
                    updateHopDistancesForSelection();
                }
                updateOverlayLegend();
            });

        QObject::connect(
            sizing_mode_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx < 0 || viewport == nullptr) {
                    return;
                }
                const auto mode =
                    static_cast<graph::NodeSizingMode>(sizing_mode_combo->itemData(idx).toInt());
                viewport->setNodeSizingMode(mode);
                updateOverlayLegend();
            });

        return pane;
    }

    QWidget* buildCenterPane(QWidget* parent) {
        auto* pane = new QWidget(parent);
        pane->setMinimumWidth(160);
        auto* grid = new QGridLayout(pane);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(0);

        viewport = new graph::GraphViewport(pane);
        grid->addWidget(viewport, 0, 0);

        auto* overlay_container = new QWidget(pane);
        overlay_container->setAttribute(Qt::WA_TransparentForMouseEvents);
        overlay_container->setAttribute(Qt::WA_TranslucentBackground);
        overlay_container->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        auto* overlay_layout = new QVBoxLayout(overlay_container);
        overlay_layout->setContentsMargins(10, 10, 10, 10);
        overlay_layout->setAlignment(Qt::AlignTop | Qt::AlignLeft);

        overlay_label = new QLabel(overlay_container);
        overlay_label->setProperty("badge", true);
        overlay_label->setProperty("mono", true);
        overlay_label->setFont(QFont(fonts.mono_family, 9));
        overlay_label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        overlay_label->setAttribute(Qt::WA_TransparentForMouseEvents);
        overlay_layout->addWidget(overlay_label);

        grid->addWidget(overlay_container, 0, 0, Qt::AlignTop | Qt::AlignLeft);

        QObject::connect(
            viewport,
            &graph::GraphViewport::nodeSelected,
            owner,
            [this](std::uint32_t doc_id) {
                selectArticle(static_cast<core::DocId>(doc_id), false);
            });

        QObject::connect(
            viewport,
            &graph::GraphViewport::nodeHovered,
            owner,
            [this](std::uint32_t doc_id) {
                if (!store.isLoaded()) {
                    return;
                }
                const auto id = static_cast<core::DocId>(doc_id);
                if (!store.graph().validDoc(id)) {
                    return;
                }
                const auto& meta = store.graph().meta(id);
                owner->statusBar()->showMessage(
                    QString::fromStdString(std::format(
                        "Hover: {} | In {} / Out {} | {}",
                        store.graph().title(id),
                        meta.in_degree,
                        meta.out_degree,
                        core::structuralClassName(meta.structuralClassEnum()))),
                    3000);
            });

        return pane;
    }

    QWidget* buildRightPane(QWidget* parent) {
        auto* pane = new QWidget(parent);
        pane->setMinimumWidth(220);
        auto* layout = new QVBoxLayout(pane);
        layout->setContentsMargins(10, 8, 10, 10);
        layout->setSpacing(8);

        auto* top_bar = new QHBoxLayout();
        top_bar->setContentsMargins(0, 0, 0, 0);
        top_bar->setSpacing(4);

        back_btn = makeIconToolButton(pane, QStringLiteral("Back"));
        forward_btn = makeIconToolButton(pane, QStringLiteral("Forward"));
        focus_graph_btn = makeIconToolButton(pane, QStringLiteral("Focus node on graph"));
        zoom_out_btn = makeIconToolButton(pane, QStringLiteral("Zoom out (Ctrl+-)"));

        zoom_reset_btn = new QToolButton(pane);
        zoom_reset_btn->setToolTip(QStringLiteral("Reset zoom (Ctrl+0)"));
        zoom_reset_btn->setAutoRaise(true);
        zoom_reset_btn->setProperty("mono", true);
        zoom_reset_btn->setFont(QFont(fonts.mono_family, 9));
        zoom_reset_btn->setText(QStringLiteral("100%"));

        zoom_in_btn = makeIconToolButton(pane, QStringLiteral("Zoom in (Ctrl++)"));

        top_bar->addWidget(back_btn);
        top_bar->addWidget(forward_btn);
        top_bar->addWidget(focus_graph_btn);
        top_bar->addStretch(1);
        top_bar->addWidget(zoom_out_btn);
        top_bar->addWidget(zoom_reset_btn);
        top_bar->addWidget(zoom_in_btn);
        layout->addLayout(top_bar);

        article_title_label = new QLabel(pane);
        article_title_label->setWordWrap(true);
        QFont title_font(fonts.sans_family, 14);
        title_font.setWeight(QFont::DemiBold);
        article_title_label->setFont(title_font);
        article_title_label->setStyleSheet(QStringLiteral("font-size: 18px; font-weight: 600;"));
        layout->addWidget(article_title_label);

        article_meta_label = new QLabel(pane);
        article_meta_label->setWordWrap(true);
        article_meta_label->setProperty("secondary", true);
        article_meta_label->setProperty("mono", true);
        article_meta_label->setFont(QFont(fonts.mono_family, 9));
        layout->addWidget(article_meta_label);

        reader_browser = new QTextBrowser(pane);
        reader_browser->setOpenLinks(false);
        reader_browser->setOpenExternalLinks(false);
        reader_browser->viewport()->installEventFilter(new ReaderWheelZoomFilter(
            [this](int step_pct) { setReaderZoom(reader_zoom_pct + step_pct); },
            reader_browser));
        layout->addWidget(reader_browser, 1);

        QObject::connect(back_btn, &QToolButton::clicked, owner, [this]() { goBack(); });
        QObject::connect(forward_btn, &QToolButton::clicked, owner, [this]() { goForward(); });
        QObject::connect(focus_graph_btn, &QToolButton::clicked, owner, [this]() {
            if (viewport != nullptr && store.isLoaded() && store.graph().validDoc(current_doc_id)) {
                viewport->setSelectedNode(current_doc_id, true);
            }
        });
        QObject::connect(zoom_out_btn, &QToolButton::clicked, owner, [this]() {
            setReaderZoom(reader_zoom_pct - kReaderZoomStepPct);
        });
        QObject::connect(zoom_reset_btn, &QToolButton::clicked, owner, [this]() {
            setReaderZoom(100);
        });
        QObject::connect(zoom_in_btn, &QToolButton::clicked, owner, [this]() {
            setReaderZoom(reader_zoom_pct + kReaderZoomStepPct);
        });
        QObject::connect(
            reader_browser,
            &QTextBrowser::anchorClicked,
            owner,
            [this](const QUrl& url) { handleReaderAnchor(url); });

        return pane;
    }

    void installReaderShortcuts() {
        auto* zoom_in_sc = new QShortcut(QKeySequence(QKeySequence::ZoomIn), owner);
        zoom_in_sc->setContext(Qt::WindowShortcut);
        QObject::connect(zoom_in_sc, &QShortcut::activated, owner, [this]() {
            setReaderZoom(reader_zoom_pct + kReaderZoomStepPct);
        });

        const QKeySequence eq_seq(Qt::CTRL | Qt::Key_Equal);
        if (eq_seq != QKeySequence(QKeySequence::ZoomIn)) {
            auto* zoom_eq_sc = new QShortcut(eq_seq, owner);
            zoom_eq_sc->setContext(Qt::WindowShortcut);
            QObject::connect(zoom_eq_sc, &QShortcut::activated, owner, [this]() {
                setReaderZoom(reader_zoom_pct + kReaderZoomStepPct);
            });
        }

        auto* zoom_out_sc = new QShortcut(QKeySequence(QKeySequence::ZoomOut), owner);
        zoom_out_sc->setContext(Qt::WindowShortcut);
        QObject::connect(zoom_out_sc, &QShortcut::activated, owner, [this]() {
            setReaderZoom(reader_zoom_pct - kReaderZoomStepPct);
        });

        auto* zoom_reset_sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_0), owner);
        zoom_reset_sc->setContext(Qt::WindowShortcut);
        QObject::connect(zoom_reset_sc, &QShortcut::activated, owner, [this]() {
            setReaderZoom(100);
        });
    }

    void setLeftSidebarVisible(bool visible) {
        if (splitter == nullptr) {
            return;
        }
        QList<int> sizes = splitter->sizes();
        if (sizes.size() != 3) {
            return;
        }
        if (!visible) {
            if (sizes[0] > 0) {
                saved_left_width = std::max(sizes[0], 200);
                sizes[1] += sizes[0];
                sizes[0] = 0;
                splitter->setSizes(sizes);
            }
            return;
        }
        if (sizes[0] > 0) {
            return;
        }
        const int total = sizes[0] + sizes[1] + sizes[2];
        const int target_w = std::max(saved_left_width, 200);
        int take_center = std::min(target_w, std::max(0, sizes[1] - 160));
        int take_right = 0;
        if (take_center < target_w && sizes[2] > 220) {
            take_right = std::min(target_w - take_center, sizes[2] - 220);
        }
        sizes[0] = std::max(take_center + take_right, 200);
        sizes[2] = std::max(0, sizes[2] - take_right);
        sizes[1] = std::max(160, total - sizes[0] - sizes[2]);
        splitter->setSizes(sizes);
    }

    void setRightSidebarVisible(bool visible) {
        if (splitter == nullptr) {
            return;
        }
        QList<int> sizes = splitter->sizes();
        if (sizes.size() != 3) {
            return;
        }
        if (!visible) {
            if (sizes[2] > 0) {
                saved_right_width = std::max(sizes[2], 220);
                sizes[1] += sizes[2];
                sizes[2] = 0;
                splitter->setSizes(sizes);
            }
            return;
        }
        if (sizes[2] > 0) {
            return;
        }
        const int total = sizes[0] + sizes[1] + sizes[2];
        const int target_w = std::max(saved_right_width, 220);
        int take_center = std::min(target_w, std::max(0, sizes[1] - 160));
        int take_left = 0;
        if (take_center < target_w && sizes[0] > 200) {
            take_left = std::min(target_w - take_center, sizes[0] - 200);
        }
        sizes[2] = std::max(take_center + take_left, 220);
        sizes[0] = std::max(0, sizes[0] - take_left);
        sizes[1] = std::max(160, total - sizes[0] - sizes[2]);
        splitter->setSizes(sizes);
    }

    void syncSidebarTogglesFromSplitter() {
        if (splitter == nullptr) {
            return;
        }
        const QList<int> sizes = splitter->sizes();
        if (sizes.size() != 3) {
            return;
        }
        if (sizes[0] > 0) {
            saved_left_width = sizes[0];
        }
        if (sizes[2] > 0) {
            saved_right_width = sizes[2];
        }
        if (toggle_left_btn != nullptr) {
            const QSignalBlocker blocker(toggle_left_btn);
            toggle_left_btn->setChecked(sizes[0] > 0);
        }
        if (toggle_right_btn != nullptr) {
            const QSignalBlocker blocker(toggle_right_btn);
            toggle_right_btn->setChecked(sizes[2] > 0);
        }
    }

    void refreshThemeIcons() {
        const QColor fg = palette.text_primary;
        const QColor muted = palette.text_muted;
        const QColor secondary = palette.text_secondary;

        if (toggle_left_btn != nullptr) {
            toggle_left_btn->setIcon(theme::IconLoader::tintedIcon("panel-left", fg, 16));
        }
        if (toggle_right_btn != nullptr) {
            toggle_right_btn->setIcon(theme::IconLoader::tintedIcon("panel-right", fg, 16));
        }
        if (load_theme_btn != nullptr) {
            load_theme_btn->setIcon(theme::IconLoader::tintedIcon("palette", fg, 16));
        }
        if (open_dataset_btn != nullptr) {
            open_dataset_btn->setIcon(theme::IconLoader::tintedIcon("folder-open", fg, 16));
        }
        if (reset_view_btn != nullptr) {
            reset_view_btn->setIcon(theme::IconLoader::tintedIcon("maximize-2", fg, 16));
        }
        if (labels_btn != nullptr) {
            labels_btn->setIcon(theme::IconLoader::tintedIcon("tag", fg, 16));
        }
        if (search_icon_action != nullptr) {
            search_icon_action->setIcon(theme::IconLoader::tintedIcon("search", muted, 15));
        }
        if (back_btn != nullptr) {
            back_btn->setIcon(theme::IconLoader::tintedIcon("arrow-left", fg, 16));
        }
        if (forward_btn != nullptr) {
            forward_btn->setIcon(theme::IconLoader::tintedIcon("arrow-right", fg, 16));
        }
        if (focus_graph_btn != nullptr) {
            focus_graph_btn->setIcon(theme::IconLoader::tintedIcon("crosshair", fg, 16));
        }
        if (zoom_out_btn != nullptr) {
            zoom_out_btn->setIcon(theme::IconLoader::tintedIcon("zoom-out", fg, 16));
        }
        if (zoom_in_btn != nullptr) {
            zoom_in_btn->setIcon(theme::IconLoader::tintedIcon("zoom-in", fg, 16));
        }
        for (CollapsibleSection* sec : sections) {
            if (sec != nullptr) {
                sec->setIconColor(secondary);
            }
        }
    }

    void setReaderZoom(int next_pct) {
        const int clamped = std::clamp(next_pct, kMinReaderZoomPct, kMaxReaderZoomPct);
        if (clamped == reader_zoom_pct) {
            return;
        }
        reader_zoom_pct = clamped;
        updateReaderZoomUi();
        reapplyReaderHtmlPreservingScroll();
    }

    void updateReaderZoomUi() {
        if (zoom_reset_btn != nullptr) {
            zoom_reset_btn->setText(QStringLiteral("%1%").arg(reader_zoom_pct));
        }
        if (zoom_out_btn != nullptr) {
            zoom_out_btn->setEnabled(reader_zoom_pct > kMinReaderZoomPct);
        }
        if (zoom_in_btn != nullptr) {
            zoom_in_btn->setEnabled(reader_zoom_pct < kMaxReaderZoomPct);
        }
    }

    void reapplyReaderHtmlPreservingScroll() {
        if (reader_browser == nullptr) {
            return;
        }
        const int scroll_val = reader_browser->verticalScrollBar()->value();
        reader_browser->setHtml(
            wrapReaderHtml(palette, fonts, current_raw_body_html, reader_zoom_pct));
        reader_browser->verticalScrollBar()->setValue(scroll_val);
    }

    void updateReaderNavButtons() {
        const bool can_back = history_index.has_value() && *history_index > 0u;
        const bool can_forward =
            history_index.has_value() && (*history_index + 1u) < nav_history.size();
        const bool can_focus = store.isLoaded() && store.graph().validDoc(current_doc_id);

        if (back_btn != nullptr) {
            back_btn->setEnabled(can_back);
        }
        if (forward_btn != nullptr) {
            forward_btn->setEnabled(can_forward);
        }
        if (focus_graph_btn != nullptr) {
            focus_graph_btn->setEnabled(can_focus);
        }
    }

    void goBack() {
        if (!history_index.has_value() || *history_index == 0u) {
            return;
        }
        --(*history_index);
        selectArticle(nav_history[*history_index], true, false);
    }

    void goForward() {
        if (!history_index.has_value() || (*history_index + 1u) >= nav_history.size()) {
            return;
        }
        ++(*history_index);
        selectArticle(nav_history[*history_index], true, false);
    }

    void openListItem(QListWidgetItem* item) {
        if (item == nullptr || !store.isLoaded()) {
            return;
        }
        bool ok = false;
        const quint32 raw_id = item->data(Qt::UserRole).toUInt(&ok);
        if (!ok) {
            return;
        }
        const auto doc_id = static_cast<core::DocId>(raw_id);
        if (store.graph().validDoc(doc_id)) {
            selectArticle(doc_id, true);
        }
    }

    void handleReaderAnchor(const QUrl& url) {
        if (url.scheme().compare(QStringLiteral("doc"), Qt::CaseInsensitive) == 0) {
            QString id_str = url.host();
            if (id_str.isEmpty()) {
                id_str = url.path();
                while (id_str.startsWith(QLatin1Char('/'))) {
                    id_str.remove(0, 1);
                }
            }
            bool ok = false;
            const quint32 raw_id = id_str.toUInt(&ok);
            if (ok && store.isLoaded()) {
                const auto doc_id = static_cast<core::DocId>(raw_id);
                if (store.graph().validDoc(doc_id)) {
                    selectArticle(doc_id, true);
                    return;
                }
            }
            owner->statusBar()->showMessage(
                QStringLiteral("Linked article ID is not present in loaded graph."), 3000);
            return;
        }

        if (url.scheme().isEmpty() && !url.fragment().isEmpty()) {
            reader_browser->scrollToAnchor(url.fragment());
            return;
        }

        owner->statusBar()->showMessage(
            QStringLiteral("External or unresolved link: %1").arg(url.toString()), 3000);
    }

    void ensureClassVisible(core::StructuralClass cls) {
        const auto idx = static_cast<std::size_t>(cls);
        if (idx < class_checks.size() && class_checks[idx] != nullptr &&
            !class_checks[idx]->isChecked()) {
            class_checks[idx]->setChecked(true);
        }
    }

    void applyStructuralMaskFromCheckboxes() {
        std::uint8_t mask = 0u;
        for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
            if (class_checks[i] != nullptr && class_checks[i]->isChecked()) {
                mask = static_cast<std::uint8_t>(mask | (1u << i));
            }
        }
        if (viewport != nullptr) {
            viewport->setStructuralClassMask(mask);
        }
        updateOverlayLegend();
    }

    void updateHopDistancesForSelection() {
        if (viewport == nullptr) {
            return;
        }
        if (!store.isLoaded() || !store.graph().validDoc(current_doc_id)) {
            viewport->setHopDistances({});
            return;
        }
        const auto wavefront = core::computeHopWavefront(store.graph(), current_doc_id, 0u);
        viewport->setHopDistances(wavefront.distances);
    }

    void selectArticle(core::DocId doc_id, bool animate_focus, bool record_history = true) {
        if (!store.isLoaded() || !store.graph().validDoc(doc_id)) {
            return;
        }

        const auto& graph = store.graph();
        const auto& meta = graph.meta(doc_id);
        ensureClassVisible(meta.structuralClassEnum());

        if (record_history) {
            if (!history_index.has_value()) {
                nav_history.clear();
                nav_history.push_back(doc_id);
                history_index = 0u;
            } else if (nav_history[*history_index] != doc_id) {
                nav_history.resize(*history_index + 1u);
                nav_history.push_back(doc_id);
                history_index = nav_history.size() - 1u;
            }
        }

        current_doc_id = doc_id;
        updateReaderNavButtons();

        if (viewport != nullptr) {
            viewport->setSelectedNode(doc_id, animate_focus);
            if (viewport->colorMode() == graph::ColorMode::HopDistance) {
                updateHopDistancesForSelection();
            }
        }

        const std::string_view graph_title = graph.title(doc_id);
        article_title_label->setText(toQString(graph_title));

        const std::string meta_text = std::format(
            "{} | {} | In {} / Out {} / PR {:.5f} / Community {}",
            core::structuralClassName(meta.structuralClassEnum()),
            core::categoryName(meta.primary_category_id),
            meta.in_degree,
            meta.out_degree,
            meta.pagerank_score,
            meta.community_id);
        article_meta_label->setText(toQString(meta_text));

        auto fetched = db.fetchArticle(doc_id);
        if (fetched) {
            if (!fetched->title.empty()) {
                article_title_label->setText(toQString(fetched->title));
            }
            current_raw_body_html = toQString(fetched->html_body);
        } else {
            current_raw_body_html = QStringLiteral(
                "<p>Could not load article body for <strong>%1</strong>: %2</p>")
                                        .arg(toQString(graph_title).toHtmlEscaped(),
                                             toQString(fetched.error()).toHtmlEscaped());
        }

        reader_browser->setHtml(
            wrapReaderHtml(palette, fonts, current_raw_body_html, reader_zoom_pct));
        reader_browser->verticalScrollBar()->setValue(0);

        updateOverlayLegend();
        owner->statusBar()->showMessage(
            QStringLiteral("Selected: %1 (ID %2)")
                .arg(article_title_label->text())
                .arg(doc_id));
    }

    void refreshHubsList() {
        if (hubs_list == nullptr) {
            return;
        }
        hubs_list->clear();
        if (!store.isLoaded()) {
            return;
        }
        const auto& graph = store.graph();
        for (const core::DocId doc_id : top_hub_ids) {
            if (!graph.validDoc(doc_id)) {
                continue;
            }
            const std::string_view title = graph.title(doc_id);
            const auto& meta = graph.meta(doc_id);
            const std::string label = std::format("{}  (in: {})", title, meta.in_degree);
            auto* item = new QListWidgetItem(toQString(label), hubs_list);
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
    }

    void refreshSearchResults(const QString& query) {
        const QString trimmed = query.trimmed();
        const bool has_query = !trimmed.isEmpty();

        if (search_results_hdr != nullptr) {
            search_results_hdr->setVisible(has_query);
        }
        results_list->setVisible(has_query);
        results_list->clear();

        if (!has_query || !store.isLoaded() || search_ranker == nullptr) {
            return;
        }

        const auto& graph = store.graph();
        const std::string utf8_query = trimmed.toStdString();
        const auto matches = search_ranker->search(utf8_query, 30u);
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
        if (!store.isLoaded()) {
            dataset_stats_label->setText(
                QStringLiteral("No dataset loaded.\nUse the Open Folder button to load graph.bin, layout.bin, and articles.db."));
            return;
        }

        const auto& graph = store.graph();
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

    void updateOverlayLegend() {
        if (overlay_label == nullptr) {
            return;
        }
        if (!store.isLoaded()) {
            overlay_label->setText(QStringLiteral("No dataset loaded"));
            return;
        }

        const auto& graph = store.graph();
        const std::uint8_t mask = (viewport != nullptr) ? viewport->structuralClassMask() : 0x7Fu;
        std::uint32_t visible_count = 0u;
        for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
            if (((static_cast<unsigned>(mask) >> i) & 1u) != 0u) {
                visible_count += class_counts[i];
            }
        }

        const char* color_name = "Community";
        if (viewport != nullptr) {
            switch (viewport->colorMode()) {
                case graph::ColorMode::Community:
                    color_name = "Community";
                    break;
                case graph::ColorMode::Category:
                    color_name = "Category";
                    break;
                case graph::ColorMode::StructuralClass:
                    color_name = "Structural Class";
                    break;
                case graph::ColorMode::HopDistance:
                    color_name = "Hop Distance";
                    break;
            }
        }

        const char* size_name =
            (viewport != nullptr && viewport->nodeSizingMode() == graph::NodeSizingMode::Uniform)
                ? "Uniform"
                : "Degree-Scaled";

        const std::string text = std::format(
            "{} | {} | {}/{} visible",
            color_name,
            size_name,
            visible_count,
            graph.nodeCount());
        overlay_label->setText(toQString(text));
    }

    void showEmptyReaderState() {
        current_doc_id = core::kInvalidDocId;
        updateReaderNavButtons();

        if (!store.isLoaded()) {
            article_title_label->setText(QStringLiteral("No Dataset Loaded"));
            article_meta_label->setText(
                QStringLiteral("Select a directory containing graph.bin, layout.bin, and articles.db."));
            current_raw_body_html = QStringLiteral(
                "<h2>SimpleWiki Network Explorer</h2>"
                "<p>No processed dataset is loaded yet. Click the folder icon "
                "in the toolbar or run with <code>--data-dir &lt;path&gt;</code>.</p>");
        } else {
            article_title_label->setText(QStringLiteral("Explore Articles"));
            article_meta_label->setText(
                QStringLiteral("Select a node in the graph or search in the sidebar."));
            current_raw_body_html = QStringLiteral(
                "<h2>Dataset Ready</h2>"
                "<p>Loaded <strong>%1</strong> articles and <strong>%2</strong> directed links. "
                "Click any node on the canvas or type in the search bar to inspect an article.</p>")
                                        .arg(store.graph().nodeCount())
                                        .arg(store.graph().edgeCount());
        }

        reader_browser->setHtml(
            wrapReaderHtml(palette, fonts, current_raw_body_html, reader_zoom_pct));
    }
};

MainWindow::MainWindow(theme::BundledFonts fonts, QWidget* parent)
    : QMainWindow(parent), impl_(std::make_unique<Impl>()) {
    impl_->fonts = std::move(fonts);
    impl_->owner = this;
    impl_->buildUi();
}

MainWindow::~MainWindow() = default;

bool MainWindow::loadDatasetDir(const std::filesystem::path& data_dir) {
    storage::MappedGraphStore new_store;
    if (auto res = new_store.load(data_dir); !res) {
        const QString msg = toQString(res.error());
        statusBar()->showMessage(QStringLiteral("Dataset load failed: %1").arg(msg), 6000);
        if (isVisible()) {
            QMessageBox::warning(this, QStringLiteral("Failed to Load Graph Dataset"), msg);
        }
        return false;
    }

    storage::ArticleDatabase new_db;
    if (auto res = new_db.openReadOnly(data_dir / "articles.db"); !res) {
        const QString msg = toQString(res.error());
        statusBar()->showMessage(QStringLiteral("Article DB open failed: %1").arg(msg), 6000);
        if (isVisible()) {
            QMessageBox::warning(this, QStringLiteral("Failed to Open Article Database"), msg);
        }
        return false;
    }

    impl_->store = std::move(new_store);
    impl_->db = std::move(new_db);
    impl_->data_dir = data_dir;
    impl_->current_doc_id = core::kInvalidDocId;
    impl_->nav_history.clear();
    impl_->history_index.reset();

    const auto& graph = impl_->store.graph();
    impl_->search_ranker = std::make_unique<core::DefaultSearchRanker>(graph);

    impl_->class_counts.fill(0u);
    impl_->lcc_count = 0u;
    std::vector<std::uint8_t> seen_communities(65536u, 0u);
    std::uint32_t unique_communities = 0u;
    std::vector<core::DocId> ranked_docs(graph.nodeCount());

    for (core::DocId id = 0u; id < graph.nodeCount(); ++id) {
        ranked_docs[id] = id;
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
            ++unique_communities;
        }
    }
    impl_->community_count = unique_communities;

    const std::size_t top_n = std::min<std::size_t>(ranked_docs.size(), 25u);
    auto hub_cmp = [&graph](core::DocId a, core::DocId b) noexcept {
        const auto& ma = graph.meta(a);
        const auto& mb = graph.meta(b);
        if (ma.in_degree != mb.in_degree) {
            return ma.in_degree > mb.in_degree;
        }
        if (ma.pagerank_score != mb.pagerank_score) {
            return ma.pagerank_score > mb.pagerank_score;
        }
        return a < b;
    };
    if (top_n < ranked_docs.size()) {
        std::ranges::partial_sort(
            ranked_docs.begin(),
            ranked_docs.begin() + static_cast<std::ptrdiff_t>(top_n),
            ranked_docs.end(),
            hub_cmp);
    } else {
        std::ranges::sort(ranked_docs, hub_cmp);
    }
    impl_->top_hub_ids.assign(
        ranked_docs.begin(),
        ranked_docs.begin() + static_cast<std::ptrdiff_t>(top_n));

    for (QCheckBox* cb : impl_->class_checks) {
        if (cb != nullptr) {
            const QSignalBlocker blocker(cb);
            cb->setChecked(true);
        }
    }

    impl_->updateClassCheckboxLabels();
    impl_->updateDatasetStats();
    impl_->refreshHubsList();

    if (impl_->viewport != nullptr) {
        impl_->viewport->setStructuralClassMask(0x7Fu);
        impl_->viewport->setDataset(&impl_->store);
    }

    impl_->search_edit->clear();
    impl_->refreshSearchResults(QString());
    impl_->showEmptyReaderState();
    impl_->updateOverlayLegend();

    statusBar()->showMessage(
        QStringLiteral("Loaded dataset from %1 (%2 nodes, %3 edges)")
            .arg(pathToQString(data_dir))
            .arg(graph.nodeCount())
            .arg(graph.edgeCount()));
    return true;
}

void MainWindow::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;

    if (auto* app = qobject_cast<QApplication*>(QCoreApplication::instance())) {
        app->setStyleSheet(
            palette.buildApplicationQss(impl_->fonts.sans_family, impl_->fonts.mono_family));
    }

    if (impl_->theme_combo != nullptr) {
        const QSignalBlocker blocker(impl_->theme_combo);
        const int idx = impl_->theme_combo->findText(palette.name);
        if (idx >= 0) {
            impl_->theme_combo->setCurrentIndex(idx);
        } else {
            if (impl_->theme_combo->count() > kBuiltInThemeCount) {
                impl_->theme_combo->setItemText(kBuiltInThemeCount, palette.name);
            } else {
                impl_->theme_combo->addItem(palette.name);
            }
            impl_->theme_combo->setCurrentIndex(kBuiltInThemeCount);
        }
    }

    impl_->refreshThemeIcons();

    if (impl_->viewport != nullptr) {
        impl_->viewport->setTheme(palette);
    }

    impl_->reapplyReaderHtmlPreservingScroll();
}

}  // namespace wiki::ui
