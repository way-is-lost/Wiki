#include "ui/main_window.hpp"

#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/graph/graph_viewport.hpp"
#include "ui/race/race_panel.hpp"
#include "ui/reader/article_reader.hpp"
#include "ui/sidebar/control_sidebar.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QCoreApplication>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QGridLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QString>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wiki::ui {

namespace {

constexpr int kBuiltInThemeCount = 8;
constexpr int kMinLeftWidth = 220;
constexpr int kMinCenterWidth = 180;
constexpr int kMinRightWidth = 240;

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
    Qt::ToolButtonStyle style = Qt::ToolButtonIconOnly) {
    auto* btn = new QToolButton(parent);
    btn->setText(text);
    btn->setToolTip(tooltip);
    btn->setCheckable(checkable);
    if (checkable) {
        btn->setChecked(checked);
    }
    btn->setAutoRaise(true);
    btn->setToolButtonStyle(style);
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

    int saved_left_width = 300;
    int saved_right_width = 420;

    // Splitter & left stack
    QSplitter* splitter = nullptr;
    QStackedWidget* left_stack = nullptr;

    // Toolbar controls (Qt parented)
    QToolButton* toggle_left_btn = nullptr;
    QToolButton* toggle_right_btn = nullptr;
    QToolButton* explore_mode_btn = nullptr;
    QToolButton* race_mode_btn = nullptr;
    theme::ThemedComboBox* theme_combo = nullptr;
    QToolButton* load_theme_btn = nullptr;
    QToolButton* open_dataset_btn = nullptr;
    QToolButton* reset_view_btn = nullptr;
    QToolButton* labels_btn = nullptr;
    QToolButton* ego_view_btn = nullptr;
    QToolButton* ego_spring_btn = nullptr;

    // Panes (Qt parented)
    sidebar::ControlSidebar* control_sidebar = nullptr;
    race::RacePanel* race_panel = nullptr;
    graph::GraphViewport* viewport = nullptr;
    QLabel* overlay_label = nullptr;
    reader::ArticleReader* article_reader = nullptr;

    MainWindow* owner = nullptr;

    void buildUi() {
        owner->setWindowTitle(QStringLiteral("SimpleWiki Network Explorer"));
        owner->resize(1440, 900);

        buildToolbar();

        splitter = new QSplitter(Qt::Horizontal, owner);
        splitter->setChildrenCollapsible(true);

        left_stack = new QStackedWidget(splitter);
        left_stack->setMinimumWidth(kMinLeftWidth);
        control_sidebar = new sidebar::ControlSidebar(fonts, left_stack);
        race_panel = new race::RacePanel(fonts, left_stack);
        left_stack->addWidget(control_sidebar);
        left_stack->addWidget(race_panel);
        left_stack->setCurrentWidget(control_sidebar);

        QWidget* center_pane = buildCenterPane(splitter);
        article_reader = new reader::ArticleReader(fonts, splitter);
        article_reader->setMinimumWidth(kMinRightWidth);

        splitter->addWidget(left_stack);
        splitter->addWidget(center_pane);
        splitter->addWidget(article_reader);
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setStretchFactor(2, 0);
        splitter->setSizes({saved_left_width, 720, saved_right_width});

        owner->setCentralWidget(splitter);
        owner->statusBar()->showMessage(QStringLiteral("Ready"));

        if (viewport != nullptr) {
            viewport->setLabelFontFamily(fonts.sans_family);
        }

        wireSignals();
        updateOverlayLegend();
        refreshThemeIcons();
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
            true);
        toggle_left_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_B));
        toolbar->addWidget(toggle_left_btn);

        toggle_right_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Article Reader"),
            QStringLiteral("Toggle article reader (Ctrl+\\)"),
            true,
            true);
        toggle_right_btn->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Backslash));
        toolbar->addWidget(toggle_right_btn);

        toolbar->addSeparator();

        auto* mode_group = new QButtonGroup(toolbar);
        mode_group->setExclusive(true);

        explore_mode_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Explore"),
            QStringLiteral("Explore network mode"),
            true,
            true,
            Qt::ToolButtonTextBesideIcon);
        race_mode_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Wiki Race"),
            QStringLiteral("Wiki Race game mode"),
            true,
            false,
            Qt::ToolButtonTextBesideIcon);
        mode_group->addButton(explore_mode_btn);
        mode_group->addButton(race_mode_btn);
        toolbar->addWidget(explore_mode_btn);
        toolbar->addWidget(race_mode_btn);

        toolbar->addSeparator();

        theme_combo = new theme::ThemedComboBox(toolbar);
        for (const auto& built_in : theme::ThemePalette::builtInThemes()) {
            theme_combo->addItem(built_in.name);
        }
        toolbar->addWidget(theme_combo);

        load_theme_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Load JSON Theme"),
            QStringLiteral("Load JSON Theme..."));
        toolbar->addWidget(load_theme_btn);

        toolbar->addSeparator();

        open_dataset_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Open Dataset"),
            QStringLiteral("Open Dataset..."));
        toolbar->addWidget(open_dataset_btn);

        reset_view_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Reset View"),
            QStringLiteral("Reset View"));
        toolbar->addWidget(reset_view_btn);

        labels_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Labels"),
            QStringLiteral("Toggle hub labels"),
            true,
            true);
        toolbar->addWidget(labels_btn);

        ego_view_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Ego View"),
            QStringLiteral("Toggle Local Ego View"),
            true,
            false);
        toolbar->addWidget(ego_view_btn);

        ego_spring_btn = makeIconToolButton(
            toolbar,
            QStringLiteral("Ego Spring"),
            QStringLiteral("Toggle Ego Spring relaxation"),
            true,
            true);
        ego_spring_btn->setEnabled(false);
        toolbar->addWidget(ego_spring_btn);
    }

    QWidget* buildCenterPane(QWidget* parent) {
        auto* pane = new QWidget(parent);
        pane->setMinimumWidth(kMinCenterWidth);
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
        return pane;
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
            openJsonThemeDialog();
        });

        QObject::connect(open_dataset_btn, &QToolButton::clicked, owner, [this]() {
            const QString start_dir =
                data_dir.empty() ? QStringLiteral(".") : pathToQString(data_dir);
            const QString dir_path = QFileDialog::getExistingDirectory(
                owner, QStringLiteral("Open Processed Dataset Directory"), start_dir);
            if (!dir_path.isEmpty()) {
                owner->loadDatasetDir(qStringToPath(dir_path));
            }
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

        QObject::connect(ego_view_btn, &QToolButton::toggled, owner, [this](bool enabled) {
            if (enabled) {
                const core::DocId selected =
                    (viewport != nullptr) ? viewport->selectedNode() : core::kInvalidDocId;
                const bool has_valid_selection =
                    store.isLoaded() && selected != core::kInvalidDocId &&
                    store.graph().validDoc(selected);
                if (!has_valid_selection) {
                    if (ego_view_btn != nullptr) {
                        const QSignalBlocker blocker(ego_view_btn);
                        ego_view_btn->setChecked(false);
                    }
                    if (viewport != nullptr) {
                        viewport->setViewMode(graph::ViewMode::GlobalMap);
                    }
                    if (ego_spring_btn != nullptr) {
                        ego_spring_btn->setEnabled(false);
                    }
                    const QString hint = QStringLiteral(
                        "Select an article node on the graph or via the sidebar before "
                        "switching to Local Ego View.");
                    owner->statusBar()->showMessage(hint, 5000);
                    if (owner->isVisible()) {
                        QMessageBox::information(
                            owner, QStringLiteral("Local Ego View"), hint);
                    }
                    updateOverlayLegend();
                    return;
                }
            }

            if (viewport != nullptr) {
                viewport->setViewMode(
                    enabled ? graph::ViewMode::LocalEgo : graph::ViewMode::GlobalMap);
            }
            if (ego_spring_btn != nullptr) {
                ego_spring_btn->setEnabled(enabled);
                if (enabled && viewport != nullptr) {
                    const QSignalBlocker spring_blocker(ego_spring_btn);
                    ego_spring_btn->setChecked(viewport->egoSpringEnabled());
                }
            }
            updateOverlayLegend();
        });

        QObject::connect(ego_spring_btn, &QToolButton::toggled, owner, [this](bool enabled) {
            if (viewport != nullptr) {
                viewport->setEgoSpringEnabled(enabled);
            }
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
                if (viewport != nullptr) {
                    viewport->setColorMode(mode);
                    if (mode == graph::ColorMode::HopDistance) {
                        updateHopDistancesForSelection();
                    }
                }
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::nodeSizingModeChanged,
            owner,
            [this](graph::NodeSizingMode mode) {
                if (viewport != nullptr) {
                    viewport->setNodeSizingMode(mode);
                }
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
                if (viewport != nullptr) {
                    viewport->setHighlightPath(path);
                }
                updateOverlayLegend();
            });

        QObject::connect(
            control_sidebar,
            &sidebar::ControlSidebar::hopDistancesComputed,
            owner,
            [this](const std::vector<std::uint8_t>& distances) {
                if (viewport != nullptr) {
                    viewport->setHopDistances(distances);
                    viewport->setColorMode(graph::ColorMode::HopDistance);
                }
                if (control_sidebar != nullptr) {
                    control_sidebar->syncColorMode(graph::ColorMode::HopDistance);
                }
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
                    toQString(std::format(
                        "Hover: {} | In {} / Out {} | {}",
                        store.graph().title(id),
                        meta.in_degree,
                        meta.out_degree,
                        core::structuralClassName(meta.structuralClassEnum()))),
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
                if (toggle_left_btn != nullptr) {
                    const QSignalBlocker blocker(toggle_left_btn);
                    toggle_left_btn->setChecked(true);
                }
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
                    if (viewport != nullptr) {
                        viewport->setHighlightPath({}, {});
                        viewport->setHighlightSubset({});
                        viewport->setSelectedNode(core::kInvalidDocId, false);
                    }
                    if (store.isLoaded() && race_panel != nullptr &&
                        store.graph().validDoc(race_panel->startNode()) &&
                        article_reader != nullptr &&
                        article_reader->currentDocId() != race_panel->startNode()) {
                        article_reader->displayArticle(race_panel->startNode(), false);
                    }
                }
                updateOverlayLegend();
            });

        QObject::connect(
            race_panel,
            &race::RacePanel::openArticleRequested,
            owner,
            [this](std::uint32_t raw_doc_id) {
                const auto doc_id = static_cast<core::DocId>(raw_doc_id);
                if (store.isLoaded() && store.graph().validDoc(doc_id) &&
                    article_reader != nullptr && article_reader->currentDocId() != doc_id) {
                    article_reader->displayArticle(doc_id, false);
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
                    if (viewport->viewMode() == graph::ViewMode::LocalEgo) {
                        viewport->setViewMode(graph::ViewMode::GlobalMap);
                        if (ego_view_btn != nullptr) {
                            const QSignalBlocker blocker(ego_view_btn);
                            ego_view_btn->setChecked(false);
                        }
                        if (ego_spring_btn != nullptr) {
                            ego_spring_btn->setEnabled(false);
                        }
                    }
                    viewport->setHighlightPath(optimal_path, player_trail);
                    viewport->resetView();
                }
                if (article_reader != nullptr) {
                    article_reader->setRaceModeLocked(false);
                }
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
        owner->applyTheme(*parsed);
    }

    void switchToExploreMode() {
        if (explore_mode_btn != nullptr) {
            const QSignalBlocker blocker(explore_mode_btn);
            explore_mode_btn->setChecked(true);
        }
        if (left_stack != nullptr && control_sidebar != nullptr) {
            left_stack->setCurrentWidget(control_sidebar);
        }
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
        if (toggle_left_btn != nullptr) {
            const QSignalBlocker blocker(toggle_left_btn);
            toggle_left_btn->setChecked(true);
        }
        updateOverlayLegend();
    }

    void selectExploreArticle(core::DocId doc_id, bool animate_focus, bool push_history) {
        if (!store.isLoaded() || !store.graph().validDoc(doc_id)) {
            return;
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

        updateOverlayLegend();
        owner->statusBar()->showMessage(
            QStringLiteral("Selected: %1 (ID %2)")
                .arg(toQString(graph.title(doc_id)))
                .arg(doc_id));
    }

    void updateHopDistancesForSelection() {
        if (viewport == nullptr || !store.isLoaded()) {
            return;
        }
        const core::DocId sel = viewport->selectedNode();
        if (!store.graph().validDoc(sel)) {
            viewport->setHopDistances({});
            return;
        }
        const auto wavefront = core::computeHopWavefront(store.graph(), sel, 0u);
        viewport->setHopDistances(wavefront.distances);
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
                saved_left_width = std::max(sizes[0], kMinLeftWidth);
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
        const int target_w = std::max(saved_left_width, kMinLeftWidth);
        const int take_center = std::min(target_w, std::max(0, sizes[1] - kMinCenterWidth));
        int take_right = 0;
        if (take_center < target_w && sizes[2] > kMinRightWidth) {
            take_right = std::min(target_w - take_center, sizes[2] - kMinRightWidth);
        }
        sizes[0] = std::max(take_center + take_right, kMinLeftWidth);
        sizes[2] = std::max(0, sizes[2] - take_right);
        sizes[1] = std::max(kMinCenterWidth, total - sizes[0] - sizes[2]);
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
                saved_right_width = std::max(sizes[2], kMinRightWidth);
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
        const int target_w = std::max(saved_right_width, kMinRightWidth);
        const int take_center = std::min(target_w, std::max(0, sizes[1] - kMinCenterWidth));
        int take_left = 0;
        if (take_center < target_w && sizes[0] > kMinLeftWidth) {
            take_left = std::min(target_w - take_center, sizes[0] - kMinLeftWidth);
        }
        sizes[2] = std::max(take_center + take_left, kMinRightWidth);
        sizes[0] = std::max(0, sizes[0] - take_left);
        sizes[1] = std::max(kMinCenterWidth, total - sizes[0] - sizes[2]);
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

        if (toggle_left_btn != nullptr) {
            toggle_left_btn->setIcon(theme::IconLoader::tintedIcon("panel-left", fg, 16));
        }
        if (toggle_right_btn != nullptr) {
            toggle_right_btn->setIcon(theme::IconLoader::tintedIcon("panel-right", fg, 16));
        }
        if (explore_mode_btn != nullptr) {
            explore_mode_btn->setIcon(theme::IconLoader::tintedIcon("compass", fg, 16));
        }
        if (race_mode_btn != nullptr) {
            race_mode_btn->setIcon(theme::IconLoader::tintedIcon("trophy", fg, 16));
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
        if (ego_view_btn != nullptr) {
            ego_view_btn->setIcon(theme::IconLoader::tintedIcon("orbit", fg, 16));
        }
        if (ego_spring_btn != nullptr) {
            ego_spring_btn->setIcon(theme::IconLoader::tintedIcon("atom", fg, 16));
        }
        if (theme_combo != nullptr) {
            theme_combo->setArrowColors(palette.text_secondary, palette.text_muted);
        }
    }

    void updateOverlayLegend() {
        if (overlay_label == nullptr) {
            return;
        }
        if (!store.isLoaded()) {
            overlay_label->setText(QStringLiteral("No dataset loaded"));
            return;
        }
        if (race_panel != nullptr && race_panel->state() == race::RaceState::Active) {
            overlay_label->setText(QStringLiteral("Wiki Race | Active"));
            return;
        }

        const auto& graph = store.graph();
        const std::uint8_t mask = (viewport != nullptr) ? viewport->structuralClassMask() : 0x7Fu;
        const int cat_filter = (viewport != nullptr) ? viewport->categoryFilter() : -1;

        std::uint32_t visible_count = 0u;
        for (const auto& meta : graph.allMeta()) {
            const auto cls_bit = static_cast<unsigned>(meta.structuralClassEnum());
            const bool class_ok = ((static_cast<unsigned>(mask) >> cls_bit) & 1u) != 0u;
            const bool cat_ok =
                (cat_filter < 0) || (static_cast<int>(meta.primary_category_id) == cat_filter);
            if (class_ok && cat_ok) {
                ++visible_count;
            }
        }

        const char* view_name = "Global Map";
        if (viewport != nullptr && viewport->viewMode() == graph::ViewMode::LocalEgo) {
            view_name = viewport->egoSpringEnabled() ? "Local Ego (Spring)" : "Local Ego";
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

        overlay_label->setText(toQString(std::format(
            "{} | {} | {} | {}/{} visible",
            view_name,
            color_name,
            size_name,
            visible_count,
            graph.nodeCount())));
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
            impl_->race_panel->setDataset(nullptr);
        }
        if (impl_->article_reader != nullptr) {
            impl_->article_reader->setDataset(nullptr, nullptr);
        }
        if (impl_->viewport != nullptr) {
            impl_->viewport->setDataset(nullptr);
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
        impl_->race_panel->setDataset(nullptr);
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

    const auto& graph = impl_->store.graph();

    if (impl_->viewport != nullptr) {
        impl_->viewport->setViewMode(graph::ViewMode::GlobalMap);
        impl_->viewport->setInteractionLocked(false);
        impl_->viewport->setStructuralClassMask(0x7Fu);
        impl_->viewport->setCategoryFilter(-1);
        impl_->viewport->setHighlightSubset({});
        impl_->viewport->setHighlightPath({}, {});
        impl_->viewport->setDataset(&impl_->store);
    }
    if (impl_->ego_view_btn != nullptr) {
        const QSignalBlocker blocker(impl_->ego_view_btn);
        impl_->ego_view_btn->setChecked(false);
    }
    if (impl_->ego_spring_btn != nullptr) {
        const QSignalBlocker blocker(impl_->ego_spring_btn);
        impl_->ego_spring_btn->setChecked(
            impl_->viewport != nullptr ? impl_->viewport->egoSpringEnabled() : true);
        impl_->ego_spring_btn->setEnabled(false);
    }
    if (impl_->control_sidebar != nullptr) {
        impl_->control_sidebar->setDataset(&impl_->store, &impl_->db);
        if (impl_->viewport != nullptr) {
            impl_->control_sidebar->syncColorMode(impl_->viewport->colorMode());
            impl_->control_sidebar->syncNodeSizingMode(impl_->viewport->nodeSizingMode());
        }
    }
    if (impl_->race_panel != nullptr) {
        impl_->race_panel->setDataset(&impl_->store);
    }
    if (impl_->article_reader != nullptr) {
        impl_->article_reader->setRaceModeLocked(false);
        impl_->article_reader->setDataset(&impl_->store, &impl_->db);
        impl_->article_reader->showEmptyState();
    }

    impl_->switchToExploreMode();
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
    if (impl_->control_sidebar != nullptr) {
        impl_->control_sidebar->applyTheme(palette);
    }
    if (impl_->race_panel != nullptr) {
        impl_->race_panel->applyTheme(palette);
    }
    if (impl_->article_reader != nullptr) {
        impl_->article_reader->applyTheme(palette);
    }
}

}  // namespace wiki::ui
