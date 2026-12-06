#include "ui/settings/settings_dialog.hpp"

#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QComboBox>
#include <QFileInfo>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSize>
#include <QSizePolicy>
#include <QSlider>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace wiki::ui::settings {

namespace {

constexpr int kGlowMinPct = 0;
constexpr int kGlowMaxPct = 150;
constexpr int kSizeScaleMinPct = 60;
constexpr int kSizeScaleMaxPct = 180;
constexpr int kContrastMinPct = 35;
constexpr int kContrastMaxPct = 180;
constexpr int kButtonIconPx = 14;

[[nodiscard]] QString formatPercent(int pct) {
    return QStringLiteral("%1%").arg(pct);
}

[[nodiscard]] QString formatMultiplier(int pct) {
    return QString::number(static_cast<double>(pct) / 100.0, 'f', 2) + QLatin1Char('x');
}

[[nodiscard]] QFrame* makeHairlineDivider(QWidget* parent) {
    auto* line = new QFrame(parent);
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Plain);
    line->setFixedHeight(1);
    return line;
}

void addSectionHeader(
    QVBoxLayout* root,
    QWidget* parent,
    const QString& title,
    const QFont& header_font,
    bool with_divider) {
    if (with_divider) {
        root->addSpacing(4);
        root->addWidget(makeHairlineDivider(parent));
        root->addSpacing(2);
    }
    auto* lbl = new QLabel(title, parent);
    lbl->setFont(header_font);
    root->addWidget(lbl);
}

[[nodiscard]] QLabel* makeSecondaryLabel(const QString& text, QWidget* parent) {
    auto* lbl = new QLabel(text, parent);
    lbl->setProperty("secondary", true);
    return lbl;
}

}  // namespace

struct SettingsDialog::Impl {
    SettingsDialog* owner = nullptr;
    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();
    bool custom_theme_active = false;
    QString dataset_path;

    // Appearance
    theme::ThemedComboBox* theme_combo = nullptr;
    QPushButton* load_theme_btn = nullptr;
    QLabel* custom_theme_label = nullptr;

    // Graph Rendering
    theme::ThemedCheckBox* glow_check = nullptr;
    QSlider* glow_slider = nullptr;
    QLabel* glow_value_label = nullptr;
    theme::ThemedComboBox* sizing_combo = nullptr;
    QSlider* size_scale_slider = nullptr;
    QLabel* size_scale_value_label = nullptr;
    QSlider* contrast_slider = nullptr;
    QLabel* contrast_value_label = nullptr;
    theme::ThemedCheckBox* labels_check = nullptr;
    theme::ThemedCheckBox* orphans_check = nullptr;

    // Navigation
    theme::ThemedComboBox* nav_combo = nullptr;

    // Dataset
    QLabel* dataset_path_label = nullptr;
    QPushButton* open_dataset_btn = nullptr;

    // Footer
    QPushButton* reset_defaults_btn = nullptr;
    QPushButton* close_btn = nullptr;

    void buildUi() {
        owner->setWindowTitle(QStringLiteral("Settings"));
        owner->setModal(false);

        const QFont ui_font(fonts.sans_family, 10);
        const QFontMetrics ui_fm(ui_font);
        const QFont mono_font(fonts.mono_family, 9);
        const QFontMetrics mono_fm(mono_font);

        QFont header_font(fonts.sans_family, 11);
        header_font.setWeight(QFont::DemiBold);

        const int min_dialog_w = std::clamp(
            ui_fm.horizontalAdvance(QStringLiteral("Auto (Trackpad pans, wheel zooms)")) +
                ui_fm.horizontalAdvance(QStringLiteral("Canvas wheel / trackpad")) + 124,
            480,
            680);
        owner->setMinimumWidth(min_dialog_w);

        const int label_col_w =
            std::max(145, ui_fm.horizontalAdvance(QStringLiteral("Canvas wheel / trackpad")) + 14);
        const int readout_w =
            std::max(46, mono_fm.horizontalAdvance(QStringLiteral("1.80x")) + 10);

        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(18, 16, 18, 16);
        root->setSpacing(10);

        // Appearance
        addSectionHeader(root, owner, QStringLiteral("Appearance"), header_font, false);
        {
            auto* grid = new QGridLayout();
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setHorizontalSpacing(12);
            grid->setVerticalSpacing(8);
            grid->setColumnMinimumWidth(0, label_col_w);
            grid->setColumnStretch(1, 1);

            auto* theme_lbl = makeSecondaryLabel(QStringLiteral("Theme"), owner);
            theme_combo = new theme::ThemedComboBox(owner);
            const auto built_ins = theme::ThemePalette::builtInThemes();
            for (std::size_t i = 0u; i < built_ins.size(); ++i) {
                theme_combo->addItem(built_ins[i].name, static_cast<int>(i));
            }
            load_theme_btn = new QPushButton(QStringLiteral("Load JSON Theme..."), owner);
            load_theme_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

            auto* theme_row = new QHBoxLayout();
            theme_row->setContentsMargins(0, 0, 0, 0);
            theme_row->setSpacing(8);
            theme_row->addWidget(theme_combo, 1);
            theme_row->addWidget(load_theme_btn);

            grid->addWidget(theme_lbl, 0, 0);
            grid->addLayout(theme_row, 0, 1);

            custom_theme_label = new QLabel(owner);
            custom_theme_label->setProperty("secondary", true);
            custom_theme_label->setProperty("mono", true);
            custom_theme_label->setFont(mono_font);
            custom_theme_label->setVisible(false);
            grid->addWidget(custom_theme_label, 1, 1);

            root->addLayout(grid);
        }

        // Graph Rendering
        addSectionHeader(root, owner, QStringLiteral("Graph Rendering"), header_font, true);
        {
            glow_check =
                new theme::ThemedCheckBox(QStringLiteral("Atmospheric cluster glow"), owner);
            root->addWidget(glow_check);

            auto* grid = new QGridLayout();
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setHorizontalSpacing(12);
            grid->setVerticalSpacing(8);
            grid->setColumnMinimumWidth(0, label_col_w);
            grid->setColumnStretch(1, 1);

            auto makeSliderRow = [&](int row,
                                     const QString& label_text,
                                     int min_val,
                                     int max_val,
                                     int init_val,
                                     const QString& init_text,
                                     QSlider*& out_slider,
                                     QLabel*& out_value_lbl) {
                auto* lbl = makeSecondaryLabel(label_text, owner);
                out_slider = new QSlider(Qt::Horizontal, owner);
                out_slider->setRange(min_val, max_val);
                out_slider->setSingleStep(5);
                out_slider->setPageStep(10);
                out_slider->setValue(init_val);

                out_value_lbl = new QLabel(init_text, owner);
                out_value_lbl->setProperty("mono", true);
                out_value_lbl->setProperty("secondary", true);
                out_value_lbl->setFont(mono_font);
                out_value_lbl->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
                out_value_lbl->setFixedWidth(readout_w);

                auto* row_box = new QHBoxLayout();
                row_box->setContentsMargins(0, 0, 0, 0);
                row_box->setSpacing(8);
                row_box->addWidget(out_slider, 1);
                row_box->addWidget(out_value_lbl);

                grid->addWidget(lbl, row, 0);
                grid->addLayout(row_box, row, 1);
            };

            makeSliderRow(
                0,
                QStringLiteral("Glow intensity"),
                kGlowMinPct,
                kGlowMaxPct,
                70,
                formatPercent(70),
                glow_slider,
                glow_value_label);

            auto* sizing_lbl = makeSecondaryLabel(QStringLiteral("Node sizing"), owner);
            sizing_combo = new theme::ThemedComboBox(owner);
            sizing_combo->addItem(
                QStringLiteral("Incoming-link degree"),
                static_cast<int>(graph::NodeSizingMode::DegreeScaled));
            sizing_combo->addItem(
                QStringLiteral("Uniform size"),
                static_cast<int>(graph::NodeSizingMode::Uniform));
            grid->addWidget(sizing_lbl, 1, 0);
            grid->addWidget(sizing_combo, 1, 1);

            makeSliderRow(
                2,
                QStringLiteral("Node size scale"),
                kSizeScaleMinPct,
                kSizeScaleMaxPct,
                100,
                formatMultiplier(100),
                size_scale_slider,
                size_scale_value_label);

            makeSliderRow(
                3,
                QStringLiteral("Hub contrast"),
                kContrastMinPct,
                kContrastMaxPct,
                100,
                formatMultiplier(100),
                contrast_slider,
                contrast_value_label);

            root->addLayout(grid);

            labels_check = new theme::ThemedCheckBox(QStringLiteral("Show map labels"), owner);
            orphans_check =
                new theme::ThemedCheckBox(QStringLiteral("Show detached orphan islands"), owner);
            root->addWidget(labels_check);
            root->addWidget(orphans_check);
        }

        // Navigation
        addSectionHeader(root, owner, QStringLiteral("Navigation"), header_font, true);
        {
            auto* grid = new QGridLayout();
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setHorizontalSpacing(12);
            grid->setVerticalSpacing(8);
            grid->setColumnMinimumWidth(0, label_col_w);
            grid->setColumnStretch(1, 1);

            auto* nav_lbl = makeSecondaryLabel(QStringLiteral("Canvas wheel / trackpad"), owner);
            nav_combo = new theme::ThemedComboBox(owner);
            nav_combo->addItem(
                QStringLiteral("Auto (Trackpad pans, wheel zooms)"),
                static_cast<int>(graph::NavigationMode::Auto));
            nav_combo->addItem(
                QStringLiteral("Trackpad (2-finger scroll pans)"),
                static_cast<int>(graph::NavigationMode::TrackpadPan));
            nav_combo->addItem(
                QStringLiteral("Mouse wheel (Scroll zooms)"),
                static_cast<int>(graph::NavigationMode::MouseWheelZoom));

            grid->addWidget(nav_lbl, 0, 0);
            grid->addWidget(nav_combo, 0, 1);
            root->addLayout(grid);
        }

        // Dataset
        addSectionHeader(root, owner, QStringLiteral("Dataset"), header_font, true);
        {
            auto* row = new QHBoxLayout();
            row->setContentsMargins(0, 0, 0, 0);
            row->setSpacing(10);

            dataset_path_label = new QLabel(QStringLiteral("No dataset loaded"), owner);
            dataset_path_label->setProperty("secondary", true);
            dataset_path_label->setProperty("mono", true);
            dataset_path_label->setFont(mono_font);
            dataset_path_label->setWordWrap(true);
            dataset_path_label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);

            open_dataset_btn = new QPushButton(QStringLiteral("Open Dataset..."), owner);
            open_dataset_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

            row->addWidget(dataset_path_label, 1);
            row->addWidget(open_dataset_btn);
            root->addLayout(row);
        }

        // Footer
        root->addSpacing(4);
        root->addWidget(makeHairlineDivider(owner));
        {
            auto* footer = new QHBoxLayout();
            footer->setContentsMargins(0, 2, 0, 0);
            footer->setSpacing(8);

            reset_defaults_btn = new QPushButton(QStringLiteral("Restore Defaults"), owner);
            reset_defaults_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

            close_btn = new QPushButton(QStringLiteral("Close"), owner);
            close_btn->setDefault(true);

            footer->addWidget(reset_defaults_btn);
            footer->addStretch(1);
            footer->addWidget(close_btn);
            root->addLayout(footer);
        }

        connectSignals();
        syncPreferences(AppPreferences{});
        applyThemeToControls();
    }

    void connectSignals() {
        QObject::connect(theme_combo, &QComboBox::currentIndexChanged, owner, [this](int idx) {
            if (idx < 0) {
                return;
            }
            custom_theme_active = false;
            custom_theme_label->clear();
            custom_theme_label->setVisible(false);
            emit owner->builtInThemeSelected(idx);
        });

        QObject::connect(theme_combo, &QComboBox::activated, owner, [this](int idx) {
            if (idx >= 0 && custom_theme_active) {
                custom_theme_active = false;
                custom_theme_label->clear();
                custom_theme_label->setVisible(false);
                emit owner->builtInThemeSelected(idx);
            }
        });

        QObject::connect(load_theme_btn, &QPushButton::clicked, owner, [this]() {
            emit owner->loadCustomThemeRequested();
        });

        QObject::connect(glow_check, &QCheckBox::toggled, owner, [this](bool checked) {
            glow_slider->setEnabled(checked);
            emit owner->glowEnabledChanged(checked);
        });

        QObject::connect(glow_slider, &QSlider::valueChanged, owner, [this](int val) {
            glow_value_label->setText(formatPercent(val));
            emit owner->glowIntensityChanged(static_cast<float>(val) / 100.0f);
        });

        QObject::connect(sizing_combo, &QComboBox::currentIndexChanged, owner, [this](int idx) {
            if (idx < 0) {
                return;
            }
            const auto mode =
                static_cast<graph::NodeSizingMode>(sizing_combo->itemData(idx).toInt());
            contrast_slider->setEnabled(mode == graph::NodeSizingMode::DegreeScaled);
            emit owner->nodeSizingModeChanged(mode);
        });

        QObject::connect(size_scale_slider, &QSlider::valueChanged, owner, [this](int val) {
            size_scale_value_label->setText(formatMultiplier(val));
            emit owner->nodeSizeScaleChanged(static_cast<float>(val) / 100.0f);
        });

        QObject::connect(contrast_slider, &QSlider::valueChanged, owner, [this](int val) {
            contrast_value_label->setText(formatMultiplier(val));
            emit owner->degreeContrastChanged(static_cast<float>(val) / 100.0f);
        });

        QObject::connect(labels_check, &QCheckBox::toggled, owner, [this](bool checked) {
            emit owner->showLabelsChanged(checked);
        });

        QObject::connect(orphans_check, &QCheckBox::toggled, owner, [this](bool checked) {
            emit owner->showDetachedOrphansChanged(checked);
        });

        QObject::connect(nav_combo, &QComboBox::currentIndexChanged, owner, [this](int idx) {
            if (idx < 0) {
                return;
            }
            const auto mode =
                static_cast<graph::NavigationMode>(nav_combo->itemData(idx).toInt());
            emit owner->navigationModeChanged(mode);
        });

        QObject::connect(open_dataset_btn, &QPushButton::clicked, owner, [this]() {
            emit owner->openDatasetRequested();
        });

        QObject::connect(reset_defaults_btn, &QPushButton::clicked, owner, [this]() {
            emit owner->resetDefaultsRequested();
        });

        QObject::connect(close_btn, &QPushButton::clicked, owner, [this]() {
            owner->close();
        });
    }

    void syncPreferences(const AppPreferences& prefs) {
        custom_theme_active = !prefs.custom_theme_path.trimmed().isEmpty();
        {
            const QSignalBlocker blocker(theme_combo);
            const int max_idx = std::max(0, theme_combo->count() - 1);
            theme_combo->setCurrentIndex(std::clamp(prefs.theme_index, 0, max_idx));
        }
        if (custom_theme_active) {
            const QFileInfo fi(prefs.custom_theme_path);
            custom_theme_label->setText(
                QStringLiteral("Active custom theme: %1").arg(fi.fileName()));
            custom_theme_label->setToolTip(prefs.custom_theme_path);
            custom_theme_label->setVisible(true);
        } else {
            custom_theme_label->clear();
            custom_theme_label->setToolTip(QString());
            custom_theme_label->setVisible(false);
        }

        {
            const QSignalBlocker blocker(glow_check);
            glow_check->setChecked(prefs.glow_enabled);
        }
        const int glow_pct = std::clamp(
            static_cast<int>(std::lround(prefs.glow_intensity * 100.0f)),
            kGlowMinPct,
            kGlowMaxPct);
        {
            const QSignalBlocker blocker(glow_slider);
            glow_slider->setValue(glow_pct);
        }
        glow_slider->setEnabled(prefs.glow_enabled);
        glow_value_label->setText(formatPercent(glow_pct));

        {
            const QSignalBlocker blocker(sizing_combo);
            const int idx = sizing_combo->findData(static_cast<int>(prefs.sizing_mode));
            if (idx >= 0) {
                sizing_combo->setCurrentIndex(idx);
            }
        }

        const int scale_pct = std::clamp(
            static_cast<int>(std::lround(prefs.node_size_scale * 100.0f)),
            kSizeScaleMinPct,
            kSizeScaleMaxPct);
        {
            const QSignalBlocker blocker(size_scale_slider);
            size_scale_slider->setValue(scale_pct);
        }
        size_scale_value_label->setText(formatMultiplier(scale_pct));

        const int contrast_pct = std::clamp(
            static_cast<int>(std::lround(prefs.degree_contrast * 100.0f)),
            kContrastMinPct,
            kContrastMaxPct);
        {
            const QSignalBlocker blocker(contrast_slider);
            contrast_slider->setValue(contrast_pct);
        }
        contrast_slider->setEnabled(prefs.sizing_mode == graph::NodeSizingMode::DegreeScaled);
        contrast_value_label->setText(formatMultiplier(contrast_pct));

        {
            const QSignalBlocker blocker(labels_check);
            labels_check->setChecked(prefs.show_labels);
        }
        {
            const QSignalBlocker blocker(orphans_check);
            orphans_check->setChecked(prefs.show_detached_orphans);
        }
        {
            const QSignalBlocker blocker(nav_combo);
            const int idx = nav_combo->findData(static_cast<int>(prefs.navigation_mode));
            if (idx >= 0) {
                nav_combo->setCurrentIndex(idx);
            }
        }
    }

    void applyThemeToControls() {
        const QColor fg = palette.text_primary;
        const QColor secondary = palette.text_secondary;
        const QColor muted = palette.text_muted;
        const QColor check_fg = palette.is_dark ? palette.window_bg : palette.elevated_bg;

        const std::array<theme::ThemedComboBox*, 3> combos = {
            theme_combo,
            sizing_combo,
            nav_combo,
        };
        for (theme::ThemedComboBox* combo : combos) {
            if (combo != nullptr) {
                combo->setArrowColors(secondary, muted);
            }
        }

        const std::array<theme::ThemedCheckBox*, 3> checks = {
            glow_check,
            labels_check,
            orphans_check,
        };
        for (theme::ThemedCheckBox* cb : checks) {
            if (cb != nullptr) {
                cb->setCheckColors(check_fg, muted);
            }
        }

        if (load_theme_btn != nullptr) {
            load_theme_btn->setIcon(theme::IconLoader::tintedIcon("palette", fg, kButtonIconPx));
        }
        if (open_dataset_btn != nullptr) {
            open_dataset_btn->setIcon(
                theme::IconLoader::tintedIcon("folder-open", fg, kButtonIconPx));
        }
        if (reset_defaults_btn != nullptr) {
            reset_defaults_btn->setIcon(
                theme::IconLoader::tintedIcon("rotate-ccw", fg, kButtonIconPx));
        }
    }
};

SettingsDialog::SettingsDialog(theme::BundledFonts fonts, QWidget* parent)
    : QDialog(parent), impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    impl_->fonts = std::move(fonts);
    impl_->buildUi();
}

SettingsDialog::~SettingsDialog() = default;

void SettingsDialog::syncPreferences(const AppPreferences& prefs) {
    impl_->syncPreferences(prefs);
}

void SettingsDialog::setDatasetPath(const QString& path) {
    impl_->dataset_path = path.trimmed();
    if (impl_->dataset_path.isEmpty()) {
        impl_->dataset_path_label->setText(QStringLiteral("No dataset loaded"));
        impl_->dataset_path_label->setToolTip(QString());
    } else {
        impl_->dataset_path_label->setText(impl_->dataset_path);
        impl_->dataset_path_label->setToolTip(impl_->dataset_path);
    }
}

void SettingsDialog::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;
    impl_->applyThemeToControls();
}

}  // namespace wiki::ui::settings
