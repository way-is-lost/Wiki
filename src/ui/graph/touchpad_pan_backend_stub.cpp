#include "ui/graph/touchpad_pan_backend.hpp"

#include <utility>

namespace wiki::ui::graph {

struct TouchpadPanBackend::Impl {};

TouchpadPanBackend::TouchpadPanBackend(
    QWidget* /*target_widget*/,
    PanCallback /*on_pan*/,
    ZoomCallback /*on_zoom*/,
    ShouldInterceptCallback /*should_intercept*/)
    : impl_(std::make_unique<Impl>()) {}

TouchpadPanBackend::~TouchpadPanBackend() = default;

void TouchpadPanBackend::ensureAttached() {}

bool TouchpadPanBackend::isGestureActive() const noexcept {
    return false;
}

}  // namespace wiki::ui::graph
