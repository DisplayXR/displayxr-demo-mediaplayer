// SPDX-License-Identifier: Apache-2.0
//
// Window — the app window + native-handle extraction. The DisplayXR runtime
// renders into a handle the app owns (the `_handle` app class), so we must hand
// it the platform-native view/window:
//   macOS  -> NSView* (CAMetalLayer-backed) via SDL_Metal_CreateView
//   Windows-> HWND via SDL window properties
//   Linux  -> &LinuxHandles: displayxr-common's DxrLinuxWindow — THE desktop-
//             Linux window every DisplayXR demo uses (X11 or native Wayland,
//             picked by its capability probe). It owns the window chrome
//             (the client-side title bar on GNOME Wayland, the X11 header bar),
//             the phase-snapped drags (title bar, right-drag anywhere), F11 to
//             the panel and the Wayland geometry feed. SDL still provides audio,
//             camera and the file dialog on Linux, but no window.
// macOS / Windows: one SDL codebase; only the handle extraction is per-platform.
// Desktop Linux: src/platform/WindowLinux.cpp.
#pragma once

#include "platform/ModeKeys.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct SDL_Window;
#if defined(__linux__) && !defined(__ANDROID__)
class DxrLinuxWindow;   // displayxr-common (dxr_linux_window.h)
#endif

namespace mp {

class Window {
public:
#if defined(__linux__) && !defined(__ANDROID__)
    // What NativeHandle() points at on desktop Linux. `wayland` is known from
    // Create() (the capability probe's verdict — it picks the binding extension
    // before the instance exists); `win` exists from RealizeOnPanel() on, which
    // XrSession runs after the system-properties query and before
    // xrCreateSession — the window helper's ordering contract.
    struct LinuxHandles {
        bool wayland = false;           // true: XR_DXR_wayland_surface_binding; false: xlib
        DxrLinuxWindow* win = nullptr;  // null until RealizeOnPanel(), or with no platform
    };
    //! --platform=x11|wayland|auto from the command line (default auto). Read
    //! by Create(); 0 = auto, 1 = x11, 2 = wayland.
    static void SetLinuxPlatformRequest(int request);
#endif

    // Create the native window now that the 3D panel is known (desktop Linux;
    // a no-op elsewhere, where Create() already made it). (left, top) is the
    // panel's top-left in virtual-desktop px, (panelW, panelH) its size (0 =
    // unknown). The window opens where SetPosition() last asked, if it did.
    void RealizeOnPanel(int32_t left, int32_t top, uint32_t panelW, uint32_t panelH);

    // Pointer position in window points (the PointSize() space).
    void MousePosition(float& x, float& y) const;

    // The pointer shape ImGui wants (an ImGuiMouseCursor value; -1 = none).
    // Desktop Linux only — the SDL ImGui backend sets cursors itself elsewhere.
    void SetImGuiCursor(int imguiCursor);

    // Hide / show the OS pointer over the window. The runtime-drawn depth cursor
    // (XR_DXR_cursor_depth) replaces it while it draws; called on transitions only.
    void SetOsCursorHidden(bool hidden);

    Window();   // out of line: a member of incomplete type (desktop Linux)
    ~Window();

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    bool Create(const char* title, int width, int height);
    void Destroy();

    // NSView* (macOS), HWND (Windows), or &X11Handles (desktop Linux), to pass
    // into the OpenXR window binding.
    void* NativeHandle() const { return nativeHandle_; }
    // The SDL_Window itself (for the ImGui SDL3 backend).
    SDL_Window* SdlWindow() const { return window_; }

    // Backing-store size in pixels (Retina-aware). This is the runtime's canvas.
    void PixelSize(uint32_t& width, uint32_t& height) const;
    // Logical (point) size — the space SDL/ImGui mouse coordinates live in.
    void PointSize(uint32_t& width, uint32_t& height) const;
    // The OS display scale of the window's monitor (1.0 at 100%, 2.0 on Retina): the
    // desktop UI scale (ui/UiScale.h).
    float DisplayScale() const;
    // The factor a size meant for 100% scaling needs on the display under (x, y) (SDL
    // global desktop coordinates): its scaling on Windows, 1.0 on macOS, whose window
    // sizes are already in points.
    static float ContentScaleAt(int x, int y);
    void SetSize(int width, int height);

    void SetTitle(const char* title);

    // Move the window to (x, y) in SDL global desktop coordinates — top-down
    // virtual-desktop pixels on every platform (Windows virtual screen, X11 root,
    // and macOS SDL global coordinates alike), matching the convention of
    // XrDisplayDesktopPositionDXR directly. No per-platform flip needed.
    void SetPosition(int x, int y);

    // Make the window visible. Deferred until after XR setup so the window doesn't flash on
    // top of the workspace shell while the runtime is still binding/hiding the HWND.
    void Show();

    // Forward every SDL event to a sink (the ImGui backend) before our own handling.
    // The argument is an `SDL_Event*` (void to keep SDL out of this header).
    void SetEventHook(std::function<void(void*)> hook);

    void ToggleFullscreen();      // `F` key, and the ImGui button
    bool IsFullscreen() const { return fullscreen_; }
    // Escape quits (default, the base player) or only leaves full screen (Media Player Pro,
    // where a stray Escape must never end a live monitoring session).
    void SetEscapeQuits(bool q) { escapeQuits_ = q; }
    // Escape backs out instead (#252: a slideshow started from the media browser goes back
    // to it): it neither quits nor leaves full screen, and TakeEscapeRequest() reports it.
    void SetEscapeBacksOut(bool b) { escapeBacksOut_ = b; }
    bool TakeEscapeRequest();

    // Pump SDL events; returns false when the user asked to quit (close / Esc).
    bool PumpEvents();

    // The last 2D/3D key since the previous call (platform/ModeKeys.h: Ctrl+Shift+3 / 2 / 1,
    // or this release's bare-V hint); None if none. Clears the latch on read.
    ModeKey TakeModeKey();
    // The 2D/3D chord in effect (the runtime's setting once XR_DXR_display_info carries it).
    void SetModeChord(const ModeChord& c) { modeChord_ = c; }
    const ModeChord& GetModeChord() const { return modeChord_; }
    // True once per SHIFT+TAB (toggle HUD). Clears the latch on read.
    bool TakeToggleHudRequest();

    // --- M4 transport / stereo controls (keyboard; ImGui adds pointer UI later) ---
    // Net convergence steps since last read: `=` = +1, `-` = -1 (key-repeat counts),
    // reset to 0 on read. The caller scales each step into its parallax budget.
    int TakeConvergenceSteps();
    bool TakeResetConvergence();   // `0` — convergence back to 0
    bool TakeAutoConvergeRequest(); // Backspace — apply auto-convergence (LIF w/o convergence)
    // Net frame steps since last read (key-repeat counts): Right / `]` = +1, Left / `[`
    // = -1, Shift+Right / Shift+Left = +/- kFrameJump. The editor convention (Resolve,
    // Premiere, Avid, RV): the arrows walk frames, Up/Down walk the folder.
    int TakeFrameStep();
    // One-shot Left (-1) / Right (+1) press since last read, repeats excluded: what the
    // arrows mean on a still, where there is no frame to step (previous / next asset).
    int TakeArrowPress();
    static constexpr int kFrameJump = 5;  // frames per Shift+arrow, Resolve's jump
    bool TakeSwapEyesRequest();    // `X` — toggle L/R eye assignment
    bool TakeCaptureRequest();     // `I` — snapshot the composed atlas to a PNG
    bool TakeTogglePauseRequest(); // Space — play/pause
    bool TakeOpenFileRequest();    // Ctrl+O — open the file picker
    bool TakeOpenFolderRequest();  // Ctrl+Shift+O — open a folder (#252)
    bool TakeOpenSettingsRequest(); // Ctrl+, (and Cmd+, on macOS) — the Settings window (#265)

    // --- Drag and drop (#44) ---
    // Paths dropped on the window since the last read, in drop order; moved into `out`
    // and the latch cleared. Returns false (leaving `out` untouched) if nothing was
    // dropped. SDL3 delivers one SDL_EVENT_DROP_FILE per file, so a multi-file drop
    // arrives as several paths — the caller decides what that means.
    bool TakeDroppedPaths(std::vector<std::string>& out);

    // --- Folder navigation / slideshow ---
    bool TakePrevMediaRequest();      // Up arrow — previous asset in the folder
    bool TakeNextMediaRequest();      // Down arrow — next asset in the folder
    bool TakeToggleSlideshowRequest(); // `S` — toggle slideshow ("diaporama")
    bool TakeToggleMuteRequest();      // `M` — toggle audio mute
    bool TakeCycleLayoutRequest();     // `L` — cycle the stereo-layout override (#45)
    bool TakeConvertRequest();         // Shift+L — "Convert to 3D" on/off (XR_DXR_lift)
    bool TakeToggleCameraRequest();    // `C` — live camera on/off (#90)
    bool TakeToggleAutoConvRequest();  // `A` — auto-convergence on/off (#92)
    bool TakeCycleAutoConvPolicyRequest();  // Shift+A — next subject policy (#92)
    // Ctrl+left-click since the last read, in window POINT coordinates (#92: pin the
    // auto-convergence subject). False if none.
    bool TakeCtrlClick(float& x, float& y);
    bool TakeOpenUrlRequest();         // Ctrl+U — the stream-URL popup (#93)

    // --- VR180 / VR360 viewer (#155) ---
    // While a VR projection is on screen the arrow keys steer the view instead of stepping
    // frames / walking the folder (`[` / `]` still step, PageUp / PageDown walk the folder).
    void SetArrowsPanView(bool on) { arrowsPanView_ = on; }
    // Net arrow nudges since the last read (key-repeat counts): +x = Right, +y = Up.
    bool TakeViewNudge(int& dx, int& dy);
    // Left-button drag since the last read, in window points (Ctrl+drag excluded: that is
    // the auto-convergence pin). The app ignores it while ImGui owns the mouse.
    bool TakeViewDrag(float& dx, float& dy);
    float TakeWheelSteps();            // net wheel notches since the last read (+ = up)
    bool TakeDoubleClick();            // left double-click in the content
    bool TakeRecenterRequest();        // `R` — re-centre the VR view
    bool TakeCycleProjectionRequest(); // `P` — cycle the VR projection override
    bool TakeHelpRequest();            // F1 / `?` — the shortcuts panel (#251)
    // While an ImGui text field has focus the app's single-key shortcuts (Space, L, V,
    // ESC-quits, ...) must not fire on what the user types. The app sets this each frame
    // from ImGui's WantTextInput; PumpEvents then leaves key-downs to ImGui alone.
    void SetKeyboardCaptured(bool c) { keyboardCaptured_ = c; }
    // An open request (a dialog, Settings, the shortcuts panel) read but not yet taken by the
    // app (#276: an Esc right behind it must not quit).
    bool OpenRequestPending() const {
        return openFileRequested_ || openFolderRequested_ || openUrlRequested_ || openSettingsRequested_ ||
               helpRequested_;
    }
    // SDL camera events since the last read, as {SDL event type, SDL_CameraID} pairs
    // (ADDED / REMOVED / APPROVED / DENIED). Moved into `out`; false if none. They only
    // arrive once the app has initialised SDL's camera subsystem.
    bool TakeCameraEvents(std::vector<std::pair<uint32_t, uint32_t>>& out);

    // Discrete pointer activity (click / wheel / window-enter) since last read — wakes
    // the auto-hide UI. Continuous motion is detected by polling (jitter-immune).
    bool TakeMouseActivity();
    // True once when the cursor left the window (auto-hide should drop the UI).
    bool TakeMouseLeft();
    // True once after a plain left click (no Ctrl, not a window drag) anywhere in the
    // window. The app decides whether it landed outside the UI (Pro: hide the UI now).
    bool TakePlainClick();
    // Is the cursor currently inside the window? (gates motion polling.)
    bool MouseInWindow() const { return mouseInWindow_; }

    // Called to render a frame *during* the macOS modal resize loop (which would
    // otherwise block our main loop), giving continuous live resize.
    void SetLiveResizeCallback(std::function<void()> cb);

private:
    SDL_Window* window_ = nullptr;
    void* metalView_ = nullptr;   // SDL_MetalView (macOS only); owned, destroyed on Destroy
    void* nativeHandle_ = nullptr;
#if defined(__linux__) && !defined(__ANDROID__)
    LinuxHandles linux_;          // nativeHandle_ points here when a platform resolved
    std::unique_ptr<DxrLinuxWindow> lwin_;
    int linuxBackend_ = 0;        // the probe's verdict: 0 none, 1 X11, 2 Wayland
    std::string title_;
    int reqW_ = 0, reqH_ = 0;     // requested content size (px)
    bool hasPos_ = false;
    int posX_ = 0, posY_ = 0;     // SetPosition() before RealizeOnPanel()
    float mouseX_ = -1.0f, mouseY_ = -1.0f;
    int lastCursor_ = -2;
    // Wayland sends no key repeat (the client repeats): the held key that
    // repeats the app's nudge keys, and when it next fires.
    uint32_t heldKeysym_ = 0;
    uint32_t heldMods_ = 0;
    int64_t heldNextNs_ = 0;
    void HandleLinuxKey(uint32_t keysym, uint32_t keycode, uint32_t mods, bool repeat, bool* quit);
#endif
    bool osCursorHidden_ = false;   // SetOsCursorHidden(): the depth cursor replaces it
    ModeKey modeKey_ = ModeKey::None;   // TakeModeKey()
    ModeChord modeChord_;
    bool toggleHudRequested_ = false;
    int convergenceSteps_ = 0;
    int frameStepRequest_ = 0;
    int arrowPress_ = 0;
    bool resetConvergenceRequested_ = false;
    bool autoConvergeRequested_ = false;
    bool swapEyesRequested_ = false;
    bool captureRequested_ = false;
    bool togglePauseRequested_ = false;
    bool openFileRequested_ = false;
    bool openFolderRequested_ = false;
    bool prevMediaRequested_ = false;
    bool nextMediaRequested_ = false;
    bool toggleSlideshowRequested_ = false;
    bool toggleMuteRequested_ = false;
    bool cycleLayoutRequested_ = false;
    bool convertRequested_ = false;
    bool toggleCameraRequested_ = false;
    bool toggleAutoConvRequested_ = false;
    bool cycleAutoConvPolicyRequested_ = false;
    bool ctrlClick_ = false;
    float ctrlClickX_ = 0.0f, ctrlClickY_ = 0.0f;
    bool openUrlRequested_ = false;
    bool openSettingsRequested_ = false;
    // VR viewer input (#155).
    bool arrowsPanView_ = false;
    int viewNudgeX_ = 0, viewNudgeY_ = 0;
    float viewDragX_ = 0.0f, viewDragY_ = 0.0f;
    bool leftDown_ = false;
    float wheelSteps_ = 0.0f;
    bool doubleClick_ = false;
    bool recenterRequested_ = false;
    bool cycleProjectionRequested_ = false;
    bool helpRequested_ = false;
#if defined(__linux__) && !defined(__ANDROID__)
    float dragLastX_ = 0.0f, dragLastY_ = 0.0f;
    uint32_t lastClickMs_ = 0;
    int32_t lastClickX_ = 0, lastClickY_ = 0;
#endif
    bool keyboardCaptured_ = false;
    std::vector<std::pair<uint32_t, uint32_t>> cameraEvents_;
    std::vector<std::string> dropBatch_;
    bool mouseActivity_ = false;
    bool mouseLeft_ = false;
    bool plainClick_ = false;
    bool mouseInWindow_ = true;
    bool fullscreen_ = false;
    bool escapeQuits_ = true;
    bool escapeBacksOut_ = false;
    bool escapeRequested_ = false;
    std::function<void()> liveResizeCb_;
    std::function<void(void*)> eventHook_;
    bool eventWatchAdded_ = false;
};

} // namespace mp
