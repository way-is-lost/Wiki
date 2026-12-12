#include "ui/race/race_panel.hpp"

#include "core/binary_codec.hpp"
#include "core/csr_graph.hpp"
#include "core/graph_algorithms.hpp"
#include "ui/format_utils.hpp"
#include "ui/theme/icon_loader.hpp"
#include "ui/theme/themed_widgets.hpp"

#include <QButtonGroup>
#include <QComboBox>
#include <QDate>
#include <QElapsedTimer>
#include <QEvent>
#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPalette>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QShortcut>
#include <QSignalBlocker>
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
constexpr std::uint8_t kUnreachableDist = 255u;

enum class RadarTone : std::uint8_t {
    Neutral = 0,
    Warm = 1,
    Cold = 2,
};

struct DifficultyPreset {
    const char* label;
    std::uint32_t min_par;
    std::uint32_t max_par;
    float start_top_fraction;
    float target_top_fraction;
    std::uint32_t preferred_start_out_degree;
    std::uint32_t preferred_target_in_degree;
    bool avoid_numeric_titles;
};

constexpr std::array<DifficultyPreset, 4> kDifficultyPresets = {{
    {"Short (2-3 hops)", 2u, 3u, 0.20f, 0.10f, 10u, 20u, true},
    {"Standard (3-4 hops)", 3u, 4u, 0.35f, 0.25f, 8u, 12u, true},
    {"Deep (5-7 hops)", 5u, 7u, 0.70f, 0.60f, 6u, 6u, true},
    {"Wildcard (4-7 hops)", 4u, 7u, 1.00f, 1.00f, 0u, 0u, false},
}};

[[nodiscard]] QString toQString(std::string_view sv) {
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

[[nodiscard]] QString stripTablesFromHtml(const QString& html) {
    static const QRegularExpression re_table_tag(
        QStringLiteral("<(/?)table\\b[^>]*>"), QRegularExpression::CaseInsensitiveOption);

    QString out;
    out.reserve(html.size());
    qsizetype cursor = 0;
    int depth = 0;
    auto it = re_table_tag.globalMatch(html);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        if (depth == 0 && m.capturedStart() > cursor) {
            out.append(html.mid(cursor, m.capturedStart() - cursor));
        }
        if (m.captured(1).isEmpty()) {
            ++depth;
        } else if (depth > 0) {
            --depth;
        }
        cursor = m.capturedEnd();
    }
    if (depth == 0 && cursor < html.size()) {
        out.append(html.mid(cursor));
    }
    return out;
}

[[nodiscard]] QString stripTagsAndDecodeLead(QString text) {
    static const QRegularExpression re_tag(QStringLiteral("<[^>]*>"));
    static const QRegularExpression re_ws(QStringLiteral("\\s+"));
    text.remove(re_tag);
    text.replace(QStringLiteral("&quot;"), QStringLiteral("\""), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&apos;"), QStringLiteral("'"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&#39;"), QStringLiteral("'"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&#x27;"), QStringLiteral("'"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&nbsp;"), QStringLiteral(" "), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&lt;"), QStringLiteral("<"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&gt;"), QStringLiteral(">"), Qt::CaseInsensitive);
    text.replace(QStringLiteral("&amp;"), QStringLiteral("&"), Qt::CaseInsensitive);
    text.replace(re_ws, QStringLiteral(" "));
    return text.trimmed();
}

[[nodiscard]] QString extractLeadClueFromHtml(std::string_view html_utf8) {
    if (html_utf8.empty()) {
        return {};
    }
    const QString cleaned = stripTablesFromHtml(toQString(html_utf8));
    static const QRegularExpression re_p(
        QStringLiteral("<p\\b[^>]*>(.*?)</p>"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::DotMatchesEverythingOption);

    QString plain;
    auto it = re_p.globalMatch(cleaned);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString candidate = stripTagsAndDecodeLead(m.captured(1));
        if (candidate.size() >= 12) {
            plain = candidate;
            break;
        }
    }
    if (plain.isEmpty()) {
        plain = stripTagsAndDecodeLead(cleaned);
    }
    if (plain.size() <= 4) {
        return {};
    }

    constexpr qsizetype kMaxClueChars = 165;
    if (plain.size() > kMaxClueChars) {
        qsizetype sentence_end = -1;
        for (qsizetype i = 45; i < kMaxClueChars; ++i) {
            const QChar ch = plain[i];
            if ((ch == QLatin1Char('.') || ch == QLatin1Char('!') || ch == QLatin1Char('?')) &&
                (i + 1 >= plain.size() || plain[i + 1].isSpace())) {
                sentence_end = i + 1;
                break;
            }
        }
        if (sentence_end > 0) {
            plain = plain.left(sentence_end).trimmed();
        } else {
            qsizetype cut = plain.lastIndexOf(QLatin1Char(' '), kMaxClueChars - 3);
            if (cut < 40) {
                cut = kMaxClueChars - 3;
            }
            plain = plain.left(cut).trimmed() + QStringLiteral("...");
        }
    }
    return plain;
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
    const storage::ArticleDatabase* db = nullptr;

    RaceState state = RaceState::Idle;
    RaceAssistMode assist_mode = RaceAssistMode::Guided;
    std::uint64_t active_seed = 0u;
    QString active_seed_label;
    std::uint32_t clicks = 0u;
    std::uint32_t backtracks = 0u;
    std::uint32_t hints_used = 0u;
    std::uint32_t par_distance = 0u;
    core::DocId start_id = core::kInvalidDocId;
    core::DocId target_id = core::kInvalidDocId;
    core::DocId last_hinted_doc = core::kInvalidDocId;
    std::uint32_t hint_tier_on_doc = 0u;
    QString target_lead_clue;
    RadarTone radar_tone = RadarTone::Neutral;
    std::vector<core::DocId> player_trail;
    std::vector<core::DocId> optimal_path;
    std::vector<std::uint8_t> reverse_distances;

    QElapsedTimer elapsed_timer;
    qint64 final_elapsed_ms = 0;
    QTimer* tick_timer = nullptr;

    // Stacked pages (Qt parented)
    QStackedWidget* stack = nullptr;

    // Page 0: Setup card
    QLineEdit* seed_edit = nullptr;
    QToolButton* random_seed_btn = nullptr;
    QPushButton* daily_seed_btn = nullptr;
    theme::ThemedComboBox* difficulty_combo = nullptr;
    QPushButton* guided_mode_btn = nullptr;
    QPushButton* purist_mode_btn = nullptr;
    QLabel* mode_desc_label = nullptr;
    QPushButton* start_btn = nullptr;
    QLabel* setup_status_label = nullptr;

    // Page 1: Active race HUD
    QLabel* active_start_label = nullptr;
    QLabel* active_target_label = nullptr;
    QLabel* active_target_hint_label = nullptr;
    QLabel* active_target_clue_label = nullptr;
    QLabel* active_timer_label = nullptr;
    QLabel* active_clicks_par_label = nullptr;
    QLabel* active_radar_label = nullptr;
    QFrame* active_hint_frame = nullptr;
    QLabel* active_hint_label = nullptr;
    QListWidget* active_trail_list = nullptr;
    QPushButton* backtrack_btn = nullptr;
    QPushButton* hint_btn = nullptr;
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

        auto* find_shortcut = new QShortcut(QKeySequence(QKeySequence::Find), owner);
        find_shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        QObject::connect(find_shortcut, &QShortcut::activated, owner, [this]() {
            if (state == RaceState::Active) {
                emit owner->findInArticleRequested();
            }
        });

        assignFreshRandomSeed();
        updateSetupAvailability();
    }

    QWidget* buildSetupPage(QWidget* parent) {
        auto* page = new QWidget(parent);
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(10, 10, 10, 10);
        layout->setSpacing(8);

        auto* heading = new QLabel(QStringLiteral("Wikipedia Link Race"), page);
        heading->setProperty("role", QStringLiteral("heading"));
        layout->addWidget(heading);

        auto* desc = new QLabel(
            QStringLiteral("Navigate from a Start article to a Target article using only "
                           "in-article links. Share a seed to compare runs."),
            page);
        desc->setWordWrap(true);
        desc->setProperty("secondary", true);
        layout->addWidget(desc);

        layout->addSpacing(4);

        auto* seed_lbl = new QLabel(QStringLiteral("Seed"), page);
        seed_lbl->setProperty("caption", true);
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

        daily_seed_btn = new QPushButton(QStringLiteral("Daily"), page);
        daily_seed_btn->setToolTip(QStringLiteral("Use today's shared Daily Challenge seed"));

        seed_row->addWidget(seed_edit, 1);
        seed_row->addWidget(random_seed_btn);
        seed_row->addWidget(daily_seed_btn);
        layout->addLayout(seed_row);

        auto* diff_lbl = new QLabel(QStringLiteral("Difficulty / Par"), page);
        diff_lbl->setProperty("caption", true);
        layout->addWidget(diff_lbl);

        difficulty_combo = new theme::ThemedComboBox(page);
        for (std::size_t i = 0u; i < kDifficultyPresets.size(); ++i) {
            difficulty_combo->addItem(
                QString::fromUtf8(kDifficultyPresets[i].label),
                static_cast<int>(i));
        }
        difficulty_combo->setCurrentIndex(1);
        layout->addWidget(difficulty_combo);

        auto* mode_lbl = new QLabel(QStringLiteral("Play Mode"), page);
        mode_lbl->setProperty("caption", true);
        layout->addWidget(mode_lbl);

        auto* mode_frame = new QFrame(page);
        mode_frame->setProperty("segmented", true);
        auto* mode_layout = new QHBoxLayout(mode_frame);
        mode_layout->setContentsMargins(0, 0, 0, 0);
        mode_layout->setSpacing(2);

        auto* mode_group = new QButtonGroup(mode_frame);
        mode_group->setExclusive(true);

        guided_mode_btn = new QPushButton(QStringLiteral("Guided"), mode_frame);
        guided_mode_btn->setProperty("segment", true);
        guided_mode_btn->setCheckable(true);
        guided_mode_btn->setChecked(true);
        guided_mode_btn->setToolTip(
            QStringLiteral("Target lead clue, Warm/Cold proximity radar, and hints"));

        purist_mode_btn = new QPushButton(QStringLiteral("Purist"), mode_frame);
        purist_mode_btn->setProperty("segment", true);
        purist_mode_btn->setCheckable(true);
        purist_mode_btn->setToolTip(
            QStringLiteral("Classic Wikipedia Race - no radar, no lead clue, no hints"));

        mode_group->addButton(guided_mode_btn);
        mode_group->addButton(purist_mode_btn);
        mode_layout->addWidget(guided_mode_btn, 1);
        mode_layout->addWidget(purist_mode_btn, 1);
        layout->addWidget(mode_frame);

        mode_desc_label = new QLabel(page);
        mode_desc_label->setWordWrap(true);
        mode_desc_label->setProperty("muted", true);
        mode_desc_label->setFont(QFont(fonts.sans_family, 9));
        updateModeDescription();
        layout->addWidget(mode_desc_label);

        layout->addSpacing(4);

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
        rules_hdr->setProperty("caption", true);
        layout->addWidget(rules_hdr);

        auto* rules_body = new QLabel(
            QStringLiteral("1. Pick a difficulty, play mode, or shareable/daily seed.\n"
                           "2. Follow links in the reader; press Ctrl+F to scan long articles.\n"
                           "3. Use Backtrack to escape dead ends without adding extra clicks."),
            page);
        rules_body->setWordWrap(true);
        rules_body->setProperty("muted", true);
        layout->addWidget(rules_body);

        layout->addStretch(1);

        QObject::connect(random_seed_btn, &QToolButton::clicked, owner, [this]() {
            assignFreshRandomSeed();
        });
        QObject::connect(daily_seed_btn, &QPushButton::clicked, owner, [this]() {
            assignDailySeed();
        });
        QObject::connect(guided_mode_btn, &QPushButton::toggled, owner, [this](bool checked) {
            if (checked) {
                assist_mode = RaceAssistMode::Guided;
                updateModeDescription();
            }
        });
        QObject::connect(purist_mode_btn, &QPushButton::toggled, owner, [this](bool checked) {
            if (checked) {
                assist_mode = RaceAssistMode::Purist;
                updateModeDescription();
            }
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

        active_target_clue_label = new QLabel(route_card);
        active_target_clue_label->setWordWrap(true);
        active_target_clue_label->setProperty("muted", true);
        active_target_clue_label->setFont(QFont(fonts.sans_family, 9));
        active_target_clue_label->setVisible(false);

        route_layout->addWidget(from_tag, 0, 0, Qt::AlignTop);
        route_layout->addWidget(active_start_label, 0, 1);
        route_layout->addWidget(to_tag, 1, 0, Qt::AlignTop);
        route_layout->addWidget(active_target_label, 1, 1);
        route_layout->addWidget(active_target_hint_label, 2, 0, 1, 2);
        route_layout->addWidget(active_target_clue_label, 3, 0, 1, 2);
        route_layout->setColumnStretch(1, 1);
        layout->addWidget(route_card);

        auto* metrics_card = new QFrame(page);
        metrics_card->setProperty("card", true);
        auto* metrics_vbox = new QVBoxLayout(metrics_card);
        metrics_vbox->setContentsMargins(10, 8, 10, 8);
        metrics_vbox->setSpacing(4);

        auto* metrics_top = new QHBoxLayout();
        metrics_top->setContentsMargins(0, 0, 0, 0);
        metrics_top->setSpacing(8);

        const QFont mono_font(fonts.mono_family, 10);
        active_timer_label = new QLabel(QStringLiteral("00:00.0"), metrics_card);
        active_timer_label->setProperty("mono", true);
        active_timer_label->setFont(mono_font);

        active_clicks_par_label = new QLabel(QStringLiteral("Clicks: 0 / Par: 0"), metrics_card);
        active_clicks_par_label->setProperty("mono", true);
        active_clicks_par_label->setFont(mono_font);
        active_clicks_par_label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

        metrics_top->addWidget(active_timer_label);
        metrics_top->addStretch(1);
        metrics_top->addWidget(active_clicks_par_label);
        metrics_vbox->addLayout(metrics_top);

        active_radar_label = new QLabel(metrics_card);
        active_radar_label->setWordWrap(true);
        active_radar_label->setFont(QFont(fonts.sans_family, 9));
        active_radar_label->setVisible(false);
        metrics_vbox->addWidget(active_radar_label);
        layout->addWidget(metrics_card);

        active_hint_frame = new QFrame(page);
        active_hint_frame->setProperty("card", true);
        auto* hint_layout = new QVBoxLayout(active_hint_frame);
        hint_layout->setContentsMargins(10, 6, 10, 6);
        hint_layout->setSpacing(2);
        active_hint_label = new QLabel(active_hint_frame);
        active_hint_label->setWordWrap(true);
        active_hint_label->setProperty("secondary", true);
        active_hint_label->setFont(QFont(fonts.sans_family, 9));
        hint_layout->addWidget(active_hint_label);
        active_hint_frame->setVisible(false);
        layout->addWidget(active_hint_frame);

        auto* trail_hdr = new QLabel(QStringLiteral("Visited Trail"), page);
        trail_hdr->setProperty("caption", true);
        layout->addWidget(trail_hdr);

        active_trail_list = new QListWidget(page);
        active_trail_list->setAlternatingRowColors(true);
        active_trail_list->setUniformItemSizes(true);
        active_trail_list->setSelectionMode(QAbstractItemView::NoSelection);
        layout->addWidget(active_trail_list, 1);

        auto* active_actions_row = new QHBoxLayout();
        active_actions_row->setSpacing(6);

        backtrack_btn = new QPushButton(QStringLiteral("Backtrack"), page);
        backtrack_btn->setToolTip(
            QStringLiteral("Step back to previous article without adding a click"));
        backtrack_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));
        backtrack_btn->setEnabled(false);

        hint_btn = new QPushButton(QStringLiteral("Hint"), page);
        hint_btn->setToolTip(
            QStringLiteral("Reveal a stepping-stone link (marks run as Assisted)"));
        hint_btn->setIconSize(QSize(kButtonIconPx, kButtonIconPx));

        active_actions_row->addWidget(backtrack_btn, 1);
        active_actions_row->addWidget(hint_btn, 1);
        layout->addLayout(active_actions_row);

        give_up_btn = new QPushButton(QStringLiteral("Give Up"), page);
        give_up_btn->setProperty("destructive", true);
        layout->addWidget(give_up_btn);

        QObject::connect(backtrack_btn, &QPushButton::clicked, owner, [this]() {
            owner->backtrackStep();
        });
        QObject::connect(hint_btn, &QPushButton::clicked, owner, [this]() {
            owner->requestHint();
        });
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
        player_hdr->setProperty("caption", true);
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
        optimal_hdr->setProperty("caption", true);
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
        if (backtrack_btn != nullptr) {
            backtrack_btn->setIcon(theme::IconLoader::tintedIcon("arrow-left", fg, kButtonIconPx));
        }
        if (hint_btn != nullptr) {
            hint_btn->setIcon(theme::IconLoader::tintedIcon("radar", fg, kButtonIconPx));
        }
        if (difficulty_combo != nullptr) {
            difficulty_combo->setArrowColors(palette.text_secondary, palette.text_muted);
        }
        applyRadarTonePalette();
        refreshPostOutcomeIcon();
    }

    void applyRadarTonePalette() {
        if (active_radar_label == nullptr) {
            return;
        }
        QColor color = palette.text_secondary;
        if (radar_tone == RadarTone::Warm) {
            color = palette.accent;
        } else if (radar_tone == RadarTone::Cold) {
            color = palette.edge_path;
        }
        QPalette pal = active_radar_label->palette();
        pal.setColor(QPalette::WindowText, color);
        active_radar_label->setPalette(pal);
    }

    void setRadarMessage(const QString& text, RadarTone tone, bool visible) {
        radar_tone = tone;
        if (active_radar_label == nullptr) {
            return;
        }
        active_radar_label->setText(text);
        active_radar_label->setVisible(visible && !text.isEmpty());
        applyRadarTonePalette();
    }

    void updateModeDescription() {
        if (mode_desc_label == nullptr) {
            return;
        }
        if (assist_mode == RaceAssistMode::Guided) {
            mode_desc_label->setText(
                QStringLiteral("Guided: target lead clue, Warm/Cold proximity radar, and hints."));
        } else {
            mode_desc_label->setText(
                QStringLiteral("Purist: title and category only, no radar, no hints."));
        }
    }

    void assignDailySeed() {
        if (seed_edit != nullptr) {
            seed_edit->setText(QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")));
        }
    }

    [[nodiscard]] std::uint8_t distanceOf(core::DocId id) const noexcept {
        if (id < reverse_distances.size()) {
            return reverse_distances[id];
        }
        return kUnreachableDist;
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
        cfg.start_top_fraction = preset.start_top_fraction;
        cfg.target_top_fraction = preset.target_top_fraction;
        cfg.preferred_start_out_degree = preset.preferred_start_out_degree;
        cfg.preferred_target_in_degree = preset.preferred_target_in_degree;
        cfg.avoid_numeric_titles = preset.avoid_numeric_titles;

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
        backtracks = 0u;
        hints_used = 0u;
        last_hinted_doc = core::kInvalidDocId;
        hint_tier_on_doc = 0u;
        final_elapsed_ms = 0;
        player_trail.clear();
        player_trail.push_back(start_id);
        reverse_distances = core::computeReverseDistances(graph, target_id);

        target_lead_clue.clear();
        if (db != nullptr && db->isOpen()) {
            if (auto fetched = db->fetchArticle(target_id); fetched.has_value()) {
                target_lead_clue = extractLeadClueFromHtml(fetched->html_body);
            }
        }

        if (setup_status_label != nullptr) {
            setup_status_label->clear();
        }

        const std::string_view start_title = graph.title(start_id);
        const std::string_view target_title = graph.title(target_id);
        const auto& target_meta = graph.meta(target_id);

        active_start_label->setText(toQString(start_title));
        active_target_label->setText(toQString(target_title));
        active_target_hint_label->setText(
            QStringLiteral("%1 - %2 incoming links")
                .arg(toQString(core::categoryName(target_meta.primary_category_id)),
                     formatWithCommas(target_meta.in_degree)));

        const bool is_guided = (assist_mode == RaceAssistMode::Guided);
        if (active_target_clue_label != nullptr) {
            const bool show_clue = is_guided && !target_lead_clue.isEmpty();
            active_target_clue_label->setText(show_clue ? target_lead_clue : QString());
            active_target_clue_label->setVisible(show_clue);
        }

        if (active_hint_frame != nullptr) {
            active_hint_frame->setVisible(false);
        }
        if (active_hint_label != nullptr) {
            active_hint_label->clear();
        }
        if (backtrack_btn != nullptr) {
            backtrack_btn->setEnabled(false);
        }
        if (hint_btn != nullptr) {
            hint_btn->setVisible(is_guided);
            hint_btn->setEnabled(is_guided);
        }

        if (is_guided) {
            const std::uint8_t start_d = distanceOf(start_id);
            if (start_d == 1u) {
                setRadarMessage(
                    QStringLiteral("Hot - Target is 1 link away from this page!"),
                    RadarTone::Warm,
                    true);
            } else {
                setRadarMessage(
                    QStringLiteral("Radar: Ready - follow links toward Target"),
                    RadarTone::Neutral,
                    true);
            }
        } else {
            setRadarMessage(QString(), RadarTone::Neutral, false);
        }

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

        QString mode_summary = (assist_mode == RaceAssistMode::Purist)
                                   ? QStringLiteral("Purist")
                                   : QStringLiteral("Guided");
        if (hints_used > 0u) {
            mode_summary = QStringLiteral("Guided (Assisted: %1 %2)")
                               .arg(hints_used)
                               .arg(hints_used == 1u ? QStringLiteral("hint")
                                                     : QStringLiteral("hints"));
        }

        QString summary = QStringLiteral(
                              "Score:   %1\n"
                              "Clicks:  %2 / Par %3\n"
                              "Mode:    %4\n"
                              "Time:    %5\n"
                              "Seed:    %6")
                              .arg(score_str)
                              .arg(clicks)
                              .arg(par_distance)
                              .arg(mode_summary, time_str, seed_summary);
        if (backtracks > 0u) {
            summary.append(QStringLiteral("\nBacktracks: %1").arg(backtracks));
        }
        post_summary_label->setText(summary);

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

void RacePanel::setDataset(const storage::MappedGraphStore* store,
                           const storage::ArticleDatabase* db) {
    resetRace();
    impl_->store = store;
    impl_->db = db;
    impl_->updateSetupAvailability();
}

void RacePanel::applyTheme(const theme::ThemePalette& palette) {
    impl_->palette = palette;
    impl_->refreshIcons();
}

void RacePanel::setAssistMode(RaceAssistMode mode) {
    impl_->assist_mode = mode;
    if (impl_->guided_mode_btn != nullptr && impl_->purist_mode_btn != nullptr) {
        const QSignalBlocker b1(impl_->guided_mode_btn);
        const QSignalBlocker b2(impl_->purist_mode_btn);
        impl_->guided_mode_btn->setChecked(mode == RaceAssistMode::Guided);
        impl_->purist_mode_btn->setChecked(mode == RaceAssistMode::Purist);
    }
    impl_->updateModeDescription();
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

    const core::DocId prev_id =
        impl_->player_trail.empty() ? core::kInvalidDocId : impl_->player_trail.back();
    const std::uint8_t prev_dist = impl_->distanceOf(prev_id);
    const std::uint8_t cur_dist = impl_->distanceOf(doc_id);

    ++impl_->clicks;
    impl_->player_trail.push_back(doc_id);
    impl_->updateClicksParLabel();
    populateTrailWidget(impl_->active_trail_list, &graph, impl_->player_trail, false);
    if (impl_->backtrack_btn != nullptr) {
        impl_->backtrack_btn->setEnabled(impl_->player_trail.size() > 1u);
    }
    if (impl_->active_hint_frame != nullptr) {
        impl_->active_hint_frame->setVisible(false);
    }

    if (doc_id != impl_->target_id) {
        const bool is_literal_dead_end = graph.outNeighbors(doc_id).empty();
        if (impl_->assist_mode == RaceAssistMode::Guided) {
            if (is_literal_dead_end || cur_dist == kUnreachableDist) {
                impl_->setRadarMessage(
                    QStringLiteral("Dead end - no path to Target. Use Backtrack."),
                    RadarTone::Cold,
                    true);
            } else if (cur_dist == 1u) {
                impl_->setRadarMessage(
                    QStringLiteral("Hot - Target is 1 link away from this page!"),
                    RadarTone::Warm,
                    true);
            } else if (cur_dist < prev_dist) {
                impl_->setRadarMessage(
                    QStringLiteral("Warmer - moved closer to Target"),
                    RadarTone::Warm,
                    true);
            } else if (cur_dist == prev_dist) {
                impl_->setRadarMessage(
                    QStringLiteral("Steady - same distance from Target"),
                    RadarTone::Neutral,
                    true);
            } else {
                impl_->setRadarMessage(
                    QStringLiteral("Colder - moved farther from Target"),
                    RadarTone::Cold,
                    true);
            }
        } else if (is_literal_dead_end) {
            impl_->setRadarMessage(
                QStringLiteral("Dead end (0 outgoing links) - use Backtrack."),
                RadarTone::Cold,
                true);
        } else {
            impl_->setRadarMessage(QString(), RadarTone::Neutral, false);
        }
    }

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

bool RacePanel::backtrackStep() {
    if (impl_->state != RaceState::Active || impl_->store == nullptr ||
        !impl_->store->isLoaded() || impl_->player_trail.size() <= 1u) {
        return false;
    }

    const core::CsrGraph& graph = impl_->store->graph();
    impl_->player_trail.pop_back();
    ++impl_->backtracks;

    const core::DocId cur_id = impl_->player_trail.back();
    populateTrailWidget(impl_->active_trail_list, &graph, impl_->player_trail, false);
    if (impl_->backtrack_btn != nullptr) {
        impl_->backtrack_btn->setEnabled(impl_->player_trail.size() > 1u);
    }
    if (impl_->active_hint_frame != nullptr) {
        impl_->active_hint_frame->setVisible(false);
    }

    if (impl_->assist_mode == RaceAssistMode::Guided) {
        const std::uint8_t cur_d = impl_->distanceOf(cur_id);
        if (cur_d == 1u) {
            impl_->setRadarMessage(
                QStringLiteral("Hot - Target is 1 link away from this page!"),
                RadarTone::Warm,
                true);
        } else {
            impl_->setRadarMessage(
                QStringLiteral("Stepped back - choose another link"),
                RadarTone::Neutral,
                true);
        }
    } else {
        impl_->setRadarMessage(QString(), RadarTone::Neutral, false);
    }

    emit liveTrailUpdated(impl_->player_trail);
    emit openArticleRequested(static_cast<std::uint32_t>(cur_id));
    emit statusMessageRequested(
        QStringLiteral("Backtracked to %1 (no extra click added).")
            .arg(toQString(graph.title(cur_id))),
        3000);
    return true;
}

bool RacePanel::requestHint() {
    if (impl_->state != RaceState::Active || impl_->assist_mode != RaceAssistMode::Guided ||
        impl_->store == nullptr || !impl_->store->isLoaded() || impl_->player_trail.empty()) {
        return false;
    }

    const core::CsrGraph& graph = impl_->store->graph();
    const core::DocId cur_id = impl_->player_trail.back();
    const std::uint8_t cur_d = impl_->distanceOf(cur_id);

    auto showHint = [this](const QString& text) {
        if (impl_->active_hint_label != nullptr) {
            impl_->active_hint_label->setText(text);
        }
        if (impl_->active_hint_frame != nullptr) {
            impl_->active_hint_frame->setVisible(true);
        }
        emit statusMessageRequested(text, 4000);
    };

    if (cur_d == kUnreachableDist || graph.outNeighbors(cur_id).empty()) {
        showHint(QStringLiteral(
            "This article has no path to the target. Use Backtrack to step back."));
        return false;
    }

    if (cur_d == 1u) {
        ++impl_->hints_used;
        showHint(QStringLiteral(
            "Target is linked directly on this page. Use Ctrl+F to find it."));
        return true;
    }

    if (cur_id != impl_->last_hinted_doc) {
        impl_->last_hinted_doc = cur_id;
        impl_->hint_tier_on_doc = 0u;
    }

    if (impl_->hint_tier_on_doc == 0u) {
        core::DocId best_next = core::kInvalidDocId;
        std::uint8_t best_d = cur_d;
        for (const core::DocId v : graph.outNeighbors(cur_id)) {
            const std::uint8_t vd = impl_->distanceOf(v);
            if (vd >= cur_d) {
                continue;
            }
            if (best_next == core::kInvalidDocId) {
                best_next = v;
                best_d = vd;
                continue;
            }
            const auto& ma = graph.meta(v);
            const auto& mb = graph.meta(best_next);
            const bool better = (vd < best_d) ||
                                (vd == best_d && ma.in_degree > mb.in_degree) ||
                                (vd == best_d && ma.in_degree == mb.in_degree &&
                                 ma.pagerank_score > mb.pagerank_score) ||
                                (vd == best_d && ma.in_degree == mb.in_degree &&
                                 ma.pagerank_score == mb.pagerank_score && v < best_next);
            if (better) {
                best_next = v;
                best_d = vd;
            }
        }
        if (best_next != core::kInvalidDocId) {
            ++impl_->hints_used;
            ++impl_->hint_tier_on_doc;
            const auto& next_meta = graph.meta(best_next);
            showHint(QStringLiteral("Hint: Try following \"%1\" (%2) - use Ctrl+F to locate it.")
                         .arg(toQString(graph.title(best_next)),
                              toQString(core::categoryName(next_meta.primary_category_id))));
            return true;
        }
    }

    // Tier 1+: Reveal a major incoming hub that links directly to the target.
    core::DocId best_hub = core::kInvalidDocId;
    for (const core::DocId h : graph.inNeighbors(impl_->target_id)) {
        if (h == cur_id || h == impl_->start_id) {
            continue;
        }
        const auto& hm = graph.meta(h);
        if (hm.isDisambiguation() || hm.isListPage()) {
            continue;
        }
        if (best_hub == core::kInvalidDocId || hm.in_degree > graph.meta(best_hub).in_degree ||
            (hm.in_degree == graph.meta(best_hub).in_degree && h < best_hub)) {
            best_hub = h;
        }
    }
    if (best_hub == core::kInvalidDocId) {
        for (const core::DocId h : graph.inNeighbors(impl_->target_id)) {
            if (h != cur_id) {
                best_hub = h;
                break;
            }
        }
    }
    if (best_hub != core::kInvalidDocId) {
        ++impl_->hints_used;
        ++impl_->hint_tier_on_doc;
        const auto& hub_meta = graph.meta(best_hub);
        showHint(QStringLiteral("Hint: Target is linked from \"%1\" (%2).")
                     .arg(toQString(graph.title(best_hub)),
                          toQString(core::categoryName(hub_meta.primary_category_id))));
        return true;
    }

    return false;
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
    impl_->backtracks = 0u;
    impl_->hints_used = 0u;
    impl_->par_distance = 0u;
    impl_->final_elapsed_ms = 0;
    impl_->start_id = core::kInvalidDocId;
    impl_->target_id = core::kInvalidDocId;
    impl_->last_hinted_doc = core::kInvalidDocId;
    impl_->hint_tier_on_doc = 0u;
    impl_->target_lead_clue.clear();
    impl_->player_trail.clear();
    impl_->optimal_path.clear();
    impl_->reverse_distances.clear();

    if (impl_->active_target_clue_label != nullptr) {
        impl_->active_target_clue_label->clear();
        impl_->active_target_clue_label->setVisible(false);
    }
    if (impl_->active_hint_frame != nullptr) {
        impl_->active_hint_frame->setVisible(false);
    }
    if (impl_->active_hint_label != nullptr) {
        impl_->active_hint_label->clear();
    }
    impl_->setRadarMessage(QString(), RadarTone::Neutral, false);
    if (impl_->backtrack_btn != nullptr) {
        impl_->backtrack_btn->setEnabled(false);
    }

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

RaceAssistMode RacePanel::assistMode() const noexcept {
    return impl_->assist_mode;
}

std::uint32_t RacePanel::clickCount() const noexcept {
    return impl_->clicks;
}

std::uint32_t RacePanel::backtrackCount() const noexcept {
    return impl_->backtracks;
}

std::uint32_t RacePanel::hintCount() const noexcept {
    return impl_->hints_used;
}

std::uint32_t RacePanel::parDistance() const noexcept {
    return impl_->par_distance;
}

std::uint8_t RacePanel::currentDistanceToTarget() const noexcept {
    if (impl_->state != RaceState::Active || impl_->player_trail.empty()) {
        return kUnreachableDist;
    }
    return impl_->distanceOf(impl_->player_trail.back());
}

QString RacePanel::targetLeadClue() const {
    return impl_->target_lead_clue;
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
