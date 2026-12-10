#pragma once

#include <QPointF>

#include <functional>
#include <memory>

class QWidget;

namespace wiki::ui::graph {

// Isolated platform touchpad pan/pinch backend.
// On Windows, binds Direct Manipulation (IDirectManipulationViewport) with
// X/Y scroll rails disabled so two-finger diagonal panning works from the
// very start of a gesture without OS axis-locking. On other platforms, this
// is a lightweight no-op because Qt delivers native 2D touchpad events.
class TouchpadPanBackend {
public:
    using PanCallback = std::function<void(float dx_dip, float dy_dip)>;
    using ZoomCallback = std::function<void(const QPointF& local_pos, float scale_factor)>;
    using ShouldInterceptCallback = std::function<bool()>;

    TouchpadPanBackend(
        QWidget* target_widget,
        PanCallback on_pan,
        ZoomCallback on_zoom,
        ShouldInterceptCallback should_intercept);
    ~TouchpadPanBackend();

    TouchpadPanBackend(const TouchpadPanBackend&) = delete;
    TouchpadPanBackend& operator=(const TouchpadPanBackend&) = delete;
    TouchpadPanBackend(TouchpadPanBackend&&) = delete;
    TouchpadPanBackend& operator=(TouchpadPanBackend&&) = delete;

    // Ensures the backend is attached to the target widget's native window.
    // Safe to call repeatedly (e.g. on showEvent / resizeEvent).
    void ensureAttached();

    // True while a Direct Manipulation touchpad gesture (or its inertia) is active.
    [[nodiscard]] bool isGestureActive() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wiki::ui::graph
