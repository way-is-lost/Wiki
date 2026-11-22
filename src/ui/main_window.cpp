#include "ui/main_window.hpp"

#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "core/title_index.hpp"
#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/graph/graph_viewport.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSplitter>
#include <QStatusBar>
#include <QString>
#include <QTextBrowser>
#include <QToolBar>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <array>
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
    const QString& body_html) {
    const QString css = palette.buildReaderCss(fonts.sans_family, fonts.mono_family);
    return QStringLiteral("<!DOCTYPE html><html><head><meta charset=\"utf-8\"><style>") +
           css + QStringLiteral("</style></head><body>") + body_html +
           QStringLiteral("</body></html>");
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
    bool showing_custom_article = false;

    // Toolbar controls (Qt parented)
    QComboBox* theme_combo = nullptr;
    QPushButton* load_theme_btn = nullptr;
    QPushButton* open_dataset_btn = nullptr;
    QPushButton* reset_view_btn = nullptr;
    QLabel* mode_badge = nullptr;

    // Left pane controls (Qt parented)
    QLineEdit* search_edit = nullptr;
    QListWidget* results_list = nullptr;
    QComboBox* color_mode_combo = nullptr;
    QComboBox* sizing_mode_combo = nullptr;
    std::array<QCheckBox*, core::kStructuralClassCount> class_checks{};
    QLabel* dataset_stats_label = nullptr;

    // Center pane controls (Qt parented)
    graph::GraphViewport* viewport = nullptr;
    QLabel* overlay_label = nullptr;

    // Right pane controls (Qt parented)
    QLabel* article_title_label = nullptr;
    QLabel* article_meta_label = nullptr;
    QTextBrowser* reader_browser = nullptr;

    MainWindow* owner = nullptr;

    void buildUi() {
        owner->setWindowTitle(QStringLiteral("SimpleWiki Network Explorer"));
        owner->resize(1440, 900);

        buildToolbar();

        auto* splitter = new QSplitter(Qt::Horizontal, owner);
        splitter->setChildrenCollapsible(false);
        splitter->addWidget(buildLeftPane(splitter));
        splitter->addWidget(buildCenterPane(splitter));
        splitter->addWidget(buildRightPane(splitter));
        splitter->setStretchFactor(0, 0);
        splitter->setStretchFactor(1, 1);
        splitter->setStretchFactor(2, 0);
        splitter->setSizes({280, 740, 420});

        owner->setCentralWidget(splitter);
        owner->statusBar()->showMessage(QStringLiteral("Ready"));

        updateClassCheckboxLabels();
        updateDatasetStats();
        updateOverlayLegend();
        showEmptyReaderState();
    }

    void buildToolbar() {
        auto* toolbar = new QToolBar(QStringLiteral("Main Toolbar"), owner);
        toolbar->setMovable(false);
        toolbar->setFloatable(false);
        owner->addToolBar(Qt::TopToolBarArea, toolbar);

        auto* theme_label = new QLabel(QStringLiteral("Theme: "), toolbar);
        toolbar->addWidget(theme_label);

        theme_combo = new QComboBox(toolbar);
        for (const auto& built_in : theme::ThemePalette::builtInThemes()) {
            theme_combo->addItem(built_in.name);
        }
        toolbar->addWidget(theme_combo);

        load_theme_btn = new QPushButton(QStringLiteral("Load JSON Theme..."), toolbar);
        toolbar->addWidget(load_theme_btn);

        toolbar->addSeparator();

        open_dataset_btn = new QPushButton(QStringLiteral("Open Dataset..."), toolbar);
        toolbar->addWidget(open_dataset_btn);

        reset_view_btn = new QPushButton(QStringLiteral("Reset View"), toolbar);
        toolbar->addWidget(reset_view_btn);

        auto* spacer = new QWidget(toolbar);
        spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        toolbar->addWidget(spacer);

        mode_badge = new QLabel(QStringLiteral("Mode: Explore"), toolbar);
        mode_badge->setProperty("badge", true);
        mode_badge->setProperty("mono", true);
        toolbar->addWidget(mode_badge);

        QObject::connect(
            theme_combo,
            &QComboBox::currentIndexChanged,
            owner,
            [this](int idx) {
                if (idx >= 0 && idx < 4) {
                    const auto built_in = static_cast<theme::BuiltInTheme>(idx);
                    owner->applyTheme(theme::ThemePalette::fromBuiltIn(built_in));
                }
            });

        QObject::connect(load_theme_btn, &QPushButton::clicked, owner, [this]() {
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

        QObject::connect(open_dataset_btn, &QPushButton::clicked, owner, [this]() {
            const QString start_dir =
                data_dir.empty() ? QStringLiteral(".") : pathToQString(data_dir);
            const QString dir_path = QFileDialog::getExistingDirectory(
                owner, QStringLiteral("Open Processed Dataset Directory"), start_dir);
            if (dir_path.isEmpty()) {
                return;
            }
            owner->loadDatasetDir(qStringToPath(dir_path));
        });

        QObject::connect(reset_view_btn, &QPushButton::clicked, owner, [this]() {
            if (viewport != nullptr) {
                viewport->resetView();
            }
        });
    }

    QWidget* buildLeftPane(QWidget* parent) {
        auto* pane = new QWidget(parent);
        pane->setMinimumWidth(240);
        auto* layout = new QVBoxLayout(pane);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(8);

        auto* search_hdr = new QLabel(QStringLiteral("Quick Search"), pane);
        QFont hdr_font = search_hdr->font();
        hdr_font.setWeight(QFont::DemiBold);
        search_hdr->setFont(hdr_font);
        layout->addWidget(search_hdr);

        search_edit = new QLineEdit(pane);
        search_edit->setPlaceholderText(QStringLiteral("Search articles..."));
        search_edit->setClearButtonEnabled(true);
        layout->addWidget(search_edit);

        results_list = new QListWidget(pane);
        results_list->setAlternatingRowColors(true);
        results_list->setUniformItemSizes(true);
        results_list->setMinimumHeight(180);
        layout->addWidget(results_list, 1);

        auto* render_hdr = new QLabel(QStringLiteral("Visual Encoding"), pane);
        render_hdr->setFont(hdr_font);
        layout->addWidget(render_hdr);

        auto* color_row = new QHBoxLayout();
        color_row->setSpacing(6);
        auto* color_lbl = new QLabel(QStringLiteral("Color Mode"), pane);
        color_lbl->setProperty("secondary", true);
        color_mode_combo = new QComboBox(pane);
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
        layout->addLayout(color_row);

        auto* size_row = new QHBoxLayout();
        size_row->setSpacing(6);
        auto* size_lbl = new QLabel(QStringLiteral("Node Sizing"), pane);
        size_lbl->setProperty("secondary", true);
        sizing_mode_combo = new QComboBox(pane);
        sizing_mode_combo->addItem(
            QStringLiteral("Degree-Scaled"),
            static_cast<int>(graph::NodeSizingMode::DegreeScaled));
        sizing_mode_combo->addItem(
            QStringLiteral("Uniform"),
            static_cast<int>(graph::NodeSizingMode::Uniform));
        size_row->addWidget(size_lbl);
        size_row->addWidget(sizing_mode_combo, 1);
        layout->addLayout(size_row);

        auto* filter_hdr = new QLabel(QStringLiteral("Structural Classes"), pane);
        filter_hdr->setFont(hdr_font);
        layout->addWidget(filter_hdr);

        const QFont mono_font(fonts.mono_family, 9);
        const QString mono_style =
            QStringLiteral("font-family: \"%1\", monospace; font-size: 11px;")
                .arg(fonts.mono_family);
        for (std::size_t i = 0u; i < core::kStructuralClassCount; ++i) {
            auto* cb = new QCheckBox(pane);
            cb->setChecked(true);
            cb->setFont(mono_font);
            cb->setStyleSheet(mono_style);
            class_checks[i] = cb;
            layout->addWidget(cb);

            QObject::connect(cb, &QCheckBox::toggled, owner, [this](bool) {
                applyStructuralMaskFromCheckboxes();
            });
        }

        auto* stats_card = new QFrame(pane);
        stats_card->setProperty("card", true);
        auto* stats_layout = new QVBoxLayout(stats_card);
        stats_layout->setContentsMargins(8, 8, 8, 8);
        stats_layout->setSpacing(4);

        auto* stats_hdr = new QLabel(QStringLiteral("Dataset Summary"), stats_card);
        stats_hdr->setFont(hdr_font);
        stats_layout->addWidget(stats_hdr);

        dataset_stats_label = new QLabel(stats_card);
        dataset_stats_label->setProperty("mono", true);
        dataset_stats_label->setProperty("secondary", true);
        dataset_stats_label->setFont(mono_font);
        dataset_stats_label->setWordWrap(true);
        stats_layout->addWidget(dataset_stats_label);

        layout->addWidget(stats_card);

        QObject::connect(
            search_edit,
            &QLineEdit::textChanged,
            owner,
            [this](const QString& text) { refreshSearchResults(text); });

        QObject::connect(search_edit, &QLineEdit::returnPressed, owner, [this]() {
            if (results_list->count() > 0) {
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
        auto* grid = new QGridLayout(pane);
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(0);

        viewport = new graph::GraphViewport(pane);
        grid->addWidget(viewport, 0, 0);

        auto* overlay_container = new QWidget(pane);
        overlay_container->setAttribute(Qt::WA_TransparentForMouseEvents);
        overlay_container->setAttribute(Qt::WA_TranslucentBackground);
        auto* overlay_layout = new QVBoxLayout(overlay_container);
        overlay_layout->setContentsMargins(10, 10, 10, 10);
        overlay_layout->setAlignment(Qt::AlignTop | Qt::AlignLeft);

        overlay_label = new QLabel(overlay_container);
        overlay_label->setProperty("badge", true);
        overlay_label->setProperty("mono", true);
        overlay_label->setFont(QFont(fonts.mono_family, 9));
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
        pane->setMinimumWidth(300);
        auto* layout = new QVBoxLayout(pane);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(8);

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
        layout->addWidget(reader_browser, 1);

        QObject::connect(
            reader_browser,
            &QTextBrowser::anchorClicked,
            owner,
            [this](const QUrl& url) { handleReaderAnchor(url); });

        return pane;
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

    void selectArticle(core::DocId doc_id, bool animate_focus) {
        if (!store.isLoaded() || !store.graph().validDoc(doc_id)) {
            return;
        }

        const auto& graph = store.graph();
        const auto& meta = graph.meta(doc_id);
        ensureClassVisible(meta.structuralClassEnum());

        current_doc_id = doc_id;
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
            showing_custom_article = true;
        } else {
            current_raw_body_html = QStringLiteral(
                "<p>Could not load article body for <strong>%1</strong>: %2</p>")
                                        .arg(toQString(graph_title).toHtmlEscaped(),
                                             toQString(fetched.error()).toHtmlEscaped());
            showing_custom_article = true;
        }

        reader_browser->setHtml(wrapReaderHtml(palette, fonts, current_raw_body_html));
        reader_browser->verticalScrollBar()->setValue(0);

        updateOverlayLegend();
        owner->statusBar()->showMessage(
            QStringLiteral("Selected: %1 (ID %2)")
                .arg(article_title_label->text())
                .arg(doc_id));
    }

    void refreshSearchResults(const QString& query) {
        results_list->clear();
        if (!store.isLoaded()) {
            return;
        }

        const auto& graph = store.graph();
        const QString trimmed = query.trimmed();

        auto appendItem = [&](core::DocId doc_id) {
            if (!graph.validDoc(doc_id)) {
                return;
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
        };

        if (trimmed.isEmpty()) {
            for (const core::DocId doc_id : top_hub_ids) {
                appendItem(doc_id);
            }
            return;
        }

        if (search_ranker != nullptr) {
            const std::string utf8_query = trimmed.toStdString();
            const auto matches = search_ranker->search(utf8_query, 30u);
            for (const auto& match : matches) {
                appendItem(match.doc_id);
            }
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
                QStringLiteral("No dataset loaded.\nClick Open Dataset... to load graph.bin, layout.bin, and articles.db."));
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
            overlay_label->setText(
                QStringLiteral("No dataset loaded | Open Dataset... to inspect graph"));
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

        std::string text = std::format(
            "Color: {} | Size: {} | Visible: {}/{} | Zoom >= 8x: local edges",
            color_name,
            size_name,
            visible_count,
            graph.nodeCount());

        if (graph.validDoc(current_doc_id)) {
            text += std::format(" | Selected: {}", graph.title(current_doc_id));
        }

        overlay_label->setText(toQString(text));
    }

    void showEmptyReaderState() {
        showing_custom_article = false;
        current_doc_id = core::kInvalidDocId;

        if (!store.isLoaded()) {
            article_title_label->setText(QStringLiteral("No Dataset Loaded"));
            article_meta_label->setText(
                QStringLiteral("Select a directory containing graph.bin, layout.bin, and articles.db."));
            current_raw_body_html = QStringLiteral(
                "<h2>SimpleWiki Network Explorer</h2>"
                "<p>No processed dataset is loaded yet. Click <strong>Open Dataset...</strong> "
                "in the toolbar or run with <code>--data-dir &lt;path&gt;</code>.</p>");
        } else {
            article_title_label->setText(QStringLiteral("Explore Articles"));
            article_meta_label->setText(
                QStringLiteral("Select a node in the graph or pick an article from Quick Search."));
            current_raw_body_html = QStringLiteral(
                "<h2>Dataset Ready</h2>"
                "<p>Loaded <strong>%1</strong> articles and <strong>%2</strong> directed links. "
                "Click any node on the canvas or type in Quick Search to inspect an article.</p>")
                                        .arg(store.graph().nodeCount())
                                        .arg(store.graph().edgeCount());
        }

        reader_browser->setHtml(wrapReaderHtml(palette, fonts, current_raw_body_html));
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
            if (impl_->theme_combo->count() > 4) {
                impl_->theme_combo->setItemText(4, palette.name);
            } else {
                impl_->theme_combo->addItem(palette.name);
            }
            impl_->theme_combo->setCurrentIndex(4);
        }
    }

    if (impl_->viewport != nullptr) {
        impl_->viewport->setTheme(palette);
    }

    if (impl_->reader_browser != nullptr) {
        const int scroll_val = impl_->reader_browser->verticalScrollBar()->value();
        impl_->reader_browser->setHtml(
            wrapReaderHtml(palette, impl_->fonts, impl_->current_raw_body_html));
        impl_->reader_browser->verticalScrollBar()->setValue(scroll_val);
    }
}

}  // namespace wiki::ui
