#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <initguid.h>
#include <directmanipulation.h>

#include "ui/graph/touchpad_pan_backend.hpp"

#include <QAbstractNativeEventFilter>
#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QCursor>
#include <QPoint>
#include <QPointF>
#include <QTimer>
#include <QWidget>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <utility>

namespace wiki::ui::graph {

namespace {

constexpr UINT kDmPointerHitTest = 0x0250u;
constexpr DWORD kPtTouchpad = 5u;

constexpr LONG kViewportSizePx = 1000;
constexpr LONG kContentSizePx = 100000;
constexpr float kCenterLeftPx = 49500.0f;
constexpr float kCenterTopPx = 49500.0f;
constexpr float kCenterRightPx = 50500.0f;
constexpr float kCenterBottomPx = 50500.0f;

using GetPointerTypeFn = BOOL(WINAPI*)(UINT32, DWORD*);

[[nodiscard]] GetPointerTypeFn resolveGetPointerType() noexcept {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32 == nullptr) {
        return nullptr;
    }
    const FARPROC proc = GetProcAddress(user32, "GetPointerType");
    GetPointerTypeFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(proc));
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
}

template <typename T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    ~ComPtr() noexcept { reset(); }

    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void reset(T* p = nullptr) noexcept {
        if (ptr_ != nullptr) {
            ptr_->Release();
        }
        ptr_ = p;
    }

    [[nodiscard]] T* get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

    [[nodiscard]] T** put() noexcept {
        reset();
        return &ptr_;
    }

    [[nodiscard]] void** putVoid() noexcept {
        reset();
        return reinterpret_cast<void**>(&ptr_);
    }

private:
    T* ptr_ = nullptr;
};

}  // namespace

struct TouchpadPanBackend::Impl final : public QAbstractNativeEventFilter {
    class ViewportEventHandler final : public IDirectManipulationViewportEventHandler {
    public:
        explicit ViewportEventHandler(Impl* owner) noexcept : owner_(owner) {}

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
            if (ppv == nullptr) {
                return E_POINTER;
            }
            if (IsEqualIID(riid, IID_IUnknown) ||
                IsEqualIID(riid, IID_IDirectManipulationViewportEventHandler)) {
                *ppv = static_cast<IDirectManipulationViewportEventHandler*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        ULONG STDMETHODCALLTYPE AddRef() override {
            return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }

        ULONG STDMETHODCALLTYPE Release() override {
            const ULONG next = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (next == 0u) {
                delete this;
            }
            return next;
        }

        HRESULT STDMETHODCALLTYPE OnViewportStatusChanged(
            IDirectManipulationViewport* /*viewport*/,
            DIRECTMANIPULATION_STATUS current,
            DIRECTMANIPULATION_STATUS previous) override {
            if (owner_ != nullptr) {
                owner_->handleViewportStatusChanged(current, previous);
            }
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnViewportUpdated(
            IDirectManipulationViewport* /*viewport*/) override {
            return S_OK;
        }

        HRESULT STDMETHODCALLTYPE OnContentUpdated(
            IDirectManipulationViewport* /*viewport*/,
            IDirectManipulationContent* content) override {
            if (owner_ != nullptr && content != nullptr) {
                owner_->handleContentUpdated(content);
            }
            return S_OK;
        }

        void detachOwner() noexcept { owner_ = nullptr; }

    private:
        std::atomic<ULONG> ref_count_{1u};
        Impl* owner_ = nullptr;
    };

    QWidget* target_widget = nullptr;
    PanCallback on_pan;
    ZoomCallback on_zoom;
    ShouldInterceptCallback should_intercept;

    GetPointerTypeFn get_pointer_type = nullptr;
    bool com_initialized_by_us = false;
    bool filter_installed = false;

    HWND hwnd = nullptr;
    ComPtr<IDirectManipulationManager> manager;
    ComPtr<IDirectManipulationUpdateManager> update_manager;
    ComPtr<IDirectManipulationViewport> viewport;
    ComPtr<IDirectManipulationContent> content;
    ComPtr<ViewportEventHandler> event_handler;
    DWORD handler_cookie = 0u;

    QTimer poll_timer;
    bool gesture_active = false;
    bool has_last_transform = false;
    bool suppress_next_transform = false;
    float last_scale = 1.0f;
    float last_tx = 0.0f;
    float last_ty = 0.0f;

    Impl(QWidget* widget, PanCallback pan_cb, ZoomCallback zoom_cb, ShouldInterceptCallback intercept_cb)
        : target_widget(widget),
          on_pan(std::move(pan_cb)),
          on_zoom(std::move(zoom_cb)),
          should_intercept(std::move(intercept_cb)),
          get_pointer_type(resolveGetPointerType()) {
        poll_timer.setInterval(16);
        QObject::connect(&poll_timer, &QTimer::timeout, [this]() {
            if (update_manager) {
                update_manager->Update(nullptr);
            }
        });
    }

    ~Impl() override {
        detach();
        if (com_initialized_by_us) {
            CoUninitialize();
            com_initialized_by_us = false;
        }
    }

    void detach() noexcept {
        poll_timer.stop();
        gesture_active = false;
        has_last_transform = false;
        suppress_next_transform = false;

        if (filter_installed) {
            if (auto* app = QCoreApplication::instance(); app != nullptr) {
                app->removeNativeEventFilter(this);
            }
            filter_installed = false;
        }

        if (event_handler) {
            event_handler->detachOwner();
        }
        if (viewport) {
            if (handler_cookie != 0u) {
                viewport->RemoveEventHandler(handler_cookie);
                handler_cookie = 0u;
            }
            viewport->Abandon();
        }
        if (manager && hwnd != nullptr) {
            manager->Deactivate(hwnd);
        }

        content.reset();
        viewport.reset();
        update_manager.reset();
        manager.reset();
        event_handler.reset();
        hwnd = nullptr;
    }

    void resetContentToCenter() noexcept {
        if (!viewport) {
            return;
        }
        suppress_next_transform = true;
        has_last_transform = false;
        viewport->ZoomToRect(kCenterLeftPx, kCenterTopPx, kCenterRightPx, kCenterBottomPx, FALSE);
        if (update_manager) {
            update_manager->Update(nullptr);
        }
        if (content) {
            float xform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
            if (SUCCEEDED(content->GetContentTransform(xform, 6u))) {
                last_scale = xform[0];
                last_tx = xform[4];
                last_ty = xform[5];
                has_last_transform = true;
                suppress_next_transform = false;
            }
        }
    }

    void ensureAttached() {
        if (target_widget == nullptr || get_pointer_type == nullptr) {
            return;
        }
        QWidget* top_window = target_widget->window();
        if (top_window == nullptr) {
            return;
        }
        const WId wid = top_window->winId();
        if (wid == 0) {
            return;
        }
        HWND current_hwnd = reinterpret_cast<HWND>(wid);
        if (current_hwnd == hwnd && viewport) {
            return;
        }

        detach();

        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (com_hr == S_OK) {
            com_initialized_by_us = true;
        } else if (com_hr != S_FALSE && com_hr != RPC_E_CHANGED_MODE) {
            return;
        }

        if (FAILED(CoCreateInstance(
                CLSID_DirectManipulationManager,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_IDirectManipulationManager,
                manager.putVoid()))) {
            detach();
            return;
        }

        if (FAILED(manager->GetUpdateManager(
                IID_IDirectManipulationUpdateManager, update_manager.putVoid()))) {
            detach();
            return;
        }

        if (FAILED(manager->CreateViewport(
                nullptr, current_hwnd, IID_IDirectManipulationViewport, viewport.putVoid()))) {
            detach();
            return;
        }

        // Explicitly omit RAILS_X and RAILS_Y so Windows Precision Touchpad
        // delivers unconstrained simultaneous 2D diagonal panning from pixel 1.
        const DIRECTMANIPULATION_CONFIGURATION config =
            DIRECTMANIPULATION_CONFIGURATION_INTERACTION |
            DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_X |
            DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_Y |
            DIRECTMANIPULATION_CONFIGURATION_TRANSLATION_INERTIA |
            DIRECTMANIPULATION_CONFIGURATION_SCALING;

        if (FAILED(viewport->ActivateConfiguration(config))) {
            detach();
            return;
        }

        if (FAILED(viewport->SetViewportOptions(
                DIRECTMANIPULATION_VIEWPORT_OPTIONS_MANUALUPDATE))) {
            detach();
            return;
        }

        event_handler.reset(new ViewportEventHandler(this));
        if (FAILED(viewport->AddEventHandler(current_hwnd, event_handler.get(), &handler_cookie))) {
            detach();
            return;
        }

        const RECT vp_rect{0, 0, kViewportSizePx, kViewportSizePx};
        if (FAILED(viewport->SetViewportRect(&vp_rect))) {
            detach();
            return;
        }

        if (FAILED(viewport->GetPrimaryContent(
                IID_IDirectManipulationContent, content.putVoid()))) {
            detach();
            return;
        }

        const RECT content_rect{0, 0, kContentSizePx, kContentSizePx};
        if (FAILED(content->SetContentRect(&content_rect))) {
            detach();
            return;
        }

        ComPtr<IDirectManipulationPrimaryContent> primary_content;
        if (SUCCEEDED(content->QueryInterface(
                IID_IDirectManipulationPrimaryContent, primary_content.putVoid()))) {
            primary_content->SetZoomBoundaries(0.1f, 10.0f);
        }

        if (FAILED(manager->Activate(current_hwnd))) {
            detach();
            return;
        }

        if (FAILED(viewport->Enable())) {
            detach();
            return;
        }

        hwnd = current_hwnd;
        resetContentToCenter();
        update_manager->Update(nullptr);

        if (auto* app = QCoreApplication::instance(); app != nullptr) {
            app->installNativeEventFilter(this);
            filter_installed = true;
        }
    }

    void handleViewportStatusChanged(
        DIRECTMANIPULATION_STATUS current, DIRECTMANIPULATION_STATUS previous) {
        if (current == DIRECTMANIPULATION_RUNNING || current == DIRECTMANIPULATION_INERTIA) {
            gesture_active = true;
            if (!poll_timer.isActive()) {
                poll_timer.start();
            }
            return;
        }

        if (current == DIRECTMANIPULATION_READY) {
            gesture_active = false;
            poll_timer.stop();
            if (previous == DIRECTMANIPULATION_RUNNING || previous == DIRECTMANIPULATION_INERTIA) {
                resetContentToCenter();
            }
        }
    }

    void handleContentUpdated(IDirectManipulationContent* updated_content) {
        if (target_widget == nullptr) {
            return;
        }
        float xform[6] = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
        if (FAILED(updated_content->GetContentTransform(xform, 6u))) {
            return;
        }

        const float scale = xform[0];
        const float tx = xform[4];
        const float ty = xform[5];
        if (!std::isfinite(scale) || !std::isfinite(tx) || !std::isfinite(ty)) {
            return;
        }

        if (suppress_next_transform || !has_last_transform) {
            last_scale = scale;
            last_tx = tx;
            last_ty = ty;
            has_last_transform = true;
            suppress_next_transform = false;
            return;
        }

        const float dx_phys = tx - last_tx;
        const float dy_phys = ty - last_ty;
        const float scale_ratio = (last_scale > 1e-5f) ? (scale / last_scale) : 1.0f;

        last_scale = scale;
        last_tx = tx;
        last_ty = ty;

        if (std::abs(scale_ratio - 1.0f) > 1e-4f) {
            if (on_zoom) {
                const QPoint local_pt = target_widget->mapFromGlobal(QCursor::pos());
                on_zoom(QPointF(local_pt), std::clamp(scale_ratio, 0.50f, 2.00f));
            }
            return;
        }

        const float dpr = std::max(static_cast<float>(target_widget->devicePixelRatioF()), 1.0f);
        const float dx_dip = dx_phys / dpr;
        const float dy_dip = dy_phys / dpr;
        if ((std::abs(dx_dip) > 1e-4f || std::abs(dy_dip) > 1e-4f) && on_pan) {
            on_pan(dx_dip, dy_dip);
        }
    }

    bool nativeEventFilter(
        const QByteArray& event_type, void* message, qintptr* /*result*/) override {
        if (message == nullptr || !viewport || !update_manager || target_widget == nullptr) {
            return false;
        }
        if (event_type != "windows_generic_MSG" && event_type != "windows_dispatcher_MSG") {
            return false;
        }

        const auto* msg = static_cast<const MSG*>(message);
        if (msg->message != kDmPointerHitTest || msg->hwnd != hwnd) {
            return false;
        }

        if (should_intercept && !should_intercept()) {
            return false;
        }
        if (!target_widget->isVisible()) {
            return false;
        }

        const QPoint global_pos = QCursor::pos();
        QWidget* under_cursor = QApplication::widgetAt(global_pos);
        if (under_cursor != target_widget &&
            (under_cursor == nullptr || !target_widget->isAncestorOf(under_cursor))) {
            return false;
        }

        const UINT32 pointer_id = static_cast<UINT32>(msg->wParam & 0xFFFFu);
        DWORD pointer_type = 0u;
        if (!get_pointer_type(pointer_id, &pointer_type) || pointer_type != kPtTouchpad) {
            return false;
        }

        if (SUCCEEDED(viewport->SetContact(pointer_id))) {
            gesture_active = true;
            if (!poll_timer.isActive()) {
                poll_timer.start();
            }
            update_manager->Update(nullptr);
        }
        return false;
    }
};

TouchpadPanBackend::TouchpadPanBackend(
    QWidget* target_widget,
    PanCallback on_pan,
    ZoomCallback on_zoom,
    ShouldInterceptCallback should_intercept)
    : impl_(std::make_unique<Impl>(
          target_widget, std::move(on_pan), std::move(on_zoom), std::move(should_intercept))) {}

TouchpadPanBackend::~TouchpadPanBackend() = default;

void TouchpadPanBackend::ensureAttached() {
    if (impl_ != nullptr) {
        impl_->ensureAttached();
    }
}

bool TouchpadPanBackend::isGestureActive() const noexcept {
    return impl_ != nullptr && impl_->gesture_active;
}

}  // namespace wiki::ui::graph
