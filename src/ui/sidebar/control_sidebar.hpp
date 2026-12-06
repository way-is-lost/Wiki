#pragma once

#include "core/types.hpp"
#include "storage/article_database.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/graph/graph_viewport.hpp"
#include "ui/theme/font_loader.hpp"
#include "ui/theme/theme_palette.hpp"

#include <QString>
#include <QWidget>

#include <cstdint>
#include <memory>
#include <vector>

namespace wiki::ui::sidebar {

class ControlSidebar : public QWidget {
    Q_OBJECT

public:
    explicit ControlSidebar(theme::BundledFonts fonts, QWidget* parent = nullptr);
    ~ControlSidebar() override;

    void setDataset(const storage::MappedGraphStore* store,
                    const storage::ArticleDatabase* db);
    void applyTheme(const theme::ThemePalette& palette);

    void setSelectedNode(core::DocId doc_id);
    void setRawCategoryFilter(const QString& raw_category);
    void syncColorMode(graph::ColorMode mode);
    void syncNodeSizingMode(graph::NodeSizingMode mode);
    void ensureStructuralClassChecked(core::StructuralClass cls);
    void clearHops();
    void clearShortestPath();

    [[nodiscard]] std::uint8_t structuralClassMask() const noexcept;

signals:
    void articleSelected(std::uint32_t doc_id, bool animate_focus);
    void colorModeChanged(wiki::ui::graph::ColorMode mode);
    void nodeSizingModeChanged(wiki::ui::graph::NodeSizingMode mode);
    void structuralMaskChanged(std::uint8_t mask);
    void primaryCategoryFilterChanged(int category_id);
    void highlightSubsetChanged(const std::vector<wiki::core::DocId>& subset);
    void shortestPathHighlighted(const std::vector<wiki::core::DocId>& path);
    void shortestPathCleared();
    void hopDistancesComputed(const std::vector<std::uint8_t>& distances);
    void hopsCleared();
    void statusMessageRequested(const QString& message, int timeout_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui::sidebar
