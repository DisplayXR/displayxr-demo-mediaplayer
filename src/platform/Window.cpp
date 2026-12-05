// SPDX-License-Identifier: Apache-2.0
#include "Window.h"

#include "Log.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>

namespace mp {

#if !(defined(__linux__) && !defined(__ANDROID__))
namespace {
// SDL event watch — fires synchronously on the main thread as events are pumped,
// INCLUDING during the macOS modal live-resize loop. We re-render from here so the
// window keeps updating while the user drags, instead of freezing until mouse-up.
bool SDLCALL ResizeEventWatch(void* userdata, SDL_Event* e) {
    if (e->type == SDL_EVENT_WINDOW_RESIZED ||
        e->type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        e->type == SDL_EVENT_WINDOW_EXPOSED) {
        auto* cb = static_cast<std::function<void()>*>(userdata);
        if (cb && *cb) (*cb)();
    }
    return true;  // keep the event in the queue for normal handling
}
} // namespace
#endif


#if !(defined(__linux__) && !defined(__ANDROID__))
// Desktop Linux implements these in WindowLinux.cpp (displayxr-common's window).
Window::Window() = default;
Window::~Window() { Destroy(); }

bool Window::Create(const char* title, int width, int height) {
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        LOG_ERROR("SDL_Init failed: %s", SDL_GetError());
        return false;
    }

    // The runtime presents into our view via Vulkan/MoltenVK; on macOS we still
    // request a Metal-capable window so SDL gives us a CAMetalLayer-backed NSView.
    // Resizable from the start — the render path reads the live pixel size each
    // frame, so tiles + letterboxing re-fit automatically.
    // Created HIDDEN: in workspace mode the runtime hides/binds the HWND during session
    // creation, which takes a couple of seconds. A window shown up-front flashes on top of
    // the shell during that init; we show it (via Show()) only after XR setup completes.
    Uint32 flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN;
#if defined(__APPLE__)
    flags |= SDL_WINDOW_METAL;
#endif
    window_ = SDL_CreateWindow(title, width, height, flags);
    if (!window_) {
        LOG_ERROR("SDL_CreateWindow failed: %s", SDL_GetError());
        return false;
    }

#if defined(__APPLE__)
    // SDL_Metal_CreateView returns an NSView* (CAMetalLayer-backed) — exactly what
    // XR_DXR_cocoa_window_binding wants as its viewHandle.
    metalView_ = SDL_Metal_CreateView(window_);
    if (!metalView_) {
        LOG_ERROR("SDL_Metal_CreateView failed: %s", SDL_GetError());
        return false;
    }
    nativeHandle_ = metalView_;
#elif defined(_WIN32)
    SDL_PropertiesID props = SDL_GetWindowProperties(window_);
    nativeHandle_ = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!nativeHandle_) {
        LOG_ERROR("Could not get Win32 HWND from SDL window");
        return false;
    }
#else
    LOG_WARN("No native window-handle extraction for this platform");
#endif

    LOG_INFO("Window created (%dx%d), native handle=%p", width, height, nativeHandle_);
    return true;
}

void Window::PixelSize(uint32_t& width, uint32_t& height) const {
    int w = 0, h = 0;
    if (window_) SDL_GetWindowSizeInPixels(window_, &w, &h);
    width = (uint32_t)(w > 0 ? w : 0);
    height = (uint32_t)(h > 0 ? h : 0);
}

void Window::PointSize(uint32_t& width, uint32_t& height) const {
    int w = 0, h = 0;
    if (window_) SDL_GetWindowSize(window_, &w, &h);
    width = (uint32_t)(w > 0 ? w : 0);
    height = (uint32_t)(h > 0 ? h : 0);
}

float Window::DisplayScale() const {
    const float s = window_ ? SDL_GetWindowDisplayScale(window_) : 0.0f;
    return s > 0.0f ? s : 1.0f;
}

float Window::ContentScaleAt(int x, int y) {
    const SDL_Point p{x, y};
    const float s = SDL_GetDisplayContentScale(SDL_GetDisplayForPoint(&p));
    return s > 0.0f ? s : 1.0f;
}

void Window::SetSize(int width, int height) {
    if (window_) SDL_SetWindowSize(window_, width, height);
}

void Window::SetTitle(const char* title) {
    if (window_) SDL_SetWindowTitle(window_, title);
}

void Window::SetPosition(int x, int y) {
    if (window_) SDL_SetWindowPosition(window_, x, y);
}

void Window::Show() {
    if (window_) SDL_ShowWindow(window_);
}

void Window::RealizeOnPanel(int32_t, int32_t, uint32_t, uint32_t) {}   // Create() made it
void Window::SetImGuiCursor(int) {}   // the SDL ImGui backend owns the cursor here

void Window::SetOsCursorHidden(bool hidden) {
    // The caller also locks ImGui's cursor (ImGuiLayer::SetCursorLocked), or the SDL
    // backend would SDL_ShowCursor() again on the next ImGui frame.
    osCursorHidden_ = hidden;
    if (hidden) SDL_HideCursor();
    else SDL_ShowCursor();
}

void Window::MousePosition(float& x, float& y) const { SDL_GetMouseState(&x, &y); }

#endif  // !desktop Linux

void Window::SetEventHook(std::function<void(void*)> hook) {
    eventHook_ = std::move(hook);
}

void Window::SetLiveResizeCallback(std::function<void()> cb) {
    liveResizeCb_ = std::move(cb);
    // A macOS modal-resize concern; the desktop-Linux window has no SDL window.
#if !(defined(__linux__) && !defined(__ANDROID__))
    if (!eventWatchAdded_) {
        SDL_AddEventWatch(ResizeEventWatch, &liveResizeCb_);
        eventWatchAdded_ = true;
    }
#endif
}

#if !(defined(__linux__) && !defined(__ANDROID__))
bool Window::PumpEvents() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (eventHook_) eventHook_(&e);   // feed ImGui first (it may want the input)
        if (e.type == SDL_EVENT_QUIT) return false;
        if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return false;
        // Discrete pointer activity wakes the auto-hide UI. Continuous motion is handled
        // by polling in the app (jitter-immune), NOT here — a noisy sensor emits a stream
        // of tiny MOTION events that would otherwise pin the UI permanently visible.
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_WHEEL)
            mouseActivity_ = true;
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT &&
            (SDL_GetModState() & SDL_KMOD_CTRL)) {
            ctrlClick_ = true;  // #92: pin the auto-convergence subject
            ctrlClickX_ = e.button.x;
            ctrlClickY_ = e.button.y;
        }
        // VR viewer (#155): left-drag, wheel and double-click are reported; the app uses
        // them only while a VR projection is on screen and ImGui does not want the mouse.
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) {
            leftDown_ = !(SDL_GetModState() & SDL_KMOD_CTRL);
            if (leftDown_) plainClick_ = true;
            if (e.button.clicks == 2) doubleClick_ = true;
        }
        if (e.type == SDL_EVENT_MOUSE_BUTTON_UP && e.button.button == SDL_BUTTON_LEFT) leftDown_ = false;
        if (e.type == SDL_EVENT_MOUSE_MOTION && leftDown_ && (e.motion.state & SDL_BUTTON_LMASK)) {
            viewDragX_ += e.motion.xrel;
            viewDragY_ += e.motion.yrel;
        }
        if (e.type == SDL_EVENT_MOUSE_WHEEL) wheelSteps_ += e.wheel.y;
        if (e.type == SDL_EVENT_WINDOW_MOUSE_ENTER) { mouseInWindow_ = true; mouseActivity_ = true; }
        if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE) { mouseInWindow_ = false; mouseLeft_ = true; }
        // Drag and drop (#44). SDL3 delivers this on Windows, macOS and X11 through the
        // same event, so there is no per-platform handler here.
        //
        // TRAP: in SDL3 the path is `drop.data` and SDL OWNS the string — it is valid only
        // for the duration of this event, so it must be COPIED now. (SDL2 used `drop.file`
        // and required SDL_free(); most examples online are still SDL2 and would leak or
        // double-free here.)
        //
        // Readiness is deliberately NOT keyed off SDL_EVENT_DROP_COMPLETE: every event of
        // one drop is delivered inside this single SDL_PollEvent drain, so the batch is
        // already whole by the time the app drains it later in the same frame. DROP_BEGIN
        // is used only to discard a stale partial batch. SDL_EVENT_DROP_TEXT is ignored.
        if (e.type == SDL_EVENT_DROP_BEGIN) dropBatch_.clear();
        if (e.type == SDL_EVENT_DROP_FILE && e.drop.data) {
            if (!window_ || e.drop.windowID == SDL_GetWindowID(window_)) {
                dropBatch_.emplace_back(e.drop.data);
                mouseActivity_ = true;   // a drop is input: wake the auto-hide UI
            }
        }
        // Live camera (#90): forward hot-plug / permission events to the app.
        if (e.type == SDL_EVENT_CAMERA_DEVICE_ADDED || e.type == SDL_EVENT_CAMERA_DEVICE_REMOVED ||
            e.type == SDL_EVENT_CAMERA_DEVICE_APPROVED || e.type == SDL_EVENT_CAMERA_DEVICE_DENIED) {
            cameraEvents_.emplace_back((uint32_t)e.type, (uint32_t)e.cdevice.which);
            if (e.type == SDL_EVENT_CAMERA_DEVICE_REMOVED || e.type == SDL_EVENT_CAMERA_DEVICE_DENIED)
                mouseActivity_ = true;  // wake the UI so the status change is seen
        }
        if (e.type == SDL_EVENT_KEY_DOWN && !keyboardCaptured_) {
            // The 2D/3D keys first, and they swallow the key (ModeKeys.h): the physical digit
            // (scancode, not keycode: Shift changes the keycode), exactly Ctrl+Shift. A held
            // chord does not repeat.
            {
                const SDL_Scancode sc = e.key.scancode;
                const int digit = sc == SDL_SCANCODE_1 ? 1 : sc == SDL_SCANCODE_2 ? 2 : sc == SDL_SCANCODE_3 ? 3 : 0;
                const SDL_Keymod m = e.key.mod;
                const ModeKey k = ClassifyModeKey(modeChord_, digit, e.key.key == SDLK_V, (m & SDL_KMOD_CTRL) != 0,
                                                  (m & SDL_KMOD_SHIFT) != 0, (m & SDL_KMOD_ALT) != 0,
                                                  (m & SDL_KMOD_GUI) != 0);
                if (k != ModeKey::Pass) {
                    if (!e.key.repeat) modeKey_ = k;
                    continue;
                }
            }
            // Convergence nudges repeat while held; everything else is one-shot. The
            // convergence keys form the contiguous `0 - =` cluster: `=`/`-` nudge, `0` resets.
            const bool arrow = e.key.key == SDLK_LEFT || e.key.key == SDLK_RIGHT || e.key.key == SDLK_UP ||
                               e.key.key == SDLK_DOWN;
            if (arrowsPanView_ && arrow) {  // VR viewer: the arrows steer (repeat counts)
                viewNudgeX_ += e.key.key == SDLK_RIGHT ? 1 : e.key.key == SDLK_LEFT ? -1 : 0;
                viewNudgeY_ += e.key.key == SDLK_UP ? 1 : e.key.key == SDLK_DOWN ? -1 : 0;
            }
            else if (e.key.key == SDLK_EQUALS) ++convergenceSteps_;
            else if (e.key.key == SDLK_MINUS) --convergenceSteps_;
            else if (e.key.key == SDLK_RIGHTBRACKET) ++frameStepRequest_;  // ']' next frame
            else if (e.key.key == SDLK_LEFTBRACKET) --frameStepRequest_;   // '[' prev frame
            else if (e.key.key == SDLK_RIGHT || e.key.key == SDLK_LEFT) {
                // Editor arrows: a frame (Shift: a jump) on video; on a still the one-shot
                // press walks the folder instead (the app decides, it knows the content).
                const int dir = (e.key.key == SDLK_RIGHT) ? 1 : -1;
                frameStepRequest_ += dir * ((e.key.mod & SDL_KMOD_SHIFT) ? kFrameJump : 1);
                if (!e.key.repeat) arrowPress_ = dir;
            }
            else if (!e.key.repeat) {
                if (e.key.key == SDLK_ESCAPE) {
                    if (escapeBacksOut_) escapeRequested_ = true;
                    // An Esc read in the same batch as an open request (Ctrl+O, Ctrl+,, F1) lands
                    // before the app has opened that surface and taken the keyboard. It is the
                    // surface's Esc, handed over after the open, never a quit (#276).
                    else if (OpenRequestPending()) escapeRequested_ = true;
                    else if (escapeQuits_) return false;
                    else if (fullscreen_) ToggleFullscreen();
                }
                if (e.key.key == SDLK_TAB && (e.key.mod & SDL_KMOD_SHIFT)) toggleHudRequested_ = true;
                if (e.key.key == SDLK_0) resetConvergenceRequested_ = true;
                if (e.key.key == SDLK_BACKSPACE) autoConvergeRequested_ = true;
                if (e.key.key == SDLK_X) swapEyesRequested_ = true;
                if (e.key.key == SDLK_SPACE) togglePauseRequested_ = true;
                if (e.key.key == SDLK_UP || e.key.key == SDLK_PAGEUP) prevMediaRequested_ = true;
                if (e.key.key == SDLK_DOWN || e.key.key == SDLK_PAGEDOWN) nextMediaRequested_ = true;
                if (e.key.key == SDLK_R) recenterRequested_ = true;          // VR re-centre (#155)
                if (e.key.key == SDLK_P) cycleProjectionRequested_ = true;   // VR projection (#155)
                if (e.key.key == SDLK_S) toggleSlideshowRequested_ = true;
                if (e.key.key == SDLK_M) toggleMuteRequested_ = true;
                if (e.key.key == SDLK_L) {
                    if (e.key.mod & SDL_KMOD_SHIFT) convertRequested_ = true;  // Convert to 3D
                    else cycleLayoutRequested_ = true;  // stereo layout override
                }
                if (e.key.key == SDLK_C && !(e.key.mod & SDL_KMOD_CTRL))
                    toggleCameraRequested_ = true;  // live camera on/off (#90)
                if (e.key.key == SDLK_I) captureRequested_ = true;  // snapshot the atlas
                if (e.key.key == SDLK_A && !(e.key.mod & SDL_KMOD_CTRL)) {  // auto-conv (#92)
                    if (e.key.mod & SDL_KMOD_SHIFT) cycleAutoConvPolicyRequested_ = true;
                    else toggleAutoConvRequested_ = true;
                }
                if (e.key.key == SDLK_O && (e.key.mod & SDL_KMOD_CTRL)) {
                    if (e.key.mod & SDL_KMOD_SHIFT) openFolderRequested_ = true;  // Ctrl+Shift+O — open folder (#252)
                    else openFileRequested_ = true;                               // Ctrl+O — open
                }
                if (e.key.key == SDLK_U && (e.key.mod & SDL_KMOD_CTRL)) openUrlRequested_ = true;  // Ctrl+U — stream URL (#93)
#if defined(__APPLE__)
                if (e.key.key == SDLK_COMMA && (e.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)))  // Cmd+, is the Mac's
#else
                if (e.key.key == SDLK_COMMA && (e.key.mod & SDL_KMOD_CTRL))
#endif
                    openSettingsRequested_ = true;  // the Settings window (#265)
                if (e.key.key == SDLK_F || e.key.key == SDLK_F11) ToggleFullscreen();
                // '?' is Shift+/ on most layouts; SDL reports the unshifted key, so take both.
                if (e.key.key == SDLK_F1 || e.key.key == SDLK_SLASH || e.key.key == SDLK_QUESTION)
                    helpRequested_ = true;
            }
        }
    }
    return true;
}

void Window::ToggleFullscreen() {
    fullscreen_ = !fullscreen_;
    if (window_) SDL_SetWindowFullscreen(window_, fullscreen_);
    LOG_INFO("Fullscreen %s", fullscreen_ ? "on" : "off");
}
#endif  // !desktop Linux

ModeKey Window::TakeModeKey() {
    const ModeKey k = modeKey_;
    modeKey_ = ModeKey::Pass;
    return k;
}

bool Window::TakeToggleHudRequest() {
    bool v = toggleHudRequested_;
    toggleHudRequested_ = false;
    return v;
}

int Window::TakeConvergenceSteps() {
    int v = convergenceSteps_;
    convergenceSteps_ = 0;
    return v;
}

bool Window::TakeResetConvergence() {
    bool v = resetConvergenceRequested_;
    resetConvergenceRequested_ = false;
    return v;
}

bool Window::TakeAutoConvergeRequest() {
    bool v = autoConvergeRequested_;
    autoConvergeRequested_ = false;
    return v;
}

int Window::TakeFrameStep() {
    int v = frameStepRequest_;
    frameStepRequest_ = 0;
    return v;
}

int Window::TakeArrowPress() {
    int v = arrowPress_;
    arrowPress_ = 0;
    return v;
}

bool Window::TakeSwapEyesRequest() {
    bool v = swapEyesRequested_;
    swapEyesRequested_ = false;
    return v;
}

bool Window::TakeCaptureRequest() {
    bool v = captureRequested_;
    captureRequested_ = false;
    return v;
}

bool Window::TakeTogglePauseRequest() {
    bool v = togglePauseRequested_;
    togglePauseRequested_ = false;
    return v;
}

bool Window::TakeOpenFileRequest() {
    bool v = openFileRequested_;
    openFileRequested_ = false;
    return v;
}

bool Window::TakeOpenSettingsRequest() {
    bool v = openSettingsRequested_;
    openSettingsRequested_ = false;
    return v;
}

bool Window::TakeOpenFolderRequest() {
    bool v = openFolderRequested_;
    openFolderRequested_ = false;
    return v;
}

bool Window::TakeCycleLayoutRequest() {
    bool v = cycleLayoutRequested_;
    cycleLayoutRequested_ = false;
    return v;
}

bool Window::TakeConvertRequest() {
    bool v = convertRequested_;
    convertRequested_ = false;
    return v;
}

bool Window::TakeToggleCameraRequest() {
    bool v = toggleCameraRequested_;
    toggleCameraRequested_ = false;
    return v;
}

bool Window::TakeToggleAutoConvRequest() {
    bool v = toggleAutoConvRequested_;
    toggleAutoConvRequested_ = false;
    return v;
}

bool Window::TakeCycleAutoConvPolicyRequest() {
    bool v = cycleAutoConvPolicyRequested_;
    cycleAutoConvPolicyRequested_ = false;
    return v;
}

bool Window::TakeCtrlClick(float& x, float& y) {
    if (!ctrlClick_) return false;
    ctrlClick_ = false;
    x = ctrlClickX_;
    y = ctrlClickY_;
    return true;
}


bool Window::TakeOpenUrlRequest() {
    bool v = openUrlRequested_;
    openUrlRequested_ = false;
    return v;
}

bool Window::TakeViewNudge(int& dx, int& dy) {
    dx = viewNudgeX_;
    dy = viewNudgeY_;
    viewNudgeX_ = viewNudgeY_ = 0;
    return dx != 0 || dy != 0;
}

bool Window::TakeViewDrag(float& dx, float& dy) {
    dx = viewDragX_;
    dy = viewDragY_;
    viewDragX_ = viewDragY_ = 0.0f;
    return dx != 0.0f || dy != 0.0f;
}

float Window::TakeWheelSteps() {
    const float v = wheelSteps_;
    wheelSteps_ = 0.0f;
    return v;
}

bool Window::TakeDoubleClick() {
    const bool v = doubleClick_;
    doubleClick_ = false;
    return v;
}

bool Window::TakeRecenterRequest() {
    const bool v = recenterRequested_;
    recenterRequested_ = false;
    return v;
}

bool Window::TakeCycleProjectionRequest() {
    const bool v = cycleProjectionRequested_;
    cycleProjectionRequested_ = false;
    return v;
}

bool Window::TakeHelpRequest() {
    const bool v = helpRequested_;
    helpRequested_ = false;
    return v;
}

bool Window::TakeCameraEvents(std::vector<std::pair<uint32_t, uint32_t>>& out) {
    if (cameraEvents_.empty()) return false;
    out.swap(cameraEvents_);
    cameraEvents_.clear();
    return true;
}

bool Window::TakeDroppedPaths(std::vector<std::string>& out) {
    if (dropBatch_.empty()) return false;
    out = std::move(dropBatch_);
    dropBatch_.clear();   // `moved-from` is unspecified, not guaranteed empty
    return true;
}

bool Window::TakePrevMediaRequest() {
    bool v = prevMediaRequested_;
    prevMediaRequested_ = false;
    return v;
}

bool Window::TakeNextMediaRequest() {
    bool v = nextMediaRequested_;
    nextMediaRequested_ = false;
    return v;
}

bool Window::TakeEscapeRequest() {
    bool v = escapeRequested_;
    escapeRequested_ = false;
    return v;
}

bool Window::TakeToggleSlideshowRequest() {
    bool v = toggleSlideshowRequested_;
    toggleSlideshowRequested_ = false;
    return v;
}

bool Window::TakeToggleMuteRequest() {
    bool v = toggleMuteRequested_;
    toggleMuteRequested_ = false;
    return v;
}

bool Window::TakeMouseActivity() {
    bool v = mouseActivity_;
    mouseActivity_ = false;
    return v;
}

bool Window::TakePlainClick() {
    bool v = plainClick_;
    plainClick_ = false;
    return v;
}

bool Window::TakeMouseLeft() {
    bool v = mouseLeft_;
    mouseLeft_ = false;
    return v;
}

#if !(defined(__linux__) && !defined(__ANDROID__))
void Window::Destroy() {
    if (eventWatchAdded_) {
        SDL_RemoveEventWatch(ResizeEventWatch, &liveResizeCb_);
        eventWatchAdded_ = false;
    }
#if defined(__APPLE__)
    if (metalView_) {
        SDL_Metal_DestroyView((SDL_MetalView)metalView_);
        metalView_ = nullptr;
    }
#endif
    nativeHandle_ = nullptr;
    if (window_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
    SDL_Quit();
}
#endif  // !desktop Linux

} // namespace mp
