#pragma once

#include "core/types.hpp"
#include "storage/mapped_graph_store.hpp"
#include "ui/theme/theme_palette.hpp"

#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLWidget>

#include <cstdint>
#include <memory>
#include <span>

class QEvent;
class QMouseEvent;
class QWheelEvent;

namespace wiki::ui::graph {

enum class ColorMode : std::uint8_t {
    Community = 0,
    Category = 1,
    StructuralClass = 2,
    HopDistance = 3,
};

enum class NodeSizingMode : std::uint8_t {
    DegreeScaled = 0,
    Uniform = 1,
};

enum class ViewMode : std::uint8_t {
    GlobalMap = 0,
    LocalEgo = 1,
};

enum class NavigationMode : std::uint8_t {
    Auto = 0,
    TrackpadPan = 1,
    MouseWheelZoom = 2,
};

class GraphViewport : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core {
    Q_OBJECT

public:
    explicit GraphViewport(QWidget* parent = nullptr);
    ~GraphViewport() override;

    void setDataset(const storage::MappedGraphStore* store);
    void setTheme(const theme::ThemePalette& palette);
    void setColorMode(ColorMode mode);
    void setNodeSizingMode(NodeSizingMode mode);
    void setViewMode(ViewMode mode);
    void setEgoSpringEnabled(bool enabled);
    void setStructuralClassMask(std::uint8_t bitmask);
    void setCategoryFilter(int primary_category_id);
    void setHighlightSubset(std::span<const core::DocId> subset);
    void setInteractionLocked(bool locked);
    void setSelectedNode(core::DocId doc_id, bool animate_focus = true);
    void setHighlightPath(std::span<const core::DocId> optimal_path,
                          std::span<const core::DocId> player_trail = {});
    void setHopDistances(std::span<const std::uint8_t> distances);
    void setShowLabels(bool enabled);
    void setLabelFontFamily(const QString& family);
    void setGlowEnabled(bool enabled);
    void setGlowIntensity(float intensity);
    void setNodeSizeScale(float scale);
    void setDegreeContrast(float contrast);
    void setShowDetachedOrphans(bool visible);
    void setNavigationMode(NavigationMode mode);
    void setStatusOverlayText(const QString& text);
    void resetView();

    [[nodiscard]] ColorMode colorMode() const noexcept;
    [[nodiscard]] NodeSizingMode nodeSizingMode() const noexcept;
    [[nodiscard]] ViewMode viewMode() const noexcept;
    [[nodiscard]] bool egoSpringEnabled() const noexcept;
    [[nodiscard]] std::uint8_t structuralClassMask() const noexcept;
    [[nodiscard]] int categoryFilter() const noexcept;
    [[nodiscard]] bool interactionLocked() const noexcept;
    [[nodiscard]] core::DocId selectedNode() const noexcept;
    [[nodiscard]] bool showLabels() const noexcept;
    [[nodiscard]] bool glowEnabled() const noexcept;
    [[nodiscard]] float glowIntensity() const noexcept;
    [[nodiscard]] float nodeSizeScale() const noexcept;
    [[nodiscard]] float degreeContrast() const noexcept;
    [[nodiscard]] bool showDetachedOrphans() const noexcept;
    [[nodiscard]] NavigationMode navigationMode() const noexcept;

signals:
    void nodeSelected(std::uint32_t doc_id);
    void nodeHovered(std::uint32_t doc_id);

protected:
    bool event(QEvent* event) override;
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;

    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui::graph
