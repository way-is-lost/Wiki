#include "ui/race/race_panel.hpp"

#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "ui/format_utils.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QComboBox>
#include <QElapsedTimer>
#include <QEvent>
#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QRandomGenerator>
#include <QSize>
#include <QSplitter>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace wiki::ui::race {

namespace {

constexpr int kButtonIconPx = 15;
constexpr int kTickIntervalMs = 200;

struct DifficultyPreset {
    const char* label;
    std::uint32_t min_par;
    std::uint32_t max_par;
};

constexpr std::array<DifficultyPreset, 3> kDifficultyPresets = {{
    {"Short (3-4 hops)", 3u, 4u},
    {"Standard (4-5 hops)", 4u, 5u},
    {"Deep (5-7 hops)", 5u, 7u},
}};

[[nodiscard]] QString toQString(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] std::uint64_t generateRandomSeedValue() noexcept {
    return static_cast<std::uint64_t>(QRandomGenerator::global()->bounded(100000u, 999999999u));
}

[[nodiscard]] std::uint64_t parseOrHashSeed(const QString& raw_text) {
    const QString trimmed = raw_text.trimmed();
    const std::string utf8 = trimmed.toStdString();
    if (utf8.empty()) {
        return 0u;
    }

    std::uint64_t numeric_seed = 0u;
    const char* begin = utf8.data();
    const char* end = begin + utf8.size();
    const auto [ptr, ec] = std::from_chars(begin, end, numeric_seed, 10);
    if (ec == std::errc{} && ptr == end) {
        return numeric_seed;
    }

    return core::fnv1a64(std::as_bytes(std::span<const char>(begin, utf8.size())));
}

[[nodiscard]] QString formatElapsedTime(qint64 elapsed_ms) {
    const qint64 clamped_ms = std::max<qint64>(0, elapsed_ms);
    const qint64 total_tenths = clamped_ms / 100;
    const qint64 tenths = total_tenths % 10;
    const qint64 total_seconds = total_tenths / 10;
    const qint64 seconds = total_seconds % 60;
    const qint64 minutes = total_seconds / 60;
    return toQString(std::format("{:02}:{:02}.{}", minutes, seconds, tenths));
}

[[nodiscard]] QString formatScoreVsPar(std::uint32_t clicks, std::uint32_t par) {
    if (clicks == par) {
        return QStringLiteral("Par");
    }
    if (clicks < par) {
        return QStringLiteral("%1 Under Par").arg(par - clicks);
    }
    return QStringLiteral("%1 Over Par").arg(clicks - par);
}

void populateTrailWidget(
    QListWidget* list_widget,
    const core::CsrGraph* graph,
    std::span<const core::DocId> trail,
    bool clickable) {
    if (list_widget == nullptr) {
        return;
    }
    list_widget->clear();
    if (graph == nullptr) {
        return;
    }

    for (std::size_t i = 0u; i < trail.size(); ++i) {
        const core::DocId doc_id = trail[i];
        const std::string_view title = graph->validDoc(doc_id) ? graph->title(doc_id) : "Unknown";
        const QString row_text = toQString(std::format("{}. {}", i, title));
        auto* item = new QListWidgetItem(row_text, list_widget);
        item->setData(Qt::UserRole, static_cast<quint32>(doc_id));
        if (clickable) {
            item->setToolTip(
                QStringLiteral("%1 (click to inspect article)").arg(toQString(title)));
        } else {
            item->setToolTip(toQString(title));
        }
    }
    if (list_widget->count() > 0) {
        list_widget->scrollToBottom();
    }
}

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

struct RacePanel::Impl {
    RacePanel* owner = nullptr;
    theme::BundledFonts fonts;
    theme::ThemePalette palette = theme::ThemePalette::obsidianDark();

    const storage::MappedGraphStore* store = nullptr;

    RaceState state = RaceState::Idle;
    std::uint64_t active_seed = 0u;
    QString active_seed_label;
    std::uint32_t clicks = 0u;
    std::uint32_t par_distance = 0u;
    core::DocId start_id = core::kInvalidDocId;
    core::DocId target_id = core::kInvalidDocId;
    std::vector<core::DocId> player_trail;
    std::vector<core::DocId> optimal_path;

    QElapsedTimer elapsed_timer;
    qint64 final_elapsed_ms = 0;
    QTimer* tick_timer = nullptr;

    // Stacked pages (Qt parented)
    QStackedWidget* stack = nullptr;

    // Page 0: Setup card
    QLineEdit* seed_edit = nullptr;
    QToolButton* random_seed_btn = nullptr;
    theme::ThemedComboBox* difficulty_combo = nullptr;
    QPushButton* start_btn = nullptr;
    QLabel* setup_status_label = nullptr;

    // Page 1: Active race HUD
    QLabel* active_start_label = nullptr;
    QLabel* active_target_label = nullptr;
    QLabel* active_target_hint_label = nullptr;
    QLabel* active_timer_label = nullptr;
    QLabel* active_clicks_par_label = nullptr;
    QListWidget* active_trail_list = nullptr;
    QPushButton* give_up_btn = nullptr;

    // Page 2: Post-game comparison view
    QLabel* post_icon_label = nullptr;
    QLabel* post_outcome_label = nullptr;
    QLabel* post_score_badge = nullptr;
    QLabel* post_summary_label = nullptr;
    QListWidget* post_player_list = nullptr;
    QListWidget* post_optimal_list = nullptr;
    QPushButton* play_again_btn = nullptr;
    QPushButton* new_seed_btn = nullptr;
    QPushButton* back_setup_btn = nullptr;

    void buildUi() {
        auto* root = new QVBoxLayout(owner);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(6);

        stack = new QStackedWidget(owner);
        stack->addWidget(buildSetupPage(stack));
        stack->addWidget(buildActivePage(stack));
        stack->addWidget(buildPostGamePage(stack));
        root->addWidget(stack, 1);

        tick_timer = new QTimer(owner);
        tick_timer->setInterval(kTickIntervalMs);
        QObject::connect(tick_timer, &QTimer::timeout, owner, [this]() {
            if (state == RaceState::Active && active_timer_label != nullptr) {
                active_timer_label->setText(formatElapsedTime(elapsed_timer.elapsed()));
            }
        });

        assignFreshRandomSeed();
        updateSetupAvailability();
    }

    QWidget* buildSetupPage(QWidget* parent) {
        auto* page = new QWidget(parent);
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(10);

        auto* heading = new QLabel(QStringLiteral("Wikipedia Link Race"), page);
        QFont heading_font(fonts.sans_family, 12);
        heading_font.setWeight(QFont::DemiBold);
        heading->setFont(heading_font);
        layout->addWidget(heading);

        auto* desc = new QLabel(
            QStringLiteral("Navigate from a Start article to a Target article using only "
                           "in-article links. Share a seed to compare runs."),
            page);
        desc->setWordWrap(true);
        desc->setProperty("secondary", true);
        layout->addWidget(desc);

        auto* seed_lbl = new QLabel(QStringLiteral("Seed"), page);
        seed_lbl->setProperty("secondary", true);
        layout->addWidget(seed_lbl);

        auto* seed_row = new QHBoxLayout();
        seed_row->setSpacing(4);
        seed_edit = new QLineEdit(page);
        seed_edit->setProperty("mono", true);
        seed_edit->setFont(QFont(fonts.mono_family, 9));
        seed_edit->setPlaceholderText(QStringLiteral("Integer or text seed"));

        random_seed_btn = new QToolButton(page);
        random_seed_btn->setToolTip(QStringLiteral("Generate random seed"));
        random_seed_btn->setAutoRaise(false);
        random_seed_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

        seed_row->addWidget(seed_edit, 1);
        seed_row->addWidget(random_seed_btn);
        layout->addLayout(seed_row);

        auto* diff_lbl = new QLabel(QStringLiteral("Difficulty / Par"), page);
        diff_lbl->setProperty("secondary", true);
        layout->addWidget(diff_lbl);

        difficulty_combo = new theme::ThemedComboBox(page);
        for (std::size_t i = 0u; i < kDifficultyPresets.size(); ++i) {
            difficulty_combo->addItem(
                QString::fromUtf8(kDifficultyPresets[i].label),
                static_cast<int>(i));
        }
        difficulty_combo->setCurrentIndex(1);
        layout->addWidget(difficulty_combo);

        start_btn = new QPushButton(QStringLiteral("Start Race"), page);
        start_btn->setProperty("accent", true);
        start_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));
        layout->addWidget(start_btn);

        setup_status_label = new QLabel(page);
        setup_status_label->setWordWrap(true);
        setup_status_label->setProperty("muted", true);
        layout->addWidget(setup_status_label);

        auto* divider = new QFrame(page);
        divider->setFrameShape(QFrame::HLine);
        divider->setFixedHeight(1);
        layout->addWidget(divider);

        auto* rules_hdr = new QLabel(QStringLiteral("How It Works"), page);
        QFont rules_font(fonts.sans_family, 10);
        rules_font.setWeight(QFont::DemiBold);
        rules_hdr->setFont(rules_font);
        rules_hdr->setProperty("secondary", true);
        layout->addWidget(rules_hdr);

        auto* rules_body = new QLabel(
            QStringLiteral("1. Pick a target separation range or shareable seed.\n"
                           "2. Global search and graph shortcuts lock during play.\n"
                           "3. Follow links inside the reader while your trail updates live on the map."),
            page);
        rules_body->setWordWrap(true);
        rules_body->setProperty("muted", true);
        layout->addWidget(rules_body);

        layout->addStretch(1);

        QObject::connect(random_seed_btn, &QToolButton::clicked, owner, [this]() {
            assignFreshRandomSeed();
        });
        QObject::connect(start_btn, &QPushButton::clicked, owner, [this]() {
            startFromSetupInputs();
        });
        QObject::connect(seed_edit, &QLineEdit::returnPressed, owner, [this]() {
            startFromSetupInputs();
        });

        return page;
    }

    QWidget* buildActivePage(QWidget* parent) {
        auto* page = new QWidget(parent);
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(8);

        auto* route_card = new QFrame(page);
        route_card->setProperty("card", true);
        auto* route_layout = new QGridLayout(route_card);
        route_layout->setContentsMargins(10, 8, 10, 8);
        route_layout->setSpacing(4);

        auto* from_tag = new QLabel(QStringLiteral("Start"), route_card);
        from_tag->setProperty("muted", true);
        active_start_label = new QLabel(route_card);
        active_start_label->setWordWrap(true);
        QFont strong_font(fonts.sans_family, 10);
        strong_font.setWeight(QFont::DemiBold);
        active_start_label->setFont(strong_font);

        auto* to_tag = new QLabel(QStringLiteral("Target"), route_card);
        to_tag->setProperty("muted", true);
        active_target_label = new QLabel(route_card);
        active_target_label->setWordWrap(true);
        active_target_label->setFont(strong_font);

        active_target_hint_label = new QLabel(route_card);
        active_target_hint_label->setWordWrap(true);
        active_target_hint_label->setProperty("secondary", true);
        active_target_hint_label->setFont(QFont(fonts.sans_family, 9));

        route_layout->addWidget(from_tag, 0, 0, Qt::AlignTop);
        route_layout->addWidget(active_start_label, 0, 1);
        route_layout->addWidget(to_tag, 1, 0, Qt::AlignTop);
        route_layout->addWidget(active_target_label, 1, 1);
        route_layout->addWidget(active_target_hint_label, 2, 0, 1, 2);
        route_layout->setColumnStretch(1, 1);
        layout->addWidget(route_card);

        auto* metrics_card = new QFrame(page);
        metrics_card->setProperty("card", true);
        auto* metrics_layout = new QHBoxLayout(metrics_card);
        metrics_layout->setContentsMargins(10, 8, 10, 8);
        metrics_layout->setSpacing(8);

        const QFont mono_font(fonts.mono_family, 10);
        active_timer_label = new QLabel(QStringLiteral("00:00.0"), metrics_card);
        active_timer_label->setProperty("mono", true);
        active_timer_label->setFont(mono_font);

        active_clicks_par_label = new QLabel(QStringLiteral("Clicks: 0 | Par: 0"), metrics_card);
        active_clicks_par_label->setProperty("mono", true);
        active_clicks_par_label->setFont(mono_font);
        active_clicks_par_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

        metrics_layout->addWidget(active_timer_label);
        metrics_layout->addStretch(1);
        metrics_layout->addWidget(active_clicks_par_label);
        layout->addWidget(metrics_card);

        auto* trail_hdr = new QLabel(QStringLiteral("Visited Trail"), page);
        trail_hdr->setProperty("secondary", true);
        layout->addWidget(trail_hdr);

        active_trail_list = new QListWidget(page);
        active_trail_list->setAlternatingRowColors(true);
        active_trail_list->setUniformItemSizes(true);
        active_trail_list->setSelectionMode(QAbstractItemView::NoSelection);
        layout->addWidget(active_trail_list, 1);

        give_up_btn = new QPushButton(QStringLiteral("Give Up"), page);
        give_up_btn->setProperty("destructive", true);
        layout->addWidget(give_up_btn);

        QObject::connect(give_up_btn, &QPushButton::clicked, owner, [this]() {
            owner->giveUpRace();
        });

        return page;
    }

    QWidget* buildPostGamePage(QWidget* parent) {
        auto* page = new QWidget(parent);
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(8);

        auto* summary_card = new QFrame(page);
        summary_card->setProperty("card", true);
        auto* summary_layout = new QVBoxLayout(summary_card);
        summary_layout->setContentsMargins(10, 8, 10, 8);
        summary_layout->setSpacing(6);

        auto* hdr_row = new QHBoxLayout();
        hdr_row->setSpacing(6);

        post_icon_label = new QLabel(summary_card);
        post_icon_label->setFixedSize(18, 18);

        post_outcome_label = new QLabel(summary_card);
        QFont outcome_font(fonts.sans_family, 11);
        outcome_font.setWeight(QFont::DemiBold);
        post_outcome_label->setFont(outcome_font);

        post_score_badge = new QLabel(summary_card);
        post_score_badge->setProperty("badge", true);
        post_score_badge->setProperty("mono", true);
        post_score_badge->setFont(QFont(fonts.mono_family, 9));

        hdr_row->addWidget(post_icon_label);
        hdr_row->addWidget(post_outcome_label, 1);
        hdr_row->addWidget(post_score_badge);
        summary_layout->addLayout(hdr_row);

        post_summary_label = new QLabel(summary_card);
        post_summary_label->setWordWrap(true);
        post_summary_label->setProperty("secondary", true);
        post_summary_label->setProperty("mono", true);
        post_summary_label->setFont(QFont(fonts.mono_family, 9));
        summary_layout->addWidget(post_summary_label);
        layout->addWidget(summary_card);

        auto* lists_splitter = new QSplitter(Qt::Vertical, page);
        lists_splitter->setChildrenCollapsible(false);

        auto* player_box = new QWidget(lists_splitter);
        auto* player_box_layout = new QVBoxLayout(player_box);
        player_box_layout->setContentsMargins(0, 0, 0, 0);
        player_box_layout->setSpacing(3);
        auto* player_hdr = new QLabel(QStringLiteral("Your Trail"), player_box);
        player_hdr->setProperty("secondary", true);
        post_player_list = new QListWidget(player_box);
        post_player_list->setAlternatingRowColors(true);
        post_player_list->setUniformItemSizes(true);
        player_box_layout->addWidget(player_hdr);
        player_box_layout->addWidget(post_player_list, 1);

        auto* optimal_box = new QWidget(lists_splitter);
        auto* optimal_box_layout = new QVBoxLayout(optimal_box);
        optimal_box_layout->setContentsMargins(0, 0, 0, 0);
        optimal_box_layout->setSpacing(3);
        auto* optimal_hdr = new QLabel(QStringLiteral("Optimal Shortest Path"), optimal_box);
        optimal_hdr->setProperty("secondary", true);
        post_optimal_list = new QListWidget(optimal_box);
        post_optimal_list->setAlternatingRowColors(true);
        post_optimal_list->setUniformItemSizes(true);
        optimal_box_layout->addWidget(optimal_hdr);
        optimal_box_layout->addWidget(post_optimal_list, 1);

        lists_splitter->addWidget(player_box);
        lists_splitter->addWidget(optimal_box);
        lists_splitter->setStretchFactor(0, 1);
        lists_splitter->setStretchFactor(1, 1);
        layout->addWidget(lists_splitter, 1);

        auto* actions_row = new QHBoxLayout();
        actions_row->setSpacing(6);
        play_again_btn = new QPushButton(QStringLiteral("Play Again"), page);
        play_again_btn->setProperty("accent", true);
        play_again_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

        new_seed_btn = new QPushButton(QStringLiteral("New Random Seed"), page);
        new_seed_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

        actions_row->addWidget(play_again_btn, 1);
        actions_row->addWidget(new_seed_btn, 1);
        layout->addLayout(actions_row);

        back_setup_btn = new QPushButton(QStringLiteral("Change Difficulty or Seed"), page);
        layout->addWidget(back_setup_btn);

        auto bindTrailList = [this](QListWidget* list_widget) {
            QObject::connect(
                list_widget,
                &QListWidget::itemClicked,
                owner,
                [this](QListWidgetItem* item) { openItemArticle(item); });
            list_widget->installEventFilter(new EnterKeyActivateFilter(
                [this, list_widget]() { openItemArticle(list_widget->currentItem()); },
                list_widget));
        };
        bindTrailList(post_player_list);
        bindTrailList(post_optimal_list);

        QObject::connect(play_again_btn, &QPushButton::clicked, owner, [this]() {
            startRaceInternal(active_seed, active_seed_label);
        });
        QObject::connect(new_seed_btn, &QPushButton::clicked, owner, [this]() {
            assignFreshRandomSeed();
            startFromSetupInputs();
        });
        QObject::connect(back_setup_btn, &QPushButton::clicked, owner, [this]() {
            owner->resetRace();
        });

        return page;
    }

    void refreshIcons() {
        const QColor fg = palette.text_primary;
        const QColor accent_fg = palette.is_dark ? palette.window_bg : palette.elevated_bg;

        if (random_seed_btn != nullptr) {
            random_seed_btn->setIcon(theme::IconLoader::tintedIcon("shuffle", fg, kButtonIconPx));
        }
        if (start_btn != nullptr) {
            start_btn->setIcon(theme::IconLoader::tintedIcon("play", accent_fg, kButtonIconPx));
        }
        if (play_again_btn != nullptr) {
            play_again_btn->setIcon(
                theme::IconLoader::tintedIcon("play", accent_fg, kButtonIconPx));
        }
        if (new_seed_btn != nullptr) {
            new_seed_btn->setIcon(theme::IconLoader::tintedIcon("shuffle", fg, kButtonIconPx));
        }
        if (difficulty_combo != nullptr) {
            difficulty_combo->setArrowColors(palette.text_secondary, palette.text_muted);
        }
        refreshPostOutcomeIcon();
    }

    void refreshPostOutcomeIcon() {
        if (post_icon_label == nullptr) {
            return;
        }
        const std::string_view icon_name = (state == RaceState::Won) ? "trophy" : "route";
        const QColor icon_color =
            (state == RaceState::Won) ? palette.accent : palette.text_secondary;
        const QIcon icon = theme::IconLoader::tintedIcon(icon_name, icon_color, 16);
        post_icon_label->setPixmap(icon.pixmap(16, 16));
    }

    void assignFreshRandomSeed() {
        const std::uint64_t next_seed = generateRandomSeedValue();
        if (seed_edit != nullptr) {
            seed_edit->setText(QString::number(static_cast<qulonglong>(next_seed)));
        }
    }

    [[nodiscard]] DifficultyPreset currentDifficulty() const noexcept {
        if (difficulty_combo == nullptr) {
            return kDifficultyPresets[1];
        }
        const int idx = difficulty_combo->currentData().toInt();
        if (idx >= 0 && static_cast<std::size_t>(idx) < kDifficultyPresets.size()) {
            return kDifficultyPresets[static_cast<std::size_t>(idx)];
        }
        return kDifficultyPresets[1];
    }

    void updateSetupAvailability() {
        const bool ready = store != nullptr && store->isLoaded() && store->graph().nodeCount() >= 2u;
        if (start_btn != nullptr) {
            start_btn->setEnabled(ready);
        }
        if (setup_status_label != nullptr) {
            if (ready) {
                setup_status_label->setText(
                    QStringLiteral("Dataset ready. Press Start Race to generate a pair."));
            } else {
                setup_status_label->setText(
                    QStringLiteral("Load a dataset to enable Wikipedia Link Race."));
            }
        }
    }

    bool startFromSetupInputs() {
        if (seed_edit->text().trimmed().isEmpty()) {
            assignFreshRandomSeed();
        }
        const QString seed_label = seed_edit->text().trimmed();
        const std::uint64_t seed = parseOrHashSeed(seed_label);
        return startRaceInternal(seed, seed_label);
    }

    bool startRaceInternal(std::uint64_t seed, const QString& seed_label) {
        if (store == nullptr || !store->isLoaded()) {
            if (setup_status_label != nullptr) {
                setup_status_label->setText(QStringLiteral("No dataset loaded."));
            }
            emit owner->statusMessageRequested(
                QStringLiteral("Load a dataset before starting a race."), 3000);
            return false;
        }

        if (state == RaceState::Active && tick_timer != nullptr) {
            tick_timer->stop();
        }

        const DifficultyPreset preset = currentDifficulty();
        core::RacePairConfig cfg{};
        cfg.seed = seed;
        cfg.min_par = preset.min_par;
        cfg.max_par = preset.max_par;

        auto pair_res = core::generateRacePair(store->graph(), cfg);
        if (!pair_res) {
            const QString err_q = toQString(pair_res.error());
            if (setup_status_label != nullptr) {
                setup_status_label->setText(err_q);
            }
            emit owner->statusMessageRequested(err_q, 4000);
            return false;
        }

        const core::CsrGraph& graph = store->graph();
        state = RaceState::Active;
        active_seed = seed;
        active_seed_label = seed_label.isEmpty()
                                ? QString::number(static_cast<qulonglong>(seed))
                                : seed_label;
        start_id = pair_res->start;
        target_id = pair_res->target;
        optimal_path = std::move(pair_res->optimal_path.path);
        par_distance = pair_res->optimal_path.distance;
        clicks = 0u;
        final_elapsed_ms = 0;
        player_trail.clear();
        player_trail.push_back(start_id);

        if (setup_status_label != nullptr) {
            setup_status_label->clear();
        }

        const std::string_view start_title = graph.title(start_id);
        const std::string_view target_title = graph.title(target_id);
        const auto& target_meta = graph.meta(target_id);

        active_start_label->setText(toQString(start_title));
        active_target_label->setText(toQString(target_title));
        active_target_hint_label->setText(
            QStringLiteral("%1 - %2 incoming links - Community %3")
                .arg(toQString(core::categoryName(target_meta.primary_category_id)),
                     formatWithCommas(target_meta.in_degree),
                     QString::number(target_meta.community_id)));

        active_timer_label->setText(QStringLiteral("00:00.0"));
        updateClicksParLabel();
        populateTrailWidget(active_trail_list, &graph, player_trail, false);

        stack->setCurrentIndex(1);
        elapsed_timer.restart();
        tick_timer->start();

        emit owner->clearTrailsRequested();
        emit owner->raceActiveChanged(true);
        emit owner->liveTrailUpdated(player_trail);
        emit owner->openArticleRequested(static_cast<std::uint32_t>(start_id));
        emit owner->statusMessageRequested(
            toQString(std::format(
                "Race started: {} -> {} (Par {})", start_title, target_title, par_distance)),
            4000);
        return true;
    }

    void updateClicksParLabel() {
        if (active_clicks_par_label != nullptr) {
            active_clicks_par_label->setText(
                QStringLiteral("Clicks: %1 / Par: %2").arg(clicks).arg(par_distance));
        }
    }

    void enterPostGameView(bool won) {
        if (tick_timer != nullptr) {
            tick_timer->stop();
        }
        final_elapsed_ms = elapsed_timer.elapsed();
        state = won ? RaceState::Won : RaceState::GaveUp;

        const core::CsrGraph* graph =
            (store != nullptr && store->isLoaded()) ? &store->graph() : nullptr;

        const QString time_str = formatElapsedTime(final_elapsed_ms);
        const QString score_str =
            won ? formatScoreVsPar(clicks, par_distance) : QStringLiteral("Gave Up");

        post_outcome_label->setText(
            won ? QStringLiteral("Target Reached") : QStringLiteral("Race Ended"));
        post_score_badge->setText(score_str);

        const QString seed_summary =
            (active_seed_label == QString::number(static_cast<qulonglong>(active_seed)))
                ? active_seed_label
                : QStringLiteral("%1 (%2)")
                      .arg(active_seed_label)
                      .arg(static_cast<qulonglong>(active_seed));

        post_summary_label->setText(QStringLiteral(
            "Score:   %1\n"
            "Clicks:  %2 / Par %3\n"
            "Time:    %4\n"
            "Seed:    %5")
                                        .arg(score_str)
                                        .arg(clicks)
                                        .arg(par_distance)
                                        .arg(time_str, seed_summary));

        populateTrailWidget(post_player_list, graph, player_trail, true);
        populateTrailWidget(post_optimal_list, graph, optimal_path, true);
        refreshPostOutcomeIcon();

        stack->setCurrentIndex(2);

        emit owner->raceActiveChanged(false);
        emit owner->revealTrailsRequested(optimal_path, player_trail);
    }

    void openItemArticle(const QListWidgetItem* item) {
        if (item == nullptr || store == nullptr || !store->isLoaded()) {
            return;
        }
        bool ok = false;
        const quint32 raw_id = item->data(Qt::UserRole).toUInt(&ok);
        if (!ok) {
            return;
        }
        const auto doc_id = static_cast<core::DocId>(raw_id);
        if (store->graph().validDoc(doc_id)) {
            emit owner->openArticleRequested(static_cast<std::uint32_t>(doc_id));
        }
    }
};

RacePanel::RacePanel(theme::BundledFonts fonts, QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    impl_->fonts = std::move(fonts);
    impl_->buildUi();
    impl_->refreshIcons();
}

RacePanel::~RacePanel() = default;

void RacePanel::setDataset(const storage::MappedGraphStore* store) {
    resetRace();
    impl_->store = store;
    impl_->updateSetupAvailability();
}

void RacePanel::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;
    impl_->refreshIcons();
}

void RacePanel::recordPlayerNavigation(core::DocId doc_id) {
    if (impl_->state != RaceState::Active || impl_->store == nullptr || !impl_->store->isLoaded()) {
        return;
    }
    const core::CsrGraph& graph = impl_->store->graph();
    if (!graph.validDoc(doc_id)) {
        return;
    }
    if (!impl_->player_trail.empty() && impl_->player_trail.back() == doc_id) {
        return;
    }

    ++impl_->clicks;
    impl_->player_trail.push_back(doc_id);
    impl_->updateClicksParLabel();
    populateTrailWidget(impl_->active_trail_list, &graph, impl_->player_trail, false);
    emit liveTrailUpdated(impl_->player_trail);

    if (doc_id == impl_->target_id) {
        impl_->enterPostGameView(true);
        const QString score_str = formatScoreVsPar(impl_->clicks, impl_->par_distance);
        emit statusMessageRequested(
            QStringLiteral("Race complete in %1 clicks (%2, %3).")
                .arg(impl_->clicks)
                .arg(score_str, formatElapsedTime(impl_->final_elapsed_ms)),
            5000);
    }
}

bool RacePanel::startRaceWithSeed(std::uint64_t seed) {
    QString label = (impl_->seed_edit != nullptr) ? impl_->seed_edit->text().trimmed() : QString();
    if (label.isEmpty() || parseOrHashSeed(label) != seed) {
        label = QString::number(static_cast<qulonglong>(seed));
        if (impl_->seed_edit != nullptr) {
            impl_->seed_edit->setText(label);
        }
    }
    return impl_->startRaceInternal(seed, label);
}

void RacePanel::giveUpRace() {
    if (impl_->state != RaceState::Active) {
        return;
    }
    impl_->enterPostGameView(false);
    emit statusMessageRequested(
        QStringLiteral("Race ended. Optimal shortest path (%1 hops) revealed.")
            .arg(impl_->par_distance),
        4000);
}

void RacePanel::resetRace() {
    const bool was_active = (impl_->state == RaceState::Active);
    if (impl_->tick_timer != nullptr) {
        impl_->tick_timer->stop();
    }

    impl_->state = RaceState::Idle;
    impl_->clicks = 0u;
    impl_->par_distance = 0u;
    impl_->final_elapsed_ms = 0;
    impl_->start_id = core::kInvalidDocId;
    impl_->target_id = core::kInvalidDocId;
    impl_->player_trail.clear();
    impl_->optimal_path.clear();

    if (impl_->active_trail_list != nullptr) {
        impl_->active_trail_list->clear();
    }
    if (impl_->post_player_list != nullptr) {
        impl_->post_player_list->clear();
    }
    if (impl_->post_optimal_list != nullptr) {
        impl_->post_optimal_list->clear();
    }
    if (impl_->stack != nullptr) {
        impl_->stack->setCurrentIndex(0);
    }
    impl_->updateSetupAvailability();

    if (was_active) {
        emit raceActiveChanged(false);
    }
    emit clearTrailsRequested();
}

RaceState RacePanel::state() const noexcept {
    return impl_->state;
}

std::uint32_t RacePanel::clickCount() const noexcept {
    return impl_->clicks;
}

std::uint32_t RacePanel::parDistance() const noexcept {
    return impl_->par_distance;
}

core::DocId RacePanel::startNode() const noexcept {
    return impl_->start_id;
}

core::DocId RacePanel::targetNode() const noexcept {
    return impl_->target_id;
}

const std::vector<core::DocId>& RacePanel::playerTrail() const noexcept {
    return impl_->player_trail;
}

const std::vector<core::DocId>& RacePanel::optimalPath() const noexcept {
    return impl_->optimal_path;
}

}  // namespace wiki::ui::race
