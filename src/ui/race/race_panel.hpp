#pragma once

#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <QString>
#include <QWidget>

#include <cstdint>
#include <memory>
#include <vector>

namespace wiki::ui::race {

enum class RaceState : std::uint8_t {
    Idle = 0,
    Active = 1,
    Won = 2,
    GaveUp = 3,
};

enum class RaceAssistMode : std::uint8_t {
    Guided = 0,
    Purist = 1,
};

class RacePanel : public QWidget {
    Q_OBJECT

public:
    explicit RacePanel(theme::BundledFonts fonts, QWidget* parent = nullptr);
    ~RacePanel() override;

    void setDataset(const storage::MappedGraphStore* store,
                    const storage::ArticleDatabase* db = nullptr);
    void applyTheme(const theme::ThemePalette& palette);
    void setAssistMode(RaceAssistMode mode);

    void recordPlayerNavigation(core::DocId doc_id);
    bool startRaceWithSeed(std::uint64_t seed);
    bool backtrackStep();
    bool requestHint();
    void giveUpRace();
    void resetRace();

    [[nodiscard]] RaceState state() const noexcept;
    [[nodiscard]] RaceAssistMode assistMode() const noexcept;
    [[nodiscard]] std::uint32_t clickCount() const noexcept;
    [[nodiscard]] std::uint32_t backtrackCount() const noexcept;
    [[nodiscard]] std::uint32_t hintCount() const noexcept;
    [[nodiscard]] std::uint32_t parDistance() const noexcept;
    [[nodiscard]] std::uint8_t currentDistanceToTarget() const noexcept;
    [[nodiscard]] QString targetLeadClue() const;
    [[nodiscard]] core::DocId startNode() const noexcept;
    [[nodiscard]] core::DocId targetNode() const noexcept;
    [[nodiscard]] const std::vector<core::DocId>& playerTrail() const noexcept;
    [[nodiscard]] const std::vector<core::DocId>& optimalPath() const noexcept;

signals:
    void raceActiveChanged(bool active);
    void openArticleRequested(std::uint32_t doc_id);
    void findInArticleRequested();
    void liveTrailUpdated(const std::vector<wiki::core::DocId>& player_trail);
    void revealTrailsRequested(const std::vector<wiki::core::DocId>& optimal_path,
                               const std::vector<wiki::core::DocId>& player_trail);
    void clearTrailsRequested();
    void statusMessageRequested(const QString& message, int timeout_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui::race
