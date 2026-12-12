#include "ui/main_window.hpp"

#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/format_utils.hpp"
#include "ui/graph/graph_viewport.hpp"
#include "ui/race/race_panel.hpp"
#include "ui/reader/article_reader.hpp"
#include "ui/settings/app_settings.hpp"
#include "ui/settings/settings_dialog.hpp"
#include "ui/sidebar/control_sidebar.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMessageBox>
#include <QResizeEvent>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QString>
#include <QStyleHints>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::ui {

namespace {

constexpr int kMinCenterWidth = 180;
constexpr int kHudMarginPx = 12;
constexpr int kHudGapPx = 10;
constexpr int kToolbarIconPx = 16;
constexpr int kHudIconPx = 14;
constexpr int kBannerIconPx = 13;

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

[[nodiscard]] QToolButton* makeIconToolButton(
    QWidget* parent,
    const QString& text,
    const QString& tooltip,
    bool checkable = false,
    bool checked = false,
    Qt::ToolButtonStyle style = Qt::ToolButtonIconOnly,
    int icon_px = kToolbarIconPx) {
    auto* btn = new QToolButton(parent);
    btn->setText(text);
    btn->setToolTip(tooltip);
    btn->setCheckable(checkable);
    if (checkable) {
        btn->setChecked(checked);
    }
    btn->setAutoRaise(true);
    btn->setToolButtonStyle(style);
    btn->setIconSize(QSize(icon_px, icon_px));
    return btn;
}

[[nodiscard]] std::optional<int> matchBuiltInThemeIndex(const QString& name) {
    const auto themes = theme::ThemePalette::builtInThemes();
    for (std::size_t i = 0u; i < themes.size(); ++i) {
        if (themes[i].name == name) {
            return static_cast<int>(i);
        }
    }
    return std::nullopt;
}

/**
 * @brief Center stage container that keeps GraphViewport edge-to-edge while
 *        positioning compact floating HUD frames directly above the OpenGL surface.
 */
class CanvasStageWidget final : public QWidget {
public:
    explicit CanvasStageWidget(QWidget* parent = nullptr) : QWidget(parent) {}

    void attachChildren(
        graph::GraphViewport* viewport,
        QFrame* top_center_banner,
        QFrame* top_right_hud) {
        viewport_ = viewport;
        top_center_banner_ = top_center_banner;
        top_right_hud_ = top_right_hud;
        repositionOverlayWidgets();
    }

    void repositionOverlayWidgets() {
        if (viewport_ != nullptr) {
            viewport_->setGeometry(rect());
        }

        const int w = width();
        if (w <= 0) {
            return;
        }

        int right_hud_left = w - kHudMarginPx;
        if (top_right_hud_ != nullptr && top_right_hud_->isVisible()) {
            top_right_hud_->adjustSize();
            const QSize hud_sz =
                top_right_hud_->sizeHint().expandedTo(top_right_hud_->minimumSizeHint());
            const int rx = std::max(kHudMarginPx, w - kHudMarginPx - hud_sz.width());
            top_right_hud_->setGeometry(rx, kHudMarginPx, hud_sz.width(), hud_sz.height());
            top_right_hud_->raise();
            right_hud_left = rx;
        }

        if (top_center_banner_ != nullptr && top_center_banner_->isVisible()) {
            top_center_banner_->adjustSize();
            const QSize ban_sz =
                top_center_banner_->sizeHint().expandedTo(top_center_banner_->minimumSizeHint());
            const int max_bw = std::max(120, right_hud_left - kHudMarginPx - kHudGapPx);
            const int bw = std::min(ban_sz.width(), max_bw);
            const int ideal_bx = (w - bw) / 2;
            const int max_bx = std::max(kHudMarginPx, right_hud_left - kHudGapPx - bw);
            const int bx = std::clamp(ideal_bx, kHudMarginPx, max_bx);
            top_center_banner_->setGeometry(bx, kHudMarginPx, bw, ban_sz.height());
            top_center_banner_->raise();
        }
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        repositionOverlayWidgets();
    }

    void showEvent(QShowEvent* event) override {
        QWidget::showEvent(event);
        repositionOverlayWidgets();
    }

private:
    graph::GraphViewport* viewport_ = nullptr;
    QFrame* top_center_banner_ = nullptr;
    QFrame* top_right_hud_ = nullptr;
};

}  // namespace

struct MainWindow::Impl {
    enum class BannerMode : std::uint8_t {
        None = 0,
        HopDistance = 1,
        ShortestPath = 2,
        Notice = 3,
    };

    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();
    settings::AppPreferences prefs{};

    storage::MappedGraphStore store;
    storage::ArticleDatabase db;
    std::filesystem::path data_dir;

    int min_left_width = 290;
    int default_left_width = 330;
    int min_right_width = 280;
    int default_right_width = 440;
    int saved_left_width = 330;
    int saved_right_width = 440;
    bool initial_layout_applied = false;
    bool updating_theme_programmatically = false;

    std::vector<core::DocId> active_shortest_path;
    core::DocId hop_source_id = core::kInvalidDocId;
    BannerMode banner_mode = BannerMode::None;
    QString transient_notice_text;
    QTimer* notice_timer = nullptr;

    // Splitter & left stack
    QSplitter* splitter = nullptr;
    QStackedWidget* left_stack = nullptr;

    // Slim top bar controls (Qt parented)
    QToolButton* toggle_left_btn = nullptr;
    QToolButton* explore_mode_btn = nullptr;
    QToolButton* race_mode_btn = nullptr;
    QToolButton* settings_btn = nullptr;
    QToolButton* toggle_right_btn = nullptr;

    // Center stage & floating canvas HUD (Qt parented)
    CanvasStageWidget* center_stage = nullptr;
    graph::GraphViewport* viewport = nullptr;
    QFrame* top_center_banner = nullptr;
    QLabel* banner_label = nullptr;
    QToolButton* banner_close_btn = nullptr;
    QFrame* top_right_hud = nullptr;
    QToolButton* global_mode_btn = nullptr;
    QToolButton* ego_mode_btn = nullptr;
    QToolButton* ego_spring_btn = nullptr;
    QToolButton* labels_btn = nullptr;
    QToolButton* reset_view_btn = nullptr;

    // Panes & dialog (Qt parented)
    sidebar::ControlSidebar* control_sidebar = nullptr;
    race::RacePanel* race_panel = nullptr;
    reader::ArticleReader* article_reader = nullptr;
    settings::SettingsDialog* settings_dialog = nullptr;

    MainWindow* owner = nullptr;

    void computeFontDerivedMetrics() {
        const QFont ui_font(fonts.sans_family, 10);
        const QFontMetrics fm(ui_font);
        const int filter_row_w =
            fm.horizontalAdvance(QStringLiteral("Disguised dead-end orphans  230,408")) + 76;
        min_left_width = std::clamp(filter_row_w, 290, 420);
        default_left_width = std::clamp(min_left_width + 36, 330, 460);

        const int em_w = std::max(7, fm.horizontalAdvance(QStringLiteral("m")));
        min_right_width = std::clamp(em_w * 32, 280, 400);
        default_right_width = std::clamp(em_w * 54, 420, 580);

        saved_left_width = (prefs.left_sidebar_width >= min_left_width)
                               ? prefs.left_sidebar_width
                               : default_left_width;
        saved_right_width = (prefs.right_reader_width >= min_right_width)
                                ? prefs.right_reader_width
                                : default_right_width;
    }

    void buildUi() {
        prefs = settings::loadAppPreferences();
        computeFontDerivedMetrics();

        owner->setWindowTitle(QStringLiteral("SimpleWiki Network Explorer"));
        owner->resize(1440, 900);

        buildToolbar();

        splitter = new QSplitter(Qt::Horizontal, owner);
        splitter->setChildrenCollapsible(true);

        left_stack = new QStackedWidget(splitter);
        left_stack->setMinimumWidth(min_left_width);
        control_sidebar = new sidebar::ControlSidebar(fonts, left_stack);
        race_panel = new race::RacePanel(fonts, left_stack);
        left_stack->addWidget(control_sidebar);
        left_stack->addWidget(race_panel);
        left_stack->setCurrentWidget(control_sidebar);

        center_stage = buildCenterStage(splitter);
        article_reader = new reader::ArticleReader(fonts, splitter);
        article_reader->setMinimumWidth(min_right_width);

        splitter->addWidget(left_stack);
        splitter->addWidget(center_stage);
        splitter->addWidget(article_reader);
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setStretchFactor(2, 0);

        owner->setCentralWidget(splitter);
        owner->statusBar()->showMessage(QStringLiteral("Ready"));

        notice_timer = new QTimer(owner);
        notice_timer->setSingleShot(true);
        QObject::connect(notice_timer, &QTimer::timeout, owner, [this]() {
            transient_notice_text.clear();
            updateOverlayBanner();
        });

        applyPreferencesToViewportAndControls();
        applySplitterLayout();
        wireSignals();

        applyStartupTheme();
        updateOverlayBanner();
        updateOverlayLegend();
    }

    void buildToolbar() {
        auto* toolbar = new QToolBar(QStringLiteral("Main Toolbar"), owner);
        toolbar->setMovable(false);
        toolbar->setFloatable(false);
        owner->addToolBar(Qt::TopToolBarArea, toolbar);

        toggle_left_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Left Sidebar"),
            QStringLiteral("Toggle left sidebar (Ctrl+B)"),
            true,
            prefs.left_sidebar_visible);
        toggle_left_btn->setProperty("shellToggle", true);
        toggle_left_btn->setFixedSize(28, 28);
        toggle_left_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_B));
        toolbar->addWidget(toggle_left_btn);

        auto* mode_frame = new QFrame(toolbar);
        mode_frame->setProperty("segmented", true);
        mode_frame->setMinimumHeight(28);
        auto* mode_layout = new QHBoxLayout(mode_frame);
        mode_layout->setContentsMargins(0, 0, 0, 0);
        mode_layout->setSpacing(2);

        auto* mode_group = new QButtonGroup(mode_frame);
        mode_group->setExclusive(true);

        explore_mode_btn = makeIconToolButton(
            mode_frame,
            QStringLiteral("Explore"),
            QStringLiteral("Explore network mode"),
            true,
            true,
            Qt::ToolButtonTextBesideIcon);
        explore_mode_btn->setProperty("segment", true);

        race_mode_btn = makeIconToolButton(
            mode_frame,
            QStringLiteral("Wiki Race"),
            QStringLiteral("Wiki Race game mode"),
            true,
            false,
            Qt::ToolButtonTextBesideIcon);
        race_mode_btn->setProperty("segment", true);

        mode_group->addButton(explore_mode_btn);
        mode_group->addButton(race_mode_btn);
        mode_layout->addWidget(explore_mode_btn);
        mode_layout->addWidget(race_mode_btn);
        toolbar->addWidget(mode_frame);

        // QLabel is guaranteed transparent by ThemePalette QSS and acts as toolbar stretch.
        auto* spacer = new QLabel(toolbar);
        spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        toolbar->addWidget(spacer);

        settings_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Settings"),
            QStringLiteral("Settings (Ctrl+,)"),
            false,
            false,
            Qt::ToolButtonTextBesideIcon);
        settings_btn->setMinimumHeight(28);
        settings_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Comma));
        toolbar->addWidget(settings_btn);

        toggle_right_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Article Reader"),
            QStringLiteral("Toggle article reader (Ctrl+\\)"),
            true,
            prefs.right_reader_visible);
        toggle_right_btn->setProperty("shellToggle", true);
        toggle_right_btn->setFixedSize(28, 28);
        toggle_right_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Backslash));
        toolbar->addWidget(toggle_right_btn);
    }

    CanvasStageWidget* buildCenterStage(QWidget* parent) {
        auto* stage = new CanvasStageWidget(parent);
        stage->setMinimumWidth(kMinCenterWidth);

        viewport = new graph::GraphViewport(stage);

        // Top-center dismissible overlay banner for Hop Distance / Shortest Path.
        top_center_banner = new QFrame(stage);
        top_center_banner->setProperty("hud", true);
        top_center_banner->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Maximum);
        auto* banner_layout = new QHBoxLayout(top_center_banner);
        banner_layout->setContentsMargins(10, 5, 8, 5);
        banner_layout->setSpacing(8);

        banner_label = new QLabel(top_center_banner);
        QFont banner_font(fonts.sans_family, 10);
        banner_font.setWeight(QFont::Medium);
        banner_label->setFont(banner_font);

        banner_close_btn = makeIconToolButton(
            top_center_banner,
            QStringLiteral("Reset"),
            QStringLiteral("Clear active canvas overlay"),
            false,
            false,
            Qt::ToolButtonTextBesideIcon,
            kBannerIconPx);

        banner_layout->addWidget(banner_label);
        banner_layout->addWidget(banner_close_btn);
        top_center_banner->setVisible(false);

        // Top-right floating map controls HUD.
        top_right_hud = new QFrame(stage);
        top_right_hud->setProperty("hud", true);
        top_right_hud->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Maximum);
        auto* hud_layout = new QHBoxLayout(top_right_hud);
        hud_layout->setContentsMargins(5, 4, 5, 4);
        hud_layout->setSpacing(5);

        auto* view_seg_frame = new QFrame(top_right_hud);
        view_seg_frame->setProperty("segmented", true);
        auto* view_seg_layout = new QHBoxLayout(view_seg_frame);
        view_seg_layout->setContentsMargins(0, 0, 0, 0);
        view_seg_layout->setSpacing(2);

        auto* view_group = new QButtonGroup(view_seg_frame);
        view_group->setExclusive(true);

        global_mode_btn = makeIconToolButton(
            view_seg_frame,
            QStringLiteral("Global"),
            QStringLiteral("Global network map"),
            true,
            true,
            Qt::ToolButtonTextOnly,
            kHudIconPx);
        global_mode_btn->setProperty("segment", true);

        ego_mode_btn = makeIconToolButton(
            view_seg_frame,
            QStringLiteral("Local Ego"),
            QStringLiteral("Local neighborhood around selected article"),
            true,
            false,
            Qt::ToolButtonTextOnly,
            kHudIconPx);
        ego_mode_btn->setProperty("segment", true);

        view_group->addButton(global_mode_btn);
        view_group->addButton(ego_mode_btn);
        view_seg_layout->addWidget(global_mode_btn);
        view_seg_layout->addWidget(ego_mode_btn);

        ego_spring_btn = makeIconToolButton(
            top_right_hud,
            QStringLiteral("Spring"),
            QStringLiteral("Toggle Ego Spring relaxation"),
            true,
            true,
            Qt::ToolButtonTextBesideIcon,
            kHudIconPx);
        ego_spring_btn->setEnabled(false);
        ego_spring_btn->setVisible(false);

        labels_btn = makeIconToolButton(
            top_right_hud,
            QStringLiteral("Labels"),
            QStringLiteral("Toggle map labels"),
            true,
            prefs.show_labels,
            Qt::ToolButtonTextBesideIcon,
            kHudIconPx);

        reset_view_btn = makeIconToolButton(
            top_right_hud,
            QStringLiteral("Reset"),
            QStringLiteral("Reset camera view"),
            false,
            false,
            Qt::ToolButtonTextBesideIcon,
            kHudIconPx);

        auto* hud_sep = new QFrame(top_right_hud);
        hud_sep->setFrameShape(QFrame::VLine);
        hud_sep->setFrameShadow(QFrame::Plain);
        hud_sep->setFixedSize(1, 16);

        hud_layout->addWidget(view_seg_frame);
        hud_layout->addWidget(hud_sep);
        hud_layout->addWidget(ego_spring_btn);
        hud_layout->addWidget(labels_btn);
        hud_layout->addWidget(reset_view_btn);

        stage->attachChildren(viewport, top_center_banner, top_right_hud);
        return stage;
    }

    void applyPreferencesToViewportAndControls() {
        if (viewport != nullptr) {
            viewport->setLabelFontFamily(fonts.sans_family);
            viewport->setGlowEnabled(prefs.glow_enabled);
            viewport->setGlowIntensity(prefs.glow_intensity);
            viewport->setNodeSizingMode(prefs.sizing_mode);
            viewport->setNodeSizeScale(prefs.node_size_scale);
            viewport->setDegreeContrast(prefs.degree_contrast);
            viewport->setShowLabels(prefs.show_labels);
            viewport->setShowDetachedOrphans(prefs.show_detached_orphans);
            viewport->setColorMode(prefs.color_mode);
            viewport->setNavigationMode(prefs.navigation_mode);
        }
        if (labels_btn != nullptr) {
            const QSignalBlocker blocker(labels_btn);
            labels_btn->setChecked(prefs.show_labels);
        }
        if (control_sidebar != nullptr) {
            control_sidebar->syncColorMode(prefs.color_mode);
            control_sidebar->syncNodeSizingMode(prefs.sizing_mode);
        }
        if (toggle_left_btn != nullptr) {
            const QSignalBlocker blocker(toggle_left_btn);
            toggle_left_btn->setChecked(prefs.left_sidebar_visible);
        }
        if (toggle_right_btn != nullptr) {
            const QSignalBlocker blocker(toggle_right_btn);
            toggle_right_btn->setChecked(prefs.right_reader_visible);
        }
    }

    void applyStartupTheme() {
        if (!prefs.custom_theme_path.trimmed().isEmpty()) {
            QFile file(prefs.custom_theme_path);
            if (file.open(QIODevice::ReadOnly)) {
                const QByteArray bytes = file.readAll();
                const std::string_view json_view(
                    bytes.constData(), static_cast<std::size_t>(bytes.size()));
                if (auto parsed = theme::ThemePalette::fromJsonString(json_view); parsed.has_value()) {
                    updating_theme_programmatically = true;
                    owner->applyTheme(*parsed);
                    updating_theme_programmatically = false;
                    return;
                }
            }
            prefs.custom_theme_path.clear();
        }

        constexpr int kMaxThemeIndex = static_cast<int>(theme::kBuiltInThemeCount) - 1;
        const auto built_in =
            static_cast<theme::BuiltInTheme>(std::clamp(prefs.theme_index, 0, kMaxThemeIndex));
        updating_theme_programmatically = true;
        owner->applyTheme(theme::ThemePalette::fromBuiltIn(built_in));
        updating_theme_programmatically = false;
    }

    void persistPreferences() {
        if (splitter != nullptr) {
            const QList<int> sizes = splitter->sizes();
            if (sizes.size() == 3 && (sizes[0] + sizes[1] + sizes[2]) > 0) {
                if (sizes[0] > 0) {
                    saved_left_width = std::max(sizes[0], min_left_width);
                }
                if (sizes[2] > 0) {
                    saved_right_width = std::max(sizes[2], min_right_width);
                }
                prefs.left_sidebar_visible = (sizes[0] > 0);
                prefs.right_reader_visible = (sizes[2] > 0);
            }
        }
        prefs.left_sidebar_width = saved_left_width;
        prefs.right_reader_width = saved_right_width;
        settings::saveAppPreferences(prefs);
    }

    void applySplitterLayout() {
        if (splitter == nullptr) {
            return;
        }
        if (left_stack != nullptr) {
            left_stack->setVisible(prefs.left_sidebar_visible);
        }
        if (article_reader != nullptr) {
            article_reader->setVisible(prefs.right_reader_visible);
        }
        const int total_w = (splitter->width() > 0) ? splitter->width() : owner->width();
        const int left_w =
            prefs.left_sidebar_visible ? std::max(saved_left_width, min_left_width) : 0;
        const int right_w =
            prefs.right_reader_visible ? std::max(saved_right_width, min_right_width) : 0;
        const int center_w = std::max(kMinCenterWidth, total_w - left_w - right_w);
        splitter->setSizes({left_w, center_w, right_w});
    }

    void wireSignals() {
        QObject::connect(
            splitter,
            &QSplitter::splitterMoved,
            owner,
            [this](int, int) { syncSidebarTogglesFromSplitter(); });

        QObject::connect(toggle_left_btn, &QToolButton::toggled, owner, [this](bool visible) {
            setLeftSidebarVisible(visible);
        });
        QObject::connect(toggle_right_btn, &QToolButton::toggled, owner, [this](bool visible) {
            setRightSidebarVisible(visible);
        });

        QObject::connect(explore_mode_btn, &QToolButton::toggled, owner, [this](bool checked) {
            if (!checked) {
                return;
            }
            if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
                race_panel->resetRace();
            }
            switchToExploreMode();
        });

        QObject::connect(race_mode_btn, &QToolButton::toggled, owner, [this](bool checked) {
            if (!checked) {
                return;
            }
            switchToRaceMode();
        });

        QObject::connect(settings_btn, &QToolButton::clicked, owner, [this]() {
            openSettingsDialog();
        });

        QObject::connect(banner_close_btn, &QToolButton::clicked, owner, [this]() {
            if (banner_mode == BannerMode::HopDistance) {
                if (control_sidebar != nullptr) {
                    control_sidebar->clearHops();
                }
            } else if (banner_mode == BannerMode::ShortestPath) {
                if (control_sidebar != nullptr) {
                    control_sidebar->clearShortestPath();
                }
            } else if (banner_mode == BannerMode::Notice) {
                transient_notice_text.clear();
                if (notice_timer != nullptr) {
                    notice_timer->stop();
                }
                updateOverlayBanner();
            }
        });

        QObject::connect(reset_view_btn, &QToolButton::clicked, owner, [this]() {
            if (viewport != nullptr) {
                viewport->resetView();
            }
        });

        QObject::connect(labels_btn, &QToolButton::toggled, owner, [this](bool enabled) {
            prefs.show_labels = enabled;
            if (viewport != nullptr) {
                viewport->setShowLabels(enabled);
            }
            if (settings_dialog != nullptr) {
                settings_dialog->syncPreferences(prefs);
            }
            refreshToggleIcons();
            persistPreferences();
        });

        QObject::connect(global_mode_btn, &QToolButton::toggled, owner, [this](bool checked) {
            if (!checked) {
                return;
            }
            if (viewport != nullptr) {
                viewport->setViewMode(graph::ViewMode::GlobalMap);
            }
            if (ego_spring_btn != nullptr) {
                ego_spring_btn->setEnabled(false);
                ego_spring_btn->setVisible(false);
            }
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            updateOverlayLegend();
        });

        QObject::connect(ego_mode_btn, &QToolButton::toggled, owner, [this](bool enabled) {
            if (!enabled) {
                return;
            }
            const core::DocId selected =
                (viewport != nullptr) ? viewport->selectedNode() : core::kInvalidDocId;
            const bool has_valid_selection =
                store.isLoaded() && selected != core::kInvalidDocId &&
                store.graph().validDoc(selected);
            if (!has_valid_selection) {
                {
                    const QSignalBlocker ego_blocker(ego_mode_btn);
                    const QSignalBlocker global_blocker(global_mode_btn);
                    ego_mode_btn->setChecked(false);
                    global_mode_btn->setChecked(true);
                }
                if (viewport != nullptr) {
                    viewport->setViewMode(graph::ViewMode::GlobalMap);
                }
                if (ego_spring_btn != nullptr) {
                    ego_spring_btn->setEnabled(false);
                    ego_spring_btn->setVisible(false);
                }
                if (center_stage != nullptr) {
                    center_stage->repositionOverlayWidgets();
                }
                const QString hint = QStringLiteral(
                    "Select an article node on the graph or via the sidebar before "
                    "switching to Local Ego View.");
                owner->statusBar()->showMessage(hint, 5000);
                transient_notice_text =
                    QStringLiteral("Select an article to inspect Local Ego View");
                if (notice_timer != nullptr) {
                    notice_timer->start(4500);
                }
                updateOverlayBanner();
                updateOverlayLegend();
                return;
            }

            if (viewport != nullptr) {
                viewport->setViewMode(graph::ViewMode::LocalEgo);
            }
            if (ego_spring_btn != nullptr) {
                ego_spring_btn->setEnabled(true);
                ego_spring_btn->setVisible(true);
                if (viewport != nullptr) {
                    const QSignalBlocker spring_blocker(ego_spring_btn);
                    ego_spring_btn->setChecked(viewport->egoSpringEnabled());
                }
                refreshToggleIcons();
            }
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            updateOverlayLegend();
        });

        QObject::connect(ego_spring_btn, &QToolButton::toggled, owner, [this](bool enabled) {
            if (viewport != nullptr) {
                viewport->setEgoSpringEnabled(enabled);
            }
            refreshToggleIcons();
            updateOverlayLegend();
        });

        // ControlSidebar -> MainWindow orchestration
        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::articleSelected,
            owner,
            [this](std::uint32_t doc_id, bool animate_focus) {
                selectExploreArticle(static_cast<core::DocId>(doc_id), animate_focus, true);
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::colorModeChanged,
            owner,
            [this](graph::ColorMode mode) {
                if (mode != graph::ColorMode::HopDistance) {
                    prefs.color_mode = mode;
                    hop_source_id = core::kInvalidDocId;
                    persistPreferences();
                }
                if (viewport != nullptr) {
                    viewport->setColorMode(mode);
                    if (mode == graph::ColorMode::HopDistance) {
                        updateHopDistancesForSelection();
                    }
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::nodeSizingModeChanged,
            owner,
            [this](graph::NodeSizingMode mode) {
                prefs.sizing_mode = mode;
                if (viewport != nullptr) {
                    viewport->setNodeSizingMode(mode);
                }
                if (settings_dialog != nullptr) {
                    settings_dialog->syncPreferences(prefs);
                }
                persistPreferences();
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::structuralMaskChanged,
            owner,
            [this](std::uint8_t mask) {
                if (viewport != nullptr) {
                    viewport->setStructuralClassMask(mask);
                }
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::primaryCategoryFilterChanged,
            owner,
            [this](int category_id) {
                if (viewport != nullptr) {
                    viewport->setCategoryFilter(category_id);
                }
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::highlightSubsetChanged,
            owner,
            [this](const std::vector<core::DocId>& subset) {
                if (viewport != nullptr) {
                    viewport->setHighlightSubset(subset);
                }
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::shortestPathHighlighted,
            owner,
            [this](const std::vector<core::DocId>& path) {
                active_shortest_path = path;
                if (viewport != nullptr) {
                    viewport->setHighlightPath(path);
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::hopDistancesComputed,
            owner,
            [this](const std::vector<std::uint8_t>& distances) {
                hop_source_id = resolveHopSourceId(distances);
                if (viewport != nullptr) {
                    viewport->setHopDistances(distances);
                    viewport->setColorMode(graph::ColorMode::HopDistance);
                }
                if (control_sidebar != nullptr) {
                    control_sidebar->syncColorMode(graph::ColorMode::HopDistance);
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::hopsCleared,
            owner,
            [this]() {
                hop_source_id = core::kInvalidDocId;
                if (viewport != nullptr) {
                    viewport->setHopDistances({});
                    if (viewport->colorMode() == graph::ColorMode::HopDistance) {
                        viewport->setColorMode(prefs.color_mode);
                        if (control_sidebar != nullptr) {
                            control_sidebar->syncColorMode(prefs.color_mode);
                        }
                    }
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::statusMessageRequested,
            owner,
            [this](const QString& message, int timeout_ms) {
                owner->statusBar()->showMessage(message, timeout_ms);
            });

        // GraphViewport -> Explore orchestration
        QObject::connect(
            viewport,
            &graph::GraphViewport::nodeSelected,
            owner,
            [this](std::uint32_t doc_id) {
                if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
                    return;
                }
                selectExploreArticle(static_cast<core::DocId>(doc_id), false, true);
            });

        QObject::connect(
            viewport,
            &graph::GraphViewport::nodeHovered,
            owner,
            [this](std::uint32_t doc_id) {
                if (!store.isLoaded() ||
                    (race_panel != nullptr && race_panel->state() == race::RaceState::Active)) {
                    return;
                }
                const auto id = static_cast<core::DocId>(doc_id);
                if (!store.graph().validDoc(id)) {
                    return;
                }
                const auto& meta = store.graph().meta(id);
                owner->statusBar()->showMessage(
                    QStringLiteral("Hover: %1 - %2 incoming, %3 outgoing (%4)")
                        .arg(toQString(store.graph().title(id)),
                             formatWithCommas(meta.in_degree),
                             formatWithCommas(meta.out_degree),
                             humanStructuralClassSingular(meta.structuralClassEnum())),
                    3000);
            });

        // ArticleReader -> Explore or Active Race routing
        QObject::connect(
            article_reader,
            &reader::ArticleReader::articleLinkActivated,
            owner,
            [this](std::uint32_t raw_doc_id) {
                const auto doc_id = static_cast<core::DocId>(raw_doc_id);
                if (!store.isLoaded() || !store.graph().validDoc(doc_id)) {
                    return;
                }
                if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
                    setRightSidebarVisible(true);
                    if (article_reader->currentDocId() != doc_id) {
                        article_reader->displayArticle(doc_id, true);
                    }
                    race_panel->recordPlayerNavigation(doc_id);
                    return;
                }
                selectExploreArticle(doc_id, true, true);
            });

        QObject::connect(
            article_reader,
            &reader::ArticleReader::focusNodeRequested,
            owner,
            [this](std::uint32_t raw_doc_id) {
                if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
                    return;
                }
                const auto doc_id = static_cast<core::DocId>(raw_doc_id);
                if (store.isLoaded() && store.graph().validDoc(doc_id)) {
                    if (control_sidebar != nullptr) {
                        control_sidebar->ensureStructuralClassChecked(
                            store.graph().meta(doc_id).structuralClassEnum());
                        control_sidebar->setSelectedNode(doc_id);
                    }
                    if (viewport != nullptr) {
                        viewport->setSelectedNode(doc_id, true);
                    }
                }
            });

        QObject::connect(
            article_reader,
            &reader::ArticleReader::rawCategorySelected,
            owner,
            [this](const QString& raw_category) {
                if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
                    return;
                }
                switchToExploreMode();
                setLeftSidebarVisible(true);
                if (control_sidebar != nullptr) {
                    control_sidebar->setRawCategoryFilter(raw_category);
                }
            });

        QObject::connect(
            article_reader,
            &reader::ArticleReader::statusMessageRequested,
            owner,
            [this](const QString& message, int timeout_ms) {
                owner->statusBar()->showMessage(message, timeout_ms);
            });

        // RacePanel -> Viewport / Reader orchestration
        QObject::connect(
            race_panel,
            &race::RacePanel::raceActiveChanged,
            owner,
            [this](bool active) {
                if (viewport != nullptr) {
                    viewport->setInteractionLocked(active);
                }
                if (article_reader != nullptr) {
                    article_reader->setRaceModeLocked(active);
                }
                if (active) {
                    switchToRaceMode();
                    setRightSidebarVisible(true);
                    ensureGlobalMapMode();
                    if (viewport != nullptr) {
                        viewport->setHighlightSubset({});
                        if (race_panel != nullptr && !race_panel->playerTrail().empty()) {
                            const auto& trail = race_panel->playerTrail();
                            viewport->setHighlightPath({}, trail);
                            viewport->setSelectedNode(trail.back(), trail.size() == 1u);
                        } else if (race_panel != nullptr && store.isLoaded() &&
                                   store.graph().validDoc(race_panel->startNode())) {
                            const std::array<core::DocId, 1> start_trail = {
                                race_panel->startNode()};
                            viewport->setHighlightPath({}, start_trail);
                            viewport->setSelectedNode(race_panel->startNode(), true);
                        } else {
                            viewport->setHighlightPath({}, {});
                            viewport->setSelectedNode(core::kInvalidDocId, false);
                        }
                    }
                    if (store.isLoaded() && race_panel != nullptr &&
                        store.graph().validDoc(race_panel->startNode()) &&
                        article_reader != nullptr &&
                        article_reader->currentDocId() != race_panel->startNode()) {
                        article_reader->displayArticle(race_panel->startNode(), false);
                    }
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::liveTrailUpdated,
            owner,
            [this](const std::vector<core::DocId>& player_trail) {
                if (race_panel != nullptr && race_panel->state() == race::RaceState::Active &&
                    !player_trail.empty() && viewport != nullptr) {
                    viewport->setHighlightPath({}, player_trail);
                    viewport->setSelectedNode(player_trail.back(), player_trail.size() == 1u);
                }
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::openArticleRequested,
            owner,
            [this](std::uint32_t raw_doc_id) {
                const auto doc_id = static_cast<core::DocId>(raw_doc_id);
                if (store.isLoaded() && store.graph().validDoc(doc_id) &&
                    article_reader != nullptr) {
                    setRightSidebarVisible(true);
                    if (article_reader->currentDocId() != doc_id) {
                        article_reader->displayArticle(doc_id, false);
                    }
                }
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::findInArticleRequested,
            owner,
            [this]() {
                if (article_reader != nullptr) {
                    setRightSidebarVisible(true);
                    article_reader->openFindBar();
                }
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::revealTrailsRequested,
            owner,
            [this](const std::vector<core::DocId>& optimal_path,
                   const std::vector<core::DocId>& player_trail) {
                if (viewport != nullptr) {
                    viewport->setInteractionLocked(false);
                    ensureGlobalMapMode();
                    viewport->setHighlightPath(optimal_path, player_trail);
                    viewport->resetView();
                }
                if (article_reader != nullptr) {
                    article_reader->setRaceModeLocked(false);
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::clearTrailsRequested,
            owner,
            [this]() {
                if (viewport != nullptr) {
                    viewport->setHighlightPath({}, {});
                }
                updateOverlayBanner();
                updateOverlayLegend();
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::statusMessageRequested,
            owner,
            [this](const QString& message, int timeout_ms) {
                owner->statusBar()->showMessage(message, timeout_ms);
            });
    }

    void ensureGlobalMapMode() {
        if (viewport != nullptr && viewport->viewMode() == graph::ViewMode::LocalEgo) {
            viewport->setViewMode(graph::ViewMode::GlobalMap);
        }
        syncHudViewMode(graph::ViewMode::GlobalMap);
    }

    void syncHudViewMode(graph::ViewMode mode) {
        const bool is_ego = (mode == graph::ViewMode::LocalEgo);
        if (global_mode_btn != nullptr) {
            const QSignalBlocker blocker(global_mode_btn);
            global_mode_btn->setChecked(!is_ego);
        }
        if (ego_mode_btn != nullptr) {
            const QSignalBlocker blocker(ego_mode_btn);
            ego_mode_btn->setChecked(is_ego);
        }
        if (ego_spring_btn != nullptr) {
            ego_spring_btn->setEnabled(is_ego);
            ego_spring_btn->setVisible(is_ego);
            if (is_ego && viewport != nullptr) {
                const QSignalBlocker spring_blocker(ego_spring_btn);
                ego_spring_btn->setChecked(viewport->egoSpringEnabled());
            }
        }
        if (center_stage != nullptr) {
            center_stage->repositionOverlayWidgets();
        }
    }

    void openSettingsDialog() {
        if (settings_dialog == nullptr) {
            settings_dialog = new settings::SettingsDialog(fonts, owner);
            wireSettingsDialogSignals();
        }
        settings_dialog->setDatasetPath(data_dir.empty() ? QString() : pathToQString(data_dir));
        settings_dialog->syncPreferences(prefs);
        settings_dialog->applyTheme(palette);
        settings_dialog->show();
        settings_dialog->raise();
        settings_dialog->activateWindow();
    }

    void wireSettingsDialogSignals() {
        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::builtInThemeSelected,
            owner,
            [this](int idx) {
                constexpr int kMaxThemeIndex = static_cast<int>(theme::kBuiltInThemeCount) - 1;
                const int clamped = std::clamp(idx, 0, kMaxThemeIndex);
                prefs.theme_index = clamped;
                prefs.custom_theme_path.clear();
                updating_theme_programmatically = true;
                owner->applyTheme(
                    theme::ThemePalette::fromBuiltIn(static_cast<theme::BuiltInTheme>(clamped)));
                updating_theme_programmatically = false;
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::loadCustomThemeRequested,
            owner,
            [this]() { openJsonThemeDialog(); });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::openDatasetRequested,
            owner,
            [this]() { openDatasetDialog(); });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::glowEnabledChanged,
            owner,
            [this](bool enabled) {
                prefs.glow_enabled = enabled;
                if (viewport != nullptr) {
                    viewport->setGlowEnabled(enabled);
                }
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::glowIntensityChanged,
            owner,
            [this](float intensity) {
                prefs.glow_intensity = intensity;
                if (viewport != nullptr) {
                    viewport->setGlowIntensity(intensity);
                }
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::nodeSizingModeChanged,
            owner,
            [this](graph::NodeSizingMode mode) {
                prefs.sizing_mode = mode;
                if (viewport != nullptr) {
                    viewport->setNodeSizingMode(mode);
                }
                if (control_sidebar != nullptr) {
                    control_sidebar->syncNodeSizingMode(mode);
                }
                updateOverlayLegend();
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::nodeSizeScaleChanged,
            owner,
            [this](float scale) {
                prefs.node_size_scale = scale;
                if (viewport != nullptr) {
                    viewport->setNodeSizeScale(scale);
                }
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::degreeContrastChanged,
            owner,
            [this](float contrast) {
                prefs.degree_contrast = contrast;
                if (viewport != nullptr) {
                    viewport->setDegreeContrast(contrast);
                }
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::showLabelsChanged,
            owner,
            [this](bool enabled) {
                prefs.show_labels = enabled;
                if (viewport != nullptr) {
                    viewport->setShowLabels(enabled);
                }
                if (labels_btn != nullptr) {
                    const QSignalBlocker blocker(labels_btn);
                    labels_btn->setChecked(enabled);
                }
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::showDetachedOrphansChanged,
            owner,
            [this](bool visible) {
                prefs.show_detached_orphans = visible;
                if (viewport != nullptr) {
                    viewport->setShowDetachedOrphans(visible);
                }
                updateOverlayLegend();
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::navigationModeChanged,
            owner,
            [this](graph::NavigationMode mode) {
                prefs.navigation_mode = mode;
                if (viewport != nullptr) {
                    viewport->setNavigationMode(mode);
                }
                persistPreferences();
            });

        QObject::connect(
            settings_dialog,
            &settings::SettingsDialog::resetDefaultsRequested,
            owner,
            [this]() { restoreDefaultPreferences(); });
    }

    void restoreDefaultPreferences() {
        const bool keep_left_vis = prefs.left_sidebar_visible;
        const bool keep_right_vis = prefs.right_reader_visible;
        const int keep_left_w = prefs.left_sidebar_width;
        const int keep_right_w = prefs.right_reader_width;

        prefs = settings::AppPreferences{};
        prefs.left_sidebar_visible = keep_left_vis;
        prefs.right_reader_visible = keep_right_vis;
        prefs.left_sidebar_width = keep_left_w;
        prefs.right_reader_width = keep_right_w;

        hop_source_id = core::kInvalidDocId;
        if (viewport != nullptr) {
            viewport->setHopDistances({});
        }
        applyPreferencesToViewportAndControls();

        updating_theme_programmatically = true;
        owner->applyTheme(theme::ThemePalette::fromBuiltIn(theme::BuiltInTheme::ObsidianDark));
        updating_theme_programmatically = false;

        if (settings_dialog != nullptr) {
            settings_dialog->syncPreferences(prefs);
        }
        updateOverlayBanner();
        updateOverlayLegend();
        persistPreferences();
    }

    void openDatasetDialog() {
        const QString start_dir =
            data_dir.empty() ? QStringLiteral(".") : pathToQString(data_dir);
        const QString dir_path = QFileDialog::getExistingDirectory(
            owner, QStringLiteral("Open Processed Dataset Directory"), start_dir);
        if (!dir_path.isEmpty()) {
            owner->loadDatasetDir(qStringToPath(dir_path));
        }
    }

    void openJsonThemeDialog() {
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
                QStringLiteral("Could not open '%1': %2").arg(file_path, file.errorString()));
            return;
        }
        const QByteArray bytes = file.readAll();
        const std::string_view json_view(
            bytes.constData(), static_cast<std::size_t>(bytes.size()));
        auto parsed = theme::ThemePalette::fromJsonString(json_view);
        if (!parsed) {
            QMessageBox::warning(
                owner, QStringLiteral("Invalid Theme JSON"), toQString(parsed.error()));
            return;
        }
        prefs.custom_theme_path = file_path;
        updating_theme_programmatically = true;
        owner->applyTheme(*parsed);
        updating_theme_programmatically = false;
        if (settings_dialog != nullptr) {
            settings_dialog->syncPreferences(prefs);
        }
        persistPreferences();
    }

    void switchToExploreMode() {
        if (explore_mode_btn != nullptr) {
            const QSignalBlocker blocker(explore_mode_btn);
            explore_mode_btn->setChecked(true);
        }
        if (left_stack != nullptr && control_sidebar != nullptr) {
            left_stack->setCurrentWidget(control_sidebar);
        }
        updateOverlayBanner();
        updateOverlayLegend();
    }

    void switchToRaceMode() {
        if (race_mode_btn != nullptr) {
            const QSignalBlocker blocker(race_mode_btn);
            race_mode_btn->setChecked(true);
        }
        if (left_stack != nullptr && race_panel != nullptr) {
            left_stack->setCurrentWidget(race_panel);
        }
        setLeftSidebarVisible(true);
        updateOverlayBanner();
        updateOverlayLegend();
    }

    void selectExploreArticle(core::DocId doc_id, bool animate_focus, bool push_history) {
        if (!store.isLoaded() || !store.graph().validDoc(doc_id)) {
            return;
        }
        if (!transient_notice_text.isEmpty()) {
            transient_notice_text.clear();
            if (notice_timer != nullptr) {
                notice_timer->stop();
            }
            updateOverlayBanner();
        }
        const auto& graph = store.graph();
        const auto& meta = graph.meta(doc_id);

        if (control_sidebar != nullptr) {
            control_sidebar->ensureStructuralClassChecked(meta.structuralClassEnum());
            control_sidebar->setSelectedNode(doc_id);
        }
        if (viewport != nullptr) {
            viewport->setSelectedNode(doc_id, animate_focus);
            if (viewport->colorMode() == graph::ColorMode::HopDistance) {
                updateHopDistancesForSelection();
            }
        }
        if (article_reader != nullptr && article_reader->currentDocId() != doc_id) {
            article_reader->displayArticle(doc_id, push_history);
        }

        updateOverlayBanner();
        updateOverlayLegend();
        owner->statusBar()->showMessage(
            QStringLiteral("Selected: %1 (ID %2)")
                .arg(toQString(graph.title(doc_id)))
                .arg(formatWithCommas(doc_id)));
    }

    [[nodiscard]] core::DocId resolveHopSourceId(const std::vector<std::uint8_t>& distances) const {
        if (!store.isLoaded()) {
            return core::kInvalidDocId;
        }
        const core::DocId sel =
            (viewport != nullptr) ? viewport->selectedNode() : core::kInvalidDocId;
        if (store.graph().validDoc(sel) && sel < distances.size() && distances[sel] == 0u) {
            return sel;
        }
        for (std::size_t i = 0u; i < distances.size(); ++i) {
            if (distances[i] == 0u) {
                const auto candidate = static_cast<core::DocId>(i);
                if (store.graph().validDoc(candidate)) {
                    return candidate;
                }
            }
        }
        return core::kInvalidDocId;
    }

    void updateHopDistancesForSelection() {
        if (viewport == nullptr || !store.isLoaded()) {
            return;
        }
        const core::DocId sel = viewport->selectedNode();
        if (!store.graph().validDoc(sel)) {
            hop_source_id = core::kInvalidDocId;
            viewport->setHopDistances({});
            return;
        }
        hop_source_id = sel;
        const auto wavefront = core::computeHopWavefront(store.graph(), sel, 0u);
        viewport->setHopDistances(wavefront.distances);
    }

    void setLeftSidebarVisible(bool visible) {
        prefs.left_sidebar_visible = visible;
        if (toggle_left_btn != nullptr && toggle_left_btn->isChecked() != visible) {
            const QSignalBlocker blocker(toggle_left_btn);
            toggle_left_btn->setChecked(visible);
        }
        refreshToggleIcons();
        if (splitter == nullptr) {
            return;
        }
        QList<int> sizes = splitter->sizes();
        if (sizes.size() != 3 || (sizes[0] + sizes[1] + sizes[2]) <= 0) {
            applySplitterLayout();
            return;
        }
        if (!visible) {
            if (sizes[0] > 0) {
                saved_left_width = std::max(sizes[0], min_left_width);
                sizes[1] += sizes[0];
                sizes[0] = 0;
                splitter->setSizes(sizes);
            }
            if (left_stack != nullptr) {
                left_stack->setVisible(false);
            }
            return;
        }
        if (left_stack != nullptr && !left_stack->isVisible()) {
            left_stack->setVisible(true);
        }
        if (sizes[0] > 0) {
            return;
        }
        const int total = sizes[0] + sizes[1] + sizes[2];
        const int target_w = std::max(saved_left_width, min_left_width);
        const int take_center = std::min(target_w, std::max(0, sizes[1] - kMinCenterWidth));
        int take_right = 0;
        if (take_center < target_w && sizes[2] > min_right_width) {
            take_right = std::min(target_w - take_center, sizes[2] - min_right_width);
        }
        sizes[0] = std::max(take_center + take_right, min_left_width);
        sizes[2] = std::max(0, sizes[2] - take_right);
        sizes[1] = std::max(kMinCenterWidth, total - sizes[0] - sizes[2]);
        splitter->setSizes(sizes);
    }

    void setRightSidebarVisible(bool visible) {
        prefs.right_reader_visible = visible;
        if (toggle_right_btn != nullptr && toggle_right_btn->isChecked() != visible) {
            const QSignalBlocker blocker(toggle_right_btn);
            toggle_right_btn->setChecked(visible);
        }
        refreshToggleIcons();
        if (splitter == nullptr) {
            return;
        }
        QList<int> sizes = splitter->sizes();
        if (sizes.size() != 3 || (sizes[0] + sizes[1] + sizes[2]) <= 0) {
            applySplitterLayout();
            return;
        }
        if (!visible) {
            if (sizes[2] > 0) {
                saved_right_width = std::max(sizes[2], min_right_width);
                sizes[1] += sizes[2];
                sizes[2] = 0;
                splitter->setSizes(sizes);
            }
            if (article_reader != nullptr) {
                article_reader->setVisible(false);
            }
            return;
        }
        if (article_reader != nullptr && !article_reader->isVisible()) {
            article_reader->setVisible(true);
        }
        if (sizes[2] > 0) {
            return;
        }
        const int total = sizes[0] + sizes[1] + sizes[2];
        const int target_w = std::max(saved_right_width, min_right_width);
        const int take_center = std::min(target_w, std::max(0, sizes[1] - kMinCenterWidth));
        int take_left = 0;
        if (take_center < target_w && sizes[0] > min_left_width) {
            take_left = std::min(target_w - take_center, sizes[0] - min_left_width);
        }
        sizes[2] = std::max(take_center + take_left, min_right_width);
        sizes[0] = std::max(0, sizes[0] - take_left);
        sizes[1] = std::max(kMinCenterWidth, total - sizes[0] - sizes[2]);
        splitter->setSizes(sizes);
    }

    void syncSidebarTogglesFromSplitter() {
        if (splitter == nullptr) {
            return;
        }
        const QList<int> sizes = splitter->sizes();
        if (sizes.size() != 3 || (sizes[0] + sizes[1] + sizes[2]) <= 0) {
            return;
        }
        if (sizes[0] > 0) {
            saved_left_width = std::max(sizes[0], min_left_width);
        }
        if (sizes[2] > 0) {
            saved_right_width = std::max(sizes[2], min_right_width);
        }
        prefs.left_sidebar_visible = (sizes[0] > 0);
        prefs.right_reader_visible = (sizes[2] > 0);
        if (toggle_left_btn != nullptr) {
            const QSignalBlocker blocker(toggle_left_btn);
            toggle_left_btn->setChecked(prefs.left_sidebar_visible);
        }
        if (toggle_right_btn != nullptr) {
            const QSignalBlocker blocker(toggle_right_btn);
            toggle_right_btn->setChecked(prefs.right_reader_visible);
        }
        refreshToggleIcons();
    }

    void refreshToggleIcons() {
        const QColor fg = palette.text_primary;
        const QColor muted = palette.text_muted;
        const QColor secondary = palette.text_secondary;
        const QColor accent = palette.accent;

        if (toggle_left_btn != nullptr) {
            toggle_left_btn->setIcon(theme::IconLoader::tintedIcon(
                "panel-left", toggle_left_btn->isChecked() ? fg : muted, kToolbarIconPx));
        }
        if (toggle_right_btn != nullptr) {
            toggle_right_btn->setIcon(theme::IconLoader::tintedIcon(
                "panel-right", toggle_right_btn->isChecked() ? fg : muted, kToolbarIconPx));
        }
        if (ego_spring_btn != nullptr) {
            ego_spring_btn->setIcon(theme::IconLoader::tintedIcon(
                "atom", ego_spring_btn->isChecked() ? accent : secondary, kHudIconPx));
        }
        if (labels_btn != nullptr) {
            labels_btn->setIcon(theme::IconLoader::tintedIcon(
                "tag", labels_btn->isChecked() ? accent : secondary, kHudIconPx));
        }
    }

    void refreshThemeIcons() {
        const QColor fg = palette.text_primary;
        const QColor secondary = palette.text_secondary;

        refreshToggleIcons();
        if (explore_mode_btn != nullptr) {
            explore_mode_btn->setIcon(
                theme::IconLoader::tintedIcon("compass", fg, kToolbarIconPx));
        }
        if (race_mode_btn != nullptr) {
            race_mode_btn->setIcon(
                theme::IconLoader::tintedIcon("trophy", fg, kToolbarIconPx));
        }
        if (settings_btn != nullptr) {
            settings_btn->setIcon(
                theme::IconLoader::tintedIcon("settings", fg, kToolbarIconPx));
        }
        if (reset_view_btn != nullptr) {
            reset_view_btn->setIcon(theme::IconLoader::tintedIcon("rotate-ccw", fg, kHudIconPx));
        }
        if (banner_close_btn != nullptr) {
            banner_close_btn->setIcon(theme::IconLoader::tintedIcon("x", secondary, kBannerIconPx));
        }
    }

    void updateOverlayBanner() {
        if (top_center_banner == nullptr || banner_label == nullptr || banner_close_btn == nullptr) {
            return;
        }
        const bool race_active =
            race_panel != nullptr && race_panel->state() == race::RaceState::Active;
        if (race_active || !store.isLoaded()) {
            if (!transient_notice_text.isEmpty()) {
            banner_mode = BannerMode::Notice;
            banner_label->setText(transient_notice_text);
            banner_close_btn->setText(QStringLiteral("Dismiss"));
            banner_close_btn->setToolTip(QStringLiteral("Dismiss notice"));
            top_center_banner->setVisible(true);
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            return;
        }

        banner_mode = BannerMode::None;
            top_center_banner->setVisible(false);
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            return;
        }

        if (viewport != nullptr && viewport->colorMode() == graph::ColorMode::HopDistance) {
            banner_mode = BannerMode::HopDistance;
            core::DocId src = hop_source_id;
            if (!store.graph().validDoc(src)) {
                src = viewport->selectedNode();
            }
            if (store.graph().validDoc(src)) {
                const QString raw_title = toQString(store.graph().title(src));
                const QFontMetrics fm(banner_label->font());
                const QString elided = fm.elidedText(raw_title, Qt::ElideRight, 280);
                banner_label->setText(QStringLiteral("Hop Distance from %1").arg(elided));
            } else {
                banner_label->setText(QStringLiteral("Hop Distance"));
            }
            banner_close_btn->setText(QStringLiteral("Reset"));
            banner_close_btn->setToolTip(
                QStringLiteral("Reset hop coloring and restore previous color mode"));
            top_center_banner->setVisible(true);
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            return;
        }

        if (!active_shortest_path.empty()) {
            banner_mode = BannerMode::ShortestPath;
            const std::size_t hops =
                (active_shortest_path.size() > 1u) ? (active_shortest_path.size() - 1u) : 0u;
            banner_label->setText(
                QStringLiteral("Shortest Path (%1 %2)")
                    .arg(hops)
                    .arg(hops == 1u ? QStringLiteral("hop") : QStringLiteral("hops")));
            banner_close_btn->setText(QStringLiteral("Clear"));
            banner_close_btn->setToolTip(QStringLiteral("Clear highlighted shortest path"));
            top_center_banner->setVisible(true);
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            return;
        }

        if (!transient_notice_text.isEmpty()) {
            banner_mode = BannerMode::Notice;
            banner_label->setText(transient_notice_text);
            banner_close_btn->setText(QStringLiteral("Dismiss"));
            banner_close_btn->setToolTip(QStringLiteral("Dismiss notice"));
            top_center_banner->setVisible(true);
            if (center_stage != nullptr) {
                center_stage->repositionOverlayWidgets();
            }
            return;
        }

        banner_mode = BannerMode::None;
        top_center_banner->setVisible(false);
        if (center_stage != nullptr) {
            center_stage->repositionOverlayWidgets();
        }
    }

    void updateOverlayLegend() {
        if (viewport == nullptr) {
            return;
        }
        if (!store.isLoaded()) {
            viewport->setStatusOverlayText(QStringLiteral("No dataset loaded"));
            return;
        }
        if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
            viewport->setStatusOverlayText(QStringLiteral("Wiki Race - Active"));
            return;
        }

        const auto& graph = store.graph();
        const std::uint8_t mask = viewport->structuralClassMask();
        const int cat_filter = viewport->categoryFilter();
        const bool show_orphans = viewport->showDetachedOrphans();

        std::uint32_t visible_count = 0u;
        for (const auto& meta : graph.allMeta()) {
            if (!show_orphans && !meta.isInLargestComponent()) {
                continue;
            }
            const auto cls_bit = static_cast<unsigned>(meta.structuralClassEnum());
            const bool class_ok = ((static_cast<unsigned>(mask) >> cls_bit) & 1u) != 0u;
            const bool cat_ok =
                (cat_filter < 0) || (static_cast<int>(meta.primary_category_id) == cat_filter);
            if (class_ok && cat_ok) {
                ++visible_count;
            }
        }

        const char* view_name = "Global Map";
        if (viewport->viewMode() == graph::ViewMode::LocalEgo) {
            view_name = viewport->egoSpringEnabled() ? "Local Ego (Spring)" : "Local Ego";
        }

        const char* color_name = "Community";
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

        const QString text = QStringLiteral("%1 - %2 - %3 / %4 articles")
                                 .arg(QLatin1StringView(view_name),
                                      QLatin1StringView(color_name),
                                      formatWithCommas(visible_count),
                                      formatWithCommas(graph.nodeCount()));
        viewport->setStatusOverlayText(text);
    }
};

MainWindow::MainWindow(theme::BundledFonts fonts, QWidget* parent)
    : QMainWindow(parent), impl_(std::make_unique<Impl>()) {
    impl_->fonts = std::move(fonts);
    impl_->owner = this;
    impl_->buildUi();
}

MainWindow::~MainWindow() {
    if (impl_ != nullptr) {
        // Detach dataset pointers from child panes before impl_->store/db are destroyed.
        if (impl_->control_sidebar != nullptr) {
            impl_->control_sidebar->setDataset(nullptr, nullptr);
        }
        if (impl_->race_panel != nullptr) {
            impl_->race_panel->setDataset(nullptr, nullptr);
        }
        if (impl_->article_reader != nullptr) {
            impl_->article_reader->setDataset(nullptr, nullptr);
        }
        if (impl_->viewport != nullptr) {
            impl_->viewport->setDataset(nullptr);
        }
    }
}

void MainWindow::closeEvent(QCloseEvent* event) {
    if (impl_ != nullptr) {
        impl_->persistPreferences();
    }
    QMainWindow::closeEvent(event);
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    if (impl_ != nullptr) {
        if (!impl_->initial_layout_applied) {
            impl_->initial_layout_applied = true;
            impl_->applySplitterLayout();
        }
        if (impl_->center_stage != nullptr) {
            impl_->center_stage->repositionOverlayWidgets();
        }
    }
}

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

    if (impl_->race_panel != nullptr) {
        impl_->race_panel->resetRace();
        impl_->race_panel->setDataset(nullptr, nullptr);
    }
    if (impl_->control_sidebar != nullptr) {
        impl_->control_sidebar->setDataset(nullptr, nullptr);
    }
    if (impl_->article_reader != nullptr) {
        impl_->article_reader->setDataset(nullptr, nullptr);
    }
    if (impl_->viewport != nullptr) {
        impl_->viewport->setDataset(nullptr);
    }

    impl_->store = std::move(new_store);
    impl_->db = std::move(new_db);
    impl_->data_dir = data_dir;
    impl_->active_shortest_path.clear();
    impl_->hop_source_id = core::kInvalidDocId;

    const auto& graph = impl_->store.graph();

    if (impl_->viewport != nullptr) {
        impl_->viewport->setViewMode(graph::ViewMode::GlobalMap);
        impl_->viewport->setInteractionLocked(false);
        impl_->viewport->setStructuralClassMask(0x7Fu);
        impl_->viewport->setCategoryFilter(-1);
        impl_->viewport->setHighlightSubset({});
        impl_->viewport->setHighlightPath({}, {});
        impl_->viewport->setHopDistances({});
        impl_->viewport->setColorMode(impl_->prefs.color_mode);
        impl_->viewport->setNodeSizingMode(impl_->prefs.sizing_mode);
        impl_->viewport->setGlowEnabled(impl_->prefs.glow_enabled);
        impl_->viewport->setGlowIntensity(impl_->prefs.glow_intensity);
        impl_->viewport->setNodeSizeScale(impl_->prefs.node_size_scale);
        impl_->viewport->setDegreeContrast(impl_->prefs.degree_contrast);
        impl_->viewport->setShowLabels(impl_->prefs.show_labels);
        impl_->viewport->setShowDetachedOrphans(impl_->prefs.show_detached_orphans);
        impl_->viewport->setNavigationMode(impl_->prefs.navigation_mode);
        impl_->viewport->setDataset(&impl_->store);
    }
    impl_->syncHudViewMode(graph::ViewMode::GlobalMap);
    if (impl_->labels_btn != nullptr) {
        const QSignalBlocker blocker(impl_->labels_btn);
        impl_->labels_btn->setChecked(impl_->prefs.show_labels);
    }
    if (impl_->control_sidebar != nullptr) {
        impl_->control_sidebar->setDataset(&impl_->store, &impl_->db);
        impl_->control_sidebar->syncColorMode(impl_->prefs.color_mode);
        impl_->control_sidebar->syncNodeSizingMode(impl_->prefs.sizing_mode);
    }
    if (impl_->race_panel != nullptr) {
        impl_->race_panel->setDataset(&impl_->store, &impl_->db);
    }
    if (impl_->article_reader != nullptr) {
        impl_->article_reader->setRaceModeLocked(false);
        impl_->article_reader->setDataset(&impl_->store, &impl_->db);
        impl_->article_reader->showEmptyState();
    }
    if (impl_->settings_dialog != nullptr) {
        impl_->settings_dialog->setDatasetPath(pathToQString(data_dir));
    }

    impl_->switchToExploreMode();
    impl_->updateOverlayBanner();
    impl_->updateOverlayLegend();

    statusBar()->showMessage(
        QStringLiteral("Loaded dataset from %1 (%2 nodes, %3 edges)")
            .arg(pathToQString(data_dir),
                 formatWithCommas(graph.nodeCount()),
                 formatWithCommas(graph.edgeCount())));
    return true;
}

void MainWindow::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;

    if (!impl_->updating_theme_programmatically) {
        if (const auto built_in_idx = matchBuiltInThemeIndex(palette.name);
            built_in_idx.has_value()) {
            impl_->prefs.theme_index = *built_in_idx;
            impl_->prefs.custom_theme_path.clear();
        }
    }

    if (auto* app = qobject_cast<QApplication*>(QCoreApplication::instance())) {
        app->setPalette(palette.buildApplicationPalette());
        app->setStyleSheet(
            palette.buildApplicationQss(impl_->fonts.sans_family, impl_->fonts.mono_family));
    }
    if (QStyleHints* hints = QGuiApplication::styleHints(); hints != nullptr) {
        hints->setColorScheme(palette.is_dark ? Qt::ColorScheme::Dark : Qt::ColorScheme::Light);
    }

    impl_->refreshThemeIcons();

    if (impl_->viewport != nullptr) {
        impl_->viewport->setTheme(palette);
    }
    if (impl_->control_sidebar != nullptr) {
        impl_->control_sidebar->applyTheme(palette);
    }
    if (impl_->race_panel != nullptr) {
        impl_->race_panel->applyTheme(palette);
    }
    if (impl_->article_reader != nullptr) {
        impl_->article_reader->applyTheme(palette);
    }
    if (impl_->settings_dialog != nullptr) {
        impl_->settings_dialog->applyTheme(palette);
        if (!impl_->updating_theme_programmatically) {
            impl_->settings_dialog->syncPreferences(impl_->prefs);
        }
    }
}

}  // namespace wiki::ui
