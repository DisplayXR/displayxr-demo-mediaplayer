// SPDX-License-Identifier: Apache-2.0
#include "App.h"
#include "media/ImageSequence.h"

#include "AgentTools.h"
#include "Log.h"
#include "platform/SingleInstance.h"
#include "media/DxrStereo.h"
#include "media/DxrVideoTrack.h"
#include "media/EdgeCrop.h"
#include "media/EyeAssign.h"
#include "media/HeifLoader.h"
#include "media/ImageDecoder.h"
#include "media/StereoPacking.h"
#include "media/LifLoader.h"
#include "media/MediaSource.h"
#include "media/MpoLoader.h"
#include "media/StereoDetect.h"
#include "media/StreamUrl.h"
#include "media/VideoStereoProbe.h"
#include "ui/Hud.h"
#include "ui/UiScale.h"
#include "ui/UiText.h"
#if MEDIAPLAYER_PRO
#include "ui/TabularText.h"  // the browser's LIVE chip (#267)
#endif

// The product name in the window title. Media Player Pro is the same trunk built with
// MEDIAPLAYER_PRO=1 (docs/PRO.md).
#if MEDIAPLAYER_PRO
#define MP_PRODUCT_NAME "DXR Media Player Pro"
#else
#define MP_PRODUCT_NAME "DXR Media Player"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

#include <nlohmann/json.hpp>  // parse agent-tool args / build results (XR_DXR_mcp_tools)
#include <SDL3/SDL.h>   // SDL_ShowOpenFileDialog (Tier-0 native file dialog)

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX        // keep std::min/std::max usable (windows.h defines min/max macros)
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <shlobj.h>     // SHGetKnownFolderPath — resolve the user's Pictures folder
#include <shellapi.h>   // ShellExecuteW — "Show in File Explorer" (#252)
#endif

#if defined(MEDIAPLAYER_WITH_IMGUI)
#include "imgui.h"
#endif

namespace mp {

namespace {
// RED|BLUE left/right test pattern (the no-media fallback when the idle logo is absent).
constexpr ClearColor kLeftImage{0.85f, 0.10f, 0.10f, 1.0f};   // RED  = left
constexpr ClearColor kRightImage{0.10f, 0.20f, 0.85f, 1.0f};  // BLUE = right

// Idle screen: the DisplayXR mark on a calm, slightly-cool dark grey (matches the shell
// home backdrop). Used both as the DrawViews background and the logo-composite fill.
constexpr float kIdleBgR = 0.12f, kIdleBgG = 0.12f, kIdleBgB = 0.13f;

// Convergence (horizontal image translation) budget: each '[' / ']' nudges by one
// step, clamped to ±max — fractions of a view tile, kept small for "subtle" depth.
constexpr float kConvergenceStep = 0.0025f;
constexpr float kConvergenceMax = 0.05f;

// Cheap gates in front of the DisplayXR Camera readers (DxrStereo.h), so a file that
// cannot be one is never parsed twice: the camera writes `.mp4` clips and `.jpg` stills.
bool EndsWithNoCase(const std::string& p, const char* ext) {
    const size_t n = std::strlen(ext);
    if (p.size() < n) return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower((unsigned char)p[p.size() - n + i]) != (unsigned char)ext[i]) return false;
    return true;
}
bool HasMp4Ext(const std::string& p) {
    return EndsWithNoCase(p, ".mp4") || EndsWithNoCase(p, ".mov") || EndsWithNoCase(p, ".m4v");
}
bool IsJpegFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    unsigned char m[2] = {0, 0};
    return f.read(reinterpret_cast<char*>(m), 2) && m[0] == 0xFF && m[1] == 0xD8;
}

// The render loop's stage clock (rhi/RenderPerf.h): a few steady-clock reads per frame,
// handed to the renderer's perf window (VulkanRenderer::NoteStage).
using StageClock = std::chrono::steady_clock;
double StageMs(StageClock::time_point t0, StageClock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}
double StageMs(StageClock::time_point t0) { return StageMs(t0, StageClock::now()); }

// Where the 'I'-key atlas captures land: <Pictures>/DisplayXR on Windows, else the
// working directory. xrCaptureAtlasDXR appends "_atlas.png" to the prefix we return;
// we number against existing "<stem>-<N>_<cols>x<rows>_atlas.png" so repeats accumulate
// instead of overwriting. Mirrors the modelviewer/gaussiansplat demos' convention.
std::string MakeCaptureAtlasPrefix(const std::string& stem, uint32_t cols, uint32_t rows) {
    namespace fs = std::filesystem;
    std::string dir;
#if defined(_WIN32)
    PWSTR picsW = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE, nullptr, &picsW)) &&
        picsW) {
        char buf[MAX_PATH] = {};
        WideCharToMultiByte(CP_UTF8, 0, picsW, -1, buf, MAX_PATH, nullptr, nullptr);
        CoTaskMemFree(picsW);
        dir = std::string(buf) + "\\DisplayXR";
    }
    const char* sep = "\\";
#else
    if (const char* home = std::getenv("HOME")) dir = std::string(home) + "/Pictures/DisplayXR";
    const char* sep = "/";
#endif
    if (dir.empty()) dir = ".";
    std::error_code ec;
    fs::create_directories(dir, ec);

    char suffix[64];
    std::snprintf(suffix, sizeof(suffix), "_%ux%u_atlas.png", cols, rows);
    const std::string head = stem + "-";
    const std::string suf = suffix;
    int maxN = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string fn = it->path().filename().string();
        if (fn.size() <= head.size() + suf.size()) continue;
        if (fn.compare(0, head.size(), head) != 0) continue;
        if (fn.compare(fn.size() - suf.size(), suf.size(), suf) != 0) continue;
        const std::string num = fn.substr(head.size(), fn.size() - head.size() - suf.size());
        bool digits = !num.empty();
        for (char c : num) digits = digits && (c >= '0' && c <= '9');
        if (digits) maxN = std::max(maxN, std::atoi(num.c_str()));
    }
    char tail[256];
    std::snprintf(tail, sizeof(tail), "%s-%d_%ux%u", stem.c_str(), maxN + 1, cols, rows);
    return dir + sep + tail;
}

// HUD layer disparity. 0 = zero-disparity plane (screen depth) so the UI sits exactly
// where the cursor is and clicks align across both eyes. (A small negative value would
// float it toward the viewer per PRD §9, but that offsets the perceived hit target.)
constexpr float kHudDisparity = 0.0f;

// The media browser's settings (#265, #267): on in the basic player, off in Pro, where the
// wide sources (the library walks, the Search index) are off too and "This folder" is on.
constexpr bool kBrowserDefault = !MEDIAPLAYER_PRO;
constexpr bool kBrowserWideSources = !MEDIAPLAYER_PRO;

// Auto-hide / slideshow timing.
constexpr double kIdleHideSeconds = 5.0;    // fade the UI out after this much inactivity
// The projection picker's order after its "Auto" row (#251): P's cycle order.
constexpr vr::Projection kVrPickerOrder[] = {vr::Projection::None,     vr::Projection::Equirect180,
                                             vr::Projection::Equirect360, vr::Projection::Fisheye,
                                             vr::Projection::Cubemap,  vr::Projection::Eac};
constexpr const char* kVrHintId = "vr_viewer";  // hintsFile_'s line for the VR viewer hint

// The shortcuts panel (#251), read off the key handling in platform/Window.cpp (SDL) and
// WindowLinux.cpp, plus App's own meaning for each request. Keep it in step with them. An
// empty key starts a section.
std::vector<std::pair<std::string, std::string>> ShortcutRows() {
    std::vector<std::pair<std::string, std::string>> r = {
        {"", "Playback"},
        {"Space", "Play / pause"},
        {"Left / Right", "Frame back / forward (a still: previous / next file)"},
        {"Shift+Left / Right", "Five frames back / forward"},
        {"[ / ]", "Frame back / forward"},
        {"Up / Down", "Previous / next file (also PgUp / PgDn)"},
        {"M", "Mute"},
        {"S", "Slideshow on / off"},
        {"", "3D picture"},
        {"Ctrl+Shift+3", "2D / 3D switch"},
        {"Ctrl+Shift+2 / 1", "2D / 3D"},
        {"L", "Stereo layout: auto / mono / SBS / TB"},
        {"Shift+L", "Convert a 2D picture to 3D"},
        {"X", "Swap eyes"},
        {"- / =", "Convergence"},
        {"0", "Reset convergence"},
        {"Backspace", "Converge once (the file's estimate)"},
        {"A", "Auto-convergence on / off"},
        {"Shift+A", "Auto-convergence subject"},
        {"Ctrl+click", "Pin the auto-convergence subject"},
        {"", "VR180 / VR360"},
#if !MEDIAPLAYER_PRO
        {"P", "Projection: auto, flat, VR180, VR360, fisheye, cubemap, EAC"},
#endif
        {"Drag, wheel", "Look around, zoom"},
        {"Arrows", "Look around in 5 degree steps"},
#if MEDIAPLAYER_PRO
        {"Double-click", "Re-centre the view"},
#else
        {"R, double-click", "Re-centre the view"},
#endif
#if MEDIAPLAYER_PRO
        {"", "Pro"},
        {"Tab", "Show / pin the panels"},
        {"1 .. 6", "3D, left, right, difference, anaglyph, false colour"},
        {"7, 8, 9", "Zebras, wipe, channel"},
        {"W, P, Q", "Scopes, pixel probe, frame line"},
        {"H, Z", "Zoom to fit, 1:1"},
        {"G, Shift+G", "Grade bypass, calibration bypass"},
        {"D", "Depth overlay"},
        {"T, R", "Timecode, history strip"},
        {"N, J, B", "Snapshot, next input, A/B compare"},
#endif
        {"", "Window"},
        {"F / F11", "Full screen"},
        {"Ctrl+O", "Open a file"},
#if !(defined(__linux__) && !defined(__ANDROID__))
        {"Ctrl+Shift+O", "Open a folder"},
#endif
        {"Ctrl+U", "Open a stream URL"},
        {"C", "Live camera on / off"},
        {"I", "Save a snapshot of the 3D picture"},
        {"Shift+Tab", "Hide / show all UI"},
        {"F1 or ?", "This panel"},
        {"Ctrl+,", "Settings"},
#if MEDIAPLAYER_PRO
        {"Esc", "Leave full screen"},
#else
        {"Esc", "Quit (a browser slideshow: back to the browser)"},
#endif
    };
    return r;
}
#if MEDIAPLAYER_PRO
constexpr double kStripHideSeconds = 2.5;   // Pro: the mouse-move strip goes sooner
#endif
constexpr double kStillSeconds = 5.0;       // slideshow: seconds to hold a still image
constexpr double kTransitionSeconds = 0.40; // slideshow: dip-to-black half-duration
// Scrub speed (video-seconds moved per UI frame) above which we show keyframes instead
// of exact frames — a fast sweep; below it, fine adjustment gets exact frames.
constexpr float kFastScrubSeconds = 1.0f;

// "Convert to 3D": the layout label while a converted result is on screen. ASCII arrow:
// the default ImGui font (and the CPU text HUD) have no U+2192.
constexpr const char* kConvertedLayoutName = "Mono -> 3D (converted)";

// Monotonic seconds for the converter's cadence (stale in-flight frames, re-polls).
double SteadySeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Per-eye display aspect (width/height): a FULL packing halves the frame along its
// packing axis (SBS: width, TB: height); half packings and mono use the whole frame.
float PerEyeAspect(StereoLayout layout, int frameW, int frameH) {
    return packing::PerEyeAspect(layout, frameW, frameH);
}

// "Match min-to-min": scale `contentAspect` so the content's SHORTER screen side equals
// the tile's shorter side, then center. The longer side then overflows (cropped by the
// scissor) when the content is more elongated than the tile, or sits inside it otherwise.
// Adapts dynamically to the window aspect (landscape vs portrait). No stretch.
XrSession::ViewRect MatchMinRect(const XrSession::ViewRect& tile, float contentAspect) {
    if (tile.w == 0 || tile.h == 0 || contentAspect <= 0.0f) return tile;
    const uint32_t tileMin = std::min(tile.w, tile.h);
    uint32_t cw, ch;
    if (contentAspect >= 1.0f) {           // landscape content: height is its min side
        ch = tileMin;
        cw = (uint32_t)((float)tileMin * contentAspect + 0.5f);
    } else {                               // portrait content: width is its min side
        cw = tileMin;
        ch = (uint32_t)((float)tileMin / contentAspect + 0.5f);
    }
    XrSession::ViewRect r;
    r.w = cw;
    r.h = ch;
    r.x = tile.x + (int32_t)(((int64_t)tile.w - (int64_t)cw) / 2);
    r.y = tile.y + (int32_t)(((int64_t)tile.h - (int64_t)ch) / 2);
    return r;
}
} // namespace

bool App::PanelIdentity(std::string& key, std::string& deviceName) const {
    key.clear();
    deviceName.clear();
    std::vector<XrSession::DisplayEntry> ds;
    if (!xr_.EnumerateDisplays(ds)) {
        deviceName = xr_.DisplayDeviceName();
        return !deviceName.empty();
    }
    const XrSession::DisplayEntry* pick = nullptr;
#if defined(_WIN32)
    if (HWND hwnd = (HWND)window_.NativeHandle()) {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            char name[64] = {};
            WideCharToMultiByte(CP_UTF8, 0, mi.szDevice, -1, name, (int)sizeof(name), nullptr, nullptr);
            for (const auto& d : ds)
                if (_stricmp(d.deviceName.c_str(), name) == 0) pick = &d;
        }
    }
#endif
    if (!pick) {
        if (SDL_Window* w = window_.SdlWindow()) {
            int x = 0, y = 0, ww = 0, hh = 0;
            SDL_GetWindowPosition(w, &x, &y);
            SDL_GetWindowSize(w, &ww, &hh);
            const int cx = x + ww / 2, cy = y + hh / 2;
            for (const auto& d : ds)
                if (cx >= d.x && cy >= d.y && cx < d.x + (int)d.w && cy < d.y + (int)d.h) pick = &d;
        }
    }
    if (!pick)
        for (const auto& d : ds)
            if (d.systemDefault) pick = &d;
    if (!pick) pick = &ds.front();
    key = pick->key;
    deviceName = pick->deviceName;
    return true;
}


// #135: the picture at the angular size it has on Pro's target screen. k = (W_t / D_t) /
// (W_p / D_p), W_p = the fitted picture's width on the panel (canvas pixels at the panel's
// metres per pixel), D_p = the nominal viewing distance; the same formula as
// target::PictureScale. Off (or the panel's size unknown) = the fit unchanged.
void App::UpdateViewerDistance(const XrView* views, uint32_t n, uint32_t canvasW) {
    const float panelW = xr_.DisplayWidthMeters();
    const uint32_t panelPx = xr_.DisplayPixelWidth();
    if (!views || n == 0 || !canvasW || panelW <= 0.0f || !panelPx) return;
    const float canvasM = (float)canvasW * panelW / (float)panelPx;
    float sum = 0.0f;
    int k = 0;
    for (uint32_t i = 0; i < n && i < 2; ++i) {
        const float spread = std::tan(views[i].fov.angleRight) - std::tan(views[i].fov.angleLeft);
        if (spread <= 1e-3f) continue;
        const float d = canvasM / spread;
        if (d > 0.15f && d < 5.0f) sum += d, ++k;
    }
    if (!k) return;
    const float d = sum / (float)k;
    proViewerDistM_ = proViewerDistM_ <= 0.0f ? d : proViewerDistM_ + 0.03f * (d - proViewerDistM_);
}

XrSession::ViewRect App::TargetScaled(XrSession::ViewRect fit) {
    proPictureScale_ = 1.0f;
    proPreviewLimited_ = false;
    if (isLogo_) return fit;  // the idle logo is not the picture being judged
    const float panelW = xr_.DisplayWidthMeters();
    const float dist = proViewerDistM_ > 0.0f ? proViewerDistM_ : xr_.NominalViewerDistance();
    const uint32_t panelPx = xr_.DisplayPixelWidth();
    if (proTargetW_ <= 0.0f || proTargetD_ <= 0.0f || panelW <= 0.0f || dist <= 0.0f || !panelPx || !fit.w) return fit;
    const float picW = (float)fit.w * panelW / (float)panelPx;
    const float k = (proTargetW_ / proTargetD_) / (picW / dist);
    // Outside what a viewport can hold: say so (the Inspector) rather than draw a wrong size.
    constexpr float kMaxViewportPx = 16384.0f;
    if (!(k > 0.05f && k < 20.0f) || (float)fit.w * k > kMaxViewportPx || (float)fit.h * k > kMaxViewportPx) {
        proPreviewLimited_ = true;
        return fit;
    }
    proPictureScale_ = k;
    const float cx = (float)fit.x + 0.5f * (float)fit.w, cy = (float)fit.y + 0.5f * (float)fit.h;
    fit.w = (uint32_t)((float)fit.w * k + 0.5f);
    fit.h = (uint32_t)((float)fit.h * k + 0.5f);
    fit.x = (int32_t)std::lround(cx - 0.5f * (float)fit.w);
    fit.y = (int32_t)std::lround(cy - 0.5f * (float)fit.h);
    return fit;
}

bool App::Initialize(const char* mediaPath) {
    // Default 768x432 x display scale; MEDIAPLAYER_WINDOW="WxH" or the uniform "WxH+X+Y" form
    // overrides (X,Y absolute virtual-desktop px — pins the window there and skips
    // the panel auto-placement; "WxH" alone still auto-places, e.g. "720x1280" to
    // test portrait aspect handling without a rebuild).
    int winW = 768, winH = 432;
    int forceX = 0, forceY = 0;
    bool forcePos = false, forceSize = false;
    if (const char* s = std::getenv("MEDIAPLAYER_WINDOW")) {
        int a = 0, b = 0, x = 0, y = 0;
        int n = std::sscanf(s, "%dx%d+%d+%d", &a, &b, &x, &y);
        if (n >= 2 && a > 0 && b > 0) { winW = a; winH = b; forceSize = true; }
        if (n >= 4) { forceX = x; forceY = y; forcePos = true; }
    }
    if (!window_.Create(MP_PRODUCT_NAME, winW, winH)) return false;
#if MEDIAPLAYER_PRO
    // Pro is a monitoring tool: Escape leaves full screen and never quits a live session.
    window_.SetEscapeQuits(false);
#endif

    // Open the window ON the 3D panel (INV-1.3; runtime#715): on multi-monitor
    // boxes SDL centers new windows on the primary display, but the window-relative
    // weave is only correct on the 3D panel itself. The runtime reports the panel's
    // top-left via XrDisplayDesktopPositionDXR (display_info v16); XrSession fires
    // this one-shot placement after the properties query and before xrCreateSession,
    // so the position is settled when the session binding captures the HWND/XID and
    // the DP's phase tracking starts. SDL global desktop coordinates are top-down
    // virtual-desktop pixels on all platforms — pass (left, top) straight through.
    // (0, 0) = primary/unknown (old runtimes too): keep SDL's default placement.
    // With a known panel pixel size, center the window on the panel (parity with
    // the other demos); otherwise fall back to the panel's top-left corner.
    auto placeOnPanel = [this, winW, winH, forceX, forceY, forcePos, forceSize](
                            int32_t left, int32_t top, uint32_t panelW, uint32_t panelH) mutable {
        // The default size is for 100% scaling: scale it like the UI, for the display the
        // window opens on. A MEDIAPLAYER_WINDOW size is taken as given.
        bool resized = false;
        if (!forceSize) {
            const float sc = forcePos ? Window::ContentScaleAt(forceX, forceY)
                                      : Window::ContentScaleAt(left, top);
            if (sc != 1.0f) {
                winW = (int)((float)winW * sc);
                winH = (int)((float)winH * sc);
                window_.SetSize(winW, winH);
                resized = true;
            }
        }
        if (forcePos) {
            window_.SetPosition(forceX, forceY);
            LOG_INFO("MEDIAPLAYER_WINDOW override: placed window at absolute (%d, %d)",
                     forceX, forceY);
        } else if (left != 0 || top != 0) {
            int x = left, y = top;
            if (panelW > 0 && panelH > 0) {
                x = left + ((int)panelW - winW) / 2;
                y = top + ((int)panelH - winH) / 2;
            }
            window_.SetPosition(x, y);
            LOG_INFO("Placed window on 3D panel at (%d, %d)%s", x, y,
                     (panelW > 0) ? " (centered)" : "");
        } else if (resized) {
            // SDL centred the window at its old size: centre it again at the new one.
            window_.SetPosition(SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        }
        // Desktop Linux: the window is created HERE, now that the panel is known
        // (displayxr-common's window helper: after the system properties, before
        // xrCreateSession). A no-op elsewhere, where Create() already made it.
        window_.RealizeOnPanel(left, top, panelW, panelH);
    };
#if MEDIAPLAYER_PRO
    xr_.RequestLocal2D(true);  // pinned Pro panels show flat (HudSubmit::flat)
#endif
    if (!xr_.Initialize(window_.NativeHandle(), placeOnPanel)) {
        LOG_ERROR("OpenXR initialization failed");
        return false;
    }
    // "Convert to 3D": follow the runtime's 2D->3D conversion task. Without XR_DXR_lift the
    // client stays unattached and the toggle is never drawn.
    xr_.SetLiftEventHandler([this](const XrEventDataBaseHeader* e) { lift_.OnEvent(e); });
    if (xr_.HasLift()) lift_.Attach(xr_.LiftApi(), xr_.Handle());
    // Input providers: the Input popup appears only when the runtime offers the extension
    // and lists at least one provider.
    xr_.SetInputEventHandler([this](const XrEventDataBaseHeader* e) { input_.OnEvent(e); });
    if (xr_.HasInputProviders())
        input_.Attach(xr_.InputApi(), xr_.Instance(), xr_.SystemId(), xr_.Handle());

    if (!renderer_.Initialize(xr_.PhysicalDevice(), xr_.Device(), xr_.GraphicsQueue(),
                              xr_.GraphicsQueueFamily(), (VkFormat)xr_.SwapchainFormat(),
                              xr_.SwapchainWidth(), xr_.SwapchainHeight(),
                              xr_.SwapchainImages())) {
        LOG_ERROR("Vulkan renderer initialization failed");
        return false;
    }
#if defined(_WIN32)
    // MEDIAPLAYER_ZEROCOPY_FENCE: each fenced read goes straight back to the decoder, so its
    // next fill of that texture GPU-waits our frames rather than overwriting them.
    renderer_.SetSharedReadSink(
        [this](void* tex, uint64_t gen, uint64_t value) { video_.NoteSharedRead(tex, gen, value); });
#endif
    // Transparent-background experiment: when the session was created with it, clear
    // the letterbox to alpha 0 so the runtime composes those pixels through.
    renderer_.SetTransparentLetterbox(xr_.TransparentBackground());

    // Audio is the A/V master: the video decoder paces frames to the audio clock when a
    // clip has sound (else it falls back to its own wall clock).
    // A/V sync (LOXR-873): the video follows the audio clock shifted by the offset, so a +
    // offset shows each frame that much before its sound (= the sound plays later). Clamped
    // at 0: a negative clock would read as "audio gone" and hand pacing to the wall clock.
    video_.SetMasterClock([this]() {
        return ShiftedAudioClock(audio_.ClockSeconds(), avOffsetMs_.load(std::memory_order_relaxed));
    });
    // The video owns Loop (#216): at each wrap it restarts the audio, which never loops by
    // itself, so the two always start a pass together. Called on the decode thread;
    // AudioPlayer::Seek is an atomic store, and the decoder is always stopped before the
    // audio player (ReloadMedia / Shutdown), so audio_ outlives every call.
    video_.SetLoopCallback([this]() { audio_.Seek(0.0); });

    // Load a stereo image or video if one was given; otherwise the loop falls back
    // to the RED|BLUE L/R test pattern (and the user can Open one at runtime). The
    // argument may be a single file OR a folder — for a folder we load the first
    // supported asset (sorted), and LoadMedia builds the prev/next list from it.
    ReadStereoEnv();   // must precede the first LoadMedia below
    // Stereo HEIC (#154) is offered only when this build's FFmpeg reads HEIF items.
    MediaSource::SetHeifSupported(HeifLoader::Available());
#if MEDIAPLAYER_PRO
    // Pro review formats (MXF, EXR / DPX / TIFF sequences, 10-bit kept): before any load.
    VideoDecoder::SetProFormats(true);
    MediaSource::SetProFormats(true);
    video_.SetSequenceFps(launch_.proSeqFps);
#endif

    // Live camera (#90). The command line (main.cpp) wins over the env vars. The picker
    // and 'C' key are desktop-only: Android's TransportCaps leave caps.camera false.
    uiState_.caps.camera = true;
    // The Open menu (#252 phase 0): Open file / Open folder / Recent. Desktop only.
    uiState_.caps.openMenu = true;
    uiState_.caps.settings = true;  // the gear + Ctrl+, (#265)
    recentFile_ = RecentListPath(MEDIAPLAYER_PRO ? "MediaPlayerPro" : "MediaPlayer");
    if (recent_.Load(recentFile_))
        LOG_INFO("Recent: %zu item(s) from '%s'", recent_.Items().size(), recentFile_.c_str());
    // One-time hints (#251) live beside the Recent list, so MEDIAPLAYER_RECENT_FILE=off (the
    // tests) keeps neither and a hint shows once per run.
    if (!recentFile_.empty()) {
        hintsFile_ = (std::filesystem::u8path(recentFile_).parent_path() / "hints_shown.txt").u8string();
        std::ifstream in(std::filesystem::u8path(hintsFile_));
        for (std::string line; std::getline(in, line);) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line == kVrHintId) vrHintShown_ = true;
        }
    }
    uiState_.helpRows = ShortcutRows();
    RefreshRecentLabels();
    // Settings (#265), beside the Recent list. A browser test run (MEDIAPLAYER_SHOW_BROWSER)
    // never reads or writes the user's file unless MEDIAPLAYER_SETTINGS_FILE names one.
    {
        std::string file = SettingsPath(MEDIAPLAYER_PRO ? "MediaPlayerPro" : "MediaPlayer");
        const char* show = std::getenv("MEDIAPLAYER_SHOW_BROWSER");
        if (!std::getenv("MEDIAPLAYER_SETTINGS_FILE") && show && *show && std::string(show) != "0") file.clear();
        if (settings_.Load(file)) LOG_INFO("Settings: read '%s'", file.c_str());
        else LOG_INFO("Settings: %s", file.empty() ? "not kept (memory only)" : ("none yet at '" + file + "'").c_str());
        settingsGen_ = settings_.Generation();
        settingsPanel_.SetStore(&settings_);
    }
    if (!launch_.camera) {
        if (const char* e = std::getenv("MEDIAPLAYER_CAMERA")) {
            launch_.camera = true;          // "auto" / "" = default pick; "0" = index 0
            launch_.cameraSelector = e;
        }
    }
    if (launch_.cameraFps <= 0) {
        if (const char* e = std::getenv("MEDIAPLAYER_CAMERA_FPS")) launch_.cameraFps = std::atoi(e);
    }
    // Auto-convergence (#92): DEFAULT OFF. --auto-conv wins over MEDIAPLAYER_AUTO_CONV,
    // whose value is the policy ("1"/"on" = the default policy, "0"/"off" = off).
    if (!launch_.autoConv) {
        if (const char* e = std::getenv("MEDIAPLAYER_AUTO_CONV")) {
            const std::string v = e;
            if (!v.empty() && v != "0" && v != "off") {
                launch_.autoConv = true;
                if (v != "1" && v != "on") launch_.autoConvPolicy = v;
            }
        }
    }
    if (!launch_.autoConvPolicy.empty()) {
        autoconv::SubjectPolicy p = autoconv::SubjectPolicy::Nearest;
        if (autoconv::ParsePolicy(launch_.autoConvPolicy, p) && p != autoconv::SubjectPolicy::Focus)
            autoConvPolicy_ = p;
        else
            LOG_WARN("auto-conv: unknown policy '%s' (nearest|sharp|centre) - using nearest",
                     launch_.autoConvPolicy.c_str());
    }
    // Comfort-clamp tunables (percent of eye width; CLAMP=1 turns the clamp on — it is
    // off by default, see AutoConvergenceController::Config).
    {
        autoconv::AutoConvergenceController::Config& cc = autoConvCtl_.MutableConfig();
        if (const char* e = std::getenv("MEDIAPLAYER_AUTO_CONV_FRONT")) cc.frontBudget = (float)std::atof(e) / 100.f;
        if (const char* e = std::getenv("MEDIAPLAYER_AUTO_CONV_REAR")) cc.rearBudget = (float)std::atof(e) / 100.f;
        if (const char* e = std::getenv("MEDIAPLAYER_AUTO_CONV_CLAMP")) cc.comfortClamp = (*e && *e != '0');
        LOG_INFO("auto-conv comfort clamp %s (front %.2f%%, rear %.2f%% of eye width)",
                 cc.comfortClamp ? "on" : "off", cc.frontBudget * 100.f, cc.rearBudget * 100.f);
    }
    if (launch_.autoConv) SetAutoConv(true, "launch");
    LOG_INFO("auto-conv: %s at start (policy %s)", autoConvEnabled_ ? "ON" : "OFF",
             autoconv::PolicyName(autoConvPolicy_));
    if (launch_.camera) {
        if (mediaPath && *mediaPath)
            LOG_WARN("--camera given: ignoring the media path '%s'", mediaPath);
        mediaPath = nullptr;
        if (!LoadLive(launch_.cameraSelector)) LOG_WARN("Live camera did not start");
    }

    // Stream URL (#93): --url, a URL given as the media path, or MEDIAPLAYER_URL (which
    // only auto-opens when the command line named nothing else, and always seeds the
    // Stream URL popup). Desktop-only UI: Android's TransportCaps leave caps.url false.
    uiState_.caps.url = true;
    const char* envUrl = std::getenv("MEDIAPLAYER_URL");
    uiState_.urlSeed = !launch_.url.empty() ? launch_.url : (envUrl ? envUrl : "");
    if (!launch_.camera) {
        std::string url = launch_.url;
        if (url.empty() && mediaPath && stream::IsNetworkUrl(mediaPath)) url = mediaPath;
        if (url.empty() && !(mediaPath && *mediaPath) && envUrl && *envUrl) url = envUrl;
        if (!url.empty()) {
            if (mediaPath && *mediaPath && url != mediaPath)
                LOG_WARN("--url given: ignoring the media path '%s'", mediaPath);
            mediaPath = nullptr;
            if (!LoadUrl(url)) LOG_WARN("Stream did not start");
        }
    }

    if (mediaPath && *mediaPath) {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (fs::is_directory(fs::path(mediaPath), ec) && !ec) {
            std::vector<std::string> files;
            for (fs::directory_iterator it(mediaPath, ec), end; !ec && it != end;
                 it.increment(ec)) {
                std::error_code fe;
                if (!it->is_regular_file(fe) || fe) continue;
                const std::string s = it->path().string();
                if (MediaSource::IsSupported(s)) files.push_back(s);
            }
            std::sort(files.begin(), files.end());
            if (!files.empty()) {
                LOG_INFO("Folder '%s': %zu asset(s), opening first", mediaPath, files.size());
                if (LoadMedia(files.front())) {
                    NoteRecent(mediaPath);
                    // A folder on the command line means "play this folder", as a dropped
                    // one does (#252): the slideshow starts.
                    SetSlideshow(true);
                    char t[64];
                    std::snprintf(t, sizeof(t), "Slideshow: %zu items", files.size());
                    ShowToast(t);
                }
            } else {
                LOG_WARN("No supported media in folder '%s'", mediaPath);
            }
        }
#if defined(_WIN32)
        else if (browser::win::IsCloudOnlyPath(mediaPath)) {
            // In the cloud (#252): download it first; the idle screen shows meanwhile.
            openIntent_ = OpenIntent::User;
            ReloadMedia(mediaPath);
            openIntent_ = OpenIntent::Other;
        }
#endif
        else if (deovr::IsDeoVrSource(mediaPath)) {
            StartDeoVr(mediaPath);  // a DeoVR library file: read it, then open what it lists
        }
        else if (LoadMedia(mediaPath)) {
            NoteRecent(mediaPath);
        }
    }
    if (!hasMedia_) {
        LoadIdleLogo();  // DisplayXR mark on dark grey; falls back to RED|BLUE if absent
    }

    // Dear ImGui transport bar, rendered into the window-space HUD layer (M4). If it
    // can't init, RenderOneFrame falls back to the CPU-rasterized text HUD.
    if (xr_.HasHud()) {
        imgui_.SetUiScale(window_.DisplayScale());  // before Init: the font is rasterized at it
        if (imgui_.Init((void*)window_.SdlWindow(), xr_.VkInstanceHandle(), xr_.PhysicalDevice(),
                        xr_.Device(), xr_.GraphicsQueue(), xr_.GraphicsQueueFamily(),
                        (VkFormat)xr_.HudFormat(), xr_.HudWidth(), xr_.HudHeight(),
                        xr_.HudImages(), renderer_.FramesInFlight())) {
            window_.SetEventHook([this](void* ev) { imgui_.ProcessEvent(ev); });
#if MEDIAPLAYER_BROWSER
            // The media browser (#252). Pro makes it on the first Open that wants it (#267).
            if (MEDIAPLAYER_PRO) browserDeferred_ = true;
            else CreateBrowser();
#endif
        } else {
            LOG_WARN("ImGui unavailable — using the text HUD");
        }
    }
    RegisterSettingsRows();
#if MEDIAPLAYER_PRO
    InitPro();
#endif

    // Expose the player's transport controls to agents (XR_DXR_mcp_tools). Inert when the
    // runtime lacks the extension or the MCP capability gate is off.
    SetupAgentTools();

    // Now that the XR session exists (the runtime has bound/hidden the HWND in workspace
    // mode), reveal the window. Standalone: the real window appears. Workspace: the runtime
    // keeps it hidden and composites via the shell — same as the Gauss/model demos.
    window_.Show();
    return true;
}

int App::Run() {
    startMode_ = []() {
        const char* e = std::getenv("MEDIAPLAYER_START_MODE");
        return e ? std::atoi(e) : -1;
    }();
    dumpPath_ = std::getenv("MEDIAPLAYER_DUMP_ATLAS");
    dumpHudPath_ = std::getenv("MEDIAPLAYER_DUMP_HUD");
    if (const char* f = std::getenv("MEDIAPLAYER_DUMP_FRAME")) dumpFrame_ = std::max(1, std::atoi(f));
    openAfterPath_ = std::getenv("MEDIAPLAYER_OPEN_AFTER");  // test: swap media mid-run
    // Test (#267): the Settings window at launch (its rows in a HUD dump).
    if (const char* st = std::getenv("MEDIAPLAYER_SHOW_SETTINGS"); st && *st && std::string(st) != "0")
        OpenSettings("test");
    // Test (#252): show the media browser at launch, without a click.
    if (const char* b = std::getenv("MEDIAPLAYER_SHOW_BROWSER"); b && *b && std::string(b) != "0") {
        ShowBrowser();
#if MEDIAPLAYER_BROWSER
        // Test: "3d" starts on the 3D grid (the "3D only" filter).
        if (browser_ && std::string(b) == "3d") browser_->SetDepthFilter(browser::DepthFilter::Only3D);
        if (const char* src = std::getenv("MEDIAPLAYER_BROWSER_SOURCE"); browser_ && src && *src)
            browser_->SetStartSource(src);
        // Test: "details" starts in the details view; a query starts a search.
        if (const char* v = std::getenv("MEDIAPLAYER_BROWSER_VIEW"); browser_ && v && std::string(v) == "details")
            browser_->SetDetails(true);
        if (const char* q = std::getenv("MEDIAPLAYER_BROWSER_QUERY"); browser_ && q && *q) browser_->SetQuery(q);
        // Test: the focus ring on tile N (0 = the first), as the arrow keys would put it.
        if (const char* fo = std::getenv("MEDIAPLAYER_BROWSER_FOCUS"); browser_ && fo && *fo)
            browser_->SetStartFocus((size_t)std::max(0, std::atoi(fo)));
        // Test: select files by their place among the files ("0,2,3").
        if (const char* se = std::getenv("MEDIAPLAYER_BROWSER_SELECT"); browser_ && se && *se) {
            std::vector<size_t> files;
            for (const char* c = se; *c;) {
                char* end = nullptr;
                const long v = std::strtol(c, &end, 10);
                if (end == c) break;
                if (v >= 0) files.push_back((size_t)v);
                c = *end == ',' ? end + 1 : end;
            }
            browser_->SetStartSelection(std::move(files));
        }
#endif
    }
#if MEDIAPLAYER_BROWSER
    // Started with no file: open as Open would (#252): outside a workspace that is the
    // browser, on the place last shown; in one, the shell's picker. A file on the command
    // line (Explorer, Recent) opens itself; a cloud file downloading shows its card.
    else if (!MEDIAPLAYER_PRO && BrowserAllowed() && settings_.GetBool("browser.at_start", true) && !hasMedia_ &&
             !CloudFetchBusy() &&
             !std::getenv("MEDIAPLAYER_NO_BROWSER_AT_START")) {
        RequestOpenFile();
    }
    // Test (#252): play tile N of the browser (0 = the first; folders count) once it is listed:
    // a folder's slideshow, or the grid's from a file.
    if (const char* ss = std::getenv("MEDIAPLAYER_BROWSER_SLIDESHOW"); browser_ && ss && *ss)
        browser_->SetStartSlideshow((size_t)std::max(0, std::atoi(ss)));
#endif
    // Test: switch "Convert to 3D" on without a keystroke (headless runs). Retried until it
    // takes, because an in-process session may only learn the conversion task a moment
    // after start. Never set by the player itself.
    if (const char* c = std::getenv("MEDIAPLAYER_CONVERT")) convertAtStart_ = (*c && *c != '0');
    // Test: with MEDIAPLAYER_CONVERT, first pick this provider id (spec 5 hint).
    if (const char* p = std::getenv("MEDIAPLAYER_CONVERT_PROVIDER")) convertProviderAtStart_ = p;
    // Test: one non-persisted input-provider request, "<family>=<id>" (id from the runtime's
    // list; "" after '=' = back to the default), sent once the session runs.
    if (const char* r = std::getenv("MEDIAPLAYER_INPUT_REQUEST")) inputRequestAtStart_ = r;
    if (const char* h = std::getenv("MEDIAPLAYER_HUD")) showHud_ = (*h && *h != '0');
    // Env-gated initial stereo state (test scaffolding: lets a headless atlas dump
    // prove convergence/swap without keystrokes). Interactive keys still apply on top.
    if (const char* c = std::getenv("MEDIAPLAYER_CONV")) convergence_ = (float)std::atof(c);
    if (const char* s = std::getenv("MEDIAPLAYER_SWAP")) swapEyes_ = (*s && *s != '0');
    // Depth cursor kill switch, and a pinned pointer (canvas UV) for headless tests.
    if (const char* d = std::getenv("MEDIAPLAYER_DEPTH_CURSOR")) depthCursorAllowed_ = (*d && *d != '0');
    if (const char* p = std::getenv("MEDIAPLAYER_DEPTH_CURSOR_UV"))
        depthCursorPinned_ = std::sscanf(p, "%f,%f", &depthCursorPinU_, &depthCursorPinV_) == 2;
#if defined(__APPLE__)
    // macOS hides the pointer through displayxr-common's Cocoa adapter (+[NSCursor
    // hide]), NOT SDL_HideCursor: SDL's hide installs an invisible NSCursor, and the
    // runtime's default cursor look mirrors the CURRENT NSCursor — it would draw
    // nothing. The pointer UV still comes from us (setPointerUV overrides the adapter).
    xr_.Cursor().setWindowCocoa(window_.NativeHandle());
#endif
    xr_.Cursor().onDepthCursorShownChanged([this](bool shown) {
        // The runtime draws the cursor now: hide the OS pointer (and keep ImGui's SDL
        // backend from re-showing it every frame), or give it back.
        depthCursorShown_ = shown;
        ApplyCursorHidden();
        LOG_DEBUG("depth cursor: %s", shown ? "runtime draws (lifted over popped-out content; OS cursor hidden)"
                                           : "on the glass (OS cursor)");
    });
    const auto bootNow = std::chrono::steady_clock::now();
    fpsWindowStart_ = bootNow;
    lastFrameTime_ = bootNow;
    lastActivity_ = bootNow;   // UI starts visible, then fades after the idle timeout
    if (const char* fs = std::getenv("MEDIAPLAYER_FULLSCREEN"); fs && *fs && *fs != '0')
        window_.ToggleFullscreen();

    // Render during the macOS modal resize loop too, for continuous live resize.
    window_.SetLiveResizeCallback([this]() { RenderOneFrame(); });

    bool keepRunning = true;
    // The render loop's stages (rhi/RenderPerf.h): the pump is timed here, the rest inside
    // RenderOneFrame, and each rendered iteration is closed with its wall time, loop top to
    // loop top (what no stage covers is "other").
    StageClock::time_point loopT0 = StageClock::now();
    while (keepRunning && !xr_.ExitRequested()) {
        keepRunning = window_.PumpEvents();
        const auto nowT = std::chrono::steady_clock::now();
        bool activity = window_.TakeMouseActivity();   // any input revives the UI
        if (const ModeKey mk = window_.TakeModeKey(); mk != ModeKey::None) {  // Ctrl+Shift+3 / 2 / 1
            OnModeKey(mk);
            activity = true;
        }
        if (window_.TakeToggleHudRequest()) {                        // SHIFT+TAB (master)
            showHud_ = !showHud_;
            LOG_INFO("HUD %s", showHud_ ? "on" : "off");
            activity = true;
#if MEDIAPLAYER_PRO
            // Pro's clean feed: entering it drops the panels, leaving it puts them back.
            if (!showHud_) {
                proPanelsBeforeClean_ = pro_.PanelsPinned();
                pro_.SetPanelsPinned(false);
            } else {
                pro_.SetPanelsPinned(proPanelsBeforeClean_, /*quiet=*/true);
            }
            proPanelsSeen_ = pro_.PanelsShown();
#endif
        }
        // M4 transport / stereo controls.
        if (const int steps = window_.TakeConvergenceSteps(); steps != 0) {  // '-' / '='
            convergence_ += steps * kConvergenceStep;
            if (convergence_ > kConvergenceMax) convergence_ = kConvergenceMax;
            if (convergence_ < -kConvergenceMax) convergence_ = -kConvergenceMax;
            LOG_INFO("convergence=%+.3f", convergence_);
            char t[48];
            std::snprintf(t, sizeof(t), "Convergence %+.1f%%", convergence_ * 100.0f);
            ShowToast(t);
            activity = true;
        }
        if (window_.TakeResetConvergence()) {                         // '0'
            convergence_ = 0.0f;
            mediaAutoConvOn_ = false;
            LOG_INFO("convergence reset");
            ShowToast("Convergence reset");
            activity = true;
        }
        if (window_.TakeAutoConvergeRequest()) {                      // Backspace
            if (mediaAutoConvAvailable_) {
                convergence_ = 0.0f;  // the estimate alone, as at load; undo with '0'
                mediaAutoConvOn_ = true;
                LOG_INFO("auto-convergence applied: %+.4f%s", mediaAutoConvergence_,
                         mediaConvFromFile_ ? " (the file's own)" : "");
                char t[48];
                std::snprintf(t, sizeof(t), mediaConvFromFile_ ? "Convergence as shot %+.1f%%" : "Auto-converge %+.1f%%",
                              mediaAutoConvergence_ * 100.0f);
                ShowToast(t);
            } else {
                ShowToast("Auto-converge: file already has convergence");
            }
            activity = true;
        }
        // Left / Right (and '[' / ']') step frames on video. On a still there is no frame
        // to step, so the one-shot arrow press walks the folder like Up / Down do - the
        // photo-viewer habit kept without a mode.
        {
            const int fs = window_.TakeFrameStep();
            const int press = window_.TakeArrowPress();
            if (isVideo_) {
                if (fs != 0) { StepFrame(fs); activity = true; }
            } else if (press != 0) {
                RequestNavTransition(press);
                activity = true;
            }
        }
        if (window_.TakeSwapEyesRequest()) {                          // 'X'
            swapEyes_ = !swapEyes_;
            LOG_INFO("swap eyes %s", swapEyes_ ? "on" : "off");
            activity = true;
        }
        if (window_.TakeToggleAutoConvRequest()) {                    // 'A' (#92)
            SetAutoConv(!autoConvEnabled_, "key");
            activity = true;
        }
        if (window_.TakeCycleAutoConvPolicyRequest()) {               // Shift+A (#92)
            using P = autoconv::SubjectPolicy;
            const P next = autoConvPolicy_ == P::Nearest     ? P::Sharpness
                           : autoConvPolicy_ == P::Sharpness ? P::Centre
                                                             : P::Nearest;
            SetAutoConvPolicy(next);
            activity = true;
        }
        bool ctrlClicked = false;
        if (float cx = 0.f, cy = 0.f; window_.TakeCtrlClick(cx, cy)) {  // Ctrl+click (#92)
            ctrlClicked = true;
            // Window points -> canvas pixels -> the eye image under the cursor (the content
            // rect before the convergence shift, which is at most a few percent).
            uint32_t pw = 0, ph = 0, cw = 0, ch = 0;
            window_.PointSize(pw, ph);
            window_.PixelSize(cw, ch);
            if (AutoConvApplies() && pw && ph && cw && ch) {  // live or a stereo file
                const XrSession::ViewRect fit = TargetScaled(MatchMinRect({0, 0, cw, ch}, FitAspect()));
                const float px = cx * (float)cw / (float)pw, py = cy * (float)ch / (float)ph;
                // The edge crop shows the middle (1 - w) of the picture in that rect.
                const float keep = 1.0f - edgeCrop_;
                const float u = 0.5f + ((px - (float)fit.x) / (float)std::max(1u, fit.w) - 0.5f) * keep;
                const float v = 0.5f + ((py - (float)fit.y) / (float)std::max(1u, fit.h) - 0.5f) * keep;
                if (u >= 0.f && u <= 1.f && v >= 0.f && v <= 1.f) SetAutoConvFocus(u, v);
            }
            activity = true;
        }
        if (window_.TakeCaptureRequest()) {                           // 'I' — atlas snapshot
            if (xr_.HasAtlasCapture()) {
                const std::string stem = isLive_ ? std::string("live")
                    : isStream_ ? std::string("stream")
                    : currentMediaPath_.empty()
                    ? std::string("capture")
                    : std::filesystem::path(currentMediaPath_).stem().string();
                const std::string prefix = MakeCaptureAtlasPrefix(
                    stem, xr_.ActiveTileColumns(), xr_.ActiveTileRows());
                ShowToast(xr_.CaptureAtlas(prefix) ? "Captured atlas" : "Capture failed");
            } else {
                ShowToast("Capture unsupported");
            }
            activity = true;
        }
        if (window_.TakeOpenFileRequest()) { RequestOpenFile(); activity = true; }     // Ctrl+O
        // Test (#267): MEDIAPLAYER_OPEN_AT=<frame> presses Open once, as the button and Ctrl+O do.
        static const long kOpenAt = [] {
            const char* f = std::getenv("MEDIAPLAYER_OPEN_AT");
            return f ? std::atol(f) : 0L;
        }();
        if (kOpenAt > 0 && !openAtDone_ && (long)rendered_ >= kOpenAt) {
            openAtDone_ = true;
            LOG_INFO("test: Open at frame %ld", (long)rendered_);
            RequestOpenFile();
        }
        if (window_.TakeOpenFolderRequest()) { RequestOpenFolder(); activity = true; } // Ctrl+Shift+O
        if (window_.TakeOpenSettingsRequest()) { OpenSettings("key"); activity = true; }  // Ctrl+, (#265)
        TickSettings(/*flush=*/false);
        // Dropped files (#44). Loading happens HERE, on the app thread — not in the SDL
        // event handler — matching the discipline the native dialog already follows.
        if (std::vector<std::string> dropped; window_.TakeDroppedPaths(dropped)) {
            HandleDroppedPaths(std::move(dropped));
            activity = true;
        }
        // A second launch (Explorer, a shortcut) handed us its file: open it as Open
        // would, and come to the front.
        if (std::vector<std::string> forwarded; single_instance::Take(forwarded)) {
            for (const std::string& p : forwarded) {
                if (p.empty()) continue;
                LOG_INFO("Forwarded launch: %s", p.c_str());
                CloseBrowser();
                OpenChosenPath(p, /*play=*/true);  // a folder: its slideshow, as on the command line
            }
            if (SDL_Window* w = window_.SdlWindow()) {
                SDL_RestoreWindow(w);
                SDL_RaiseWindow(w);
            }
#if defined(_WIN32)
            if (HWND hwnd = (HWND)window_.NativeHandle()) SetForegroundWindow(hwnd);
#endif
            activity = true;
        }
        if (window_.TakeHelpRequest()) {  // F1 / '?': the shortcuts panel (#251)
            uiState_.helpOpen = !uiState_.helpOpen;
            activity = true;
        }
        // Esc closes the shortcuts panel (#251), backs out of a slideshow from the media
        // browser to it (#252), else quits. An Esc that came in the same batch as the key that
        // opened the browser or Settings arrives here too, and closes what it opened (#276).
        window_.SetEscapeBacksOut(uiState_.helpOpen || (fromBrowserList_ && !browsing_));
        if (window_.TakeEscapeRequest()) {
            if (uiState_.helpOpen) uiState_.helpOpen = false;
            else if (fromBrowserList_ && !browsing_) BackToBrowser();
            else if (settingsPanel_.IsOpen()) settingsPanel_.Close();
#if MEDIAPLAYER_BROWSER
            else if (browsing_) CloseBrowser();
#endif
            activity = true;
        }
        if (window_.TakeTogglePauseRequest()) { TogglePlayback(); activity = true; }  // Space
        if (window_.TakePrevMediaRequest()) { RequestNavTransition(-1); activity = true; }  // Up
        if (window_.TakeNextMediaRequest()) { RequestNavTransition(+1); activity = true; }  // Down
        if (window_.TakeToggleSlideshowRequest()) { ToggleSlideshow(); activity = true; } // 'S'
        if (window_.TakeToggleMuteRequest()) { ToggleMute(); activity = true; }            // 'M'
        if (window_.TakeCycleLayoutRequest()) { CycleLayoutOverride(); activity = true; }  // 'L'
        VrHandleInput(activity);  // VR viewer (#155): drag / wheel / arrows / R / P
        if (window_.TakeConvertRequest()) { SetConvert(!lift_.On(), "key"); activity = true; }  // Shift+L
        if (window_.TakeToggleCameraRequest()) { ToggleLive(); activity = true; }          // 'C'
        if (window_.TakeOpenUrlRequest()) { OpenUrlPrompt(); activity = true; }            // Ctrl+U
        // Camera hot-plug events (only arrive once the camera subsystem is up).
        if (std::vector<std::pair<uint32_t, uint32_t>> camEv; window_.TakeCameraEvents(camEv)) {
            for (const auto& ev : camEv) {
                if (ev.first == SDL_EVENT_CAMERA_DEVICE_REMOVED && isLive_ && LiveIsCamera() &&
                    ev.second == camera_.DeviceId()) {
                    camera_.NotifyRemoved();
                } else if (ev.first == SDL_EVENT_CAMERA_DEVICE_ADDED &&
                           uiState_.cameraComboWasOpen) {
                    RefreshCameraList(false);
                }
            }
            activity = true;
        }
        if (window_.TakeMouseLeft()) {
#if MEDIAPLAYER_PRO
            proHideStrip_ = true;
#endif
            // Cursor left the window — drop the UI now (push idle past the hide threshold).
            lastActivity_ =
                nowT - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                           std::chrono::duration<double>(kIdleHideSeconds + 1.0));
        }
        if (activity) lastActivity_ = nowT;
        {
            const bool plainClick = window_.TakePlainClick();
#if MEDIAPLAYER_PRO
            // Pro: a plain click on the picture drops the transport strip at once. ImGui's
            // hover state is from the last frame, which is the frame the user clicked on;
            // an open popup also counts as "wants the mouse", so the click that closes a
            // dropdown is a click on the UI.
            if (plainClick && !imgui_.WantCaptureMouse()) proHideStrip_ = true;
#else
            (void)plainClick;
#endif
            (void)ctrlClicked;
        }
        xr_.PollEvents();
        if (xr_.TakeModeChanged()) OnRenderingModeChanged();

        // Open-file results: the workspace picker completion (drained by PollEvents)
        // and the native dialog (parked off-thread). Either may yield a new path.
        // Either picker is an explicit "load this one thing" gesture, so it retires any
        // playlist a multi-file drop installed and the directory scan resumes (#44).
        std::string picked;
        if (xr_.TakePickedFile(picked)) {
            openFilePending_ = false;
            if (!picked.empty()) OpenChosenPath(picked);
        }
        bool gotNative = false;
        {
            std::lock_guard<std::mutex> lk(nativePathMutex_);
            if (hasNativePath_) { hasNativePath_ = false; picked = nativePath_; gotNative = true; }
        }
        if (gotNative) {
            openFilePending_ = false;
            nativeDialogUp_ = false;
            if (pinPickPending_) {
                // The browser's "Add folder...": pin it, and the browser shows it (#252).
                pinPickPending_ = false;
#if MEDIAPLAYER_BROWSER
                if (!picked.empty() && browser_) {
                    pinned_.Add(picked);
                    if (!pinnedFile_.empty()) pinned_.Save(pinnedFile_);
                    browserProvider_->SetPinned(pinned_.Items());
                    browser_->Refresh();
                    ShowToast("Pinned");
                }
#endif
            } else if (!picked.empty()) {
                OpenChosenPath(picked);  // outside the lock
            }
        }
        // Test hook: exercise the media-swap path without a dialog.
        if (openAfterPath_ && !openedAfter_ && frames_ > 150) {
            openedAfter_ = true;
            playlistFixed_ = false;
            // Test: pause the playing video first (a pause must not carry over to the new file).
            if (const char* p = std::getenv("MEDIAPLAYER_OPEN_AFTER_PAUSED"); p && *p && *p != '0' && isVideo_ &&
                !video_.Paused()) {
                TogglePlayback();
            }
            ReloadMedia(openAfterPath_);
        }

        PollLive();
        PollStream();
        if (xr_.IsRunning()) {
            renderer_.NoteStage(RenderStage::Pump, StageMs(loopT0));
            RenderOneFrame();
            const StageClock::time_point loopEnd = StageClock::now();
            renderer_.EndStageLoop(StageMs(loopT0, loopEnd));
            if (!renderer_.LastSlowLoop().empty()) LOG_WARN("slow frame: %s", renderer_.LastSlowLoop().c_str());
            loopT0 = loopEnd;
        } else {
            loopT0 = StageClock::now();  // not rendering: nothing to time
        }
    }

    LOG_INFO("Exiting render loop after %llu frames (%llu rendered, userQuit=%d xrExit=%d)",
             (unsigned long long)frames_, (unsigned long long)rendered_,
             !keepRunning, xr_.ExitRequested());
    return 0;
}

void App::RenderOneFrame() {
    // The live-resize event watch can call us during the modal loop (and SDL may
    // fire an EXPOSED before the session is running). Skip when not running, and
    // never re-enter — OpenXR's wait/begin/end frame ordering must stay strict.
    if (!xr_.IsRunning() || inRenderFrame_) return;
    inRenderFrame_ = true;
    struct Guard { bool& f; ~Guard() { f = false; } } guard{inRenderFrame_};
    // INV-4.10: the video upload, the atlas pass and the HUD pass all record into ONE
    // frame command buffer that is submitted once. The normal path calls SubmitFrame()
    // explicitly before releasing the HUD / atlas images; this backstop covers every
    // early return (e.g. xrBeginFrame failing after an upload was recorded) so a
    // recorded frame is never left open. No-op when nothing is open. It commits a frame
    // staged off the render thread first (normally already committed after BeginFrame), so
    // no copy of a ring frame outlives this call.
    struct SubmitGuard {
        VulkanRenderer& r;
        ~SubmitGuard() {
            r.CommitUpload();
            r.SubmitFrame();
        }
    } submitGuard{renderer_};

    // Advance UI fades + the slideshow machine (may swap media at a fade's mid-black).
    TickUi();
    PollCloudFetch();  // a cloud download finished: open the file (#252)
    PollDeoVr();       // a DeoVR library arrived: open what it lists

    // Mode chip at start-up: name the mode the session came up in, once. Skipped when a
    // request is about to change it anyway (MEDIAPLAYER_START_MODE, Pro's auto-3D) - the
    // mode-changed event names the new one - and while the idle screen borrows a flat
    // mode, which is handed back (and so named) when media opens.
    if (!initialModeToastDone_ && xr_.HasRenderingModes()) {
        initialModeToastDone_ = true;
        const bool startModeWillChange =
            startMode_ >= 0 && !startModeRequested_ && (uint32_t)startMode_ != xr_.CurrentModeIndex();
        if (!startModeWillChange && pendingModeRequest_ < 0 && idleModeRequested_ < 0) ToastRenderingMode();
    }

    if (startMode_ >= 0 && !startModeRequested_) {
        xr_.RequestMode((uint32_t)startMode_);
        startModeRequested_ = true;
    }

    // Idle-screen mode borrow (#64), issued here rather than at the edge that queued
    // it: LoadIdleLogo() runs during Init, when the session exists but is not yet
    // running, and a mode request then is dropped.
    if (pendingModeRequest_ >= 0) {
        xr_.RequestMode((uint32_t)pendingModeRequest_);
        pendingModeRequest_ = -1;
    }

    // Pull the latest decoded video frame (if any) and upload its YUV planes — the GPU
    // does the colour convert + downscale, so no swscale ran on the decode thread.
    // The live camera (#90) publishes into a FrameRing of its own, so it rides the same
    // upload path. Freeze = stop acquiring: the last uploaded texture keeps drawing.
    // A stream (#93) is video_ in live mode: same ring, same freeze-by-not-acquiring.
    // Held from what is OPEN, not from what this frame draws (#276): the media browser, the
    // Settings window (#265), or a menu / popup / text field the transport UI had open when it
    // last drew. A frame that draws no UI (shouldRender false around the browser's mode switch,
    // no HUD image) used to release it, and an Esc on the next pump then quit the player.
    window_.SetKeyboardCaptured(KeyboardHeldByUi());
    FrameRing* ring = isLive_     ? (livePaused_ ? nullptr : &live_->Ring())
                      : isStream_ ? (streamPaused_ ? nullptr : &video_.Ring())
                                  : (isVideo_ ? &video_.Ring() : nullptr);
    // Off-thread upload (rhi/AsyncUpload): the upload thread copies this ring's waiting frames
    // into staging ahead of the take (queue mode, the live sources), and a frame taken below
    // on demand. The frame stays ours (no AcquireLatest) until CommitUpload after BeginFrame.
    renderer_.SetUploadSource(ring);
    if (ring) {
        // Stage "upload": this block, less the Pro hooks and the auto-convergence sampling
        // inside it, which are stages of their own (nestedMs).
        const StageClock::time_point upload0 = StageClock::now();
        double nestedMs = 0.0;
        if (const FrameRing::Frame* vf = ring->AcquireLatest()) {
            if (ring == &video_.Ring()) convertLastFrame_ = vf;  // a clip's frames only (not the camera's)
            // Off-thread upload: hand the frame over first, so an on-demand copy also runs
            // while the hooks below do. Only a frame that will be uploaded: not a zero-copy one,
            // and not while a converted picture is bound. The hooks can unbind it (a size
            // change) but never bind one, so a frame not staged here is staged below if needed.
            const bool stageNow = !vf->gpu && !convertBound_;
            const bool staged = stageNow && renderer_.StageFrame(ring, *vf);
#if MEDIAPLAYER_PRO
            {
                // Pro: timecode, measured delay and the rig checks see every uploaded frame.
                const StageClock::time_point pro0 = StageClock::now();
                pro::Station& station = pro_.GetStation();
                station.OnFrame(*vf, layout_, isLive_, isLive_ ? live_->GetStats().eyeOffsetFrames : -1,
                                swapEyes_ != mediaEyeSwap_);  // rig checks measure the eyes as shown
                const StageClock::time_point pro1 = StageClock::now();
                pro_.OnFrame(*vf, layout_);  // scopes, pixel probe, colour-space burn-in
                const StageClock::time_point pro2 = StageClock::now();
                // The station's rest (alert log, delay) is "other".
                renderer_.NoteStage(RenderStage::Rig, station.LastRigMs());
                renderer_.NoteStage(RenderStage::Thumbs, station.LastThumbMs());
                renderer_.NoteStage(RenderStage::Scopes, StageMs(pro1, pro2));
                nestedMs += StageMs(pro0, pro2);
            }
#endif
            const auto sampleAutoConv = [&] {
                const StageClock::time_point ac0 = StageClock::now();
                SampleAutoConv(*vf);
                const double ms = StageMs(ac0);
                renderer_.NoteStage(RenderStage::AutoConv, ms);
                nestedMs += ms;
            };
            if (isLive_) {
                OnLiveFrame(*vf);
                sampleAutoConv();  // ~5 Hz; downsample only, measured on the worker
            } else if (isStream_) {
                SettleLiveLayout(*vf, "Stream");
                sampleAutoConv();  // streams converge like the camera (#93 follow-up)
            } else if (isVideo_) {
                sampleAutoConv();  // a playing clip converges like a stream (Part of #128)
            }
            // "Convert to 3D": hand the frame to the converter (latest-wins, one in flight).
            // While a converted picture is bound it REPLACES the source, so the source frame
            // is not uploaded; a stalled converter freezes on its last good picture.
            if (lift_.On()) SubmitConvertFrame(*vf, SteadySeconds());
            bool bound = convertBound_;
#if defined(_WIN32)
            // Zero-copy (#28): a GPU frame carries a shared RGBA texture handle (the producer
            // converted NV12->RGBA on the D3D side) — bind it directly. Falls back to the CPU
            // upload if the import fails.
            // MEDIAPLAYER_ZEROCOPY_10BIT: a packed Y'CbCr texture carries its range / matrix and
            // takes the HDR tags below, as a CPU frame does.
            bool packedBound = false;
            if (!bound && vf->gpu && vf->gpuSharedHandle) {
                bound = renderer_.BindSharedRGBA(vf->gpuSharedHandle, (uint32_t)vf->width,
                                                 (uint32_t)vf->height, vf->gpuPackedYuv, vf->gpuPacked10,
                                                 vf->fullRange, (int)vf->matrix);
                packedBound = bound && vf->gpuPackedYuv;
                // MEDIAPLAYER_ZEROCOPY_FENCE: the producer did not CPU-wait this frame; our GPU
                // waits its ready fence instead.
                if (bound && vf->gpuFenceValue)
                    renderer_.SetSharedFence(vf->gpuReadyFence, vf->gpuReadFence, vf->gpuFenceGen,
                                             vf->gpuFenceValue);
            }
#else
            const bool packedBound = false;
#endif
            if (bound && staged) renderer_.CancelStagedFrame();  // (cannot happen: see stageNow)
            if (!bound) {
                // Staged off the render thread above (copied ahead, or on demand while we went
                // on), recorded at CommitUpload; else (MEDIAPLAYER_ASYNC_UPLOAD=0, no free slot,
                // a frame not staged above) staged now or copied here.
                const bool i420 = (vf->format == PixFormat::I420);
                if (!staged && vf->format == PixFormat::V210) {  // raw v210 (#238): decoded on the GPU
                    if (stageNow || !renderer_.StageFrame(ring, *vf)) renderer_.UploadV210(*vf);
                } else if (!staged && (stageNow || !renderer_.StageFrame(ring, *vf)))
                    renderer_.UploadYUV(vf->plane[0].data(), vf->plane[1].data(),
                                        i420 ? vf->plane[2].data() : nullptr, (uint32_t)vf->width,
                                        (uint32_t)vf->height,
                                        i420 ? 0 : vf->format == PixFormat::P016 ? 2 : 1, vf->fullRange,
                                        (int)vf->matrix);  // the frame's colour tag (BT.709 default)
            }
#if MEDIAPLAYER_PRO
            if (!bound || packedBound) {
                // HDR (#134): the shader maps HLG / PQ / scene-linear EXR to the SDR panel. A
                // live source tags HDR but not primaries; HDR on the BT.2020 matrix is BT.2020.
                const bool hdr = vf->transfer == ColorTransfer::HLG || vf->transfer == ColorTransfer::PQ;
                renderer_.SetSourceHdr((int)vf->transfer,
                                       vf->primaries2020 || (hdr && vf->matrix == ColorMatrix::BT2020),
                                       vf->peakNits);
            }
#else
            (void)packedBound;
#endif
        }
        renderer_.NoteStage(RenderStage::Upload, StageMs(upload0) - nestedMs);
    }

    if (!inputRequestAtStart_.empty() && rendered_ == 60) {  // MEDIAPLAYER_INPUT_REQUEST
        const size_t eq = inputRequestAtStart_.find('=');
        XrInputRoleFamilyDXR fam;
        if (eq != std::string::npos && input::ParseFamily(inputRequestAtStart_.substr(0, eq), fam))
            SetInputProvider(fam, inputRequestAtStart_.substr(eq + 1), /*persist=*/false, "env");
        inputRequestAtStart_.clear();
    }
    if (convertAtStart_ && rendered_ >= 30 && rendered_ % 60 == 30) {  // MEDIAPLAYER_CONVERT
        // No XR_DXR_lift at all: nothing will ever come, and no toast either.
        if (!convertProviderAtStart_.empty() && lift_.HasCandidates() &&
            SetConvertProvider(convertProviderAtStart_, "env").empty())
            convertProviderAtStart_.clear();
        if (lift_.GetAvailability() == lift::Availability::Hidden || SetConvert(true, "env") ||
            rendered_ > 1200)
            convertAtStart_ = false;
    }
#if !MEDIAPLAYER_PRO
    // The switch turned a 2D file to 3D: the next 2D files walked to convert too.
    if (stickConvert_ && hasMedia_ && !lift_.On() && stickConvertTried_ != currentMediaPath_ && ConvertEligible() &&
        lift_.GetAvailability() == lift::Availability::Enabled) {
        stickConvertTried_ = currentMediaPath_;
        SetConvert(true, "2D/3D switch, kept while walking");
    }
#endif
    PumpConvert(SteadySeconds());  // "Convert to 3D": poll + upload a landed result (no-op off)
    {
        const StageClock::time_point ac0 = StageClock::now();
        SampleAutoConvStatic();  // a still / a paused clip: measured once per change (Part of #128)
        TickAutoConv();  // smoothed auto-convergence shift (#92); exactly 0 while never enabled
        renderer_.NoteStage(RenderStage::AutoConv, StageMs(ac0));
    }
    UpdateDepthCursor();

    XrSession::Frame frame;
    // xrWaitFrame is where the display paces us; the renderer's perf window subtracts it
    // from the frame time to get the render thread's own (rhi/RenderPerf.h). XrSession
    // times it alone; the rest of BeginFrame (xrBeginFrame, xrLocateViews, the swapchain
    // image acquire / wait) is the xr_begin stage.
    const StageClock::time_point begin0 = StageClock::now();
    const bool begun = xr_.BeginFrame(frame);
    renderer_.NoteXrWait(frame.waitFrameMs);
    renderer_.NoteStage(RenderStage::XrBegin, StageMs(begin0) - frame.waitFrameMs);
    {
        // The frame staged above: its copy ran on the upload thread meanwhile (the Pro hooks,
        // xrWaitFrame); record its GPU copy now, waiting only for what is left of the copy.
        // Before the `begun` check, as the synchronous upload was recorded before BeginFrame.
        // Part of the upload stage. After it the ring frame is no longer read.
        const StageClock::time_point commit0 = StageClock::now();
        renderer_.CommitUpload();
        renderer_.NoteStage(RenderStage::Upload, StageMs(commit0));
    }
    if (!begun) return;

    XrSession::ViewRect rects[XrSession::kMaxViews];          // full per-view tiles (submitted)
    bool gridPending = false;  // the browser's 3D grid draws the atlas, after the HUD (#252)
    XrSession::ViewRect contentRects[XrSession::kMaxViews];   // aspect-fit content within each tile

    if (frame.shouldRender) {
        // Stage "draw": the geometry and the recorded draw, less Pro's Tick (pro_tick).
        const StageClock::time_point draw0 = StageClock::now();
        double proTickMs = 0.0;
        // Each active view's tile = canvas_px * mode.viewScale, so the rects we clear
        // and submit match what the runtime samples.
        uint32_t canvasW = 0, canvasH = 0;
        window_.PixelSize(canvasW, canvasH);
        xr_.ComputeViewRects(canvasW, canvasH, rects);

        // Map the 2-view source onto the N display views by eye-X vs the views' center
        // (collapsed untracked eyes all get the left half: see media/EyeAssign.h).
        float eyeX[XrSession::kMaxViews];
        float minX = frame.views[0].pose.position.x;
        float maxX = minX;
        for (uint32_t v = 0; v < frame.viewCount; ++v) {
            const float x = frame.views[v].pose.position.x;
            eyeX[v] = x;
            if (x < minX) minX = x;
            if (x > maxX) maxX = x;
        }
        const float centerX = 0.5f * (minX + maxX);

        ClearColor colors[XrSession::kMaxViews];
        ViewUV uvs[XrSession::kMaxViews];
        bool isLeftView[XrSession::kMaxViews];
        for (uint32_t v = 0; v < frame.viewCount; ++v) {
            // 'X' swaps which SBS half each eye samples (XOR the geometric L/R).
            // mediaEyeSwap_ is the container's word that the packing is R|L; XOR it in so
            // it composes with the user's X toggle instead of overriding it.
            const bool isLeft =
                eyes::IsLeftView(eyeX, frame.viewCount, v) != (swapEyes_ != mediaEyeSwap_);
            isLeftView[v] = isLeft;
            colors[v] = isLeft ? kLeftImage : kRightImage;  // RED|BLUE fallback
            // Mono AND Dual both sample the WHOLE source per eye: mono because there
            // is one picture, Dual because each eye's picture lives in its own
            // container track and this leg only ever decoded the first of them (the
            // `abl` left view). Slicing a Dual frame in half would show half a
            // left-eye picture to each eye. The Android leg is where Dual actually
            // renders stereo (two decoders); here it degrades to flat-left.
            // A bound "Convert to 3D" result is two full-width eyes side by side: sample it
            // as SBS-full while layout_ stays Mono (contentAspect_ is the mono frame's).
            if ((layout_ == StereoLayout::Mono || layout_ == StereoLayout::Dual) &&
                !convertBound_) {
                uvs[v] = {0.0f, 0.0f, 1.0f, 1.0f};
            } else {
                // A converted mono picture is two eyes side by side (SBS-full).
                const packing::EyeRect e =
                    packing::Eye(convertBound_ && !packing::IsPacked(layout_) ? StereoLayout::SbsFull : layout_,
                                 isLeft);
                uvs[v] = ViewUV{e.x, e.y, e.w, e.h};
            }
        }

#if MEDIAPLAYER_PRO
        // Pro: QC view mode + pan/zoom rewrite the source rects; the grade (exposure, CDL,
        // LUT) and the QC shader mode are pushed to the renderer here, before the draw.
        {
            const bool stereoSrc =
                (layout_ != StereoLayout::Mono && layout_ != StereoLayout::Dual) || convertBound_;
            if (!VrActive())  // the VR viewer owns pan / zoom (#155)
                pro_.ApplyViewTransform(uvs, frame.viewCount, stereoSrc && hasMedia_ && !isLogo_,
                                        swapEyes_ != mediaEyeSwap_, packing::IsTb(layout_));
            const StageClock::time_point tick0 = StageClock::now();
            pro_.Tick(ProStatus());
            proTickMs = StageMs(tick0);
            renderer_.NoteStage(RenderStage::ProTick, proTickMs);
        }
#endif
        // Diagnostic: dump the per-view geometry once per mode change.
        const char* mode = xr_.ActiveModeName();
        if (mode != prevMode_) {
            prevMode_ = mode;
            LOG_INFO("Mode '%s': %u views, centerX=%.4f, canvas=%ux%u, tile=%ux%u",
                     mode, frame.viewCount, centerX, canvasW, canvasH, rects[0].w, rects[0].h);
        }

#if MEDIAPLAYER_BROWSER
        // The browser: its mode, and whether the 3D grid draws the atlas this frame. It
        // does so after the HUD is laid out (below), at the rects of THIS frame's tiles.
        if (browsing_) {
            // Test: MEDIAPLAYER_BROWSER_3D_AT=<frame> turns the 3D filter on mid-run, as a
            // click on "3D" would (#252: a hang reported after that click).
            static const long k3dAt = [] {
                const char* f = std::getenv("MEDIAPLAYER_BROWSER_3D_AT");
                return f ? std::atol(f) : 0L;
            }();
            if (k3dAt > 0 && (long)rendered_ == k3dAt && browser_) {
                LOG_INFO("test: 3D filter on at frame %ld", k3dAt);
                browser_->SetDepthFilter(browser::DepthFilter::Only3D);
            }
            // Test: MEDIAPLAYER_BROWSER_GOTO=<source> at MEDIAPLAYER_BROWSER_GOTO_AT=<frame>,
            // as a click on that source in the sidebar.
            static const long kGotoAt = [] {
                const char* f = std::getenv("MEDIAPLAYER_BROWSER_GOTO_AT");
                return f ? std::atol(f) : 0L;
            }();
            if (kGotoAt > 0 && (long)rendered_ == kGotoAt && browser_) {
                if (const char* g = std::getenv("MEDIAPLAYER_BROWSER_GOTO")) {
                    LOG_INFO("test: go to '%s' at frame %ld", g, kGotoAt);
                    browser_->SetStartSource(g);
                }
            }
            RequestBrowserMode();
            if (browser_) browser_->SetStereo(GridStereo(frame.viewCount), xr_.ActiveViewScaleX());
            gridPending = GridStereo(frame.viewCount);
        }
#endif
        if (gridPending) {
            // drawn after the HUD
        } else if (renderer_.HasTexture()) {
            // Match the content's shorter side to the tile's shorter side (crop the
            // longer axis), then scale into each tile (handles non-uniform modes).
            const float sx = xr_.ActiveViewScaleX();
            const float sy = xr_.ActiveViewScaleY();
            // #135: Pro's target-screen preview scales the picture about its centre (the
            // tile scissor crops it when it grows past the tile), for the viewer's distance.
            UpdateViewerDistance(frame.views, std::min(frame.viewCount, frame.locatedCount), canvasW);
            const XrSession::ViewRect viewFit = TargetScaled(MatchMinRect({0, 0, canvasW, canvasH}, FitAspect()));
            const int32_t lbx = (int32_t)((float)viewFit.x * sx);  // horizontal inset of the content
            // Convergence = horizontal image translation: shift the two eyes' content
            // oppositely within their tiles, moving the zero-disparity plane. A LIF's
            // baked convergence (mediaConvergence_, scaled 0.5 to match the reference
            // per-eye shift) lands it at the author's intended plane; convergence_ trims.
            // Auto-convergence (#92) adds its own shift, which is a fraction of the EYE's
            // on-screen width (contentW), converted here to the tile fraction the others use.
            // The first two are fractions of the tile, so Pro's target-screen preview scales
            // them with the picture: parallax from convergence then keeps its share of the
            // picture, as the picture's own parallax does.
            const float convBase = (convergence_ + 0.5f * mediaConvergence_) * proPictureScale_;
            const float contentW = (float)viewFit.w * sx;
            const float autoShift = autoConvergence_ + MediaAutoShift();
            int32_t cdx[XrSession::kMaxViews];
            for (uint32_t v = 0; v < frame.viewCount; ++v) {
                const float conv =
                    convBase + autoShift * contentW / (float)std::max(1u, rects[v].w);
                cdx[v] = autoconv::ConvergenceShiftPx(conv, rects[v].w, isLeftView[v]);
                contentRects[v].x = rects[v].x + cdx[v] + lbx;
                contentRects[v].y = rects[v].y + (int32_t)((float)viewFit.y * sy + 0.5f);
                contentRects[v].w = (uint32_t)((float)viewFit.w * sx + 0.5f);
                contentRects[v].h = (uint32_t)((float)viewFit.h * sy + 0.5f);
            }
            if (VrActive()) {
                // VR viewer (#155): each view samples its eye through the sphere. The
                // convergence shift becomes a horizontal lens shift of the window (still a
                // rectified pair, and the scene continues past the edge, so there is no
                // de-occlusion strip): the content rect stays put and cdx goes to 0.
                const float hfov = VrFovDeg();
                const float aspect = (float)viewFit.w / (float)std::max(1u, viewFit.h);
                const bool stereo = VrStereo();
                const vr::Model model = vr::ModelFor(vrProj_, stereo);
                for (uint32_t v = 0; v < frame.viewCount; ++v) {
                    const float shift = (float)cdx[v] / (float)std::max(1u, contentRects[v].w);
                    contentRects[v].x -= cdx[v];
                    cdx[v] = 0;
                    const vr::EyeWindow w = vr::ComputeWindow(vrProj_, stereo, vrView_, hfov, aspect, shift);
                    ViewUV u{w.x0, w.y0, w.sx, w.sy};
                    // The other eye's window differs only by the opposite shift (Pro QC views).
                    u.otherDX = 2.0f * shift * w.sx;
                    u.vrMode = vr::PackModeFlags(vrProj_, model, layout_, stereo && !isLeftView[v], vrFisheyeFovDeg_,
                                                 vrCubePadPx_);
                    u.vrPitch = w.pitchRad;
                    u.vrHeading = vr::PackHeading(w.headingRad);
                    uvs[v] = u;
                }
            }

            // The common window (media/EdgeCrop.h): show only where BOTH eyes have picture.
            // winX0..winX1 / winY0..winY1 = the unshifted picture clamped to the tile, the
            // same tile-relative window for both eyes (so the letterbox stays symmetric).
            // The picture and its shift are enlarged by Zoom(w) about the window's centre,
            // and both eyes are clipped to the span they share, so a shift past what the
            // capped w covers leaves black in both eyes, never a strip seen by one eye.
            int32_t winX0[XrSession::kMaxViews], winX1[XrSession::kMaxViews];
            int32_t winY0[XrSession::kMaxViews], winY1[XrSession::kMaxViews];
            float edgeW = 0.0f;
            {
                // The largest per-eye shift this picture can show: a camera clip's whole
                // per-frame track (one w for the clip, so the picture does not breathe as
                // it plays), a live feed / stream a fixed allowance (auto-convergence moves
                // all the time), a still exactly what it shows now (follows the slider).
                float autoLo = autoShift, autoHi = autoShift;
                if (isVideo_ && !dxrClipCurve_.Empty() && MediaAutoShiftOn()) {
                    float lo = 0.0f, hi = 0.0f;
                    dxrClipCurve_.Range(lo, hi);
                    if (swapEyes_ != mediaEyeSwap_) {  // MediaAutoShift negates the curve
                        const float nlo = -hi;
                        hi = -lo;
                        lo = nlo;
                    }
                    autoLo = std::min(autoShift, autoConvergence_ + lo);
                    autoHi = std::max(autoShift, autoConvergence_ + hi);
                }
                const bool streaming = isLive_ || isStream_;
                for (uint32_t v = 0; v < frame.viewCount; ++v) {
                    const XrSession::ViewRect& cr = contentRects[v];
                    const int32_t ux = rects[v].x + lbx;  // the unshifted picture's left edge
                    winX0[v] = std::max(ux, rects[v].x);
                    winX1[v] = std::min(ux + (int32_t)cr.w, rects[v].x + (int32_t)rects[v].w);
                    winY0[v] = std::max(cr.y, rects[v].y);
                    winY1[v] = std::min(cr.y + (int32_t)cr.h, rects[v].y + (int32_t)rects[v].h);
                    if (VrActive() || winX1[v] <= winX0[v]) continue;
                    const float base = convBase * (float)rects[v].w;
                    const float shift = streaming
                        ? std::fabs(base) + edgecrop::StreamShiftPx((float)cr.w)
                        : std::max(std::fabs(base + autoLo * contentW), std::fabs(base + autoHi * contentW));
                    edgeW = std::max(edgeW, edgecrop::CropFor((float)cr.w, (float)(winX1[v] - winX0[v]), shift));
                }
                const float z = edgecrop::Zoom(edgeW);
                for (uint32_t v = 0; v < frame.viewCount && edgeW > 0.0f; ++v) {
                    XrSession::ViewRect& cr = contentRects[v];
                    const float cx = (float)(rects[v].x + lbx) + 0.5f * (float)cr.w;  // unshifted centre
                    const float cy = (float)cr.y + 0.5f * (float)cr.h;
                    cdx[v] = (int32_t)std::lround((float)cdx[v] * z);
                    cr.w = (uint32_t)std::lround((float)cr.w * z);
                    cr.h = (uint32_t)std::lround((float)cr.h * z);
                    cr.x = (int32_t)std::lround(cx - 0.5f * (float)cr.w) + cdx[v];
                    cr.y = (int32_t)std::lround(cy - 0.5f * (float)cr.h);
                }
            }
            edgeCrop_ = edgeW;

#if MEDIAPLAYER_PRO
            {
                // The picture in window points (pointer mapping) and per-eye tile pixels (1:1).
                uint32_t pw = 0, ph = 0;
                window_.PointSize(pw, ph);
                const float k = canvasW ? (float)pw / (float)canvasW : 1.0f;
                // The edge crop enlarges the picture about its centre (pointer mapping
                // follows; the window clips it back to the rect it had).
                const float ky = canvasH ? (float)ph / (float)canvasH : 1.0f;
                const float ez = edgecrop::Zoom(edgeW);
                proPicW_ = (float)viewFit.w * k * ez;
                proPicH_ = (float)viewFit.h * ky * ez;
                proPicX_ = ((float)viewFit.x + 0.5f * (float)viewFit.w) * k - 0.5f * proPicW_;
                proPicY_ = ((float)viewFit.y + 0.5f * (float)viewFit.h) * ky - 0.5f * proPicH_;
                proTileContentW_ = (float)contentRects[0].w;
                // Parallax is right x - left x and the shift is +left, -right: convergence
                // moves the shown parallax by -2 x the shift, in % of the picture's width.
                proParallaxOffsetPct_ =
                    contentW > 0.0f && frame.viewCount > 0
                        ? -200.0f * (convBase * (float)rects[0].w + autoShift * contentW) / contentW
                        : 0.0f;
            }
#endif
            // Build the draw list: each eye's content quad, clipped to the common window
            // (above) intersected with the span both eyes share. Nothing is drawn where
            // only one eye would have picture: that stays black in both.
            XrSession::ViewRect drawVp[XrSession::kMaxViews];
            XrSession::ViewRect drawClip[XrSession::kMaxViews];
            ViewUV drawUv[XrSession::kMaxViews];
            uint32_t n = 0;
            int32_t maxShift = 0;
            for (uint32_t v = 0; v < frame.viewCount; ++v) maxShift = std::max(maxShift, std::abs(cdx[v]));
            for (uint32_t v = 0; v < frame.viewCount; ++v) {
                const XrSession::ViewRect& cr = contentRects[v];
                // The unshifted, enlarged picture less the largest shift either way.
                const int32_t ux0 = cr.x - cdx[v] + maxShift;
                const int32_t ux1 = cr.x - cdx[v] + (int32_t)cr.w - maxShift;
                const int32_t wx0 = std::max(winX0[v], ux0);
                const int32_t wx1 = std::min(winX1[v], ux1);
                drawVp[n] = cr;
                drawClip[n] = {wx0, winY0[v], (uint32_t)std::max(0, wx1 - wx0),
                               (uint32_t)std::max(0, winY1[v] - winY0[v])};
                drawUv[n] = uvs[v];
                ++n;
            }
            renderer_.DrawViews(frame.imageIndex, drawVp, drawClip, drawUv, n);
        } else if (hasMedia_) {
            const ClearColor black[XrSession::kMaxViews] = {};  // video warming up
            renderer_.ClearViews(frame.imageIndex, black, rects, frame.viewCount);
        } else {
            renderer_.ClearViews(frame.imageIndex, colors, rects, frame.viewCount);
        }
        renderer_.NoteStage(RenderStage::Draw, StageMs(draw0) - proTickMs);
        ++rendered_;

        if (dumpPath_ && !dumped_ && rendered_ >= dumpFrame_) {
            // Prefer the runtime-owned atlas capture (compositor-owned swapchain makes the
            // app-side readback unreliable); fall back to the local readback if absent.
            if (xr_.HasAtlasCapture()) {
                std::string prefix = dumpPath_;
                if (prefix.size() > 4 && prefix.compare(prefix.size() - 4, 4, ".png") == 0)
                    prefix.resize(prefix.size() - 4);
                xr_.CaptureAtlas(prefix);
            } else {
                renderer_.DumpImage(frame.imageIndex, dumpPath_);
            }
            dumped_ = true;
        }
    }

    // Window-space HUD overlay: the ImGui UI (top bar + transport + toast + slideshow
    // dip) covering the whole window, or the CPU text HUD if ImGui is unavailable. The
    // ImGui path renders whenever anything is visible (fade / toast / transition); the
    // text fallback follows the SHIFT+TAB master toggle.
    XrSession::HudSubmit hud;
    const bool imguiReady = imgui_.Ready();
    // While the master toggle is on, keep submitting the (full-window, mostly-transparent)
    // HUD layer every frame so auto-hide is driven purely by alpha — no layer on/off that
    // could flicker or be held stale by the compositor. Stop only when master-off and
    // nothing transient (toast / slideshow dip) needs to show.
#if MEDIAPLAYER_PRO
    // MEDIAPLAYER_PRO_UI=0, an A/B of the UI's render-thread cost (docs/PRO.md, first check
    // 7): no HUD at all while a live source is up, as in the clean feed with nothing showing.
    const bool uiAllowed = proPerf_.ui || !isLive_;
#else
    const bool uiAllowed = true;
#endif
    const bool wantHud =
        frame.shouldRender && xr_.HasHud() && uiAllowed &&
        (imguiReady ? (browsing_ || showHud_ || settingsPanel_.IsOpen() || CloudFetchBusy() || uiState_.fadeAlpha > 0.001f || uiState_.toastAlpha > 0.001f ||
                       uiState_.transitionAlpha > 0.001f
#if MEDIAPLAYER_PRO
                       || pro_.KeepHudAwake()
#endif
                       )
                    : showHud_);
    if (wantHud) {
        uint32_t cw = 0, ch = 0;
        window_.PixelSize(cw, ch);
        // The HUD image is the window's pixel size, so the UI draws 1:1. It cannot be a
        // bigger image drawn into in part: the runtime's Vulkan compositor ignores the
        // layer's sub-image rect. A drag-resize rebuilds it at most 5x a second; in between,
        // the last one is stretched over the window.
        if (imguiReady && cw > 0 && ch > 0 && (cw != xr_.HudWidth() || ch != xr_.HudHeight()) &&
            SteadySeconds() - lastHudResize_ >= 0.2) {
            lastHudResize_ = SteadySeconds();
            vkDeviceWaitIdle(xr_.Device());
            if (xr_.ResizeHud(cw, ch))
                imgui_.RecreateTarget((VkFormat)xr_.HudFormat(), xr_.HudWidth(), xr_.HudHeight(),
                                      xr_.HudImages());
        }
        const float hudAR = (float)xr_.HudWidth() / (float)xr_.HudHeight();
        const float winAR = (ch > 0) ? (float)cw / (float)ch : 1.0f;

        if (imguiReady) imgui_.SetUiScale(window_.DisplayScale());
        uint32_t hudIdx = 0;
        const StageClock::time_point hudAcquire0 = StageClock::now();
        const bool hudAcquired = xr_.AcquireHudImage(hudIdx);
        renderer_.NoteStage(RenderStage::HudImage, StageMs(hudAcquire0));
        if (hudAcquired) {
            if (imguiReady) {
                const StageClock::time_point uiBuild0 = StageClock::now();
                // Laid out in window pixels, shown over the whole window. The SAME rect
                // drives the cursor remap below.
                hud.enabled = true;
                hud.x = 0.0f;
                hud.y = 0.0f;
                hud.width = 1.0f;
                hud.height = 1.0f;
                hud.disparity = kHudDisparity;
#if MEDIAPLAYER_PRO
                proHud_[0] = hud.x;
                proHud_[1] = hud.y;
                proHud_[2] = hud.width;
                proHud_[3] = hud.height;
#endif

                uint32_t pw = 0, phh = 0;
                window_.PointSize(pw, phh);
                imgui_.BeginFrame((float)pw, (float)phh, hud.x, hud.y, hud.width, hud.height);
                if (browsing_)
                    BuildBrowser();  // over the whole HUD, instead of the transport (#252)
                else
                    BuildTransportUI();
                BuildCloudFetchPanel();  // a cloud file downloading before it opens (#252)
#if MEDIAPLAYER_PRO
                // Pinned panels go out flat as well (Local2D layers over the same HUD image).
                for (const pro::ProController::FlatRect& r : pro_.FlatRects()) {
                    if (hud.flatCount >= XrSession::HudSubmit::kMaxFlat) break;
                    XrSession::HudSubmit::Rect& o = hud.flat[hud.flatCount++];
                    o.x = (int32_t)std::floor(r.x);
                    o.y = (int32_t)std::floor(r.y);
                    o.w = (int32_t)std::ceil(r.x + r.w) - o.x;
                    o.h = (int32_t)std::ceil(r.y + r.h) - o.y;
                }
                hud.windowPxW = cw;
                hud.windowPxH = ch;
                pro_.ClearFlatRects();
#endif
                const StageClock::time_point uiRender0 = StageClock::now();
                renderer_.NoteStage(RenderStage::UiBuild, StageMs(uiBuild0, uiRender0));
                imgui_.RenderToHud(hudIdx, renderer_.FrameCmd());  // joins the frame's command buffer
#if MEDIAPLAYER_BROWSER
                if (gridPending && browser_ &&
                    grid_.draw(renderer_.FrameCmd(), xr_.SwapchainImages()[frame.imageIndex], xr_.SwapchainWidth(),
                               xr_.SwapchainHeight(), rects[0].w, rects[0].h, xr_.ActiveTileColumns(),
                               frame.viewCount, browser_->Stereo()))
                    gridPending = false;
#endif
                // Desktop Linux: the pointer shape ImGui wants (I-beam over the URL
                // field, ...). The SDL backend does this itself elsewhere.
                window_.SetImGuiCursor(imgui_.MouseCursor());
                renderer_.NoteStage(RenderStage::UiRender, StageMs(uiRender0));
                if (dumpHudPath_ && dumpedHud_ && hudDumpAt_ != std::chrono::steady_clock::time_point{}) {
                    // #280: the dump's whole cost to the render loop, dump frame included
                    LOG_INFO("HUD dump: %.1f ms from the dump to the next HUD frame",
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hudDumpAt_)
                                 .count());
                    hudDumpAt_ = {};
                }
                if (dumpHudPath_ && !dumpedHud_ && rendered_ >= dumpFrame_) {
                    hudDumpAt_ = std::chrono::steady_clock::now();
                    renderer_.DumpExternalImage(xr_.HudImages()[hudIdx], xr_.HudWidth(),
                                                xr_.HudHeight(), dumpHudPath_);
                    dumpedHud_ = true;
                }
            } else {
                // CPU text-HUD fallback: top-left stats panel (pre-M4 behavior). Its raster
                // and upload count as ui_render.
                const StageClock::time_point textHud0 = StageClock::now();
                const uint32_t tileW = rects[0].w, tileH = rects[0].h;
                char stereo[200];
                std::snprintf(stereo, sizeof(stereo), "conv %+.3f  eyes %s%s%s%s", convergence_,
                              swapEyes_ ? "swapped" : "normal",
                              ((isLive_ && livePaused_) || (isStream_ && streamPaused_)) ? "  [FROZEN]"
                              : (isVideo_ && video_.Paused()) ? "  [PAUSED]" : "",
                              (LiveSource() || autoConvEnabled_) ? "\n" : "",
                              (LiveSource() || autoConvEnabled_) ? AutoConvHudText().c_str() : "");  // #92
                // The layout label carries its provenance ("— detected" / "— from
                // filename" / ...), so the buffer needs headroom over the old 320.
                const std::string layoutLabel = LayoutLabel();
                char text[512];
                if (isLive_) {
                    const LiveStats cs = live_->GetStats();
                    std::snprintf(text, sizeof(text),
                                  "%.0f FPS   %s\nLIVE %s %dx%d  %s  cam %.0f fps  age %.0f ms\n"
                                  "win %ux%u  tile %ux%u\n%s",
                                  fps_, xr_.ActiveModeName(), live_->DeviceName().c_str(),
                                  mediaW_, mediaH_, layoutLabel.c_str(), cs.deliveredFps,
                                  liveAgeMs_, cw, ch, tileW, tileH, stereo);
                } else if (isStream_) {
                    const VideoDecoder::StreamStats ss = video_.GetStreamStats();
                    std::snprintf(text, sizeof(text),
                                  "%.0f FPS   %s\nSTREAM %s %dx%d  %.0f fps  %.0f kbit/s  %s\n"
                                  "win %ux%u  tile %ux%u\n%s",
                                  fps_, xr_.ActiveModeName(), stream::UrlHost(streamUrl_).c_str(),
                                  mediaW_, mediaH_, ss.fpsIn, ss.kbps, LayoutLabel().c_str(), cw,
                                  ch, tileW, tileH, stereo);
                } else if (isVideo_) {
                    std::snprintf(text, sizeof(text),
                                  "%.0f FPS   %s\nsrc %dx%d  %s  %s/%s\nwin %ux%u  tile %ux%u\n%s",
                                  fps_, xr_.ActiveModeName(), mediaW_, mediaH_,
                                  layoutLabel.c_str(), video_.CodecName(),
                                  video_.BackendName(), cw, ch, tileW, tileH, stereo);
                } else if (hasMedia_) {
                    std::snprintf(text, sizeof(text),
                                  "%.0f FPS   %s\nsrc %dx%d  %s\nwin %ux%u  tile %ux%u\n%s", fps_,
                                  xr_.ActiveModeName(), mediaW_, mediaH_,
                                  layoutLabel.c_str(), cw, ch, tileW, tileH, stereo);
                } else {
                    std::snprintf(text, sizeof(text),
                                  "%.0f FPS   %s\nsrc %s\nwin %ux%u  tile %ux%u\n%s",
                                  fps_, xr_.ActiveModeName(),
                                  isLogo_ ? "DisplayXR idle logo" : "RED|BLUE test",
                                  cw, ch, tileW, tileH, stereo);
                }
                hud::RenderText(hudPixels_, (int)xr_.HudWidth(), (int)xr_.HudHeight(), text);
                renderer_.UploadToSwapchainImage(xr_.HudImages()[hudIdx], hudPixels_.data(),
                                                 xr_.HudWidth(), xr_.HudHeight());
                hud.enabled = true;
                hud.x = 0.012f;
                hud.y = 0.018f;
                hud.height = 0.125f;
                hud.width = hud.height * hudAR / winAR;
                hud.disparity = 0.0f;
                renderer_.NoteStage(RenderStage::UiRender, StageMs(textHud0));
            }
            // The frame's ONE submit (upload + atlas + HUD), no wait — BEFORE the HUD
            // image is released (the runtime composes on this same queue).
            const StageClock::time_point submit0 = StageClock::now();
            renderer_.SubmitFrame();
            const StageClock::time_point release0 = StageClock::now();
            renderer_.NoteStage(RenderStage::Submit, StageMs(submit0, release0));
            xr_.ReleaseHudImage();
            renderer_.NoteStage(RenderStage::HudImage, StageMs(release0));
        }
    } else if (frame.shouldRender) {
        // The UI is down by choice (clean feed, faded out): no menu or field is reachable, so
        // none holds the keyboard (#276). A frame merely skipped keeps the last answer.
        uiHoldsKeys_ = false;
    }

    if (gridPending) {
        // The 3D grid did not draw (no HUD this frame): the atlas still needs its pixels.
        const ClearColor black[XrSession::kMaxViews] = {};
        renderer_.ClearViews(frame.imageIndex, black, rects, frame.viewCount);
    }
    // No HUD this frame: the same single submit, before EndFrame releases the atlas image.
    const StageClock::time_point submit0 = StageClock::now();
    renderer_.SubmitFrame();
    const StageClock::time_point end0 = StageClock::now();
    renderer_.NoteStage(RenderStage::Submit, StageMs(submit0, end0));
    xr_.EndFrame(frame, rects, &hud);
    renderer_.NoteStage(RenderStage::XrEnd, StageMs(end0));
    ++frames_;
    UpdateFps();
}

// Fill the shared UI state from live player state and hand it the callbacks. The
// widgets themselves live in ui/TransportUI.cpp — shared verbatim with Android, so
// the two legs cannot drift apart.
void App::BuildTransportUI() {
    uiState_.hasMedia = hasMedia_;
    uiState_.isVideo = isVideo_;
    // Windowed, the file name is in the title bar (UpdateFps); full screen has none.
    uiState_.mediaFilename = (currentMediaPath_.empty() || !window_.IsFullscreen())
                                 ? std::string()
                                 : std::filesystem::path(currentMediaPath_).filename().string();
    uiState_.modeName = xr_.ActiveModeName() ? xr_.ActiveModeName() : "";
    uiState_.layoutName = convertBound_ ? kConvertedLayoutName
                          : VrActive()  ? std::string(vr::ProjectionName(vrProj_)) + " " + LayoutShortName()  // #155
                                        : LayoutShortName();
    uiState_.layoutTooltip = LayoutLabel();
    uiState_.layoutPinned = layoutPinned_;
    uiState_.positionSeconds = video_.PositionSeconds();
    uiState_.durationSeconds = video_.DurationSeconds();
    // "Paused" for the icon includes "ended" — a finished clip shows Play, not Pause.
    uiState_.paused = video_.Paused() || video_.Ended();
    uiState_.muted = muted_;
    uiState_.loop = video_.Loop();
    uiState_.openFilePending = openFilePending_;
    // Desktop top bar (#251): full screen, the shortcuts panel, the projection picker.
    uiState_.caps.fullscreen = true;
    uiState_.caps.help = true;
    uiState_.caps.projection = true;
    uiState_.isFullscreen = window_.IsFullscreen();
    FillProjectionPicker();

    // Live camera (#90). Slideshow has nothing to advance through while live, so its
    // icon is hidden; the bottom transport hides itself because isVideo is false.
    uiState_.caps.slideshow = !isLive_ && !isStream_;
    uiState_.isLive = isLive_;
    uiState_.livePaused = livePaused_;
    uiState_.liveDevice = isLive_ ? live_->DeviceName() : std::string();
    uiState_.liveStatus = isLive_ ? LiveStatusText() : std::string();
    uiState_.cameraFps = isLive_ ? live_->GetStats().deliveredFps : 0.0f;
    uiState_.panelFps = fps_;
    uiState_.frameAgeMs = (float)liveAgeMs_;
    uiState_.cameraCurrent = -1;
    for (size_t i = 0; isLive_ && LiveIsCamera() && i < cameraDevs_.size(); ++i)
        if (cameraDevs_[i].id == camera_.DeviceId()) uiState_.cameraCurrent = (int)i;
    if (isLive_) uiState_.mediaFilename.clear();
    uiState_.autoConvOn = autoConvEnabled_;
    uiState_.autoConvFile = !LiveSource() && AutoConvApplies();  // a stereo file (Part of #128)
    {
        char t[64];
        if (autoConvEnabled_)
            std::snprintf(t, sizeof(t), "Auto-conv: %s %+.1f%%",
                          autoconv::PolicyName(autoConvPolicy_), autoConvergence_ * 100.0f);
        else
            std::snprintf(t, sizeof(t), "Auto-conv: off");
        uiState_.autoConvLabel = t;
    }
    // "Convert to 3D" (XR_DXR_lift): drawn only for mono content on a runtime that offers
    // the extension; greyed with the reason while the conversion task cannot serve.
    {
        const lift::Availability av = lift_.GetAvailability();
        const lift::State st = lift_.GetState();
        uiState_.caps.convert = av != lift::Availability::Hidden && ConvertEligible();
        uiState_.convertOn = lift_.On();
        uiState_.convertEnabled = av == lift::Availability::Enabled || lift_.On();
        uiState_.convertWarming = st == lift::State::Warming;
        uiState_.convertUnavailable = st == lift::State::Unavailable;
        const std::string why = lift_.Reason();
        uiState_.convertTooltip =
            !why.empty() ? why
            : lift_.On() ? std::string("Shift+L: show the original 2D picture")
                         : std::string("Shift+L: convert this 2D picture to 3D");
        // Provider selector (spec 5): the runtime's candidates, names verbatim.
        uiState_.convertProviders.clear();
        for (const lift::Candidate& c : lift_.Candidates()) {
            const bool remote = c.hosting == XR_LIFT_PROVIDER_HOSTING_REMOTE_DXR;
            ui::ConvertProviderRow row;
            row.label = c.name + "  (" + lift::TaskStateName(c.state) +
                        (remote ? ", remote" : "") + ")";
            row.preview = remote ? c.name + " (remote)" : c.name;
            row.enabled = !c.Terminal();
            uiState_.convertProviders.push_back(std::move(row));
        }
        uiState_.convertProviderCurrent = lift_.EffectiveCandidate();
#if !MEDIAPLAYER_PRO
        // The basic player: one 2D/3D switch on the transport instead of "Convert to 3D",
        // Mode and Layout on the bar (they move to the "..." menu). A 2D file shows it when
        // a converter is installed; a 3D file when the panel has a 2D and a 3D mode.
        uiState_.caps.moreMenu = true;
        uiState_.caps.convert = false;
        const bool mono = layout_ == StereoLayout::Mono;
        const bool converter = av != lift::Availability::Hidden &&
                               (av == lift::Availability::Enabled || lift_.On() || !lift_.Candidates().empty());
        const bool twoModes = xr_.FindFlatMode() >= 0 && xr_.FindStereoMode() >= 0;
        uiState_.caps.modeSwitch = hasMedia_ && !isLogo_ && (mono ? converter && ConvertEligible() : twoModes);
        uiState_.mode3D = mono ? lift_.On() : !PanelHeadingFlat();
        uiState_.modeSwitchEnabled = !mono || lift_.On() || av == lift::Availability::Enabled;
        uiState_.convertMenu = uiState_.caps.modeSwitch && mono;  // "Convert to 3D" in the "..." menu
        uiState_.modeSwitchBusy = mono && lift_.On() && st == lift::State::Warming;
        if (mono && lift_.On()) {
            const int c = lift_.EffectiveCandidate();
            const std::string by = c >= 0 ? " by " + lift_.Candidates()[c].name : std::string();
            uiState_.modeSwitchTooltip = (st == lift::State::Warming ? "Converting to 3D" + by + " (warming up)"
                                                                     : "3D, converted from 2D" + by) +
                                         "\nCtrl+Shift+3: back to 2D";
        } else if (mono) {
            uiState_.modeSwitchTooltip = !uiState_.modeSwitchEnabled && !why.empty()
                                             ? why
                                             : std::string("2D picture\nCtrl+Shift+3: convert to 3D");
        } else {
            uiState_.modeSwitchTooltip =
                uiState_.mode3D ? "3D\nCtrl+Shift+3: show in 2D (left eye)" : "2D, left eye\nCtrl+Shift+3: back to 3D";
        }
#endif
    }
    // Input popup (XR_DXR_input_providers): one combo per family the runtime can supply.
    uiState_.caps.input = input_.Attached();  // hidden only without the extension
    uiState_.inputRemember = inputRemember_;
    uiState_.inputFamilies.clear();
    for (XrInputRoleFamilyDXR fam : InputFamiliesShown()) {
        ui::InputFamilyRow row;
        row.label = input::FamilyLabel(fam);
        row.rows.push_back("Default");
        row.enabled = input_.FamilyOffered(fam);
        const std::vector<int> map = InputRowProviders(fam);
        // Pre-select the current holder; this app's own request (if it names another
        // provider) wins the display, so a pick is visible before the holder moves.
        const int shown = input_.Requested(fam) >= 0 ? input_.Requested(fam) : input_.Current(fam);
        for (size_t r = 1; r < map.size(); ++r) {
            const input::Provider& pv = input_.Providers()[map[r]];
            std::string label = pv.name;
            if (pv.current & input::FamilyBit(fam)) label += "  (in use)";
            if (!pv.present) label += "  (not connected)";
            if (pv.appPinned) label += "  (remembered)";
            row.rows.push_back(label);
            if (map[r] == shown) row.current = (int)r;
        }
        uiState_.inputFamilies.push_back(std::move(row));
    }
    // Stream URL (#93).
    uiState_.isStream = isStream_;
    uiState_.streamStatus = isStream_ ? StreamStatusText() : std::string();
    uiState_.streamHost = isStream_ ? stream::UrlHost(streamUrl_) : std::string();
    if (isStream_) {
        const VideoDecoder::StreamStats ss = video_.GetStreamStats();
        uiState_.streamFps = ss.fpsIn;
        uiState_.streamKbps = ss.kbps;
        uiState_.streamQuality = StreamQualityLabel(ss);
        uiState_.mediaFilename.clear();
    }

    ui::TransportActions actions;
    actions.Open = [this] { RequestOpenFile(); };
    actions.OpenFolder = [this] { RequestOpenFolder(); };
    actions.OpenRecent = [this](int row) { OpenRecent(row); };
    actions.ClearRecent = [this] {
        recent_.Clear();
        recent_.Save(recentFile_);
        RefreshRecentLabels();
    };
    actions.OpenSettings = [this] { OpenSettings("ui"); };
    actions.NextMode = [this] { CycleRenderingMode(); };
#if !MEDIAPLAYER_PRO
    actions.Toggle3D = [this] { Toggle3D(); };
#endif
    actions.CycleLayout = [this] { CycleLayoutOverride(); };
    actions.ToggleSlideshow = [this] { ToggleSlideshow(); };
    actions.TogglePlayback = [this] { TogglePlayback(); };
    actions.ToggleMute = [this] { ToggleMute(); };
    actions.ToggleLoop = [this] { video_.ToggleLoop(); };  // the audio follows the video's wraps
    actions.Seek = [this](float sec, bool preview) {
        video_.Seek(sec, preview);
        AutoConvNewPicture(/*newMedia=*/false);  // a jump: snap, never glide across it
        if (!preview) ResetConvertStream();  // a jump: no pre-seek result may land after it
    };
    actions.ScrubHeld = [this] { audio_.SetPaused(true); };
    actions.ScrubReleased = [this](float sec) {
        video_.Seek(sec, /*preview=*/false);
        AutoConvNewPicture(/*newMedia=*/false);
        ResetConvertStream();
        audio_.Seek(sec);
        if (!video_.Paused()) audio_.SetPaused(false);
    };

    actions.RefreshCameras = [this](bool rescan) { RefreshCameraList(rescan); };
    actions.OpenCamera = [this](int row) {
        if (row >= 0 && row < (int)cameraDevs_.size()) {
            const CameraDevice dev = cameraDevs_[row];  // copy: a refresh may reallocate
            LoadLiveDevice(dev);
        }
    };
    actions.StopCamera = [this] {
        if (isStream_) StopStream(/*showIdleIfEmpty=*/true);
        else StopLive(/*showIdleIfEmpty=*/true);
    };
    actions.OpenUrl = [this](const std::string& url) { LoadUrl(url); };
    actions.ToggleAutoConv = [this] { SetAutoConv(!autoConvEnabled_, "ui"); };
    actions.ToggleConvert = [this] { SetConvert(!lift_.On(), "ui"); };
    actions.SelectInputProvider = [this](int family, int row) {
        const std::vector<XrInputRoleFamilyDXR> fams = InputFamiliesShown();
        if (family < 0 || family >= (int)fams.size()) return;
        const std::vector<int> map = InputRowProviders(fams[family]);
        if (row < 0 || row >= (int)map.size()) return;
        const std::string id = map[row] < 0 ? std::string() : input_.Providers()[map[row]].id;
        SetInputProvider(fams[family], id, inputRemember_, "ui");
    };
    actions.SetInputRemember = [this](bool remember) { inputRemember_ = remember; };
    actions.ToggleFullscreen = [this] { window_.ToggleFullscreen(); };
    actions.SelectProjection = [this](int row) { SelectProjectionRow(row); };
    actions.SetFisheyeFov = [this](float deg) {
        vrFisheyeFovDeg_ = vrFisheyeFovBase_ = std::min(250.0f, std::max(90.0f, deg));  // MCP set_layout's range
        ++vrViewGen_;
    };
#if MEDIAPLAYER_PRO
    actions.TogglePanels = [this] { pro_.SetPanelsPinned(!pro_.PanelsPinned()); };
#endif
    actions.SelectConvertProvider = [this](int row) {
        const auto& cands = lift_.Candidates();
        if (row >= 0 && row < (int)cands.size()) SetConvertProvider(cands[row].id, "ui");
    };

    ui::BuildTransportUI(uiState_, actions);
#if MEDIAPLAYER_PRO
    // The strip is the trunk's transport alone: Pro's panels stay down until the full UI.
    if (showHud_) pro_.BuildUI(ProStatus(), uiState_.stripOnly ? 0.0f : uiState_.fadeAlpha);
#endif
    // The Settings window (#265), over everything, even with the HUD hidden: it was asked for.
    float settingsRect[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const bool settingsWasOpen = settingsPanel_.IsOpen();
    if (settingsPanel_.Build(settingsRect)) {
#if MEDIAPLAYER_PRO
        if (pro_.FlatNow()) pro_.AddFlatRect({settingsRect[0], settingsRect[1], settingsRect[2], settingsRect[3]});
#endif
    } else if (settingsWasOpen) {
        LOG_INFO("Settings: window closed");
    }
#if defined(MEDIAPLAYER_WITH_IMGUI)
    // A focused text field (the Stream URL popup) or an open menu owns the keyboard: no
    // hotkeys, and Esc closes the menu rather than quitting (#276). So does the Settings window
    // while it is open (Esc closes it), and never once it is closed.
    uiHoldsKeys_ = ImGui::GetIO().WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
    window_.SetKeyboardCaptured(KeyboardHeldByUi());
#endif
}

bool App::KeyboardHeldByUi() const {
    // The help panel is not here: it takes Esc through SetEscapeBacksOut, and the player's
    // other keys stay live under it.
    return browsing_ || settingsPanel_.IsOpen() || uiHoldsKeys_ || nativeDialogUp_;
}

void App::ApplyCursorHidden() {
    const bool idle = cursorIdle_;
#if defined(__APPLE__)
    // macOS: the depth cursor hides the pointer through the Cocoa adapter, not SDL; only
    // the idle hide goes through SDL here.
    const bool hide = idle;
#else
    const bool hide = (depthCursorShown_ && !browsing_) || idle;
#endif
    imgui_.SetCursorLocked((depthCursorShown_ && !browsing_) || idle);
    if (hide != cursorHiddenApplied_) {
        cursorHiddenApplied_ = hide;
        window_.SetOsCursorHidden(hide);
    }
}

void App::UpdateDepthCursor() {
    dxr::CursorDepth& cursor = xr_.Cursor();
    // Measured disparity is spec v7. Only stereo media qualifies: mono content (and the
    // idle logo) is on the glass by construction, so asking would be pure cost. There
    // is no depth map or lifted-content path in this player to prefer over it.
    // A "Convert to 3D" picture is stereo too.
    const bool want = depthCursorAllowed_ && xr_.CursorDepthSpec() >= 7 && hasMedia_ && !isLogo_ &&
                      (layout_ != StereoLayout::Mono || convertBound_);
    if (want != depthCursorOn_) {
        depthCursorOn_ = want;
        // enable(0) makes the helper inert: nothing is chained on xrLocateViews, so the
        // runtime does no copy, readback or match, and the OS cursor is restored.
        cursor.enable(want ? xr_.CursorDepthSpec() : 0);
        cursor.useMeasuredDisparity(want);
        LOG_INFO("depth cursor: measured-disparity %s", want ? "ON (stereo media)" : "off");
    }
    if (!want) return;

    // The pointer as a canvas UV (the canvas is the window's client area). Off the
    // canvas, or over the transport UI, nothing is requested this frame and the OS
    // cursor stays, so the buttons keep their normal pointer.
    if (depthCursorPinned_) {
        // Test mode: also read back the placement and log it ~1/s (last frame's result).
        cursor.setWantPlacement(true);
        cursor.setPointerUV(depthCursorPinU_, depthCursorPinV_);
        if (++depthCursorLogTick_ % 60 == 0) {
            const XrCursorDepthPlacementDXR& pl = cursor.placement();
            LOG_INFO("depth cursor @uv(%.3f,%.3f): willDraw=%d active=%d disparity=%.4f target=%.4f z=%.4f",
                     depthCursorPinU_, depthCursorPinV_, (int)cursor.drawState().willDraw, (int)pl.isActive,
                     pl.disparity, pl.targetDisparity, pl.pose.position.z);
        }
        return;
    }
    uint32_t pw = 0, ph = 0;
    window_.PointSize(pw, ph);
    float mx = 0.0f, my = 0.0f;
    window_.MousePosition(mx, my);
    XrVector2f uv{};
    const bool pointerIdle = cursorIdle_;  // the pointer is hidden with the UI: draw no cursor either
    if (!pointerIdle && window_.MouseInWindow() && !imgui_.WantCaptureMouse() &&
        dxr::cursorCanvasUV(mx, my, pw, ph, /*yUp=*/false, uv))
        cursor.setPointerUV(uv.x, uv.y);
    else
        cursor.setPointerUV(-1.0f, -1.0f);
}

void App::UpdateFps() {
    using namespace std::chrono;
    ++fpsWindowFrames_;
    const auto now = steady_clock::now();
    const double elapsed = duration<double>(now - fpsWindowStart_).count();
    if (elapsed >= 0.5) {
        fps_ = (float)(fpsWindowFrames_ / elapsed);
        fpsWindowFrames_ = 0;
        fpsWindowStart_ = now;

        const std::string file = (currentMediaPath_.empty() || isLive_ || isStream_)
                                     ? std::string()
                                     : std::filesystem::path(currentMediaPath_).filename().string();
        char title[400];
        std::snprintf(title, sizeof(title), "%s%s" MP_PRODUCT_NAME "  -  %.0f fps  -  %s",
                      file.c_str(), file.empty() ? "" : "  -  ", fps_, xr_.ActiveModeName());
        window_.SetTitle(title);
        LOG_DEBUG("fps=%.1f mode=%s", fps_, xr_.ActiveModeName());
    }
}

void App::Shutdown() {
    TickSettings(/*flush=*/true);  // a change still inside the save delay (#265)
    renderer_.SetUploadSource(nullptr);  // the upload thread lets go of the live ring first
    autoConvWorker_.Stop();  // #92
#if MEDIAPLAYER_PRO
    pro_.GetStation().Shutdown();  // Pro live inputs (DeckLink / test rig) join their threads
#endif
    camera_.Stop();       // join the camera worker + SDL_CloseCamera before SDL_Quit
    video_.Stop();        // join the decode thread (reads the audio clock) before audio,
    audio_.Stop();        // and before tearing down the GPU
    convertLastFrame_ = nullptr;  // the ring is reused by the next clip
#if MEDIAPLAYER_BROWSER
    if (gridReady_) {
        vkDeviceWaitIdle(xr_.Device());
        grid_.cleanup();
        gridReady_ = false;
    }
    browser_.reset();          // its thumbnail atlas holds ImGui descriptors
    browserProvider_.reset();  // joins its list and thumbnail threads
#endif
    imgui_.Shutdown();    // before xr_ destroys the Vulkan device ImGui borrows
    renderer_.Shutdown();
    lift_.Detach();       // destroy the conversion stream before its session
    input_.Detach();
    xr_.Shutdown();
    window_.Destroy();
}

// --- Settings (#265) --------------------------------------------------------------

#if MEDIAPLAYER_BROWSER
bool App::CreateBrowser() {
    // The media browser (#252): its 3D verdicts are kept beside the Recent list.
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path verdicts = recentFile_.empty() ? fs::temp_directory_path(ec) / "DisplayXR-MediaPlayer"
                                            : fs::path(recentFile_).parent_path();
    fs::create_directories(verdicts, ec);
    verdicts /= "stereo_verdicts.txt";
    browserProvider_ = std::make_unique<browser::WindowsMediaProvider>();
    browser_ = std::make_unique<browser::MediaBrowser>();
    if (browser_->Initialize(browserProvider_.get(), xr_.PhysicalDevice(), xr_.Device(),
                             renderer_.FramesInFlight(), verdicts.string())) {
        browser_->SetDesktop(true);
        browser_->SetSlideshows(true);  // play a folder, the place shown, the grid (#252)
#if MEDIAPLAYER_PRO
        // Pro (#267): 2D only. The 3D grid would draw into the projection atlas the monitored
        // picture uses and borrow the panel's mode. Network shares get shorter walks, and a
        // render's frames show as one tile per sequence.
        browser_->SetAllowStereo(false);
        browserProvider_->SetWalkLimits(3, 1500.0);
        browserProvider_->SetCollapseSequences(true);
        LOG_INFO("browser: made for Open (Pro: 2D grid, walks depth 3 / 1.5 s, sequences as one tile)");
#else
        gridReady_ = grid_.init(xr_.PhysicalDevice(), xr_.Device(), (VkFormat)xr_.SwapchainFormat(),
                                renderer_.FramesInFlight());
        if (!gridReady_) {
            LOG_WARN("browser: the 3D grid could not start - it stays flat");
            grid_.cleanup();
        }
#endif
        if (!recentFile_.empty()) {
            const fs::path dir = fs::path(recentFile_).parent_path();
            pinnedFile_ = (dir / "pinned.txt").string();
            hiddenFile_ = (dir / "hidden_folders.txt").string();
            pinned_.Load(pinnedFile_);
            hiddenFolders_.Load(hiddenFile_);
            browserPrefsFile_ = (dir / "browser_view.txt").string();
        }
        // Tests: MEDIAPLAYER_BROWSER_PREFS names the view file to use instead; a test
        // run (MEDIAPLAYER_SHOW_BROWSER) without it never reads or writes the user's.
        if (const char* p = std::getenv("MEDIAPLAYER_BROWSER_PREFS"); p && *p)
            browserPrefsFile_ = p;
        else if (const char* s = std::getenv("MEDIAPLAYER_SHOW_BROWSER"); s && *s && std::string(s) != "0")
            browserPrefsFile_.clear();
        if (!browserPrefsFile_.empty()) {
            std::ifstream in(fs::u8path(browserPrefsFile_), std::ios::binary);
            if (in) {
                std::stringstream text;
                text << in.rdbuf();
                browser_->SetViewPrefs(browser::ParseDeskViewPrefs(text.str(), browser::MediaBrowser::kCardMin,
                                                                   browser::MediaBrowser::kCardMax));
            }
            browserPrefsSaved_ = browser_->ViewPrefs();
        }
    } else {
        LOG_WARN("browser: could not start - Open uses the system dialog");
        browser_.reset();
        browserProvider_.reset();
    }
    return browser_ != nullptr;
}

// Pro makes the browser here, on the first Open that wants it (#267).
bool App::EnsureBrowser() {
    if (browser_) return true;
    if (!browserDeferred_ || !settings_.GetBool("browser.enabled", kBrowserDefault)) return false;
    browserDeferred_ = false;  // one try: a failure leaves Open on the system dialog
    return CreateBrowser();
}

// Pro's "This folder" (#267): the open file's folder, else the newest folder in Recent (a
// folder opened, or a file's folder). Empty: none (a live input, nothing opened yet). Names
// only, no disk access: a Recent entry on a stalled share must not hold up Open; the list
// thread walks the folder and copes when it is gone.
std::string App::BrowserThisFolder() const {
    namespace fs = std::filesystem;
    if (hasMedia_ && !isLogo_ && !isLive_ && !isStream_ && !currentMediaPath_.empty())
        return fs::u8path(currentMediaPath_).parent_path().u8string();
    for (const std::string& p : recent_.Items()) {
        if (!MediaSource::IsSupported(p)) return p;  // a folder (Open folder, a dropped folder)
        const std::string dir = fs::u8path(p).parent_path().u8string();
        if (!dir.empty()) return dir;
    }
    return {};
}
#endif

bool App::BrowserAvailable() const {
#if MEDIAPLAYER_BROWSER
    return browser_ || browserDeferred_;
#else
    return false;
#endif
}

bool App::BrowserAllowed() const {
    return BrowserAvailable() && settings_.GetBool("browser.enabled", kBrowserDefault);
}

// The media browser's rows, both products (Pro adds its own in ProController::AttachSettings).
// Every default is the product's behaviour before the setting existed.
void App::RegisterSettingsRows() {
    const char* group = "Opening files";
#if MEDIAPLAYER_BROWSER
    const char* why = "unavailable";
    const char* subWhy = "";  // greyed while the browser is off: no note needed
#else
    const char* why = "Windows only";
    const char* subWhy = why;
#endif
    auto have = [this] { return BrowserAvailable(); };
    auto browserOn = [this] { return BrowserAllowed(); };
    settingsPanel_.AddToggle(group, "Use the media browser for Open", "browser.enabled", kBrowserDefault,
                             MEDIAPLAYER_PRO ? "Open and Ctrl+O show the in-app media browser (2D), on Recents,\n"
                                               "pinned folders and the open file's folder.\n"
                                               "Off: the system file dialog. Ctrl+O in the browser opens it too."
                                             : "Open and Ctrl+O show the in-app media browser.\n"
                                               "Off: the system file dialog.",
                             have, why);
#if defined(MEDIAPLAYER_WITH_IMGUI)
    settingsPanel_.AddCustom(group, [] { ImGui::Indent(); });  // the browser's own options under it
#endif
#if MEDIAPLAYER_PRO
    // Never at launch in Pro (#267): no "Start in the browser" row.
    settingsPanel_.AddToggle(group, "Show This folder", "browser.source.this_folder", true,
                             "The open file's folder, else the last folder opened", browserOn, subWhy);
#else
    settingsPanel_.AddToggle(group, "Start in the media browser", "browser.at_start", true,
                             "Opened with no file, the player starts in the browser", browserOn, subWhy);
#endif
    settingsPanel_.AddToggle(group, "Show Media folders (Windows Search)", "browser.source.index", kBrowserWideSources,
                             "Media found by the Windows Search index, grouped by folder", browserOn, subWhy);
    settingsPanel_.AddToggle(group, "Show Pictures, Videos, Downloads", "browser.source.libraries",
                             kBrowserWideSources, "Walk your Pictures and Videos libraries and the Downloads folder",
                             browserOn, subWhy);
#if defined(MEDIAPLAYER_WITH_IMGUI)
    settingsPanel_.AddCustom(group, [] { ImGui::Unindent(); });
#endif
}

void App::OpenSettings(const char* via) {
    if (settingsPanel_.IsOpen()) return;
    settingsPanel_.Open();
    LOG_INFO("Settings: window opened (%s)", via);
}

void App::TickSettings(bool flush) {
    const auto now = std::chrono::steady_clock::now();
    if (settings_.Generation() != settingsGen_) {
        settingsGen_ = settings_.Generation();
        settingsChangedAt_ = now;
    }
    if (!settings_.Dirty() || settings_.Path().empty()) return;
    if (!flush) {
        if (now - settingsChangedAt_ < std::chrono::milliseconds(500)) return;
#if defined(MEDIAPLAYER_WITH_IMGUI)
        if (imgui_.Ready() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;  // not mid-drag
#endif
    }
    if (settings_.Save()) LOG_INFO("Settings: saved '%s'", settings_.Path().c_str());
    else {
        LOG_WARN("Settings: could not write '%s'", settings_.Path().c_str());
        settingsChangedAt_ = now;  // retry after the delay, not every frame
    }
}

// --- Open-file ------------------------------------------------------------------

void App::ReadStereoEnv() {
    // Read in Initialize(), BEFORE the command-line file is loaded. These two used to sit
    // with the other env reads in Run(), which runs after that first LoadMedia -- so they
    // silently had no effect on the file the app was launched with, only on files opened
    // later.
    //
    // MEDIAPLAYER_STEREO_DETECT: default `full` (App.h detectMode_) — filename, metadata,
    // the pixel detector, then the aspect assumption; `meta` skips the pixel detector;
    // `off` skips the probe entirely (container metadata included). An unrecognised value
    // reads as `meta`. Only the pixel detector can conclude a file is MONO, so under `meta`
    // / `off` (or when it cannot decide) mono content shows as stereo until the user pins
    // Mono with L — which is also what brings up the "Convert to 3D" toggle for it.
    if (const char* d = std::getenv("MEDIAPLAYER_STEREO_DETECT")) {
        if (std::strcmp(d, "off") == 0) detectMode_ = DetectMode::Off;
        else if (std::strcmp(d, "full") == 0) detectMode_ = DetectMode::Full;
        else detectMode_ = DetectMode::Meta;
        LOG_INFO("Stereo detection: %s", d);
    }
    // MEDIAPLAYER_LAYOUT forces a layout for headless/atlas-dump runs. Loads clear the
    // pin, so layoutForced_ re-applies it at every load.
    if (const char* l = std::getenv("MEDIAPLAYER_LAYOUT")) {
        layoutForced_ = true;
        if (std::strcmp(l, "mono") == 0) layoutForcedValue_ = StereoLayout::Mono;
        else if (std::strcmp(l, "sbshalf") == 0) layoutForcedValue_ = StereoLayout::SbsHalf;
        else if (std::strcmp(l, "sbsfull") == 0 || std::strcmp(l, "sbs") == 0)
            layoutForcedValue_ = StereoLayout::SbsFull;
        else if (std::strcmp(l, "tbhalf") == 0 || std::strcmp(l, "tb") == 0)
            layoutForcedValue_ = StereoLayout::TbHalf;
        else if (std::strcmp(l, "tbfull") == 0) layoutForcedValue_ = StereoLayout::TbFull;
        else layoutForced_ = false;   // "auto" or anything unrecognised
        LOG_INFO("Stereo layout forced: %s", layoutForced_ ? l : "auto");
    }
    // VR viewer (#155): MEDIAPLAYER_VR pins a projection for headless runs (flat |
    // equirect180 | equirect360 | fisheye | cubemap | eac); MEDIAPLAYER_VR_VIEW = "yaw,pitch[,fov]" in degrees
    // opens every file at that view; the clamps and the fisheye lens FOV are tunable.
    if (const char* v = std::getenv("MEDIAPLAYER_VR")) {
        vrForced_ = vr::ParseProjectionId(v, vrForcedValue_);
        LOG_INFO("VR projection forced: %s", vrForced_ ? v : "auto");
    }
    if (const char* v = std::getenv("MEDIAPLAYER_VR_PAN_MAX")) vrLimits_.panMaxDeg = (float)std::atof(v);
    if (const char* v = std::getenv("MEDIAPLAYER_VR_PITCH_MAX")) vrLimits_.pitchMaxDeg = (float)std::atof(v);
    if (const char* v = std::getenv("MEDIAPLAYER_VR_FISHEYE_FOV"))
        vrFisheyeFovDeg_ = vrFisheyeFovBase_ = (float)std::atof(v);
}

bool App::LoadMedia(const std::string& path) {
    loadSphKind_ = -1;
    loadSphCoverage_ = 0.0f;
    loadSphPadding_ = 0;
    if (!LoadMediaFile(path)) return false;
    ResolveVr(path, loadSphKind_, loadSphCoverage_, mediaW_, mediaH_, loadSphPadding_);  // #155, every kind of file
    if (const char* v = std::getenv("MEDIAPLAYER_VR_VIEW")) {
        float y = 0.f, p = 0.f, f = 0.f;
        if (std::sscanf(v, "%f,%f,%f", &y, &p, &f) >= 2) {
            vrView_ = vr::ViewState{y, p, f};
            vr::Clamp(vrView_, vrProj_, VrStereo(), VrFovDeg(), VrWindowAspect(), vrLimits_);
        }
    }
    return true;
}

bool App::LoadMediaFile(const std::string& path) {
    const MediaInfo probeInfo = MediaSource::Identify(path);

    // Layered layout resolution (#45). Work out up front which layers we even need:
    // a manual pin short-circuits everything, and a decisive filename means the content
    // detector has nothing to add (we still want a metadata pass for the eye-swap bit).
    if (layoutForced_) { layoutPinned_ = true; layoutPinnedValue_ = layoutForcedValue_; }
    const StereoLayout* manual = layoutPinned_ ? &layoutPinnedValue_ : nullptr;
    StereoLayout fnLayout = StereoLayout::Mono;
    const bool fnDecided = MediaSource::LayoutFromFilename(path, fnLayout);
    const bool wantContent = !manual && !fnDecided && detectMode_ == DetectMode::Full;

    const MediaInfo info = probeInfo;
    if (info.kind == MediaKind::Video) {
#if defined(_WIN32)
        // Zero-copy decode (#28): pin the D3D11VA decode device to the Vulkan adapter so
        // decoded surfaces can be shared into Vulkan without a CPU round trip. OPT-IN during
        // bring-up (MEDIAPLAYER_ZEROCOPY=1) — the CPU-upload path remains the default.
        const char* zc = std::getenv("MEDIAPLAYER_ZEROCOPY");
        if (zc && *zc && *zc != '0' && xr_.ZeroCopyCapable() && xr_.DeviceLUIDValid())
            video_.SetInteropAdapterLUID(xr_.DeviceLUID());
        // MEDIAPLAYER_ZEROCOPY_10BIT=1 (with MEDIAPLAYER_ZEROCOPY=1): P010 and 8-bit HDR surfaces
        // go zero-copy too, as packed Y'CbCr the renderer converts; off = the CPU path for them.
        const char* zc10 = std::getenv("MEDIAPLAYER_ZEROCOPY_10BIT");
        video_.SetZeroCopy10Bit(zc10 && *zc10 && *zc10 != '0');
        // MEDIAPLAYER_ZEROCOPY_FENCE=1: order the zero-copy frame with shared D3D11 fences on
        // the GPU (the device was made with timeline semaphores for it) instead of CPU waits.
        video_.SetZeroCopyFence(xr_.ZeroCopyFenceCapable());
#endif
        // A DisplayXR Camera clip (DxrStereo.h): its XMP box says full side-by-side, left
        // first, whatever st3d or the pixels say, and carries the suggested convergence.
        // Read from the box tree only (no media data); any other file is untouched. Its
        // layout is a fact, so the probe below skips the pixel vote for it.
        dxrClipCurve_.Clear();
        const dxrfile::VideoInfo dxrVideo = HasMp4Ext(path) ? dxrfile::ReadVideo(path) : dxrfile::VideoInfo{};
        const bool dxrSbs = dxrVideo.ours && dxrVideo.sbs;
        // Probe BEFORE opening for playback: a bounded, software-only pre-roll on its own
        // context. See VideoStereoProbe.h for why this is synchronous rather than
        // analysing presented frames.
        VideoStereoProbe::Result pr;
        if (detectMode_ != DetectMode::Off && !manual)
            pr = VideoStereoProbe::Run(path, wantContent && !dxrSbs);
        else if (detectMode_ != DetectMode::Off)  // a pinned layout still wants the projection (#155)
            pr.haveSpherical = VideoStereoProbe::ReadSpherical(path, pr.sphericalKind, pr.sphericalCoverageDeg,
                                                               &pr.sphericalPadding);
        if (pr.haveSpherical) {
            loadSphKind_ = pr.sphericalKind;
            loadSphCoverage_ = pr.sphericalCoverageDeg;
            loadSphPadding_ = pr.sphericalPadding;
        }
        MediaInfo meta;
        if (pr.haveMeta) {
            meta.layout = pr.metaLayout;
            meta.eyeSwap = pr.metaInvert;
            // AVStereo3D says "side by side" but is silent on full vs half — settle that
            // from the frame aspect, the same way the content path does. MV-HEVC (#154) is
            // full SBS by construction (the decoder composes two full views), whatever the
            // aspect: a portrait phone pair is narrower than any SBS threshold.
            if (pr.multiview) {
                meta.format = "MV-HEVC";
            } else if (packing::IsTb(meta.layout) && pr.width > 0 && pr.height > 0) {
                meta.layout = packing::ChooseTbFullOrHalf((float)pr.width / (float)pr.height);
            } else if (meta.layout != StereoLayout::Mono && pr.width > 0 && pr.height > 0) {
                bool ambiguous = false;
                meta.layout = StereoDetect::ChooseFullOrHalf(
                    (float)pr.width / (float)pr.height, ambiguous);
            }
        }
        if (dxrSbs) {
            meta = MediaInfo{};
            meta.layout = StereoLayout::SbsFull;
            meta.format = "DXR Camera";
        }
        MediaInfo vinfo = MediaSource::Resolve(
            path, MediaKind::Video, pr.ok ? pr.width : 0, pr.ok ? pr.height : 0,
            manual, (pr.haveMeta || dxrSbs) ? &meta : nullptr,
            (!dxrSbs && pr.content.decided) ? &pr.content : nullptr);
        if (vinfo.signal == StereoSignal::Metadata) vinfo.format = meta.format;

        if (!video_.Open(path)) {
            LOG_ERROR("Open: cannot decode video '%s'", path.c_str());
            return false;
        }
        if (pr.multiview && !video_.IsMultiview() && vinfo.signal == StereoSignal::Metadata) {
            // The probe saw MV-HEVC but this decoder cannot output both views: it plays the
            // base view alone, so the frame is one view wide.
            vinfo.layout = StereoLayout::Mono;
            vinfo.format = "";
        }
        isVideo_ = true;
        hasMedia_ = true;
        ClearIdleLogo();
        ApplyLayout(vinfo);
        mediaConvergence_ = 0.0f;  // no baked convergence for video
        AutoConvNewPicture(/*newMedia=*/true);  // frames are sampled as they play
        // A camera clip starts at its own convergence: the static value, then the per-frame
        // track where the demuxer reaches it (DxrVideoTrack.h). Every other clip: none.
        mediaAutoConvAvailable_ = false;
        mediaAutoConvergence_ = 0.0f;
        mediaConvFromFile_ = false;
        if (dxrVideo.ours) {
            const int samples = dxrfile::ReadConvergenceTrack(path, dxrVideo.metaTrackId, dxrClipCurve_);
            mediaAutoConvAvailable_ = dxrVideo.hasConvergence || !dxrClipCurve_.Empty();
            mediaAutoConvergence_ = dxrVideo.hasConvergence ? dxrVideo.shift : 0.0f;
            mediaConvFromFile_ = mediaAutoConvAvailable_;
            LOG_INFO("DisplayXR Camera clip '%s': layout %s, static convergence %s%+.4f, per-frame track %u "
                     "(%d samples read, %zu valid)",
                     path.c_str(), dxrVideo.sbs ? "sbs-lr" : "?", dxrVideo.hasConvergence ? "" : "(none) ",
                     (double)mediaAutoConvergence_, dxrVideo.metaTrackId, samples, dxrClipCurve_.Size());
        }
        KeepStillForConvert(nullptr, 0, 0);  // a video converts from its decoded frames
#if MEDIAPLAYER_PRO
        pro_.OnStill(nullptr, 0, 0, layout_);  // scopes follow the frames again
#endif
        mediaW_ = video_.Width();
        mediaH_ = video_.Height();
        contentAspect_ = PerEyeAspect(layout_, video_.Width(), video_.Height());
        // MEDIAPLAYER_LOOP=1 starts every clip looping (a station left playing for hours,
        // the soak harness scripts/soak_stress.ps1); the Loop button still toggles it.
        if (const char* l = std::getenv("MEDIAPLAYER_LOOP"); l && *l && *l != '0') video_.SetLoop(true);
        // In slideshow, force play-once so the clip can end and advance, regardless of
        // the user's manual loop preference.
        if (uiState_.slideshowActive) video_.SetLoop(false);
        // Audio (optional — silent if the clip has none). Match mute state; Loop is the
        // video's alone (it restarts the audio at each wrap, SetLoopCallback above).
        audio_.Open(path);
        audio_.SetMuted(muted_);
        audio_.SetVolume(volume_);
        if (soloChannel_ >= 0) SetSoloChannel(-1);  // a new clip starts with every channel
        LOG_INFO("Playing %s video (%s), per-eye aspect %.3f",
                 LayoutLabel().c_str(), path.c_str(), contentAspect_);
        currentMediaPath_ = path;
        RebuildFolderList(path);
        return true;
    }
    // LIF container (JPEG + appended views): compose stereo to SBS; a non-stereo or
    // malformed LIF falls back to flat 2D inside the loader. Detect by content — real
    // LIFs commonly ship as .jpg, so we sniff the trailer magic rather than the name
    // (a plain SBS .jpg has no trailer and keeps its filename-based layout below).
    auto hasLifExt = [](const std::string& p) {
        const size_t n = p.size();
        if (n < 4) return false;
        auto lc = [](char c) { return (char)(c | 0x20); };  // ASCII lower
        return p[n - 4] == '.' && lc(p[n - 3]) == 'l' && lc(p[n - 2]) == 'i' &&
               lc(p[n - 1]) == 'f';
    };
    if (hasLifExt(path) || LifLoader::IsLif(path)) {
        LifResult lif = LifLoader::Load(path);
        if (!lif.ok) {
            LOG_ERROR("Open: cannot load LIF '%s'", path.c_str());
            return false;
        }
        if (!renderer_.UploadTexture(lif.image.pixels.data(), (uint32_t)lif.image.width,
                                     (uint32_t)lif.image.height)) {
            return false;
        }
        isVideo_ = false;
        hasMedia_ = true;
        ClearIdleLogo();
        // The container is authoritative — the detector never runs on this path. A manual
        // pin still applies on top: forcing mono is a legitimate "show me the raw composed
        // frame" view.
        MediaInfo linfo;
        linfo.kind = MediaKind::Image;
        linfo.layout = manual ? *manual : lif.layout;
        linfo.signal = manual ? StereoSignal::Manual : StereoSignal::Metadata;
        linfo.confidence = 1.0f;
        autoInfo_ = MediaInfo{MediaKind::Image, lif.layout, StereoSignal::Metadata, false, 1.0f};
        ApplyLayout(linfo);
        mediaConvergence_ = lif.convergence;  // baked reconvergence from the LIF
        mediaAutoConvAvailable_ = lif.stereo && !lif.hasConvergence;  // estimate available
        mediaAutoConvergence_ = lif.autoConvergence;
        // The author's convergence wins: auto-conv stands aside on a LIF that carries one
        // (never stacked on the baked shift). One without it converges like an MPO.
        AutoConvNewPicture(/*newMedia=*/true);
        mediaHasBakedConv_ = lif.hasConvergence;
        if (!mediaHasBakedConv_)
            KeepStillForAutoConv(lif.image.pixels.data(), lif.image.width, lif.image.height);
        KeepStillForConvert(lif.image.pixels.data(), lif.image.width, lif.image.height);
#if MEDIAPLAYER_PRO
        pro_.OnStill(lif.image.pixels.data(), lif.image.width, lif.image.height, layout_);
#endif
        mediaW_ = lif.image.width;
        mediaH_ = lif.image.height;
        contentAspect_ = PerEyeAspect(layout_, lif.image.width, lif.image.height);
        LOG_INFO("Displaying %s LIF (%s), per-eye aspect %.3f, baked convergence %+.4f",
                 lif.stereo ? "stereo" : "mono", path.c_str(), contentAspect_, mediaConvergence_);
        currentMediaPath_ = path;
        RebuildFolderList(path);
        return true;
    }
    // HEIC / HEIF (#154): a stereo pair (`ster` group: Apple spatial photos, Galaxy 3D
    // Capture photos) composes to SBS like MPO; any other HEIC shows its primary image, and
    // the ordinary layered resolution still applies to it (a `*_2x1.heic` stays SBS).
    if (HeifLoader::IsHeifPath(path)) {
        HeifResult heif = HeifLoader::Load(path);
        if (!heif.ok) {
            LOG_ERROR("Open: cannot load HEIF '%s'", path.c_str());
            return false;
        }
        if (!renderer_.UploadTexture(heif.image.pixels.data(), (uint32_t)heif.image.width,
                                     (uint32_t)heif.image.height)) {
            return false;
        }
        isVideo_ = false;
        hasMedia_ = true;
        ClearIdleLogo();
        MediaInfo hinfo;
        if (heif.stereo) {
            hinfo.kind = MediaKind::Image;
            hinfo.layout = manual ? *manual : heif.layout;
            hinfo.signal = manual ? StereoSignal::Manual : StereoSignal::Metadata;
            hinfo.confidence = 1.0f;
            hinfo.format = "stereo HEIC";
            autoInfo_ = MediaInfo{MediaKind::Image, heif.layout, StereoSignal::Metadata, false, 1.0f, "stereo HEIC"};
        } else {
            // A plain phone photo: the container says 2D. The filename rule still outranks it.
            MediaInfo meta;
            meta.layout = StereoLayout::Mono;
            hinfo = MediaSource::Resolve(path, MediaKind::Image, heif.image.width, heif.image.height, manual, &meta,
                                         nullptr);
        }
        ApplyLayout(hinfo);
        mediaConvergence_ = 0.0f;                 // HEIC carries no baked convergence...
        mediaAutoConvAvailable_ = heif.stereo;    // ...so, like MPO, the estimate is on offer
        mediaAutoConvergence_ = heif.autoConvergence;
        AutoConvNewPicture(/*newMedia=*/true);
        KeepStillForAutoConv(heif.image.pixels.data(), heif.image.width, heif.image.height);
        KeepStillForConvert(heif.image.pixels.data(), heif.image.width, heif.image.height);
#if MEDIAPLAYER_PRO
        pro_.OnStill(heif.image.pixels.data(), heif.image.width, heif.image.height, layout_);
#endif
        mediaW_ = heif.image.width;
        mediaH_ = heif.image.height;
        contentAspect_ = PerEyeAspect(layout_, heif.image.width, heif.image.height);
        LOG_INFO("Displaying %s HEIC (%s), per-eye aspect %.3f", heif.stereo ? "stereo" : "flat", path.c_str(),
                 contentAspect_);
        currentMediaPath_ = path;
        RebuildFolderList(path);
        return true;
    }
    // MPO container (concatenated JPEGs indexed by an APP2 "MPF" segment): like LIF, the
    // loader composes the pair to SBS and the layout is settled. Must come AFTER the LIF
    // sniff (a LIF is also a JPEG) and BEFORE the plain-image path. A file that isn't a
    // well-formed two-view MPO returns ok=false and falls through to stb below, which
    // decodes its primary image as an ordinary JPEG.
    auto hasMpoExt = [](const std::string& p) {
        const size_t n = p.size();
        if (n < 4) return false;
        auto lc = [](char c) { return (char)(c | 0x20); };  // ASCII lower
        return p[n - 4] == '.' && lc(p[n - 3]) == 'm' && lc(p[n - 2]) == 'p' &&
               lc(p[n - 1]) == 'o';
    };
    if (hasMpoExt(path) || MpoLoader::IsMpo(path)) {
        MpoResult mpo = MpoLoader::Load(path);
        if (mpo.ok) {
            if (!renderer_.UploadTexture(mpo.image.pixels.data(), (uint32_t)mpo.image.width,
                                         (uint32_t)mpo.image.height)) {
                return false;
            }
            isVideo_ = false;
            hasMedia_ = true;
            ClearIdleLogo();
            MediaInfo minfo;
            minfo.kind = MediaKind::Image;
            minfo.layout = manual ? *manual : mpo.layout;
            minfo.signal = manual ? StereoSignal::Manual : StereoSignal::Metadata;
            minfo.confidence = 1.0f;
            autoInfo_ =
                MediaInfo{MediaKind::Image, mpo.layout, StereoSignal::Metadata, false, 1.0f};
            ApplyLayout(minfo);
            mediaConvergence_ = 0.0f;   // MPO carries no baked convergence...
            mediaAutoConvAvailable_ = true;   // ...so the estimate is always on offer
            // ...or, for a DisplayXR Camera still, the file's own suggestion (MpoLoader).
            mediaAutoConvergence_ = mpo.autoConvergence;
            AutoConvNewPicture(/*newMedia=*/true);
            mediaConvFromFile_ = mpo.fileConvergence;
            KeepStillForAutoConv(mpo.image.pixels.data(), mpo.image.width, mpo.image.height);
            KeepStillForConvert(mpo.image.pixels.data(), mpo.image.width, mpo.image.height);
#if MEDIAPLAYER_PRO
            pro_.OnStill(mpo.image.pixels.data(), mpo.image.width, mpo.image.height, layout_);
#endif
            mediaW_ = mpo.image.width;
            mediaH_ = mpo.image.height;
            contentAspect_ = PerEyeAspect(layout_, mpo.image.width, mpo.image.height);
            LOG_INFO("Displaying stereo MPO (%s), per-eye aspect %.3f%s", path.c_str(),
                     contentAspect_, mpo.fileConvergence ? ", convergence as shot" : "");
            currentMediaPath_ = path;
            RebuildFolderList(path);
            return true;
        }
    }
    DecodedImage img = ImageDecoder::Load(path);
    if (!img.Valid()) {
        LOG_ERROR("Open: cannot load image '%s'", path.c_str());
        return false;
    }
    // The DisplayXR Camera side-by-side export (`*_sbs.jpg`, dxr:Layout="sbs-lr"): the XMP
    // says full SBS, left first, and carries the suggested convergence. Other files: none.
    const dxrfile::StillInfo dxrStill = img.width > 0 && IsJpegFile(path) ? dxrfile::ReadStillFile(path) : dxrfile::StillInfo{};
    MediaInfo dxrMeta;
    dxrMeta.layout = StereoLayout::SbsFull;
    dxrMeta.format = "DXR Camera";
    // The layer that solves unsuffixed stills: a half-SBS frame is dimensionally identical
    // to a mono one, so only the pixels can tell them apart.
    StereoDetectResult content;
    if (wantContent && !dxrStill.sbs) {
        content = StereoDetect::AnalyzeRGBA(img.pixels.data(), img.width, img.height,
                                            (ptrdiff_t)img.width * 4);
    }
    const MediaInfo imgInfo =
        MediaSource::Resolve(path, MediaKind::Image, img.width, img.height, manual,
                             dxrStill.sbs ? &dxrMeta : nullptr, content.decided ? &content : nullptr);
    if (!renderer_.UploadTexture(img.pixels.data(), (uint32_t)img.width, (uint32_t)img.height)) {
        return false;
    }
    isVideo_ = false;
    hasMedia_ = true;
    ClearIdleLogo();
    ApplyLayout(imgInfo);
    mediaConvergence_ = 0.0f;  // plain SBS image carries no baked convergence
    AutoConvNewPicture(/*newMedia=*/true);
    // ...except the camera's side-by-side export, which suggests its own.
    mediaAutoConvAvailable_ = dxrStill.sbs && dxrStill.hasConvergence;
    mediaAutoConvergence_ = mediaAutoConvAvailable_ ? dxrStill.shift : 0.0f;
    mediaConvFromFile_ = mediaAutoConvAvailable_;
    KeepStillForAutoConv(img.pixels.data(), img.width, img.height);
    KeepStillForConvert(img.pixels.data(), img.width, img.height);
#if MEDIAPLAYER_PRO
    pro_.OnStill(img.pixels.data(), img.width, img.height, layout_);
#endif
    mediaW_ = img.width;
    mediaH_ = img.height;
    contentAspect_ = PerEyeAspect(layout_, img.width, img.height);
    LOG_INFO("Displaying %s image (%s), per-eye aspect %.3f",
             LayoutLabel().c_str(), path.c_str(), contentAspect_);
    currentMediaPath_ = path;
    RebuildFolderList(path);
    return true;
}

void App::ApplyLayout(const MediaInfo& info) {
    layout_ = info.layout;
    layoutSignal_ = info.signal;
    layoutConfidence_ = info.confidence;
    mediaEyeSwap_ = info.eyeSwap;
    if (info.signal != StereoSignal::Manual) autoInfo_ = info;
    // The pin is per-file: carrying "SBS-full" onto the next mono photo in a folder would
    // make the slideshow look broken. Cleared HERE — at the point a load commits — rather
    // than at LoadMedia entry, so a failed open leaves the still-displayed media's pin on.
    layoutPinned_ = false;
    // The panel follows the content until the user picks a mode (Ctrl+Shift+3, the Mode button,
    // Convert to 3D, which all set userModeChoice_; MEDIAPLAYER_START_MODE pins it too):
    // stereo content on a flat panel asks for the first 3D mode. The base player also takes
    // a 2D picture or video to the flat mode: a 2D photo opened from the browser went 3D,
    // because the idle screen's borrow handed the panel's 3D start mode back (#252). Pro does
    // the same until the operator picks a mode: a mono file shown in a 3D mode is the same
    // picture to both eyes through the lens, so it opened looking flat AND soft. Once the
    // operator has chosen (Ctrl+Shift+3/2/1, Mode, Convert), Pro is a monitoring station and keeps that mode
    // for every file, mono or not.
    if (!isLogo_ && !userModeChoice_ && startMode_ < 0) {
        // The mode the panel is in, or is about to be in.
        const int32_t target = pendingModeRequest_ >= 0 ? pendingModeRequest_ : (int32_t)xr_.CurrentModeIndex();
        const int32_t flat = xr_.FindFlatMode();
        const bool targetFlat = flat >= 0 ? target == flat : xr_.CurrentModeIsFlat();
        int32_t want = -1;
        const bool stereo = layout_ != StereoLayout::Mono;
        if (stereo && targetFlat && !stickFlat_) want = xr_.FindStereoMode();
#if !MEDIAPLAYER_PRO
        // The 2D/3D switch's kept choice (#252): 3D files flat, or 2D files converted (the
        // conversion asks for 3D itself, so the panel does not dip to 2D in between).
        else if (stereo && !targetFlat && stickFlat_) want = flat;
        else if (!stereo && !targetFlat &&
                 !(stickConvert_ && lift_.GetAvailability() == lift::Availability::Enabled)) want = flat;
#else
        // No 2D/3D switch in Pro, so no kept choice: a mono file opens in the flat mode.
        else if (!stereo && !targetFlat) want = flat;
#endif
        if (want >= 0 && want != target) {
            pendingModeRequest_ = want;
            silentModeTarget_ = want;  // the content's doing, not the user's: no mode chip
            LOG_INFO("%s content - requesting the %s mode [%d]%s", stereo ? "3D" : "2D",
                     want == flat ? "flat" : "first 3D", want, stickFlat_ ? " (kept 2D)" : "");
        }
    }
    // Toast only for a genuine content verdict. The aspect rung is now the routine
    // default rather than an exception, so toasting it would fire on nearly every load
    // and on every slideshow step; the HUD label carries that state persistently instead.
    if (info.signal == StereoSignal::Content) ShowToast(LayoutLabel());
}

std::string App::LayoutShortName() const {
    // MV-HEVC / stereo HEIC (#154) are composed to SBS-full internally; name the format the
    // user recognises instead, unless they have pinned another layout.
    const bool showFormat = !layoutPinned_ && autoInfo_.format && *autoInfo_.format &&
                            layout_ == autoInfo_.layout && layoutSignal_ == autoInfo_.signal;
    return showFormat ? std::string(autoInfo_.format) : std::string(MediaSource::LayoutName(layout_));
}

std::string App::LayoutLabel() const {
    if (convertBound_) return kConvertedLayoutName;  // "Convert to 3D" result on screen
    std::string s = LayoutShortName();
    if (VrActive()) s = std::string(vr::ProjectionName(vrProj_)) + " " + s;  // #155
    if (mediaEyeSwap_) s += " (R|L)";
    s += " — ";
    s += MediaSource::SignalName(layoutSignal_);
    return s;
}

void App::CycleLayoutOverride() {
    // A Dual (two-track) file is PINNED: its layout is a container fact, not a guess,
    // and none of the cycle's stops can render it. Cycling one into SBS would slice a
    // single full view in half; into Mono it is already flat here. So refuse.
    if (autoInfo_.layout == StereoLayout::Dual) {
        LOG_INFO("Layout override ignored: this file carries one view per track (Dual)");
        return;
    }
    // auto -> mono -> SBS-full -> SBS-half -> TB-full -> TB-half -> auto
    if (!layoutPinned_) {
        layoutPinned_ = true;
        layoutPinnedValue_ = StereoLayout::Mono;
    } else if (layoutPinnedValue_ == StereoLayout::Mono) {
        layoutPinnedValue_ = StereoLayout::SbsFull;
    } else if (layoutPinnedValue_ == StereoLayout::SbsFull) {
        layoutPinnedValue_ = StereoLayout::SbsHalf;
    } else if (layoutPinnedValue_ == StereoLayout::SbsHalf) {
        layoutPinnedValue_ = StereoLayout::TbFull;
    } else if (layoutPinnedValue_ == StereoLayout::TbFull) {
        layoutPinnedValue_ = StereoLayout::TbHalf;
    } else {
        layoutPinned_ = false;
    }
    layoutForced_ = false;   // an explicit keypress retires the env-var seed

    // Re-derive in place. The cached autoInfo_ is exactly why returning to auto costs no
    // reload and no re-decode.
    if (layoutPinned_) {
        layout_ = layoutPinnedValue_;
        layoutSignal_ = StereoSignal::Manual;
        layoutConfidence_ = 1.0f;
    } else {
        layout_ = autoInfo_.layout;
        layoutSignal_ = autoInfo_.signal;
        layoutConfidence_ = autoInfo_.confidence;
        mediaEyeSwap_ = autoInfo_.eyeSwap;
    }
    contentAspect_ = PerEyeAspect(layout_, mediaW_, mediaH_);
    LOG_INFO("Layout override: %s", LayoutLabel().c_str());
    ShowToast(LayoutLabel());
}

void App::ReloadMedia(const std::string& path) {
    if (deovr::IsDeoVrSource(path)) {  // a library or a video's JSON, not media
        StartDeoVr(path);
        return;
    }
    // A network URL here comes from a DeoVR library. An http(s) file (a DeoVR encoding) opens
    // like a local file below - FFmpeg reads it with range requests, so it seeks and has audio
    // and a duration. Manifests (HLS / DASH) and push protocols take the stream path.
    if (stream::IsNetworkUrl(path) && !deovr::IsHttpFile(path)) {
        LoadUrl(path, /*keepList=*/playlistFixed_);
        return;
    }
#if defined(_WIN32)
    // A cloud-only file (#252): opening it would wait for the whole download on this, the
    // render thread. Download it in the background first; PollCloudFetch opens it.
    if (browser::win::IsCloudOnlyPath(path)) {
        cloudIntent_ = openIntent_;
        if (cloudFetch_.Start(path))
            LOG_INFO("cloud: '%s' is in the cloud - downloading it before it opens", path.c_str());
        else
            ShowToast("Could not open this file");
        return;
    }
#endif
    // Every file path (Open, drop, open_file, navigation) lands here, so this is the one
    // place a file replaces the live camera.
    const bool wasLive = isLive_ || isStream_;
    // "Convert to 3D" is off on every load. Put the source picture back first, so a load
    // that fails keeps showing the previous media as it was.
    StopConvert(/*restorePicture=*/true);
    // The 2D/3D switch's choice is kept only while walking the list; any other open starts
    // the file at its own default (#252).
    stickConvertTried_.clear();
    if (!walking_) stickFlat_ = stickConvert_ = false;
    // ... and the browser's slideshow list (#252), but for its own first file.
    if (!walking_ && !startingBrowserList_) fromBrowserList_ = false;
    if (isLive_) StopLive(/*showIdleIfEmpty=*/false);
    if (isStream_) StopStream(/*showIdleIfEmpty=*/false);  // #93: a file replaces the stream
    video_.Stop();   // joins the decode thread (which reads the audio clock) FIRST,
    audio_.Stop();   // then tear down audio so the clock callback can't outlive it.
    convertLastFrame_ = nullptr;  // the ring is reused by the next clip
#if defined(_WIN32)
    // Release zero-copy imports tied to the just-stopped decoder's shared textures (#28).
    renderer_.ClearSharedImports();
#endif
    isVideo_ = false;
    uiState_.scrubValue = 0.0f;
    uiState_.scrubActive = false;
    uiState_.scrubTarget = -1.0f;
    slideshowImageElapsed_ = 0.0;
    if (!LoadMedia(path)) {
        LOG_WARN("Open: keeping previous view (failed to open '%s')", path.c_str());
        if (wasLive) {
            // The "previous view" was a camera that is now closed: a frozen frame with no
            // source behind it would read as a hung feed. Fall back to the idle screen.
            hasMedia_ = false;
            mediaW_ = mediaH_ = 0;
            LoadIdleLogo();
        }
    }
}

// --- Live camera (#90) -----------------------------------------------------------------

void App::RefreshCameraList(bool rescan) {
    // A rescan re-inits SDL's camera subsystem, which CameraSource refuses while a device
    // is open. After an unplug the dead handle is still held, so the user's "Rescan" to
    // find the replugged camera would be refused forever: release it first. The last
    // frame stays on screen (the renderer keeps its last upload) and isLive_ stays set.
    // When the same device is back in the fresh list it is re-opened at once: a Rescan
    // after an unplug means "reconnect", not "show me a list" (David, first hardware run).
    bool reconnect = false;
    if (rescan && isLive_ && LiveIsCamera()) {
        const CameraSource::State st = camera_.GetState();
        if (st == CameraSource::State::Lost || st == CameraSource::State::Failed ||
            st == CameraSource::State::Denied) {
            LOG_INFO("Live: releasing '%s' (%s) before rescan", camera_.DeviceName().c_str(),
                     CameraSource::StateName(st));
            camera_.Stop();
            liveStateSeen_ = CameraSource::State::Closed;
        }
        reconnect = LiveIsCamera() && (camera_.GetState() == CameraSource::State::Closed) &&
                    !liveSelector_.empty();
    }
    cameraDevs_.clear();
    uiState_.cameraNames.clear();
    for (CameraDevice& d : CameraSource::Enumerate(rescan)) {
        if (d.denied) continue;  // the picker never even shows a tracking camera
        uiState_.cameraNames.push_back(d.name);
        cameraDevs_.push_back(std::move(d));
    }
    if (reconnect) {
        for (const CameraDevice& d : cameraDevs_) {
            if (d.name == liveSelector_) {
                LOG_INFO("Live: '%s' is back — reconnecting", d.name.c_str());
                const CameraDevice dev = d;  // copy: LoadLiveDevice may not touch the list
                LoadLiveDevice(dev);
                return;
            }
        }
        LOG_WARN("Live: '%s' not found after rescan", liveSelector_.c_str());
        ShowToast("Camera not found - plug it in (webcam mode) and Rescan");
    }
}

bool App::LoadLive(const std::string& selector) {
    RefreshCameraList(false);
    const int idx = SelectCamera(cameraDevs_, selector);
    if (idx < 0) {
        LOG_WARN("Live: no camera matches '%s' (%zu selectable)",
                 selector.empty() ? "auto" : selector.c_str(), cameraDevs_.size());
        ShowToast("No camera found");
        return false;
    }
    const CameraDevice dev = cameraDevs_[(size_t)idx];
    return LoadLiveDevice(dev);
}

bool App::LoadLiveDevice(const CameraDevice& dev) {
    // Open FIRST (it validates synchronously and returns at once — the device itself
    // opens on the worker): a refused device leaves the current media playing.
    if (!camera_.Open(dev, 0, 0, launch_.cameraFps)) {
        ShowToast("Camera: " + camera_.LastError());
        if (isLive_ && LiveIsCamera()) StopLive(/*showIdleIfEmpty=*/true);  // closed by Open
        return false;
    }
    liveSelector_ = dev.name;
    EnterLive(&camera_, dev.name);
    return true;
}

void App::EnterLive(LiveProducer* p, const std::string& name) {
    StopConvert(/*restorePicture=*/true);  // off on every source change
    KeepStillForConvert(nullptr, 0, 0);
#if MEDIAPLAYER_PRO
    pro_.OnStill(nullptr, 0, 0, layout_);  // scopes follow the frames again
#endif
    // One live producer at a time: a previous one (the camera, or a Pro input) stops.
    if (live_ != p && isLive_) live_->Stop();
    if (p != &camera_) camera_.Stop();
    live_ = p;
    if (isStream_) StopStream(/*showIdleIfEmpty=*/false);  // #93: the camera replaces it
    video_.Stop();   // joins the decode thread before audio (see ReloadMedia)
    audio_.Stop();
    convertLastFrame_ = nullptr;  // the ring is reused by the next clip
#if defined(_WIN32)
    renderer_.ClearSharedImports();
#endif
    isLive_ = true;
    livePaused_ = false;
    isVideo_ = false;
    hasMedia_ = true;
    // No folder behind a camera: ↑/↓ and the slideshow have nothing to step through.
    currentMediaPath_.clear();
    folderFiles_.clear();
    folderIndex_ = 0;
    playlistFixed_ = false;
    fromBrowserList_ = false;
    if (uiState_.slideshowActive) SetSlideshow(false);
    uiState_.scrubValue = 0.0f;
    uiState_.scrubActive = false;
    uiState_.scrubTarget = -1.0f;
    slideshowImageElapsed_ = 0.0;
    // Raw footage: no baked reconvergence; the user's -/= convergence still applies.
    mediaConvergence_ = 0.0f;
    mediaAutoConvAvailable_ = false;
    mediaEyeSwap_ = false;
    // Unknown until the first frame — OnLiveFrame settles the layout (and leaves the idle
    // screen) then, so the previous picture stays up for the ~0.5 s the device takes.
    mediaW_ = mediaH_ = 0;
    liveAgeMs_ = 0.0;
    liveSlowSince_ = -1.0;
    liveSlowWarned_ = false;
    liveStateSeen_ = CameraSource::State::Opening;
    autoConvWorker_.RequestReset();  // #92: a new camera is a new scene
    LOG_INFO("Live: opening %s '%s'", p->Kind(), name.c_str());
    ShowToast("Live: " + name);
}

void App::StopLive(bool showIdleIfEmpty) {
    live_->Stop();
    autoConvWorker_.RequestReset();  // #92: the next source is a new scene
    isLive_ = false;
    livePaused_ = false;
    liveStateSeen_ = CameraSource::State::Closed;
    liveAgeMs_ = 0.0;
    if (showIdleIfEmpty) {
        hasMedia_ = false;
        isVideo_ = false;
        mediaW_ = mediaH_ = 0;
        LoadIdleLogo();
    }
}

void App::ToggleLive() {
    if (isLive_) {
        // 'C' on a lost/blocked camera = reconnect (rescan + re-open the same device),
        // not "live off": the user is trying to get the picture back.
        const CameraSource::State st = live_->GetState();
        if (LiveIsCamera() && (st == CameraSource::State::Lost || st == CameraSource::State::Failed ||
                               st == CameraSource::State::Denied || st == CameraSource::State::Closed)) {
            RefreshCameraList(/*rescan=*/true);
            return;
        }
        StopLive(/*showIdleIfEmpty=*/true);
        ShowToast("Live off");
        return;
    }
    LoadLive(liveSelector_.empty() ? launch_.cameraSelector : liveSelector_);
}

std::string App::LiveStatusText() const {
    if (!isLive_) return std::string();
    switch (live_->GetState()) {
        case CameraSource::State::Opening: return "OPENING";
        case CameraSource::State::Streaming: return livePaused_ ? "FROZEN" : "LIVE";
        case CameraSource::State::Stalled: return "NO SIGNAL";
        case CameraSource::State::Lost: return LiveIsCamera() ? "NO CAMERA" : "NO INPUT";
        case CameraSource::State::Denied: return "BLOCKED";
        case CameraSource::State::Failed: return "ERROR";
        case CameraSource::State::Closed: break;  // released after a loss (see RefreshCameraList)
    }
    return "NO CAMERA";
}

void App::OnLiveFrame(const FrameRing::Frame& f) {
    liveAgeMs_ = (CameraSource::NowSeconds() - live_->GetStats().lastPublishSec) * 1000.0;
    SettleLiveLayout(f, "Live");
}

void App::SettleLiveLayout(const FrameRing::Frame& f, const char* tag) {
    if (f.width == mediaW_ && f.height == mediaH_) return;
    // First frame, or a mid-stream size change (a capture box switching inputs): settle
    // the layout from the frame aspect. No content detector and no metadata for a live
    // feed — 3840x2160 (the Eyes) is 16:9, which ChooseFullOrHalf reads as SBS-half.
    const bool firstFrame = (mediaW_ == 0);
    if (firstFrame) {
        ClearIdleLogo();
    } else {
        ResetConvertStream();  // a size change is a discontinuity for the converter
    }
    mediaW_ = f.width;
    mediaH_ = f.height;
    bool ambiguous = false;
    MediaInfo li;
    li.kind = MediaKind::Video;
    li.signal = StereoSignal::Aspect;
    li.confidence = 0.5f;
    li.layout = StereoDetect::ChooseFullOrHalf((float)mediaW_ / (float)mediaH_, ambiguous);
    // A live source that knows its packing (two inputs side by side, a mono input) says
    // so; the aspect guess is only for sources that cannot tell (the camera: -1).
    if (isLive_ && live_->LayoutHint() >= 0) {
        li.layout = (StereoLayout)live_->LayoutHint();
        li.signal = StereoSignal::Metadata;
        li.confidence = 1.0f;
    }
    autoInfo_ = li;  // ApplyLayout skips autoInfo_ for Manual; L -> auto must land here
    if (layoutForced_) {  // MEDIAPLAYER_LAYOUT
        li.layout = layoutForcedValue_;
        li.signal = StereoSignal::Manual;
        li.confidence = 1.0f;
    }
    const bool keepPin = layoutPinned_ && !firstFrame;  // a size change keeps a user pin
    const StereoLayout pinned = layoutPinnedValue_;
    ApplyLayout(li);  // clears layoutPinned_
    if (layoutForced_) {
        layoutPinned_ = true;
        layoutPinnedValue_ = layoutForcedValue_;
    }
    if (keepPin) {
        layoutPinned_ = true;
        layoutPinnedValue_ = pinned;
        layout_ = pinned;
        layoutSignal_ = StereoSignal::Manual;
    }
    contentAspect_ = PerEyeAspect(layout_, mediaW_, mediaH_);
    if (firstFrame) ResolveVr("", -1, 0.0f, mediaW_, mediaH_);  // no detection live; `P` pins (#155)
    LOG_INFO("%s: %dx%d %s frames, %s, per-eye aspect %.3f", tag, mediaW_, mediaH_,
             f.format == PixFormat::NV12   ? "NV12"
             : f.format == PixFormat::P016 ? "P016"
             : f.format == PixFormat::V210 ? "v210"
                                           : "I420",
             LayoutLabel().c_str(),
             contentAspect_);
}

// --- Stream URL (#93) ------------------------------------------------------------------

bool App::LoadUrl(const std::string& url, bool keepList) {
    if (deovr::IsDeoVrSource(url)) {  // deovr:// (an unknown scheme to the classifier) or a .json URL
        StartDeoVr(url);
        return true;
    }
    const stream::UrlVerdict v = stream::ClassifyUrl(url);
    const std::string shown = stream::RedactUrl(url);
    if (v.cls == stream::UrlClass::Unsupported) {
        LOG_WARN("Stream: refusing '%s': %s", shown.c_str(), v.reason.c_str());
        ShowToast(v.reason);
        return false;
    }
    if (v.cls == stream::UrlClass::File) {
        LOG_WARN("Stream: '%s' is not a stream URL", shown.c_str());
        ShowToast("Not a stream URL: " + shown);
        return false;
    }
    uiState_.urlSeed = url;  // remembered for the popup, even if the connect fails
    StopConvert(/*restorePicture=*/true);  // off on every source change
    KeepStillForConvert(nullptr, 0, 0);
#if MEDIAPLAYER_PRO
    pro_.OnStill(nullptr, 0, 0, layout_);  // scopes follow the frames again
#endif
    if (isLive_) StopLive(/*showIdleIfEmpty=*/false);
    video_.Stop();   // joins the decode thread (reads the audio clock) before audio
    audio_.Stop();
    convertLastFrame_ = nullptr;  // the ring is reused by the next clip
#if defined(_WIN32)
    renderer_.ClearSharedImports();
#endif
    if (!video_.OpenLive(url)) {  // only without FFmpeg
        ShowToast("Streams unavailable in this build");
        isStream_ = false;
        hasMedia_ = false;
        mediaW_ = mediaH_ = 0;
        LoadIdleLogo();
        return false;
    }
    isStream_ = true;
    // Test / headless: a fixed HLS / DASH rendition index from the start (#205).
    if (const char* q = std::getenv("MEDIAPLAYER_STREAM_QUALITY")) video_.SetStreamQuality(std::atoi(q));
    autoConvWorker_.RequestReset();  // a new stream is a new scene
    streamPaused_ = false;
    streamUrl_ = url;
    isVideo_ = false;
    hasMedia_ = true;
    // No folder behind a stream: arrows and the slideshow have nothing to step through.
    // A DeoVR library is the exception: its entries stay the list.
    currentMediaPath_.clear();
    if (!keepList) {
        folderFiles_.clear();
        folderIndex_ = 0;
        playlistFixed_ = false;
        if (uiState_.slideshowActive) SetSlideshow(false);
    }
    fromBrowserList_ = false;
    uiState_.scrubValue = 0.0f;
    uiState_.scrubActive = false;
    uiState_.scrubTarget = -1.0f;
    slideshowImageElapsed_ = 0.0;
    mediaConvergence_ = 0.0f;
    mediaAutoConvAvailable_ = false;
    mediaEyeSwap_ = false;
    // Layout is settled from the first frame (SettleLiveLayout); until then the previous
    // picture stays up, exactly like the camera.
    mediaW_ = mediaH_ = 0;
    streamStateSeen_ = VideoDecoder::StreamState::Connecting;
    streamLogAt_ = 0.0;
    LOG_INFO("Stream: connecting to '%s'", shown.c_str());
    ShowToast("Connecting: " + stream::UrlHost(url));
    return true;
}

void App::StopStream(bool showIdleIfEmpty) {
    video_.Stop();
    convertLastFrame_ = nullptr;  // the ring is reused by the next clip
    isStream_ = false;
    streamPaused_ = false;
    streamStateSeen_ = VideoDecoder::StreamState::Idle;
    if (showIdleIfEmpty) {
        hasMedia_ = false;
        isVideo_ = false;
        mediaW_ = mediaH_ = 0;
        LoadIdleLogo();
    }
}

void App::OpenUrlPrompt() {
    showHud_ = true;  // the popup lives on the HUD layer
    uiState_.urlPopupRequest = true;
}

std::string App::StreamStatusText() const {
    if (!isStream_) return std::string();
    using S = VideoDecoder::StreamState;
    switch (video_.GetStreamState()) {
        case S::Streaming: return streamPaused_ ? "FROZEN" : "STREAM";
        case S::Connecting: return "CONNECTING";
        case S::Reconnecting: return "RECONNECTING";
        case S::Failed: return "FAILED";
        case S::Idle: break;
    }
    return "FAILED";
}

namespace {
// get_status / set_stream_quality: the HLS / DASH ladder, ascending bandwidth (#205).
nlohmann::json RenditionsJson(const std::vector<VideoDecoder::StreamRung>& rungs) {
    nlohmann::json a = nlohmann::json::array();
    for (const VideoDecoder::StreamRung& r : rungs)
        a.push_back({{"width", r.width}, {"height", r.height}, {"bandwidth", r.bandwidth}, {"codec", r.codec}});
    return a;
}
}  // namespace

std::string App::StreamQualityLabel(const VideoDecoder::StreamStats& ss) const {
    if (ss.rungs < 2 || ss.rung < 0) return std::string();
    const std::vector<VideoDecoder::StreamRung> rungs = video_.GetStreamRungs();
    if (ss.rung >= (int)rungs.size()) return std::string();
    std::string label = std::to_string(rungs[ss.rung].height) + "p";
    if (video_.StreamQuality() < 0) label += " auto";
    return label;
}

void App::PollStream() {
    if (!isStream_) return;
    using S = VideoDecoder::StreamState;
    const S st = video_.GetStreamState();
    const std::string host = stream::UrlHost(streamUrl_);
    if (st != streamStateSeen_) {
        const S was = streamStateSeen_;
        streamStateSeen_ = st;
        const VideoDecoder::StreamStats ss = video_.GetStreamStats();
        switch (st) {
            case S::Streaming:
                LOG_INFO("Stream: '%s' streaming %dx%d %s/%s, first frame %.0f ms after open, "
                         "reconnects=%d",
                         host.c_str(), ss.width, ss.height, ss.codec.c_str(), ss.backend.c_str(),
                         ss.connectMs, ss.reconnects);
                if (was == S::Reconnecting) ShowToast("Stream back: " + host);
                break;
            case S::Reconnecting:
                LOG_WARN("Stream: '%s' lost (%s) - reconnecting", host.c_str(),
                         ss.lastError.c_str());
                ShowToast("Stream lost - reconnecting");
                break;
            case S::Failed:
                LOG_WARN("Stream: '%s' failed: %s", host.c_str(), ss.lastError.c_str());
                ShowToast("Stream: " + (ss.lastError.empty() ? std::string("failed") : ss.lastError));
                // Never got a frame: nothing to freeze on, back to the idle screen.
                if (mediaW_ == 0) StopStream(/*showIdleIfEmpty=*/true);
                break;
            default:
                break;
        }
    }
    // Throttled stats line (every 5 s while streaming) — the log is the headless hook.
    if (isStream_ && st == S::Streaming) {
        const double now = CameraSource::NowSeconds();
        if (now >= streamLogAt_) {
            if (streamLogAt_ > 0.0) {
                const VideoDecoder::StreamStats ss = video_.GetStreamStats();
                LOG_INFO("Stream: %s %dx%d in %.1f fps %.0f kbit/s, panel %.0f fps, frames=%llu "
                         "dropped=%llu stalls=%llu reconnects=%d, rendition %d/%d (%s) switches=%d "
                         "estimate %.0f kbit/s buffer %.1f s, %s",
                         host.c_str(), ss.width, ss.height, ss.fpsIn, ss.kbps, fps_,
                         (unsigned long long)ss.frames, (unsigned long long)ss.dropped,
                         (unsigned long long)ss.stalls, ss.reconnects, ss.rung, ss.rungs,
                         video_.StreamQuality() < 0 ? "auto" : "manual", ss.switches, ss.estKbps,
                         ss.bufferSec, LayoutLabel().c_str());
            }
            streamLogAt_ = now + 5.0;
        }
    }
}

void App::PollLive() {
    if (!isLive_) return;
    const CameraSource::State st = live_->GetState();
    const double now = CameraSource::NowSeconds();
    const bool cam = LiveIsCamera();
    if (st != liveStateSeen_) {
        const CameraSource::State was = liveStateSeen_;
        liveStateSeen_ = st;
        using S = CameraSource::State;
        switch (st) {
            case S::Streaming: {
                const CameraSource::Stats cs = live_->GetStats();
                LOG_INFO("Live: '%s' streaming %dx%d NV12 @%d requested (%s range)%s",
                         live_->DeviceName().c_str(), cs.w, cs.h, cs.fpsReq,
                         cs.fullRange ? "full" : "limited",
                         cs.mjpgPath ? " via MJPG decoders" : "");
                if (was == S::Stalled) ShowToast("Live");
                break;
            }
            case S::Stalled:
                ShowToast(cam ? "No camera signal" : "No input signal");
                break;
            case S::Lost:
                ShowToast(cam ? "Camera disconnected" : "Input lost");
                break;
            case S::Denied:
            case S::Failed: {
                const std::string err = live_->LastError();
                const bool denied = (st == S::Denied);
                LOG_WARN("Live: '%s' %s: %s", live_->DeviceName().c_str(),
                         denied ? "blocked" : "failed", err.c_str());
                ShowToast(denied ? "Camera blocked by Windows privacy settings - "
                                   "Settings > Privacy & security > Camera"
                                 : std::string(cam ? "Camera: " : "Input: ") + err);
                // Never got a frame: there is nothing to freeze on, so go back to idle
                // rather than leave a dead source up. After frames, keep the last one.
                if (mediaW_ == 0) StopLive(/*showIdleIfEmpty=*/true);
                break;
            }
            default:
                break;
        }
    }
    // Ladder rung 4: the device delivers well under what was asked (CPU-bound decode on
    // a weak box). Hint once; no automatic re-open (that re-negotiates the device).
    if (isLive_ && cam && st == CameraSource::State::Streaming && !liveSlowWarned_) {
        const CameraSource::Stats cs = camera_.GetStats();
        const bool warm = cs.fpsReq > 0 && cs.published > (uint64_t)cs.fpsReq * 2;
        if (warm && cs.deliveredFps < 0.8f * (float)cs.fpsReq) {
            if (liveSlowSince_ < 0.0) liveSlowSince_ = now;
            if (now - liveSlowSince_ >= 3.0) {
                liveSlowWarned_ = true;
                LOG_WARN("Live: camera delivers %.0f of %d fps requested", cs.deliveredFps,
                         cs.fpsReq);
                char t[96];
                std::snprintf(t, sizeof(t), "Camera: CPU-bound at %.0f fps; try --camera-fps=30",
                              cs.deliveredFps);
                ShowToast(t);
            }
        } else {
            liveSlowSince_ = -1.0;
        }
    }
}

// --- VR180 / VR360 viewer (#155) -------------------------------------------------------

float App::FitAspect() const {
    if (VrActive()) return VrWindowAspect();  // the window into the scene fills the window
    return contentAspect_ * proDesqueeze_;
}

bool App::VrActive() const {
    return vrProj_ != vr::Projection::None && hasMedia_ && !isLogo_ && !convertBound_;
}

float App::VrWindowAspect() const {
    uint32_t cw = 0, ch = 0;
    window_.PixelSize(cw, ch);
    return (cw && ch) ? (float)cw / (float)ch : 16.0f / 9.0f;
}

float App::VrDefaultFovDeg() const {
    // Life-size: the window's physical width on the panel, seen from the nominal viewing
    // distance. The window's share of the panel comes from its pixel width.
    uint32_t cw = 0, ch = 0;
    window_.PixelSize(cw, ch);
    const float panelM = xr_.DisplayWidthMeters();
    const uint32_t panelPx = xr_.DisplayPixelWidth();
    float frac = (panelPx && cw) ? (float)cw / (float)panelPx : 1.0f;
    if (frac > 1.0f) frac = 1.0f;
    const float dist = xr_.NominalViewerDistance() > 0.05f ? xr_.NominalViewerDistance() : 0.6f;
    const float fov = vr::LifeSizeHFovDeg(panelM * frac, dist);
    return std::min(vrLimits_.fovMaxDeg, std::max(vrLimits_.fovMinDeg, fov));
}

void App::ResolveVr(const std::string& path, int sphKind, float sphCoverage, int frameW, int frameH, int sphPadding) {
    vrAuto_ = vr::Projection::None;
    vrCubePadPx_ = sphKind >= 0 ? sphPadding : 0;  // only the container states a cubemap's padding
    vrSignal_ = "";
    vrView_ = vr::ViewState{};  // every file opens re-centred, life-size
    ++vrViewGen_;
    vrPinned_ = vrForced_;
    vrPinnedValue_ = vrForcedValue_;
    const float aspect = (frameW > 0 && frameH > 0) ? (float)frameW / (float)frameH : 0.0f;
    int packingHint = -1;
    vrFisheyeFovDeg_ = vrFisheyeFovBase_;  // a lens stated by the previous file does not carry over
    // A stream has no path; its URL names it (a DeoVR library's video is usually a URL).
    const std::string key = !path.empty() ? path : (isStream_ ? streamUrl_ : std::string());
    bool deovrPacking = false;
    if (const deovr::Item* h = DeoVrHint(key); h && h->projectionStated) {
        // The library says so: the site's own word for its video (deovr.com/doc).
        vrAuto_ = h->projection;
        vrSignal_ = "deovr";
        packingHint = h->packing;
        deovrPacking = h->packing >= 0;
        if (h->fisheyeFovDeg > 0.0f) vrFisheyeFovDeg_ = h->fisheyeFovDeg;
    }
    if (vrAuto_ == vr::Projection::None && !*vrSignal_ && sphKind >= 0) {
        vrAuto_ = vr::FromSpherical(sphKind, sphCoverage);
        if (vrAuto_ != vr::Projection::None) vrSignal_ = "metadata";
    }
    if (vrAuto_ == vr::Projection::None && !*vrSignal_ && !key.empty()) {
        vr::Projection fp = vr::Projection::None;
        int hint = -1;
        float lensFov = 0.0f;
        // A URL's query / fragment is not part of its name.
        const std::string name = stream::IsNetworkUrl(key) ? key.substr(0, key.find_first_of("?#")) : key;
        // A name is a hint, not a fact: honoured only on a frame shaped like that projection.
        if (vr::ProjectionFromFilename(name, fp, hint, &lensFov) && vr::AspectPlausible(fp, aspect)) {
            vrAuto_ = fp;
            vrSignal_ = "filename";
            packingHint = hint;
            if (lensFov > 0.0f) vrFisheyeFovDeg_ = lensFov;  // DeoVR's lens tokens (_mkx200 ...)
        }
    }
    vrProj_ = vrPinned_ ? vrPinnedValue_ : vrAuto_;
    if (vrPinned_) vrSignal_ = "manual";
    if (vrProj_ == vr::Projection::None) return;
    // The packing: a strong layer (the user, container stereo metadata, an explicit name)
    // keeps its word; otherwise the projection's known eye aspect decides (a 2:1 frame is
    // SBS for VR180 but MONO for VR360).
    // A DeoVR library's stereoMode outranks everything but the user.
    const bool strong = deovrPacking ? layoutSignal_ == StereoSignal::Manual
                                     : (layoutSignal_ == StereoSignal::Manual ||
                                        layoutSignal_ == StereoSignal::Metadata ||
                                        layoutSignal_ == StereoSignal::Filename);
    if (!strong) {
        StereoLayout l = packingHint == 1   ? StereoLayout::SbsFull
                         : packingHint == 2 ? StereoLayout::TbFull
                         : packingHint == 0 ? StereoLayout::Mono
                                            : vr::PackingFromAspect(vrProj_, aspect);
        if (l != layout_) LOG_INFO("VR: packing %s -> %s (from the %s frame aspect %.2f)", MediaSource::LayoutName(layout_),
                                   MediaSource::LayoutName(l), vr::ProjectionName(vrProj_), aspect);
        layout_ = l;
        if (layoutSignal_ != StereoSignal::Manual) autoInfo_.layout = l;  // L -> auto lands here
        contentAspect_ = PerEyeAspect(layout_, mediaW_, mediaH_);
    }
    LOG_INFO("VR: %s %s (%s), default FOV %.1f deg%s", vr::ProjectionName(vrProj_), MediaSource::LayoutName(layout_),
             vrSignal_, VrDefaultFovDeg(),
             vrProj_ == vr::Projection::Fisheye
                 ? (" lens " + std::to_string((int)(vrFisheyeFovDeg_ + 0.5f)) + " deg").c_str()
                 : "");
    VrViewerCameOn(std::string(vr::ProjectionName(vrProj_)) + " viewer");
}

void App::VrViewerCameOn(const std::string& toast) {
    if (!toast.empty()) ShowToast(toast);
    if (vrHintShown_) return;
    vrHintShown_ = true;
    vrHintPending_ = true;  // TickUi shows it once the toast is free (the start-up mode toast)
    if (hintsFile_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(hintsFile_).parent_path(), ec);
    std::ofstream out(std::filesystem::u8path(hintsFile_), std::ios::app);
    out << kVrHintId << "\n";
    if (!out) LOG_WARN("hints: could not write '%s'", hintsFile_.c_str());
}

void App::FillProjectionPicker() {
    // "Auto" names what detection found, so a VR file shown flat by choice reads as such.
    uiState_.projectionRows.clear();
    std::string autoRow = "Auto (";
    autoRow += vrAuto_ == vr::Projection::None ? "flat" : vr::ProjectionName(vrAuto_);
    uiState_.projectionRows.push_back(autoRow + ")");
    uiState_.projectionCurrent = 0;
    for (size_t i = 0; i < std::size(kVrPickerOrder); ++i) {
        std::string row = vr::ProjectionName(kVrPickerOrder[i]);
        if (!row.empty()) row[0] = (char)std::toupper((unsigned char)row[0]);  // "flat" -> "Flat"
        uiState_.projectionRows.push_back(row);
        if (vrPinned_ && vrPinnedValue_ == kVrPickerOrder[i]) uiState_.projectionCurrent = (int)i + 1;
    }
    uiState_.projectionName = vr::ProjectionName(VrActive() ? vrProj_ : vr::Projection::None);
    // On the bar while VR is up, and while a detected VR file is shown flat (the way back).
    const bool picture = hasMedia_ && !isLogo_ && !convertBound_;
    uiState_.projectionOnBar = VrActive() || (picture && vrAuto_ != vr::Projection::None);
    uiState_.fisheyeFovShown = VrActive() && vrProj_ == vr::Projection::Fisheye;
    uiState_.fisheyeFovDeg = vrFisheyeFovDeg_;
#if !MEDIAPLAYER_PRO
    uiState_.projectionKey = "P cycles";
    uiState_.projectionKeyHint = " (P cycles)";
#endif
}

void App::SelectProjectionRow(int row) {
    if (row == 0) SetVrProjectionPin(false, vrAuto_, "ui");
    else if (row > 0 && row <= (int)std::size(kVrPickerOrder)) SetVrProjectionPin(true, kVrPickerOrder[row - 1], "ui");
}

void App::SetVrProjectionPin(bool pin, vr::Projection p, const char* why) {
    vrPinned_ = pin;
    vrPinnedValue_ = p;
    vrForced_ = false;  // an explicit choice retires the MEDIAPLAYER_VR seed
    vrProj_ = pin ? p : vrAuto_;
    vrSignal_ = pin ? "manual" : (vrAuto_ != vr::Projection::None ? vrSignal_ : "");
    vrView_ = vr::ViewState{};
    ++vrViewGen_;
    LOG_INFO("VR projection %s: %s (%s)", pin ? "pinned" : "auto", vr::ProjectionName(vrProj_), why);
    const std::string toast = std::string("Projection: ") + (pin ? "" : "auto - ") + vr::ProjectionName(vrProj_);
    if (VrActive()) VrViewerCameOn(toast);  // the first time, then how to steer it
    else ShowToast(toast);
}

void App::CycleVrProjection() {
    using P = vr::Projection;
    // auto -> flat -> VR180 -> VR360 -> fisheye -> 360 cubemap -> 360 EAC -> auto
    if (!vrPinned_) SetVrProjectionPin(true, P::None, "key");
    else if (vrPinnedValue_ == P::None) SetVrProjectionPin(true, P::Equirect180, "key");
    else if (vrPinnedValue_ == P::Equirect180) SetVrProjectionPin(true, P::Equirect360, "key");
    else if (vrPinnedValue_ == P::Equirect360) SetVrProjectionPin(true, P::Fisheye, "key");
    else if (vrPinnedValue_ == P::Fisheye) SetVrProjectionPin(true, P::Cubemap, "key");
    else if (vrPinnedValue_ == P::Cubemap) SetVrProjectionPin(true, P::Eac, "key");
    else SetVrProjectionPin(false, vrAuto_, "key");
}

void App::VrSteer(float dYawDeg, float dPitchDeg, float fovScale) {
    const float fov0 = VrFovDeg();
    vrView_.yawDeg += dYawDeg;
    vrView_.pitchDeg += dPitchDeg;
    if (fovScale != 1.0f) vrView_.fovDeg = fov0 * fovScale;
    vr::Clamp(vrView_, vrProj_, VrStereo(), VrFovDeg(), VrWindowAspect(), vrLimits_);
    ++vrViewGen_;
}

void App::VrRecenter(const char* why) {
    vrView_ = vr::ViewState{};
    ++vrViewGen_;
    LOG_INFO("VR view re-centred (%s)", why);
    ShowToast("View re-centred");
}

void App::VrHandleInput(bool& activity) {
    window_.SetArrowsPanView(VrActive());
    // In Pro, P is the pixel probe and R the rig history strip, so neither may also change
    // the VR view: P flipped a stereo picture to flat / VR180 mid-review. Pro still detects
    // VR media on its own, sets the projection over MCP, and re-centres on a double-click.
    const bool cycleProjection = window_.TakeCycleProjectionRequest();
    bool recenter = window_.TakeRecenterRequest();
#if MEDIAPLAYER_PRO
    (void)cycleProjection;
    recenter = false;
#else
    if (cycleProjection) {  // 'P'
        CycleVrProjection();
        activity = true;
    }
#endif
    float dx = 0.f, dy = 0.f;
    const bool dragged = window_.TakeViewDrag(dx, dy);
    const float wheel = window_.TakeWheelSteps();
    const bool dbl = window_.TakeDoubleClick();
    int nx = 0, ny = 0;
    const bool nudged = window_.TakeViewNudge(nx, ny);
    if (!VrActive()) return;  // flat media: the gestures keep their usual meaning (or none)
    const bool uiMouse = imgui_.Ready() && imgui_.WantCaptureMouse();
    if (recenter || (dbl && !uiMouse)) {
        VrRecenter(recenter ? "R" : "double-click");
        activity = true;
        return;
    }
    if (dragged && !uiMouse) {
        // Grab the scene: dragging right turns the view left. One window width of drag is
        // one field of view.
        uint32_t pw = 0, ph = 0;
        window_.PointSize(pw, ph);
        const float degPerPt = VrFovDeg() / (float)std::max(1u, pw);
        VrSteer(-dx * degPerPt, dy * degPerPt, 1.0f);
    }
    if (wheel != 0.0f && !uiMouse) VrSteer(0.f, 0.f, std::pow(0.9f, wheel));  // up = zoom in
    if (nudged) {
        VrSteer(5.0f * (float)nx, 5.0f * (float)ny, 1.0f);
        activity = true;
    }
}

std::string App::VrViewJson() const {
    nlohmann::json o;
    o["active"] = VrActive();
    o["projection"] = vr::ProjectionId(vrProj_);
    o["projection_signal"] = vrSignal_;
    o["projection_pinned"] = vrPinned_;
    o["detected_projection"] = vr::ProjectionId(vrAuto_);
    o["stereo"] = VrStereo();
    o["layout"] = MediaSource::LayoutName(layout_);
    const vr::Model m = vr::ModelFor(vrProj_, VrStereo());
    o["model"] = m == vr::Model::Plane ? "plane (off-axis window, rectified)"
                 : m == vr::Model::Cylinder ? "cylinder (ODS 360, rectified)"
                                            : "free (mono)";
    o["yaw_deg"] = vrView_.yawDeg;
    o["pitch_deg"] = vrView_.pitchDeg;
    o["fov_deg"] = VrFovDeg();
    o["fov_default_deg"] = VrDefaultFovDeg();
    o["pan_max_deg"] = vrLimits_.panMaxDeg;
    o["pitch_max_deg"] = vrLimits_.pitchMaxDeg;
    o["fisheye_fov_deg"] = vrFisheyeFovDeg_;
    o["cube_padding_px"] = vrCubePadPx_;
    return o.dump();
}

// --- Auto-convergence (#92) ----------------------------------------------------------

void App::SetAutoConv(bool on, const char* why) {
    // A on a DisplayXR Camera file whose own convergence is on screen is an explicit
    // "re-measure" (#304): auto-conv measures it, seeded from the file's value. With A already
    // on (carried over from another file, standing aside here), the press re-measures rather
    // than turning A off. A LIF keeps its rule. Not for the launch flag: that is no press.
    if (std::strcmp(why, "launch") != 0 && !dxrRemeasure_ && FileConvergenceWins() && !mediaHasBakedConv_ &&
        (on || autoConvEnabled_)) {
        dxrRemeasure_ = true;
        if (autoConvEnabled_) autoConvEnabled_ = false;  // restart the measurement below
        on = true;
    } else if (!on && dxrRemeasure_) {
        // A off: hand the picture back to the file's value once the measurement is dropped.
        const bool was = autoConvEnabled_;
        autoConvEnabled_ = false;
        dxrRemeasure_ = false;
        autoConvCtl_.Reset();
        autoConvergence_ = 0.0f;
        if (was) {
            LOG_INFO("auto-conv OFF (%s): the camera file's own convergence again", why);
            ShowToast("Auto-convergence off: convergence as shot");
        }
        return;
    }
    if (on == autoConvEnabled_) return;
    // A still's applied estimate (#180) is what A measures on it: hand the value over both
    // ways, so A on / off neither drops to 0 nor stacks the two. A file whose own
    // convergence wins keeps showing it with A on, so there is nothing to hand over.
    const float handover = AutoConvApplies() ? MediaAutoShift() : 0.0f;
    autoConvEnabled_ = on;
    if (!on && MediaAutoShift() != 0.0f) {
        autoConvCtl_.Reset();
        autoConvergence_ = 0.0f;
    }
    if (on) {
        if (handover != 0.0f) {
            autoConvCtl_.Seed(handover);
            autoConvergence_ = handover;
        }
        autoConvWorker_.Start();  // idles on a condition variable while off
        autoConvWorker_.RequestReset();
        autoConvHaveResult_ = false;
        autoConvLastSubmitMs_ = -1e9;
        autoConvMin_ = autoConvMax_ = autoConvergence_;
        autoConvSum_ = autoConvMsSum_ = autoConvMsMax_ = 0.0;
        autoConvTicks_ = autoConvMeasures_ = 0;
        autoConvKey_ = AutoConvKey{};  // a still / paused clip is measured afresh
        autoConvChangePending_ = 0;
    }
    LOG_INFO("auto-conv %s (%s, policy %s)", on ? "ON" : "OFF", why,
             autoconv::PolicyName(autoConvPolicy_));
    ShowToast(on ? std::string("Auto-convergence: ") + autoconv::PolicyName(autoConvPolicy_)
                 : std::string("Auto-convergence off"));
}

void App::SetAutoConvPolicy(autoconv::SubjectPolicy p) {
    autoConvPolicy_ = p;
    if (p != autoconv::SubjectPolicy::Focus) autoConvHasFocus_ = false;
    LOG_INFO("auto-conv policy %s", autoconv::PolicyName(p));
    ShowToast(std::string("Auto-conv policy: ") + autoconv::PolicyName(p));
}

void App::SetAutoConvFocus(float u, float v) {
    autoConvFocus_[0] = std::min(1.0f, std::max(0.0f, u));
    autoConvFocus_[1] = std::min(1.0f, std::max(0.0f, v));
    autoConvHasFocus_ = true;
    autoConvPolicy_ = autoconv::SubjectPolicy::Focus;
    LOG_INFO("auto-conv focus pinned at (%.3f, %.3f)", autoConvFocus_[0], autoConvFocus_[1]);
    if (!autoConvEnabled_) SetAutoConv(true, "focus");
    else ShowToast("Auto-conv: subject pinned");
}

bool App::AutoConvApplies() const {
    if (!hasMedia_ || isLogo_ || !packing::IsPacked(layout_)) return false;
    return !FileConvergenceWins();
}

bool App::FileConvergenceWins() const {
    // A LIF's baked convergence and a DisplayXR Camera file's own (still or clip) win
    // over auto-conv: it stands aside, as the HUD says (DxrStereo.h).
    return dxrfile::FileConvergenceWins(LiveSource(), mediaHasBakedConv_,
                                        mediaConvFromFile_ && mediaAutoConvAvailable_,
                                        layout_ == StereoLayout::SbsFull, dxrRemeasure_);
}

bool App::MediaAutoShiftOn() const {
    if (!mediaAutoConvAvailable_ || !mediaAutoConvOn_ || layout_ != StereoLayout::SbsFull) return false;
    return !(autoConvEnabled_ && AutoConvApplies());
}

float App::MediaAutoShift() const {
    if (!MediaAutoShiftOn()) return 0.0f;
    // A camera clip's per-frame convergence follows the frame on screen (already a shift).
    float v = mediaAutoConvergence_;
    if (isVideo_ && !dxrClipCurve_.Empty())
        v = dxrClipCurve_.ShiftAt((int64_t)std::llround(video_.PositionSeconds() * 1e6), mediaAutoConvergence_);
    return swapEyes_ != mediaEyeSwap_ ? -v : v;
}

const uint8_t* App::AutoConvLuma8(const FrameRing::Frame& f) {
    if (f.format != PixFormat::P016) return f.plane[0].data();
    // 16-bit (Pro's 10-bit path): the measurement is 8-bit.
    const size_t n = (size_t)f.width * (size_t)f.height;
    autoConvLuma8_.resize(n);
    const uint16_t* s16 = reinterpret_cast<const uint16_t*>(f.plane[0].data());
    for (size_t i = 0; i < n; ++i) autoConvLuma8_[i] = (uint8_t)(s16[i] >> 8);
    return autoConvLuma8_.data();
}

App::AutoConvKey App::AutoConvKeyNow(int64_t serial) const {
    AutoConvKey k;
    k.valid = true;
    k.media = autoConvMedia_;
    k.serial = serial;
    k.layout = layout_;
    k.swap = (swapEyes_ != mediaEyeSwap_);
    k.policy = autoConvPolicy_;
    k.vrGen = VrActive() ? vrViewGen_ : 0u;
    if (autoConvPolicy_ == autoconv::SubjectPolicy::Focus && autoConvHasFocus_) {
        k.fx = autoConvFocus_[0];
        k.fy = autoConvFocus_[1];
    }
    return k;
}

void App::SubmitAutoConv(const uint8_t* luma, int w, int h, double nowMs) {
    autoConvLastSubmitMs_ = nowMs;
    // Measure on the halves the viewer's eyes actually see (X / container swap).
    const bool swap = (swapEyes_ != mediaEyeSwap_);
    const bool focus = autoConvPolicy_ == autoconv::SubjectPolicy::Focus && autoConvHasFocus_;
    if (VrActive()) {
        // VR viewer (#155): measure what the eyes are SHOWN - each eye's window rendered
        // through the sphere (no convergence shift), side by side - so the shift the
        // controller returns is a fraction of the window's width, as the draw applies it.
        const float aspect = VrWindowAspect();
        const int ew = 480, eh = std::max(32, (int)(480.0f / std::max(0.25f, aspect)));
        vrAutoConvBuf_.assign((size_t)ew * 2 * eh, 0);
        const vr::EyeWindow win = vr::ComputeWindow(vrProj_, VrStereo(), vrView_, VrFovDeg(), aspect, 0.0f);
        const auto t0 = std::chrono::steady_clock::now();
        for (int e = 0; e < 2; ++e)
            vr::RenderEyeGray(luma, w, h, w, vr::EyeRectFor(layout_, (e == 1) != swap), vrProj_, vrFisheyeFovDeg_, win,
                              vrAutoConvBuf_.data() + e * ew, ew, eh, ew * 2,
                              (int)std::lround((float)vrCubePadPx_ * (float)w / (float)std::max(1, mediaW_)));
        const double renderMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        autoConvDownsampleMs_ = renderMs + autoConvWorker_.Submit(vrAutoConvBuf_.data(), ew * 2, ew * 2, eh,
                                                                  StereoLayout::SbsFull, false, autoConvPolicy_,
                                                                  focus ? autoConvFocus_ : nullptr, nowMs, ++autoConvTag_);
        if (nowMs < autoConvSnapUntilMs_) autoConvSnapLastTag_ = autoConvTag_;
        return;
    }
    autoConvDownsampleMs_ =
        autoConvWorker_.Submit(luma, w, w, h, layout_, swap, autoConvPolicy_,
                               focus ? autoConvFocus_ : nullptr, nowMs, ++autoConvTag_);
    if (nowMs < autoConvSnapUntilMs_) autoConvSnapLastTag_ = autoConvTag_;
}

void App::SampleAutoConv(const FrameRing::Frame& f) {
    if (!isVideo_ && !LiveSource()) return;
    if (isVideo_) autoConvHeldFrame_ = &f;  // the static path re-reads it while paused
    if (!autoConvEnabled_ || !AutoConvApplies()) return;
#if MEDIAPLAYER_PRO
    if (!proPerf_.autoConv) return;  // MEDIAPLAYER_PRO_AUTOCONV=0: no sampling (A/B, docs/PRO.md)
#endif
    if (LiveSource() && LivePaused()) return;
    // A paused / ended clip shows one picture: SampleAutoConvStatic measures it (a frame
    // step or a seek lands here as a new frame and is picked up there, unthrottled).
    if (isVideo_ && (video_.Paused() || video_.Ended())) return;
    // Zero-copy (#28) frames carry no CPU pixels: not measured (the CPU path is the default).
    // Raw v210 (#238 phase 1) has no 8-bit luma plane to measure yet (phase 2: a decimated
    // decode of the card rows).
    if (f.gpu || f.format == PixFormat::V210 || f.plane[0].empty() || f.width < 64 || f.height < 32) return;
    const double nowMs = CameraSource::NowSeconds() * 1000.0;
    if (nowMs - autoConvLastSubmitMs_ < 200.0) return;  // ~5 Hz
    SubmitAutoConv(AutoConvLuma8(f), f.width, f.height, nowMs);
    if (isVideo_) autoConvKey_ = AutoConvKeyNow(f.serial);
}

void App::SampleAutoConvStatic() {
    if (!autoConvEnabled_ || LiveSource() || !AutoConvApplies()) return;
#if MEDIAPLAYER_PRO
    if (!proPerf_.autoConv) return;  // MEDIAPLAYER_PRO_AUTOCONV=0: no sampling (A/B, docs/PRO.md)
#endif
    const uint8_t* luma = nullptr;
    int w = 0, h = 0;
    int64_t serial = 0;
    const FrameRing::Frame* f = nullptr;
    if (isVideo_) {
        if (!(video_.Paused() || video_.Ended())) return;  // playing: SampleAutoConv
        f = autoConvHeldFrame_;
        if (!f || f->gpu || f->plane[0].empty() || f->width < 64 || f->height < 32) return;
        serial = f->serial;
    } else if (autoConvStill_.empty()) {
        return;
    }
    const AutoConvKey k = AutoConvKeyNow(serial);
    if (k.Same(autoConvKey_)) return;
    // A VR drag changes the view every frame: re-measure at most ~7 Hz while it moves.
    if (VrActive() && autoConvKey_.valid && k.vrGen != autoConvKey_.vrGen &&
        CameraSource::NowSeconds() * 1000.0 - autoConvLastSubmitMs_ < 150.0)
        return;
    if (f) {
        luma = AutoConvLuma8(*f);
        w = f->width;
        h = f->height;
    } else {
        luma = autoConvStill_.data();
        w = autoConvStillW_;
        h = autoConvStillH_;
    }
    // One picture: every measurement starts clean (no median-of-3 across a layout or eye
    // order change). A different frame (new file, seek, step) snaps; the same picture
    // measured differently (layout, X, policy, the focus pin, A turned on) glides, unthrottled.
    const bool newPicture =
        autoConvKey_.valid && (k.media != autoConvKey_.media || k.serial != autoConvKey_.serial);
    autoConvWorker_.RequestReset();
    SubmitAutoConv(luma, w, h, CameraSource::NowSeconds() * 1000.0);
    autoConvChangePending_ = std::max(autoConvChangePending_, newPicture ? 2 : 1);
    autoConvChangeFrom_ = autoConvTag_;
    autoConvKey_ = k;
}

void App::AutoConvNewPicture(bool newMedia) {
    autoConvWorker_.RequestReset();  // applied before the next submission is measured
    autoConvChangePending_ = 2;
    autoConvChangeFrom_ = autoConvTag_ + 1;  // whatever is in flight is the old picture
    autoConvLastSubmitMs_ = -1e9;            // measure the first frame after it at once
    // The decoder lands a seek on its next iteration, so the first frame or two sampled
    // after it may still be the old position: every submission in this window snaps.
    autoConvSnapUntilMs_ = CameraSource::NowSeconds() * 1000.0 + 500.0;
    if (!newMedia) return;
    // A new file: the old file's shift means nothing here. Drop it now (0 until the first
    // measurement snaps in), and forget the old file's still / held frame.
    autoConvCtl_.Reset();
    autoConvergence_ = 0.0f;
    ++autoConvMedia_;
    autoConvKey_ = AutoConvKey{};
    autoConvHeldFrame_ = nullptr;
    autoConvStill_.clear();
    autoConvStillW_ = autoConvStillH_ = 0;
    mediaHasBakedConv_ = false;
    mediaAutoConvOn_ = true;
    mediaConvFromFile_ = false;  // the loader that follows says when it is the file's own
    dxrRemeasure_ = false;       // a re-measure (A) is per file
}

void App::KeepStillForAutoConv(const uint8_t* rgba, int w, int h) {
    // Kept whether or not auto-conv is on, so A can be pressed later; a layout override
    // re-measures from it.
    autoconv::StillLuma(rgba, w, h, autoConvStill_, autoConvStillW_, autoConvStillH_);
}

void App::TickAutoConv() {
    const double now = CameraSource::NowSeconds();
    double dt = autoConvLastTickSec_ < 0.0 ? 0.0 : now - autoConvLastTickSec_;
    autoConvLastTickSec_ = now;
    if (dt > 0.25) dt = 0.25;  // a stall is not a reason to jump
    autoconv::Result r;
    if (autoConvWorker_.Running() && autoConvWorker_.TakeResult(r)) {
        autoConvLast_ = r;
        autoConvHaveResult_ = true;
        ++autoConvMeasures_;
        autoConvMsSum_ += r.ms;
        autoConvMsMax_ = std::max(autoConvMsMax_, r.ms);
        // While a change is pending, a measurement of the old picture (submitted before the
        // seek / load / re-measure) must not steer; the first one after it carries the change.
        const bool stale = autoConvChangePending_ && r.tag < autoConvChangeFrom_;
        if (autoConvEnabled_ && AutoConvApplies() && !stale) {
            if (autoConvChangePending_) {
                autoConvCtl_.ExpectChange(autoConvChangePending_ == 2);
                autoConvChangePending_ = 0;
            } else if (r.tag <= autoConvSnapLastTag_) {
                autoConvCtl_.ExpectChange(true);  // still inside a seek's settle window
            }
            autoConvCtl_.Update(r);
        }
    }
    autoConvCtl_.Tick(dt, autoConvEnabled_ && AutoConvApplies());
    autoConvergence_ = autoConvCtl_.Value();
    if (!autoConvEnabled_) return;
    autoConvMin_ = std::min(autoConvMin_, autoConvergence_);
    autoConvMax_ = std::max(autoConvMax_, autoConvergence_);
    autoConvSum_ += autoConvergence_;
    ++autoConvTicks_;
    if (now - autoConvLastLogSec_ >= 1.0) {
        autoConvLastLogSec_ = now;
        const autoconv::Result& l = autoConvLast_;
        LOG_INFO("autoconv: %s d=%+.2f%% conv=%+.3f%% target=%+.3f%% ncc %.2f blocks %d "
                 "rule %s%s%s ok=%d meas %.2f ms (max %.2f) ds %.2f ms near %+.2f%% far %+.2f%% "
                 "mad %.1f eye %dx%d",
                 autoconv::PolicyName(autoConvPolicy_), l.disparityFrac * 100.0f,
                 autoConvergence_ * 100.0f, autoConvCtl_.Target() * 100.0f, l.ncc,
                 l.blocksMatched, l.rule, *autoConvCtl_.Clamp() ? " clamp-" : "",
                 autoConvCtl_.Clamp(), l.ok ? 1 : 0, l.ms, autoConvMsMax_, autoConvDownsampleMs_,
                 l.nearFrac * 100.0f, l.farFrac * 100.0f, l.sceneMad, l.eyeW, l.eyeH);
    }
}

std::string App::AutoConvHudText() const {
    char t[128];
    if (!autoConvEnabled_) {
        std::snprintf(t, sizeof(t), "autoconv OFF");
    } else if (!AutoConvApplies()) {
        // On, but nothing to measure: mono / Dual, or a file whose own convergence wins.
        const bool fileWins = hasMedia_ && packing::IsPacked(layout_) && FileConvergenceWins();
        std::snprintf(t, sizeof(t), "autoconv ON  idle (%s)",
                      !fileWins ? "not stereo" : mediaHasBakedConv_ ? "LIF convergence" : "file convergence, A re-measures");
    } else {
        std::snprintf(t, sizeof(t), "autoconv ON %s  d=%+.1f%%  conv=%+.1f%%  ncc %.2f  %.1f ms",
                      autoconv::PolicyName(autoConvPolicy_), autoConvLast_.disparityFrac * 100.0f,
                      autoConvergence_ * 100.0f, autoConvLast_.ncc, autoConvLast_.ms);
    }
    return t;
}

void App::HandleDroppedPaths(std::vector<std::string> paths) {
    browserNav_ = false;
    namespace fs = std::filesystem;

    const size_t dropped = paths.size();
    if (dropped == 1 && deovr::IsDeoVrSource(paths[0])) {  // one DeoVR library: it is its own playlist
        StartDeoVr(paths[0]);
        return;
    }
    // A dropped FOLDER means the same thing as a folder on the command line, so it is
    // expanded the same way (non-recursive, sorted, supported files only) — see the argv
    // branch in Init(). Without this a folder fails the extension test in IsSupported()
    // and is rejected as an unsupported file, which is the one drop gesture a media
    // player with folder navigation should obviously accept.
    const bool droppedOneFolder =
        dropped == 1 && [&] { std::error_code ec; return fs::is_directory(paths[0], ec) && !ec; }();

    std::vector<std::string> good;
    good.reserve(dropped);
    size_t rejected = 0;
    for (auto& p : paths) {
        std::error_code ec;
        if (fs::is_directory(p, ec) && !ec) {
            std::vector<std::string> inFolder;
            for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code fe;
                if (!it->is_regular_file(fe) || fe) continue;
                const std::string s = it->path().string();
                if (MediaSource::IsSupported(s)) inFolder.push_back(s);
            }
            std::sort(inFolder.begin(), inFolder.end());   // folders contribute in name order
            if (inFolder.empty()) ++rejected;              // an empty folder is a rejected item
            good.insert(good.end(), std::make_move_iterator(inFolder.begin()),
                        std::make_move_iterator(inFolder.end()));
            continue;
        }
#if MEDIAPLAYER_PRO
        if (pro_.HandleDroppedPath(p)) continue;  // a .cube / CDL loads as a look, not media
#endif
        if (MediaSource::IsSupported(p)) good.push_back(std::move(p));  // keep drop order
        else ++rejected;
    }
    if (good.empty()) {
        // Never reject silently — the user aimed at the window and nothing happened.
        LOG_INFO("Drop: %zu item(s), none supported", dropped);
        ShowToast(droppedOneFolder      ? "No supported media in folder"
                  : dropped == 1        ? "Unsupported file type"
                                        : "No supported files in drop");
        return;
    }

    if (droppedOneFolder) {
        // Exactly the argv-folder gesture: open the first asset and let the normal
        // directory scan govern ↑/↓, so the folder itself becomes the nav list.
        playlistFixed_ = false;
        LOG_INFO("Drop: folder '%s', %zu asset(s), opening first", paths[0].c_str(), good.size());
        ReloadMedia(good.front());
        if (currentMediaPath_ == good.front()) NoteRecent(paths[0]);
        // Dropping a folder means "play this folder" — so it starts the slideshow, unlike
        // dropping a single file. SetSlideshow (not ToggleSlideshow) so a second folder
        // drop during a running slideshow keeps it running instead of stopping it, and it
        // runs AFTER the load because it reads isVideo_ to set play-once on a clip.
        SetSlideshow(true);
        char t[64];
        std::snprintf(t, sizeof(t), "Slideshow: %zu items", good.size());
        ShowToast(t);   // replaces SetSlideshow's generic "Slideshow on"
        return;
    }

    if (good.size() == 1) {
        // A single drop is the same gesture as Ctrl+O: load it and let the normal
        // directory scan govern ↑/↓, so the user can walk the containing folder.
        playlistFixed_ = false;
        LOG_INFO("Drop: loading '%s'", good[0].c_str());
        if (rejected > 0) {
            char t[64];
            std::snprintf(t, sizeof(t), "Loaded 1 of %zu (%zu unsupported)", dropped, rejected);
            ShowToast(t);
        }
        ReloadMedia(good[0]);
        if (currentMediaPath_ == good[0]) NoteRecent(good[0]);
        return;
    }

    // Multi-file drop: the dropped set IS the nav list. Install it BEFORE loading —
    // RebuildFolderList() sees playlistFixed_ and re-locates the index inside it
    // rather than rescanning the parent directory.
    folderFiles_ = std::move(good);
    folderIndex_ = 0;
    playlistFixed_ = true;
    LOG_INFO("Drop: playlist of %zu asset(s), %zu unsupported", folderFiles_.size(), rejected);
    char t[80];
    if (rejected > 0) {
        std::snprintf(t, sizeof(t), "Playlist: %zu items (%zu unsupported)",
                      folderFiles_.size(), rejected);
    } else {
        std::snprintf(t, sizeof(t), "Playlist: %zu items", folderFiles_.size());
    }
    ShowToast(t);
    ReloadMedia(folderFiles_[0]);
}

void App::RebuildFolderList(std::string path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(path), ec);
    if (ec) p = fs::path(path);
    if (playlistFixed_) {
        // A dropped playlist replaces the directory scan (#44) — only re-locate the
        // current entry. NOTE: folderFiles_ must NOT be cleared here, and `path` may
        // alias into it, which is exactly why this runs before any mutation.
        for (size_t i = 0; i < folderFiles_.size(); ++i) {
            std::error_code e2;
            if (fs::equivalent(fs::path(folderFiles_[i]), p, e2) && !e2) {
                folderIndex_ = i;
                break;
            }
        }
        LOG_INFO("Playlist: %zu asset(s), current index %zu", folderFiles_.size(), folderIndex_);
        return;
    }
    folderFiles_.clear();   // frees any string `path` might have aliased — it's a copy now
    folderIndex_ = 0;
    for (fs::directory_iterator it(p.parent_path(), ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code fe;
        if (!it->is_regular_file(fe) || fe) continue;
        const std::string s = it->path().string();
        if (MediaSource::IsSupported(s)) folderFiles_.push_back(s);
    }
    std::sort(folderFiles_.begin(), folderFiles_.end());
    {
        // An EXR / DPX / TIFF sequence (Pro) is one clip: keep its first frame only. The
        // current file stays listed so the index below still finds it.
        std::vector<std::string> kept;
        std::vector<std::string> seen;  // sequence keys already listed (a folder may interleave two)
        for (const std::string& f : folderFiles_) {
            const std::string k = imageseq::Key(f);
            std::error_code e3;
            const bool dup = !k.empty() && std::find(seen.begin(), seen.end(), k) != seen.end();
            if (dup && !fs::equivalent(fs::path(f), p, e3)) continue;
            if (!k.empty() && !dup) seen.push_back(k);
            kept.push_back(f);
        }
        folderFiles_.swap(kept);
    }
    for (size_t i = 0; i < folderFiles_.size(); ++i) {
        std::error_code e2;
        if (fs::equivalent(fs::path(folderFiles_[i]), p, e2) && !e2) {
            folderIndex_ = i;
            break;
        }
    }
    LOG_INFO("Folder: %zu asset(s), current index %zu", folderFiles_.size(), folderIndex_);
}

void App::NavigateMedia(int delta) {
    struct Walk {
        bool& w;
        explicit Walk(bool& f) : w(f) { w = true; }
        ~Walk() { w = false; }
    } walk(walking_);
    std::string next;
    // A slideshow steps over cloud-only files (#252): opening one would stop it on a download.
    const bool skipCloud = uiState_.slideshowActive;
    if (browserNav_) {
        // Opened from the browser: walk its grid as shown (no wrap; #252). Never on into
        // folderFiles_ past either end: that is another list, in another order.
        int step = delta;
        while (BrowserNext(step, next) && skipCloud && IsCloudOnly(next)) step += delta;
        if (next.empty() || !BrowserNext(step, next)) {
            if (skipCloud) EndOfSlideshow();
            return;
        }
        ReloadMedia(next);
#if MEDIAPLAYER_BROWSER
        if (currentMediaPath_ == next) browser_->StepTo(step);
#endif
        return;
    }
    const size_t n = folderFiles_.size();
    if (n < 2) return;  // nothing to step to (LoadMedia rebuilt folderIndex_)
    const int wrapped = ((delta % (int)n) + (int)n) % (int)n;
    size_t at = folderIndex_;
    for (size_t tries = 0; tries < n; ++tries) {
        at = (at + (size_t)wrapped) % n;
        if (!skipCloud || !IsCloudOnly(folderFiles_[at])) break;
        if (tries + 1 == n) {
            EndOfSlideshow();  // nothing here but cloud-only files
            return;
        }
    }
    folderIndex_ = at;
    const std::string path = folderFiles_[folderIndex_];  // a copy: the load may rebuild the list
    ReloadMedia(path);  // sets currentMediaPath_ + rebuilds list
    // (filename is shown persistently in the top bar — no toast needed here.)
}

bool App::IsCloudOnly(const std::string& path) {
#if defined(_WIN32)
    return browser::win::IsCloudOnlyPath(path);
#else
    (void)path;
    return false;
#endif
}

void App::EndOfSlideshow() {
    if (!uiState_.slideshowActive) return;
    SetSlideshow(false);
    ShowToast("Slideshow: end of the list");
}

void App::RequestNavTransition(int delta) {
    std::string next;
    if (browserNav_ ? !BrowserNext(delta, next) : folderFiles_.size() < 2) return;
    if (transition_ != Transition::Playing) return;  // already mid-transition — ignore
    pendingNavDelta_ = delta;
    transition_ = Transition::FadeOut;
}

void App::ShowToast(const std::string& msg) { ui::ShowTransportToast(uiState_, msg); }

void App::ToggleSlideshow() { SetSlideshow(!uiState_.slideshowActive); }

void App::SetSlideshow(bool on) {
    if (on && (isLive_ || isStream_)) {
        ShowToast("Slideshow unavailable while live");
        return;
    }
    uiState_.slideshowActive = on;
    slideshowImageElapsed_ = 0.0;
    transition_ = Transition::Playing;
    if (uiState_.slideshowActive && isVideo_) video_.SetLoop(false);  // play once, then advance
    LOG_INFO("slideshow %s", uiState_.slideshowActive ? "on" : "off");
    ShowToast(uiState_.slideshowActive ? "Slideshow on" : "Slideshow off");
}

void App::LoadIdleLogo() {
    // Resolve <exe-dir>/displayxr/ — the sidecar staged next to the binary (same folder
    // as the workspace manifest). SDL_GetBasePath gives the executable's directory; the
    // returned string is owned by SDL (do not free). Prefer the composed idle lockup
    // (DisplayXR mark + bold "Media Player" label, pre-padded as a square) and fall back
    // to the bare brand mark, then to the RED|BLUE test pattern if neither is present.
    StopConvert(/*restorePicture=*/false);  // nothing to convert on the idle screen
    KeepStillForConvert(nullptr, 0, 0);
#if MEDIAPLAYER_PRO
    pro_.OnStill(nullptr, 0, 0, layout_);  // scopes follow the frames again
#endif
    namespace fs = std::filesystem;
    std::string base;
    if (const char* b = SDL_GetBasePath()) base = b;
    const fs::path dir = fs::path(base) / "displayxr";

    // {file, occupy}: idle.png carries its own margin (fills the square ~1:1); the bare
    // logo.png is the lone mark, centered at half scale so it doesn't dominate the view.
    const struct { const char* file; float occupy; } cands[] = {
        {"idle.png", 1.0f}, {"logo.png", 0.5f}};
    for (const auto& c : cands) {
        const std::string path = (dir / c.file).string();
        DecodedImage art = ImageDecoder::Load(path);
        if (!art.Valid()) continue;
        if (CompositeIdleArt(art, c.occupy)) {
            LOG_INFO("No media — showing the DisplayXR idle screen ('%s')", c.file);
            RequestFlatModeForIdle();
            return;
        }
        LOG_WARN("Idle art upload failed for '%s'", c.file);
    }
    LOG_INFO("No media, and no idle art in '%s' — showing RED|BLUE L/R test pattern",
             dir.string().c_str());
}

bool App::CompositeIdleArt(const DecodedImage& art, float occupy) {
    // Alpha-composite the (transparent-background) art centered onto an opaque dark-grey
    // square sized so the art fills `occupy` of it. DrawViews fills the surrounding view
    // with the same grey, so the lockup floats on a seamless backdrop with no black
    // letterbox bars. Mono (one image fed to both eyes) so it sits flat at screen depth.
    const int C = (int)std::lround(std::max(art.width, art.height) / occupy);
    const uint8_t bg[3] = {(uint8_t)(kIdleBgR * 255.0f + 0.5f),
                           (uint8_t)(kIdleBgG * 255.0f + 0.5f),
                           (uint8_t)(kIdleBgB * 255.0f + 0.5f)};
    std::vector<uint8_t> canvas((size_t)C * C * 4);
    for (size_t i = 0; i < canvas.size(); i += 4) {
        canvas[i] = bg[0]; canvas[i + 1] = bg[1]; canvas[i + 2] = bg[2]; canvas[i + 3] = 255;
    }
    const int ox = (C - art.width) / 2, oy = (C - art.height) / 2;
    for (int y = 0; y < art.height; ++y) {
        for (int x = 0; x < art.width; ++x) {
            const uint8_t* s = &art.pixels[((size_t)y * art.width + x) * 4];
            const float a = s[3] / 255.0f;  // alpha-over the grey backdrop
            uint8_t* d = &canvas[((size_t)(oy + y) * C + (ox + x)) * 4];
            for (int c = 0; c < 3; ++c) d[c] = (uint8_t)(s[c] * a + d[c] * (1.0f - a) + 0.5f);
        }
    }
    if (!renderer_.UploadTexture(canvas.data(), (uint32_t)C, (uint32_t)C)) return false;
    renderer_.SetBackground(kIdleBgR, kIdleBgG, kIdleBgB);
    isLogo_ = true;
    layout_ = StereoLayout::Mono;
    contentAspect_ = 1.0f;
    return true;
}

void App::ClearIdleLogo() {
    if (!isLogo_) return;
    isLogo_ = false;
    renderer_.SetBackground(0.0f, 0.0f, 0.0f);  // back to the black media letterbox
    // Hand back the mode the idle screen borrowed — but only if it is still the one
    // we asked for. If the user pressed V (or the Mode button) while the logo was up,
    // that is their choice and media inherits it.
    if (idleModeRequested_ >= 0 && pendingModeRequest_ == idleModeRequested_) {
        // The borrow was never sent (media replaced the logo before the first frame,
        // e.g. a live input opened during Init): cancel it rather than go flat.
        pendingModeRequest_ = -1;
        silentModeTarget_ = -1;
    } else if (modeBeforeIdle_ >= 0 && idleModeRequested_ >= 0 &&
               (xr_.CurrentModeIndex() == (uint32_t)idleModeRequested_ ||
                xr_.CurrentModeIndex() == (uint32_t)modeBeforeIdle_)) {  // sent, change not yet reported
        pendingModeRequest_ = modeBeforeIdle_;
    }
    modeBeforeIdle_ = -1;
    idleModeRequested_ = -1;
}

void App::RequestFlatModeForIdle() {
    // MEDIAPLAYER_START_MODE is an explicit test pin: it owns the mode outright.
    if (startMode_ >= 0) return;
    const int32_t flat = xr_.FindFlatMode();
    if (flat < 0) return;  // no flat mode on offer (or workspace-locked) — leave it
    if ((uint32_t)flat == xr_.CurrentModeIndex()) return;  // already flat
    modeBeforeIdle_ = (int32_t)xr_.CurrentModeIndex();
    idleModeRequested_ = flat;
    pendingModeRequest_ = flat;
    silentModeTarget_ = flat;  // no mode chip for the borrow itself, see OnRenderingModeChanged
}

void App::CycleRenderingMode() {
    userModeChoice_ = true;
    silentModeTarget_ = -1;  // whatever the panel lands on now is the user's doing: name it
    // Accepted requests are named by the mode-changed event; say so only when nothing
    // will change (no rendering-mode extension, a single mode, or a workspace lock).
    if (xr_.RequestNextMode()) return;
    ShowToast(xr_.HasRenderingModes() ? std::string("Mode: ") + xr_.ActiveModeName() + " (no other mode)"
                                      : std::string("Display mode switching unavailable"));
}

bool App::PanelHeadingFlat() const {
    const int32_t target = pendingModeRequest_ >= 0 ? pendingModeRequest_ : (int32_t)xr_.CurrentModeIndex();
    const int32_t flat = xr_.FindFlatMode();
    return flat >= 0 ? target == flat : xr_.CurrentModeIsFlat();
}

void App::Toggle3D() {
    if (!hasMedia_ || isLogo_) return;
    const int32_t target = pendingModeRequest_ >= 0 ? pendingModeRequest_ : (int32_t)xr_.CurrentModeIndex();
    auto request = [&](int32_t m) {
        if (m < 0 || m == target) return;
        pendingModeRequest_ = m;
        silentModeTarget_ = m;  // the switch's toast names it
    };
    if (layout_ == StereoLayout::Mono) {
        // A 2D file: convert it, or back to the picture and the flat mode.
        if (lift_.On() || convertBound_) {
            SetConvert(false, "2D/3D switch");
            stickConvert_ = false;
            request(xr_.FindFlatMode());
            ShowToast("2D");
        } else if (SetConvert(true, "2D/3D switch")) {
            stickConvert_ = true;
            stickConvertTried_ = currentMediaPath_;
        }
        return;
    }
    // A 3D file: the flat mode shows its left eye; or back to 3D.
    stickFlat_ = !PanelHeadingFlat();
    request(stickFlat_ ? xr_.FindFlatMode() : xr_.FindStereoMode());
    LOG_INFO("2D/3D switch: %s", stickFlat_ ? "2D (left eye)" : "3D");
    ShowToast(stickFlat_ ? "2D (left eye)" : "3D");
}

void App::Set3D(bool on) {
    if (!hasMedia_ || isLogo_) return;
    const bool now3D = layout_ == StereoLayout::Mono ? (lift_.On() || convertBound_) : !PanelHeadingFlat();
    if (now3D == on) {
        ShowToast(on ? "Already 3D" : "Already 2D");
        return;
    }
    Toggle3D();
}

void App::RequestDisplayMode(bool stereo) {
    const int32_t m = stereo ? xr_.FindStereoMode() : xr_.FindFlatMode();
    if (m < 0) {
        ShowToast(xr_.HasRenderingModes() ? std::string("Mode: ") + xr_.ActiveModeName() + " (no other mode)"
                                          : std::string("Display mode switching unavailable"));
        return;
    }
    userModeChoice_ = true;
    silentModeTarget_ = -1;  // the operator's doing: the mode-changed event names it
    const int32_t target = pendingModeRequest_ >= 0 ? pendingModeRequest_ : (int32_t)xr_.CurrentModeIndex();
    if (m == target) {
        ToastRenderingMode();
        return;
    }
    pendingModeRequest_ = m;
}

void App::OnModeKey(ModeKey k) {
    switch (k) {
#if MEDIAPLAYER_PRO
        case ModeKey::Toggle: CycleRenderingMode(); break;  // two modes since ADR-065: a toggle
        case ModeKey::Go2D: RequestDisplayMode(false); break;
        case ModeKey::Go3D: RequestDisplayMode(true); break;
#else
        case ModeKey::Toggle: Toggle3D(); break;
        case ModeKey::Go2D: Set3D(false); break;
        case ModeKey::Go3D: Set3D(true); break;
#endif
        case ModeKey::VHint: {
            // This release only (drop with the release after Media Player v1.27 / Pro 0.14):
            // bare V used to toggle. Say where it went, at most every few seconds.
            const auto now = std::chrono::steady_clock::now();
            if (now - lastVHint_ >= std::chrono::seconds(3)) {
                lastVHint_ = now;
                ShowToast(std::string("2D/3D is now ") + ModeChordLabel(window_.GetModeChord()));
                LOG_INFO("Bare V: showed the 2D/3D chord hint");
            }
            break;
        }
        case ModeKey::None: break;
    }
}

void App::ToastRenderingMode() { ShowToast(std::string("Mode: ") + xr_.ActiveModeName()); }

void App::OnRenderingModeChanged() {
    // Every switch is named - Ctrl+Shift+3/2/1, the Mode button, the player's own requests (Pro's
    // auto-3D, Convert to 3D, the idle screen's hand-back) and changes made outside the
    // app - except the idle screen's flat borrow: that is plumbing for the 2D logo, and
    // naming it would show "Mode: 2D" each time the player goes idle, then the real
    // mode right after when media opens.
    if (silentModeTarget_ >= 0 && xr_.CurrentModeIndex() == (uint32_t)silentModeTarget_) {
        silentModeTarget_ = -1;
        return;
    }
    ToastRenderingMode();
}

void App::TogglePlayback() {
    if (isLive_) {
        // Freeze, not pause: the camera keeps streaming (no re-negotiation on resume);
        // RenderOneFrame just stops acquiring, so the last frame stays up.
        livePaused_ = !livePaused_;
        LOG_INFO("live %s", livePaused_ ? "frozen" : "resumed");
        ShowToast(livePaused_ ? "Live - frozen" : "Live");
        return;
    }
    if (isStream_) {
        // Same freeze as the camera: the stream keeps decoding (no reconnect on resume).
        streamPaused_ = !streamPaused_;
        LOG_INFO("stream %s", streamPaused_ ? "frozen" : "resumed");
        ShowToast(streamPaused_ ? "Stream - frozen" : "Stream");
        return;
    }
    if (!isVideo_) return;
    if (video_.Ended()) {
        video_.Seek(0.0);          // restart a clip that already ran to the end
        ResetConvertStream();
        AutoConvNewPicture(/*newMedia=*/false);
        video_.SetPaused(false);
        audio_.Seek(0.0);
        audio_.SetPaused(false);
    } else {
        video_.TogglePaused();
        audio_.SetPaused(video_.Paused());
    }
    LOG_INFO("playback %s", video_.Paused() ? "paused" : "playing");
}

void App::SetAvOffsetMs(int ms) {
    ms = std::clamp(ms, -500, 500);
    avOffsetMs_.store(ms);
#if MEDIAPLAYER_PRO
    pro_.GetStation().SetLiveAudioDelayMs(std::max(0, ms));  // live audio can only be late
#endif
}

void App::SetSoloChannel(int ch) {
    soloChannel_ = ch < 0 ? -1 : ch;
    audio_.SetSolo(soloChannel_);
#if MEDIAPLAYER_PRO
    pro_.GetStation().SetLiveAudioSolo(soloChannel_);
#endif
    LOG_INFO("audio solo: %s", soloChannel_ < 0 ? "off" : ("ch " + std::to_string(soloChannel_ + 1)).c_str());
}

void App::SetVolume(float v) {
    volume_ = std::clamp(v, 0.0f, 1.0f);
    audio_.SetVolume(volume_);
#if MEDIAPLAYER_PRO
    pro_.GetStation().SetLiveAudioVolume(volume_);
#endif
}

void App::ToggleMute() {
    muted_ = !muted_;
    audio_.SetMuted(muted_);
#if MEDIAPLAYER_PRO
    pro_.GetStation().SetLiveAudioMuted(muted_);  // the DeckLink input's audio, when it is on
#endif
    LOG_INFO("audio %s", muted_ ? "muted" : "unmuted");
    ShowToast(muted_ ? "Muted" : "Unmuted");
}

void App::StepFrame(int n) {
    if (!isVideo_ || n == 0) return;
    const double fr = video_.FrameRate();
    const double fd = (fr > 1.0) ? 1.0 / fr : 1.0 / 30.0;  // frame duration (fallback 30fps)
    // Frame stepping is a paused operation; freeze both streams.
    if (!video_.Paused()) { video_.SetPaused(true); audio_.SetPaused(true); }
    // Seek so the target frame is the first one at/after sk: sk = pos + (n - 0.5)*fd.
    double t = video_.PositionSeconds() + ((double)n - 0.5) * fd;
    if (t < 0.0) t = 0.0;
    video_.Seek(t);             // exact
    ResetConvertStream();
    AutoConvNewPicture(/*newMedia=*/false);
    audio_.Seek(t);             // keep audio aligned for the eventual resume
    uiState_.scrubTarget = (float)t;    // hold the scrubber knob until the frame lands
}

// --- Convert to 3D (XR_DXR_lift) ---------------------------------------------------------

bool App::ConvertEligible() const {
    // Mono content only (a plain still, a mono LIF, a mono video, a live source settled
    // mono — or anything the user pinned Mono with L). The idle screen never converts.
    return hasMedia_ && !isLogo_ && layout_ == StereoLayout::Mono && mediaW_ > 0 && mediaH_ > 0;
}

void App::KeepStillForConvert(const uint8_t* rgba, int w, int h) {
    // Only when the runtime offers the extension: a runtime without it costs no copy.
    convertStill_.clear();
    convertStill_.shrink_to_fit();
    convertStillW_ = convertStillH_ = 0;
    if (!rgba || w <= 0 || h <= 0 || lift_.GetAvailability() == lift::Availability::Hidden)
        return;
    convertStill_.assign(rgba, rgba + (size_t)w * h * 4);
    convertStillW_ = w;
    convertStillH_ = h;
}

bool App::SetConvert(bool on, const char* why) {
    if (!on) {
        if (!lift_.On() && !convertBound_) return true;
        // A paused clip decodes nothing new: re-decode the frame on screen so the full-
        // resolution source replaces the converted picture (StopConvert's interim is the
        // downscaled frame last handed to the converter).
        const bool pausedVideo = isVideo_ && convertBound_ && (video_.Paused() || video_.Ended());
        StopConvert(/*restorePicture=*/true);
        if (pausedVideo) {
            const double fr = video_.FrameRate();
            const double fd = (fr > 1.0) ? 1.0 / fr : 1.0 / 30.0;
            video_.Seek(std::max(0.0, video_.PositionSeconds() - 0.5 * fd));
        }
        LOG_INFO("Convert to 3D off (%s)", why);
        ShowToast("Convert to 3D: off");
        return true;
    }
    if (lift_.GetAvailability() == lift::Availability::Hidden) {
        ShowToast("2D->3D conversion is not available");
        return false;
    }
    if (!ConvertEligible()) {
        ShowToast("Convert to 3D needs 2D (mono) content");
        return false;
    }
    const bool video = isVideo_ || LiveSource();
    if (!video && convertStill_.empty()) {
        ShowToast("Convert to 3D: reopen the picture");
        return false;
    }
    convertSentSerial_ = -1;
    if (!lift_.Start(video)) {
        const std::string reason = lift_.Reason();
        lift_.Stop();  // the toggle stays off; the reason is the answer
        LOG_INFO("Convert to 3D refused (%s): %s", why, reason.c_str());
        ShowToast(reason.empty() ? std::string("Convert to 3D is unavailable") : reason);
        return false;
    }
    // A converted picture wants the panel in 3D: on a flat panel ask for the stereo mode,
    // exactly as V would (and count it as the user's mode choice). Turning the toggle off
    // leaves the mode alone; otherwise the player keeps the mode as it finds it.
    if (PanelHeadingFlat()) {
        const int32_t m = xr_.FindStereoMode();
        if (m >= 0) {
            pendingModeRequest_ = m;
#if !MEDIAPLAYER_PRO
            silentModeTarget_ = m;  // the switch is the user's word: its toast, no mode chip
#endif
            LOG_INFO("Convert to 3D: flat panel - requesting 3D mode [%d]", m);
        }
    }
#if MEDIAPLAYER_PRO
    userModeChoice_ = true;
#endif
    if (!video) {
        // A still converts once: downscale its kept pixels now, PumpConvert submits them
        // (and again only if no result came back within the stale period).
        lift::FitExtent((uint32_t)convertStillW_, (uint32_t)convertStillH_,
                        lift::LiftClient::kMaxInputLongEdge, convertInW_, convertInH_);
        lift::ScaleRgba(convertStill_.data(), (uint32_t)convertStillW_, (uint32_t)convertStillH_,
                        (uint32_t)convertStillW_ * 4, convertInW_, convertInH_, convertIn_);
        convertStillPending_ = true;
    }
    LOG_INFO("Convert to 3D on (%s): %s, task %s", why, video ? "video" : "still",
             lift::TaskStateName(lift_.TaskState()));
    ShowToast(lift_.GetState() == lift::State::Warming ? "Convert to 3D (warming)"
                                                       : "Convert to 3D");
    return true;
}

std::string App::SetConvertProvider(const std::string& id, const char* why) {
    const std::string err = lift_.SetPreferred(id);
    if (!err.empty()) {
        LOG_INFO("Convert to 3D: provider pick refused (%s): %s", why, err.c_str());
        ShowToast(err);
        return err;
    }
    // A live stream was re-created with the hint; a still has to be handed over again.
    if (lift_.On() && !isVideo_ && !LiveSource()) convertStillPending_ = true;
    convertSentSerial_ = -1;
    const int i = lift_.EffectiveCandidate();
    const std::string name = i >= 0 ? lift_.Candidates()[i].name : std::string("default");
    LOG_INFO("Convert to 3D: provider %s (%s)", lift_.Preferred().empty() ? "default" : "picked",
             why);
    ShowToast("2D->3D: " + name);
    return std::string();
}

std::vector<XrInputRoleFamilyDXR> App::InputFamiliesShown() const {
    std::vector<XrInputRoleFamilyDXR> out;
    for (XrInputRoleFamilyDXR f : {XR_INPUT_ROLE_FAMILY_CONTROLLERS_DXR,
                                   XR_INPUT_ROLE_FAMILY_HAND_TRACKING_DXR,
                                   XR_INPUT_ROLE_FAMILY_GAMEPAD_DXR})
        out.push_back(f);  // every family; one nobody supplies draws greyed
    return out;
}

std::vector<int> App::InputRowProviders(XrInputRoleFamilyDXR family) const {
    std::vector<int> map{-1};  // row 0 = Default
    const XrInputRoleFamilyFlagsDXR bit = input::FamilyBit(family);
    for (size_t i = 0; i < input_.Providers().size(); ++i)
        if (input_.Providers()[i].supported & bit) map.push_back((int)i);
    return map;
}

std::string App::SetInputProvider(XrInputRoleFamilyDXR family, const std::string& id, bool persist,
                                  const char* why) {
    const std::string err = input_.SetPreference(family, id, persist);
    if (!err.empty()) {
        ShowToast(err);
        return err;
    }
    std::string name = "default";
    for (const input::Provider& p : input_.Providers())
        if (!id.empty() && p.id == id) name = p.name;
    LOG_INFO("Input: %s -> %s (%s%s)", input::FamilyKey(family), id.empty() ? "default" : "picked",
             why, persist ? ", remembered for this app" : "");
    ShowToast(std::string(input::FamilyLabel(family)) + ": " + name +
              (persist ? " (remembered)" : ""));
    return std::string();
}

void App::StopConvert(bool restorePicture) {
    if (!lift_.On() && !convertBound_) return;
    const bool wasBound = convertBound_;
    lift_.Stop();
    convertBound_ = false;
    convertStillPending_ = false;
    if (restorePicture && wasBound && hasMedia_ && !isLogo_) {
        if (!isVideo_ && !LiveSource() && !convertStill_.empty()) {
            renderer_.UploadTexture(convertStill_.data(), (uint32_t)convertStillW_,
                                    (uint32_t)convertStillH_);
        } else if (!convertIn_.empty()) {
            // Video / live: the last frame handed to the converter, until the next decode
            // (the render loop uploads every new frame again now that nothing is bound).
            renderer_.UploadTexture(convertIn_.data(), convertInW_, convertInH_);
        }
    }
    convertIn_.clear();
    convertInW_ = convertInH_ = 0;
    convertSentSerial_ = -1;
}

void App::ResetConvertStream() {
    if (!lift_.On()) return;
    lift_.Reset();
    convertSentSerial_ = -1;  // the new stream needs the frame on screen again
    if (!isVideo_ && !LiveSource()) convertStillPending_ = true;
}

bool App::SubmitConvertFrame(const FrameRing::Frame& f, double nowSec) {
    // Latest-wins: only when nothing is in flight, never every decoded frame. A zero-copy
    // GPU frame (#28, Windows opt-in) carries no CPU planes, so it cannot be submitted here.
    // Raw v210 (#238 phase 1): not a format the converter takes yet.
    if (!lift_.WantsFrame(nowSec) || f.gpu || f.format == PixFormat::V210 || f.width <= 0 || f.height <= 0) return false;
    const int fmt = f.format == PixFormat::I420   ? 0
                    : f.format == PixFormat::NV12 ? 1
                    : f.format == PixFormat::P016 ? 2
                                                  : 3;
    lift::FitExtent((uint32_t)f.width, (uint32_t)f.height, lift::LiftClient::kMaxInputLongEdge,
                    convertInW_, convertInH_);
#if MEDIAPLAYER_PRO
    // An HDR frame (#169): the converter takes an SDR picture, and its RGBA result is drawn as
    // SDR, so tone-map here the way the shader shows the source (no grade, no exposure: the
    // grade runs on the result). Scene-linear EXR was handed over as raw PQ code (white ~148).
    // An untagged frame the user marked HLG / PQ (#169) goes the same way, on BT.2020.
    if (fmt != 3 && (f.transfer != ColorTransfer::SDR || renderer_.ForcesHdr(0))) {
        const bool hdr = f.transfer == ColorTransfer::HLG || f.transfer == ColorTransfer::PQ;
        const VulkanRenderer::HdrState h =
            renderer_.HdrFor((int)f.transfer, f.primaries2020 || (hdr && f.matrix == ColorMatrix::BT2020), f.peakNits);
        if (!h.raw) {
            color::HdrParams p;
            p.transfer = (color::Transfer)h.transfer;
            p.bt2020 = h.bt2020;
            p.rollOff = h.rollOff;
            p.peakNits = h.peakNits;
            const color::HdrDisplayTable table(p);
            if (!lift::ConvertHdrYuvToRgba(f.plane[0].data(), f.plane[1].data(),
                                           fmt == 0 ? f.plane[2].data() : nullptr, (uint32_t)f.width,
                                           (uint32_t)f.height, fmt, f.fullRange,
                                           renderer_.EffectiveMatrix((int)f.transfer, (int)f.matrix), table, convertInW_,
                                           convertInH_, convertIn_))
                return false;
            if (!lift_.Submit(convertIn_.data(), convertInW_, convertInH_, convertInW_ * 4, f.serial, nowSec))
                return false;
            convertSentSerial_ = f.serial;
            return true;
        }
    }
#endif
    if (!lift::ConvertYuvToRgba(f.plane[0].data(), f.plane[1].data(),
                                fmt == 0 ? f.plane[2].data() : nullptr, (uint32_t)f.width,
                                (uint32_t)f.height, fmt, f.fullRange, convertInW_, convertInH_,
                                convertIn_))
        return false;
    if (!lift_.Submit(convertIn_.data(), convertInW_, convertInH_, convertInW_ * 4, f.serial, nowSec))
        return false;
    convertSentSerial_ = f.serial;
    return true;
}

void App::PumpConvert(double nowSec) {
    if (!lift_.Attached()) return;
    lift_.Tick(nowSec);
    if (!lift_.On()) return;
    if (!ConvertEligible()) {  // the layout left Mono (L / set_layout / a live re-settle)
        StopConvert(/*restorePicture=*/true);
        return;
    }
    // A still goes once; with look-around again whenever the last one is back (at most
    // 30 a second), so its views follow the viewer.
    const bool again = lift_.LookAround() && convertBound_ && nowSec - convertStillSentAt_ >= 1.0 / 30.0;
    if ((convertStillPending_ || again) && !isVideo_ && !LiveSource() && !convertIn_.empty() &&
        lift_.WantsFrame(nowSec)) {
        if (lift_.Submit(convertIn_.data(), convertInW_, convertInH_, convertInW_ * 4, 0, nowSec))
            convertStillSentAt_ = nowSec;
    }
    // A paused or ended clip decodes nothing new, so the render loop never offers a frame:
    // hand over the one on screen until it has gone (turned on while paused, or the
    // converter was still warming when the last frame arrived).
    if (isVideo_ && !LiveSource() && convertLastFrame_ && convertLastFrame_->serial != convertSentSerial_)
        SubmitConvertFrame(*convertLastFrame_, nowSec);
    lift::Result r;
    if (!lift_.Poll(r)) return;
    // Non-blocking: the result is a CPU image owned by the runtime until the next acquire;
    // UploadTexture stages a copy into the open frame's command buffer.
    if (renderer_.UploadTexture(r.rgba, r.width, r.height)) {
        if (!convertBound_ || r.sizeChanged)
            LOG_INFO("Convert to 3D: showing %ux%u converted (%u views, frame %llu)", r.width,
                     r.height, r.viewCount, (unsigned long long)r.frameId);
        convertBound_ = true;
        if (!isVideo_ && !LiveSource()) convertStillPending_ = false;
    }
}

void App::SetupAgentTools() {
    if (!xr_.HasMcpTools()) {
        LOG_INFO("XR_DXR_mcp_tools unavailable — agent tools not registered");
        return;
    }
    // The app id MUST equal the manifest `id` (linter INV-10.1). It is the agent-visible
    // tool prefix (e.g. mediaplayer__play_pause through the workspace aggregator).
    if (!xr_.SetMcpAppId("mediaplayer")) {
        LOG_WARN("xrSetMCPAppInfoDXR failed — skipping agent-tool registration");
        return;
    }

    // The tool tables are AgentTools.cpp (the player's) and pro/ProToolList.cpp (Pro's);
    // tests/agent_tools_test.cpp keeps names unique and the total within the runtime's
    // budget (kAgentToolBudget). A refused tool is invisible to agents, so count it (#220).
    int registered = 0;
    std::string refused;
    const AgentToolRegisterFn reg = [&](const char* n, const char* d, const char* s) {
        if (xr_.RegisterMcpTool(n, d, s)) ++registered;
        else refused += std::string(refused.empty() ? "" : ", ") + n;
    };
#if MEDIAPLAYER_PRO
    // Pro's tools first: if the budget is ever overrun, a player tool is cut, never the
    // station's (#220 lost open_decklink this way).
    pro_.RegisterTools(reg);
#endif
    RegisterPlayerAgentTools(reg);

    xr_.SetMcpToolHandler([this](const std::string& tool, const std::string& args,
                                 bool& success) {
        return DispatchAgentTool(tool, args, success);
    });
    if (refused.empty()) {
        LOG_INFO("Agent tools registered (appId=mediaplayer): %d", registered);
    } else {
        LOG_ERROR("Agent tools: %d registered, REFUSED by the runtime (agents cannot see them): %s",
                  registered, refused.c_str());
    }
}

std::string App::DispatchAgentTool(const std::string& tool, const std::string& argsJson,
                                   bool& success) {
    using json = nlohmann::json;
    success = true;
#if MEDIAPLAYER_PRO
    {
        std::string proResult;
        if (pro_.DispatchTool(tool, argsJson, proResult, success)) return proResult;  // Pro tools
    }
#endif

    // Parse args leniently: empty/whitespace means "no arguments".
    json args = json::object();
    if (argsJson.find_first_not_of(" \t\r\n") != std::string::npos) {
        json parsed = json::parse(argsJson, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_discarded()) {
            success = false;
            return "{\"error\":\"arguments are not valid JSON\"}";
        }
        if (parsed.is_object()) {
            args = std::move(parsed);
        } else if (!parsed.is_null()) {
            success = false;
            return "{\"error\":\"arguments must be a JSON object\"}";
        }
    }

    const bool playing = isLive_     ? !livePaused_
                         : isStream_ ? !streamPaused_
                                     : (isVideo_ && !video_.Paused());
    const double positionS = isVideo_ ? video_.PositionSeconds() : 0.0;
    const double durationS = isVideo_ ? video_.DurationSeconds() : 0.0;

    json out;
    auto fillAutoConv = [this](json& o) {
        const autoconv::Result& l = autoConvLast_;
        o["auto_conv_enabled"] = autoConvEnabled_;
        o["auto_conv_active"] = autoConvEnabled_ && AutoConvApplies();  // something to measure
        o["auto_conv_file_wins"] = hasMedia_ && FileConvergenceWins();  // the file's own convergence is kept
        o["auto_conv_policy"] = autoconv::PolicyName(autoConvPolicy_);
        o["auto_conv_value"] = autoConvergence_;  // applied per-eye shift, fraction of eye width
        o["media_auto_conv"] = MediaAutoShift();  // the loader's estimate as applied (#180)
        o["auto_conv_target"] = autoConvCtl_.Target();
        o["auto_conv_clamp"] = autoConvCtl_.Clamp();
        o["auto_conv_disparity_frac"] = l.disparityFrac;  // x_left - x_right, + = in front
        o["auto_conv_ok"] = l.ok;
        o["auto_conv_ncc"] = l.ncc;
        o["auto_conv_ms"] = l.ms;
        o["auto_conv_rule"] = l.rule;
        o["auto_conv_blocks"] = l.blocksMatched;
        o["auto_conv_near_frac"] = l.nearFrac;
        o["auto_conv_far_frac"] = l.farFrac;
        o["auto_conv_downsample_ms"] = autoConvDownsampleMs_;
        o["auto_conv_measurements"] = autoConvMeasures_;
        o["auto_conv_ms_mean"] = autoConvMeasures_ ? autoConvMsSum_ / (double)autoConvMeasures_ : 0.0;
        o["auto_conv_ms_max"] = autoConvMsMax_;
        o["auto_conv_value_min"] = autoConvMin_;
        o["auto_conv_value_max"] = autoConvMax_;
        o["auto_conv_value_mean"] = autoConvTicks_ ? autoConvSum_ / (double)autoConvTicks_ : 0.0;
        if (autoConvHasFocus_) {
            o["auto_conv_focus_x"] = autoConvFocus_[0];
            o["auto_conv_focus_y"] = autoConvFocus_[1];
        }
    };
    auto fillConvert = [this](json& o) {
        const lift::Availability av = lift_.GetAvailability();
        o["convert3d_available"] = av == lift::Availability::Enabled && ConvertEligible();
        o["convert3d_offered"] = lift::AvailabilityName(av);  // hidden | disabled | enabled
        o["convert3d_state"] = lift::StateName(lift_.GetState());
        o["convert3d_active"] = convertBound_;
        o["convert3d_reason"] = lift_.Reason();
        // Spec 5: the runtime's candidates (names verbatim). "selected" = what the player's
        // next create uses (its pick, else the user's default); "runtime_selected" = what a
        // hint-less create would bind.
        json cands = json::array();
        const int eff = lift_.EffectiveCandidate();
        for (size_t i = 0; i < lift_.Candidates().size(); ++i) {
            const lift::Candidate& c = lift_.Candidates()[i];
            cands.push_back({{"id", c.id},
                             {"name", c.name},
                             {"state", lift::TaskStateName(c.state)},
                             {"default", c.isUserDefault},
                             {"selected", (int)i == eff},
                             {"runtime_selected", c.isSelected},
                             {"remote", c.hosting == XR_LIFT_PROVIDER_HOSTING_REMOTE_DXR}});
        }
        o["convert3d_candidates"] = cands;
        o["convert3d_provider"] = lift_.Preferred();  // "" = no hint (the default)
        if (av != lift::Availability::Hidden) {
            o["convert3d_task_state"] = lift::TaskStateName(lift_.TaskState());
            o["convert3d_frames_submitted"] = lift_.FramesSubmitted();
            o["convert3d_frames_converted"] = lift_.FramesConverted();
        }
    };
    auto fillInput = [this](json& o) {
        // Current holder per family for this app (null when none / no extension), plus the
        // runtime's list (names verbatim).
        auto holder = [this](XrInputRoleFamilyDXR f) -> json {
            const int i = input_.Current(f);
            if (i < 0) return nullptr;
            return {{"id", input_.Providers()[i].id}, {"name", input_.Providers()[i].name}};
        };
        o["input_controllers"] = holder(XR_INPUT_ROLE_FAMILY_CONTROLLERS_DXR);
        o["input_hand_tracking"] = holder(XR_INPUT_ROLE_FAMILY_HAND_TRACKING_DXR);
        o["input_gamepad"] = holder(XR_INPUT_ROLE_FAMILY_GAMEPAD_DXR);
        json list = json::array();
        for (const input::Provider& p : input_.Providers()) {
            json fams = json::array(), cur = json::array(), req = json::array();
            for (XrInputRoleFamilyDXR f :
                 {XR_INPUT_ROLE_FAMILY_CONTROLLERS_DXR, XR_INPUT_ROLE_FAMILY_HAND_TRACKING_DXR,
                  XR_INPUT_ROLE_FAMILY_GAMEPAD_DXR}) {
                if (p.supported & input::FamilyBit(f)) fams.push_back(input::FamilyKey(f));
                if (p.current & input::FamilyBit(f)) cur.push_back(input::FamilyKey(f));
                if (p.requested & input::FamilyBit(f)) req.push_back(input::FamilyKey(f));
            }
            list.push_back({{"id", p.id},
                            {"name", p.name},
                            {"families", fams},
                            {"current", cur},
                            {"requested", req},
                            {"present", p.present},
                            {"user_default", p.userDefault},
                            {"app_pinned", p.appPinned}});
        }
        o["input_providers"] = list;
    };
    if (tool == "set_input_provider") {
        XrInputRoleFamilyDXR fam;
        if (!args.contains("family") || !args["family"].is_string() ||
            !input::ParseFamily(args["family"].get<std::string>(), fam)) {
            success = false;
            return "{\"error\":\"family must be controllers|hand_tracking|gamepad\"}";
        }
        if (!args.contains("provider") || !args["provider"].is_string()) {
            success = false;
            return "{\"error\":\"missing required string arg 'provider' (\\\"\\\" = default)\"}";
        }
        if (!input_.Attached()) {
            success = false;
            return "{\"error\":\"this runtime offers no input-provider choice\"}";
        }
        const bool persist =
            args.contains("persist") && args["persist"].is_boolean() && args["persist"].get<bool>();
        const std::string err =
            SetInputProvider(fam, args["provider"].get<std::string>(), persist, "mcp");
        if (!err.empty()) {
            success = false;
            out["error"] = err;
        }
        fillInput(out);
        return out.dump();
    }
    if (tool == "set_convert_3d") {
        if (!args.contains("on") || !args["on"].is_boolean()) {
            success = false;
            return "{\"error\":\"missing required boolean arg 'on'\"}";
        }
        // provider (spec 5, runtime #2178): a candidate id from convert3d_candidates, or ""
        // for the default. A per-session hint; it never changes the user's default.
        if (args.contains("provider") && !args["provider"].is_null()) {
            if (!args["provider"].is_string()) {
                success = false;
                return "{\"error\":\"provider must be a string (a convert3d_candidates id)\"}";
            }
            const std::string err = SetConvertProvider(args["provider"].get<std::string>(), "mcp");
            if (!err.empty()) {
                success = false;
                out["error"] = err;
                fillConvert(out);
                return out.dump();
            }
        }
        const bool want = args["on"].get<bool>();
        if (!SetConvert(want, "mcp") && want) {
            success = false;
            out["error"] = uiState_.toastText.empty() ? std::string("convert to 3D unavailable")
                                                      : uiState_.toastText;
        }
        fillConvert(out);
        return out.dump();
    }
    if (tool == "set_auto_convergence") {
        const bool hasFx = args.contains("focus_x") && args["focus_x"].is_number();
        const bool hasFy = args.contains("focus_y") && args["focus_y"].is_number();
        if (hasFx != hasFy) {
            success = false;
            return "{\"error\":\"focus_x and focus_y go together\"}";
        }
        if (args.contains("policy")) {
            autoconv::SubjectPolicy p;
            if (!args["policy"].is_string() || !autoconv::ParsePolicy(args["policy"].get<std::string>(), p)) {
                success = false;
                return "{\"error\":\"policy must be nearest|sharp|centre|focus\"}";
            }
            if (p == autoconv::SubjectPolicy::Focus && !hasFx && !autoConvHasFocus_) {
                success = false;
                return "{\"error\":\"policy focus needs focus_x/focus_y\"}";
            }
            if (p != autoconv::SubjectPolicy::Focus) SetAutoConvPolicy(p);
            else autoConvPolicy_ = p;
        }
        if (hasFx) SetAutoConvFocus(args["focus_x"].get<float>(), args["focus_y"].get<float>());
        if (args.contains("enabled") && args["enabled"].is_boolean())
            SetAutoConv(args["enabled"].get<bool>(), "mcp");
        fillAutoConv(out);
        return out.dump();
    }
    if (tool == "play_pause") {
        TogglePlayback();
        out["playing"] = isLive_     ? !livePaused_
                         : isStream_ ? !streamPaused_
                                     : (isVideo_ && !video_.Paused());
        out["position_s"] = isVideo_ ? video_.PositionSeconds() : 0.0;
        return out.dump();
    }
    if (tool == "open_file") {
        if (!args.contains("path") || !args["path"].is_string() ||
            args["path"].get<std::string>().empty()) {
            success = false;
            return "{\"error\":\"missing required string arg 'path'\"}";
        }
        const std::string path = args["path"].get<std::string>();
        playlistFixed_ = false;   // explicit single-target open retires a drop playlist
        ReloadMedia(path);  // tears down current media, then loads; keeps prior on failure
        if (currentMediaPath_ != path) {
            success = false;
            out["error"] = "could not open '" + path + "'";
            return out.dump();
        }
        out["file"] = currentMediaPath_;
        out["is_video"] = isVideo_;
        out["duration_s"] = isVideo_ ? video_.DurationSeconds() : 0.0;
        return out.dump();
    }
    if (tool == "seek") {
        if (!isVideo_) {
            success = false;
            return "{\"error\":\"no video is open (seek requires a video)\"}";
        }
        if (!args.contains("position_s") || !args["position_s"].is_number()) {
            success = false;
            return "{\"error\":\"missing required number arg 'position_s'\"}";
        }
        double t = args["position_s"].get<double>();
        if (t < 0.0) t = 0.0;
        if (durationS > 0.0 && t > durationS) t = durationS;
        video_.Seek(t);             // exact
        ResetConvertStream();
        AutoConvNewPicture(/*newMedia=*/false);
        audio_.Seek(t);             // keep audio aligned
        uiState_.scrubTarget = (float)t;    // hold the scrubber knob until the decode lands
        out["position_s"] = t;
        return out.dump();
    }
    if (tool == "navigate") {
        if (!args.contains("delta") || !args["delta"].is_number()) {
            success = false;
            return "{\"error\":\"missing required integer arg 'delta'\"}";
        }
        if (folderFiles_.size() < 2) {
            success = false;
            return "{\"error\":\"no other media in the current folder\"}";
        }
        NavigateMedia(args["delta"].get<int>());
        out["file"] = currentMediaPath_;
        out["index"] = static_cast<uint64_t>(folderIndex_);
        out["count"] = static_cast<uint64_t>(folderFiles_.size());
        return out.dump();
    }
    if (tool == "get_status") {
        out["playing"] = playing;
        out["position_s"] = positionS;
        out["duration_s"] = durationS;
        out["file"] = currentMediaPath_;
        out["has_media"] = hasMedia_;
        out["is_video"] = isVideo_;
        out["muted"] = muted_;
        out["volume"] = volume_;
        out["av_offset_ms"] = avOffsetMs_.load();
        out["solo_channel"] = soloChannel_ < 0 ? 0 : soloChannel_ + 1;  // 1-based; 0 = none
        out["folder_index"] = static_cast<uint64_t>(folderIndex_);
        out["folder_count"] = static_cast<uint64_t>(folderFiles_.size());
        out["layout"] = MediaSource::LayoutName(layout_);
        out["layout_signal"] = MediaSource::SignalName(layoutSignal_);
        // "MV-HEVC" / "stereo HEIC" when the container itself is the stereo signal (#154)
        out["source_format"] = std::string(autoInfo_.format ? autoInfo_.format : "");
        out["layout_confidence"] = layoutConfidence_;
        out["layout_pinned"] = layoutPinned_;
        out["vr_projection"] = vr::ProjectionId(VrActive() ? vrProj_ : vr::Projection::None);  // #155
        out["vr_projection_signal"] = vrSignal_;
        out["eye_swap"] = mediaEyeSwap_;
        out["swap_eyes"] = swapEyes_;
        out["live"] = isLive_;
        out["live_paused"] = livePaused_;
        fillAutoConv(out);
        fillConvert(out);
        fillInput(out);
        out["camera"] = isLive_ ? live_->DeviceName() : std::string();
        out["live_kind"] = isLive_ ? live_->Kind() : "";
        out["camera_state"] = isLive_ ? CameraSource::StateName(live_->GetState()) : "closed";
        if (isLive_) {
            const CameraSource::Stats cs = live_->GetStats();
            out["camera_fps"] = cs.deliveredFps;
            out["camera_fps_requested"] = cs.fpsReq;
            out["camera_width"] = cs.w;
            out["camera_height"] = cs.h;
            out["camera_full_range"] = cs.fullRange;
            out["camera_frames"] = cs.published;
            out["camera_dropped"] = cs.dropped;
            out["frame_age_ms"] = liveAgeMs_;
            out["panel_fps"] = fps_;
            out["camera_error"] = live_->LastError();
        }
        // Stream URL (#93).
        out["stream"] = isStream_;
        out["stream_paused"] = streamPaused_;
        out["stream_url"] = isStream_ ? stream::RedactUrl(streamUrl_) : std::string();
        out["stream_state"] =
            isStream_ ? VideoDecoder::StreamStateName(video_.GetStreamState()) : "closed";
        if (isStream_) {
            const VideoDecoder::StreamStats ss = video_.GetStreamStats();
            out["stream_fps"] = ss.fpsIn;
            out["stream_kbps"] = ss.kbps;
            out["reconnects"] = ss.reconnects;
            out["stream_width"] = ss.width;
            out["stream_height"] = ss.height;
            out["stream_frames"] = ss.frames;
            out["stream_dropped"] = ss.dropped;
            out["stream_stalls"] = ss.stalls;  // HLS / DASH: waits on the network (#197)
            // HLS / DASH adaptive bitrate (#205).
            out["stream_quality"] = video_.StreamQuality() < 0 ? nlohmann::json("auto")
                                                               : nlohmann::json(video_.StreamQuality());
            out["stream_rendition"] = ss.rung;
            out["stream_renditions"] = RenditionsJson(video_.GetStreamRungs());
            out["stream_switches"] = ss.switches;
            out["stream_estimate_kbps"] = ss.estKbps;
            out["stream_buffer_s"] = ss.bufferSec;
            out["stream_connect_ms"] = ss.connectMs;
            out["stream_codec"] = ss.codec;
            out["stream_backend"] = ss.backend;
            out["stream_error"] = ss.lastError;
            out["panel_fps"] = fps_;
        }
        return out.dump();
    }
    if (tool == "get_view") return VrViewJson();
    if (tool == "set_view") {
        if (!VrActive()) {
            success = false;
            return "{\"error\":\"no VR projection on screen (set_layout projection=... or a VR180 / VR360 file)\"}";
        }
        if (args.value("recenter", false)) vrView_ = vr::ViewState{};
        if (args.contains("yaw_deg") && args["yaw_deg"].is_number()) vrView_.yawDeg = args["yaw_deg"].get<float>();
        if (args.contains("pitch_deg") && args["pitch_deg"].is_number())
            vrView_.pitchDeg = args["pitch_deg"].get<float>();
        if (args.contains("fov_deg") && args["fov_deg"].is_number()) vrView_.fovDeg = args["fov_deg"].get<float>();
        VrSteer(0.f, 0.f, 1.0f);  // clamp + re-measure
        return VrViewJson();
    }
    if (tool == "set_layout") {
        const bool hasLayout = args.contains("layout") && args["layout"].is_string();
        const bool hasProj = args.contains("projection") && args["projection"].is_string();
        if (args.contains("fisheye_fov_deg") && args["fisheye_fov_deg"].is_number()) {
            vrFisheyeFovDeg_ = vrFisheyeFovBase_ =
                std::min(250.0f, std::max(90.0f, args["fisheye_fov_deg"].get<float>()));
            ++vrViewGen_;
        }
        if (hasProj) {
            const std::string pj = args["projection"].get<std::string>();
            vr::Projection p = vr::Projection::None;
            if (pj == "auto") SetVrProjectionPin(false, vrAuto_, "mcp");
            else if (vr::ParseProjectionId(pj, p)) SetVrProjectionPin(true, p, "mcp");
            else {
                success = false;
                return "{\"error\":\"projection must be auto|flat|equirect180|equirect360|fisheye|cubemap|eac\"}";
            }
        }
        if (!hasLayout && !hasProj && !args.contains("fisheye_fov_deg")) {
            success = false;
            return "{\"error\":\"give 'layout' and/or 'projection'\"}";
        }
        const std::string want = hasLayout ? args["layout"].get<std::string>() : std::string();
        bool pin = true;
        StereoLayout value = StereoLayout::Mono;
        if (want == "auto") pin = false;
        else if (want == "mono") value = StereoLayout::Mono;
        else if (want == "sbs_full") value = StereoLayout::SbsFull;
        else if (want == "sbs_half") value = StereoLayout::SbsHalf;
        else if (want == "tb_full") value = StereoLayout::TbFull;
        else if (want == "tb_half") value = StereoLayout::TbHalf;
        else if (!hasLayout) pin = layoutPinned_, value = layoutPinnedValue_;  // projection only
        else {
            success = false;
            return "{\"error\":\"layout must be auto|mono|sbs_full|sbs_half|tb_full|tb_half\"}";
        }
        // Reuse the cycle's re-derivation rather than duplicating it: step until the
        // state matches (the cycle has 6 stops, so this always terminates).
        for (int i = 0; i < 6; ++i) {
            if (layoutPinned_ == pin && (!pin || layoutPinnedValue_ == value)) break;
            CycleLayoutOverride();
        }
        out["layout"] = MediaSource::LayoutName(layout_);
        out["layout_signal"] = MediaSource::SignalName(layoutSignal_);
        out["layout_pinned"] = layoutPinned_;
        out["vr_projection"] = vr::ProjectionId(VrActive() ? vrProj_ : vr::Projection::None);
        out["vr_projection_pinned"] = vrPinned_;
        out["fisheye_fov_deg"] = vrFisheyeFovDeg_;
        return out.dump();
    }

    if (tool == "list_cameras") {
        json cams = json::array(), blocked = json::array();
        cameraDevs_.clear();
        uiState_.cameraNames.clear();
        for (CameraDevice& d : CameraSource::Enumerate(false)) {
            if (d.denied) {
                blocked.push_back(d.name);
                continue;
            }
            cams.push_back({{"index", (uint64_t)cameraDevs_.size()}, {"name", d.name}});
            uiState_.cameraNames.push_back(d.name);
            cameraDevs_.push_back(std::move(d));
        }
        out["cameras"] = cams;
        out["blocked"] = blocked;
        return out.dump();
    }
    if (tool == "open_camera") {
        std::string sel;
        if (args.contains("selector")) {
            if (args["selector"].is_string()) sel = args["selector"].get<std::string>();
            else if (args["selector"].is_number_integer())
                sel = std::to_string(args["selector"].get<int>());
        }
        if (!LoadLive(sel)) {
            success = false;
            out["error"] = uiState_.toastText.empty() ? std::string("camera did not open")
                                                      : uiState_.toastText;
            return out.dump();
        }
        out["camera"] = camera_.DeviceName();
        out["camera_state"] = CameraSource::StateName(camera_.GetState());
        return out.dump();
    }
    if (tool == "set_stream_quality") {
        if (!isStream_) {
            success = false;
            return "{\"error\":\"no stream is open\"}";
        }
        if (!args.contains("quality")) {
            success = false;
            return "{\"error\":\"missing required arg 'quality' ('auto', a rendition index or e.g. '720p')\"}";
        }
        const std::vector<VideoDecoder::StreamRung> rungs = video_.GetStreamRungs();
        int q = -2;
        const nlohmann::json& a = args["quality"];
        if (a.is_number_integer()) {
            q = a.get<int>();
        } else if (a.is_string()) {
            const std::string v = a.get<std::string>();
            if (v == "auto") {
                q = -1;
            } else if (!v.empty() && (v.back() == 'p' || v.back() == 'P')) {
                // "720p": the highest-bandwidth rendition of that height
                const int h = std::atoi(v.c_str());
                for (size_t i = 0; i < rungs.size(); ++i)
                    if (rungs[i].height == h) q = (int)i;
            } else if (!v.empty() && std::isdigit((unsigned char)v[0])) {
                q = std::atoi(v.c_str());
            }
        }
        if (q < -1 || q >= (int)rungs.size()) {
            success = false;
            out["error"] = rungs.empty() ? std::string("this stream has no renditions to choose from")
                                         : std::string("no such rendition");
            out["stream_renditions"] = RenditionsJson(video_.GetStreamRungs());
            return out.dump();
        }
        video_.SetStreamQuality(q);
        LOG_INFO("Stream: quality %s", q < 0 ? "auto" : StreamQualityLabel(video_.GetStreamStats()).c_str());
        out["stream_quality"] = q < 0 ? nlohmann::json("auto") : nlohmann::json(q);
        out["stream_renditions"] = RenditionsJson(video_.GetStreamRungs());
        return out.dump();
    }
    if (tool == "open_url") {
        if (!args.contains("url") || !args["url"].is_string() ||
            args["url"].get<std::string>().empty()) {
            success = false;
            return "{\"error\":\"missing required string arg 'url'\"}";
        }
        if (!LoadUrl(args["url"].get<std::string>())) {
            success = false;
            out["error"] = uiState_.toastText.empty() ? std::string("stream did not open")
                                                      : uiState_.toastText;
            return out.dump();
        }
        out["stream_url"] = stream::RedactUrl(streamUrl_);
        out["stream_state"] = VideoDecoder::StreamStateName(video_.GetStreamState());
        return out.dump();
    }
    if (tool == "close_camera") {
        if (!isLive_ && !isStream_) {
            success = false;
            return "{\"error\":\"no camera or stream is live\"}";
        }
        if (isStream_) StopStream(/*showIdleIfEmpty=*/true);
        else StopLive(/*showIdleIfEmpty=*/true);
        out["live"] = false;
        return out.dump();
    }

    success = false;
    return "{\"error\":\"unknown tool '" + tool + "'\"}";
}

void App::TickUi() {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    double dt = duration<double>(now - lastFrameTime_).count();
    lastFrameTime_ = now;
    if (dt < 0.0 || dt > 0.25) dt = 0.0;  // ignore the first frame and big hitches

    // Real mouse movement (only while the cursor is in the window): compare against the
    // resting position so a jittery sensor near rest doesn't count. A move > a few px
    // wakes the UI and re-bases the resting point.
    if (window_.MouseInWindow()) {
        float mx = 0.0f, my = 0.0f;
        window_.MousePosition(mx, my);
        if (restMouseX_ < 0.0f ||
            std::fabs(mx - restMouseX_) + std::fabs(my - restMouseY_) > 3.0f) {
            restMouseX_ = mx;
            restMouseY_ = my;
            lastActivity_ = now;
        }
    }
    // Dragging the scrubber counts as activity even with the cursor held still.
    if (uiState_.scrubActive) lastActivity_ = now;
    // Keep the UI pinned visible until a pending HUD dump lands (diagnostic/screenshot).
    if (dumpHudPath_ && !dumpedHud_) lastActivity_ = now;
    if (settingsPanel_.IsOpen()) lastActivity_ = now;  // the bar stays while Settings is up (#265)

#if !MEDIAPLAYER_PRO
    // The chrome stays while the pointer rests on it, a menu is open or the shortcuts panel
    // is up (#251): the pointer now goes with it, and must not vanish over a control.
    if (uiState_.helpOpen || (uiState_.fadeAlpha > 0.001f && imgui_.Ready() && imgui_.WantCaptureMouse()))
        lastActivity_ = now;
#endif

    // The one-time VR hint (#251), queued behind whatever toast is up so neither hides it.
    if (vrHintPending_ && VrActive() && !uiState_.helpOpen && uiState_.toastSecondsLeft <= 0.0) {
        vrHintPending_ = false;
#if MEDIAPLAYER_PRO
        const char* recentre = "double-click to re-center";  // R is Pro's history strip
#else
        const char* recentre = "R to re-center";
#endif
        ui::ShowTransportToast(uiState_,
                               std::string(vr::ProjectionName(vrProj_)) + ": drag to look, wheel to zoom, " + recentre,
                               6.0);
    }

    // Auto-hide + toast fades are shared with Android — see ui/TransportUI.cpp. What
    // counts as "activity" is platform-specific and stays here (mouse motion above).
    const double idle = duration<double>(now - lastActivity_).count();
#if MEDIAPLAYER_PRO
    {
        // Pro inspection UI (see App.h). Panels (Tab) = the full UI, held, no timers.
        // Otherwise the strip: up on real pointer motion (> 8 px from rest), held while
        // the pointer rests on it, down after kStripHideSeconds or on a click on the
        // picture. Nothing else (keys, wheel, Ctrl+click) shows it. lastActivity_ is not
        // used here, so keys cannot wake the UI.
        (void)idle;
        const bool panels = pro_.PanelsShown();
        if (panels && !proPanelsSeen_ && !showHud_) showHud_ = true;  // Tab leaves the clean feed
        // Panels just hidden (Tab, the Panels button): the strip takes over, so the button
        // under the pointer does not vanish with them.
        const bool panelsWentOff = !panels && proPanelsSeen_ && showHud_;
        proPanelsSeen_ = panels;
        bool moved = false;
        if (window_.MouseInWindow()) {
            float mx = 0.0f, my = 0.0f;
            window_.MousePosition(mx, my);
            if (proRestX_ < 0.0f) {
                proRestX_ = mx;
                proRestY_ = my;
            } else if (std::fabs(mx - proRestX_) + std::fabs(my - proRestY_) > 8.0f) {
                proRestX_ = mx;
                proRestY_ = my;
                moved = true;
            }
        }
        if (proStripSince_ == steady_clock::time_point{}) proStripSince_ = now;
        if (proHideStrip_) {
            proStrip_ = false;
        } else {
            if (moved || panelsWentOff) {
                proStrip_ = true;
                proStripSince_ = now;
            }
            if (proStrip_ && imgui_.WantCaptureMouse()) proStripSince_ = now;  // resting on it
            if (dumpHudPath_ && !dumpedHud_) proStripSince_ = now;
            if (proStrip_ && duration<double>(now - proStripSince_).count() >= kStripHideSeconds)
                proStrip_ = false;
        }
        proHideStrip_ = false;
        if (panels) proStrip_ = false;  // under the panels the strip is part of the full UI
        const bool visible = showHud_ && (panels || proStrip_);
        // While fading out, keep drawing what was showing (a strip must not flash the full
        // UI on its way down).
        if (visible) uiState_.stripOnly = !panels;
        uiState_.frameRate = isVideo_ ? video_.FrameRate() : 0.0;
        uiState_.panelsButton = pro_.PanelsFit();  // no Panels button where they cannot show
        uiState_.panelsOn = panels;
        if (!showHud_) {  // clean feed: no toasts either
            uiState_.toastText.clear();
            uiState_.toastAlpha = 0.0f;
            uiState_.toastSecondsLeft = 0.0;
        }
        // The pointer goes with the UI (it is an overlay at screen depth too), except while
        // the pixel probe needs it.
        const bool cursorIdle = !visible && !pro_.ProbeOn();
        if (cursorIdle != cursorIdle_) {
            cursorIdle_ = cursorIdle;
            ApplyCursorHidden();
        }
        ui::TickTransportUI(uiState_, dt, /*uiAwake=*/visible);
    }
#else
    const bool awake = showHud_ && idle < kIdleHideSeconds;
    ui::TickTransportUI(uiState_, dt, /*uiAwake=*/awake);
    {
        // The pointer goes with the chrome once it has faded over a picture, and comes back
        // on motion (which wakes the chrome). Never over the browser or a popup (#251).
        const bool picture = (hasMedia_ && !isLogo_) || isLive_ || isStream_;
        const bool cursorIdle = !awake && uiState_.fadeAlpha <= 0.001f && picture && !browsing_ &&
                                !uiState_.helpOpen && window_.MouseInWindow() &&
                                !(imgui_.Ready() && imgui_.WantCaptureMouse());
        if (cursorIdle != cursorIdle_) {
            cursorIdle_ = cursorIdle;
            ApplyCursorHidden();
        }
    }
#endif

    // Dip-to-black transition machine, shared by the slideshow and manual ↑/↓ nav.
    // Slideshow auto-starts a transition when a still has shown long enough / a video
    // ended; manual nav starts one via RequestNavTransition(). The swap happens at full
    // black. pendingNavDelta_ carries the step (+1 next, -1 prev).
    const float transStep = (float)(dt / kTransitionSeconds);
    if (uiState_.slideshowActive && transition_ == Transition::Playing && pendingNavDelta_ == 0) {
        bool advance = false;
        if (isVideo_) {
            advance = video_.Ended();
        } else if (hasMedia_) {
            slideshowImageElapsed_ += dt;
            advance = slideshowImageElapsed_ >= kStillSeconds;
        }
        if (advance) {
            // The list walked: the browser's grid (which ends; #252), else folderFiles_.
            std::string next;
            const bool more = browserNav_ ? BrowserNext(+1, next) : folderFiles_.size() > 1;
            if (more) {
                pendingNavDelta_ = +1;
                transition_ = Transition::FadeOut;
            } else if (browserNav_) {
                EndOfSlideshow();
            }
        }
    }
    switch (transition_) {
        case Transition::Playing:
            break;
        case Transition::FadeOut:
            uiState_.transitionAlpha = std::min(1.0f, uiState_.transitionAlpha + transStep);
            if (uiState_.transitionAlpha >= 1.0f) {
                if (pendingNavDelta_ != 0) {
                    NavigateMedia(pendingNavDelta_);  // swap while fully black
                    pendingNavDelta_ = 0;
                }
                transition_ = Transition::FadeIn;
            }
            break;
        case Transition::FadeIn:
            uiState_.transitionAlpha = std::max(0.0f, uiState_.transitionAlpha - transStep);
            if (uiState_.transitionAlpha <= 0.0f) transition_ = Transition::Playing;
            break;
    }
}

void App::RequestOpenFile() {
    if (openFilePending_) return;
    openFilePending_ = true;

    // Prefer the workspace spatial picker (XR_DXR_workspace_file_dialog). In a
    // workspace it spawns displayxr-file-picker.exe and the result arrives async via
    // xr_.TakePickedFile(); anywhere else we fall back to a native OS dialog.
    const XrSession::PickerStatus st = xr_.RequestFilePicker();
    if (st == XrSession::PickerStatus::Pending) {
        LOG_INFO("Open: workspace file picker requested");
        return;
    }
#if MEDIAPLAYER_BROWSER
    if (BrowserAllowed()) {
        LOG_INFO("Open: workspace picker unavailable (status=%d) - media browser", (int)st);
        openFilePending_ = false;  // the browser is not a pending pick
        ShowBrowser();
        return;
    }
#endif
    LOG_INFO("Open: workspace picker unavailable (status=%d) — native dialog", (int)st);
    ShowNativeOpenDialog();
}

void App::ShowNativeOpenDialog() {
    openFilePending_ = true;
    // The native dialog is a desktop window — useful for standalone/dev runs, but inside a
    // fullscreen workspace it opens behind the compositor and looks like a dead button. Toast
    // so the fallback is never a silent no-op. (The browser's "Other files..." asked for it.)
    if (!BrowserAllowed()) ShowToast("File picker unavailable — opening desktop dialog");

    static const SDL_DialogFileFilter kFilters[] = {
        // Keep in sync with MediaSource::IsSupported — SDL wants its own filter string.
        {"Stereo media", "mp4;mkv;mov;m4v;webm;3gp;jpg;jpeg;png;gif;bmp;lif;mpo;heic;heif;hif"},
        {"DeoVR library", "json"},  // media/DeoVr: ReloadMedia reads it and opens what it lists
        {"All files", "*"},
    };
    nativeDialogUp_ = true;  // Esc must not quit before the dialog window is up (#276)
    SDL_ShowOpenFileDialog((SDL_DialogFileCallback)&App::NativeFileCallback, this,
                           window_.SdlWindow(), kFilters, 3, nullptr, false);
}

void App::NativeFileCallback(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* self = static_cast<App*>(userdata);
    std::string picked;
    // filelist == NULL → error; filelist[0] == NULL → user cancelled; else first path.
    if (filelist && filelist[0]) picked = filelist[0];
    std::lock_guard<std::mutex> lk(self->nativePathMutex_);
    self->nativePath_ = picked;   // empty = cancel/error → main loop just clears pending
    self->hasNativePath_ = true;
}

void App::RequestOpenFolder() {
    if (openFilePending_) return;
    openFilePending_ = true;
    // The workspace picker chooses files only, so a folder always takes the native dialog.
    // It starts in the folder above the current file's, where its siblings are.
    namespace fs = std::filesystem;
    std::string start;
    if (!currentMediaPath_.empty()) {
        const fs::path dir = fs::path(currentMediaPath_).parent_path();
        start = (dir.has_parent_path() ? dir.parent_path() : dir).string();
    }
    LOG_INFO("Open folder: native dialog");
    // Same result slot as Open file: the main loop sees a directory and opens its first file.
    nativeDialogUp_ = true;  // Esc must not quit before the dialog window is up (#276)
    SDL_ShowOpenFolderDialog((SDL_DialogFileCallback)&App::NativeFileCallback, this, window_.SdlWindow(),
                             start.empty() ? nullptr : start.c_str(), false);
}

void App::OpenChosenPath(const std::string& path, bool play) {
    namespace fs = std::filesystem;
    browserNav_ = false;  // a pick outside the browser walks its own folder
    playlistFixed_ = false;  // an explicit pick retires a drop's playlist (#44)
    std::error_code ec;
    if (fs::is_directory(fs::path(path), ec) && !ec) {
        // The command-line folder gesture: open the first supported file (sorted) and let
        // the directory scan make the folder the arrow-key list.
        std::vector<std::string> files;
        for (fs::directory_iterator it(fs::path(path), ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fe;
            if (!it->is_regular_file(fe) || fe) continue;
            const std::string s = it->path().string();
            if (MediaSource::IsSupported(s)) files.push_back(s);
        }
        std::sort(files.begin(), files.end());
        if (files.empty()) {
            LOG_WARN("Open folder: no supported media in '%s'", path.c_str());
            ShowToast("No supported media in folder");
            return;
        }
        LOG_INFO("Open folder '%s': %zu asset(s), opening first", path.c_str(), files.size());
        ReloadMedia(files.front());
        if (currentMediaPath_ == files.front()) {
            NoteRecent(path);
            if (play) SetSlideshow(true);
            char t[64];
            std::snprintf(t, sizeof(t), play ? "Slideshow: %zu items" : "Folder: %zu items", files.size());
            ShowToast(t);
        }
        return;
    }
    openIntent_ = OpenIntent::User;
    ReloadMedia(path);
    openIntent_ = OpenIntent::Other;
    if (currentMediaPath_ == path) NoteRecent(path);
}

void App::OpenRecent(int row) {
    if (row < 0 || row >= (int)recent_.Items().size()) return;
    const std::string path = recent_.Items()[row];  // a copy: opening it reorders the list
    namespace fs = std::filesystem;
    std::error_code ec;
    // Metadata only: this does not download a cloud placeholder.
    if (!fs::exists(fs::path(path), ec)) {
        LOG_WARN("Recent: '%s' no longer exists - removed from the list", path.c_str());
        ShowToast("Not found - removed from Recent");
        recent_.Remove(path);
        recent_.Save(recentFile_);
        RefreshRecentLabels();
        return;
    }
    OpenChosenPath(path);
}

void App::NoteRecent(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(path), ec);
    if (ec) p = fs::path(path);
    std::string s = p.lexically_normal().string();
    // "D:\Media\" -> "D:\Media", but keep a root ("D:\", "/").
    while (s.size() > 3 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    if (!recent_.Add(s)) return;
    if (!recent_.Save(recentFile_) && !recentFile_.empty())
        LOG_WARN("Recent: could not write '%s'", recentFile_.c_str());
    RefreshRecentLabels();
}

void App::RefreshRecentLabels() {
    namespace fs = std::filesystem;
    uiState_.recentLabels.clear();
    for (const std::string& p : recent_.Items()) {
        std::error_code ec;
        std::string label = RecentLabel(p, fs::is_directory(fs::path(p), ec) && !ec);
        // ImGui reads "##" in a label as the start of its id: keep a literal one visible.
        for (size_t at = label.find("##"); at != std::string::npos; at = label.find("##", at + 3))
            label.replace(at, 2, "# #");
        uiState_.recentLabels.push_back(std::move(label));
    }
}

// ---------------------------------------------------------------------------
// The media browser (#252): Open shows it where there is no workspace picker. It covers
// the HUD; the player keeps its state behind it, paused.
// ---------------------------------------------------------------------------

void App::ShowBrowser() {
#if MEDIAPLAYER_BROWSER
    if (browsing_ || !EnsureBrowser()) return;
    browsing_ = true;
    if (uiState_.slideshowActive) SetSlideshow(false);
    fromBrowserList_ = false;  // Esc in the browser is the browser's again
    resumeAfterBrowse_ = isVideo_ && !video_.Paused() && !video_.Ended();
    if (resumeAfterBrowse_) TogglePlayback();
    browserProvider_->SetRecents(recent_.Items());
    browserProvider_->SetPinned(pinned_.Items());
    browserProvider_->SetHidden(hiddenFolders_.Items());
    browserProvider_->SetSources(settings_.GetBool("browser.source.libraries", kBrowserWideSources),
                                 settings_.GetBool("browser.source.index", kBrowserWideSources));
#if MEDIAPLAYER_PRO
    browserGate_ = browser::BackgroundGate();  // a capture that ended while it was closed is over
    browserProvider_->SetThisFolder(settings_.GetBool("browser.source.this_folder", true) ? BrowserThisFolder()
                                                                                         : std::string());
#endif
    browser_->Refresh();
    window_.SetKeyboardCaptured(true);  // the browser's keys from the next event on
    browserFirstFrame_ = true;          // the key that opened it is not the browser's (#276)
    LOG_INFO("browser: shown");
#endif
}

void App::CloseBrowser() {
    if (!browsing_) return;
    browsing_ = false;
    EndBrowserMode(false);
    if (resumeAfterBrowse_ && isVideo_ && video_.Paused()) TogglePlayback();
    resumeAfterBrowse_ = false;
}

void App::StartBrowserSlideshow(std::vector<std::string> paths, std::vector<int64_t> ids, size_t start,
                                int skippedCloud) {
    if (paths.empty()) return;
    if (start >= paths.size()) start = 0;
    browserNav_ = false;  // the playlist is walked, not the grid
    folderFiles_ = std::move(paths);
    playlistIds_ = std::move(ids);
    folderIndex_ = start;
    playlistFixed_ = true;
    const std::string first = folderFiles_[start];  // a copy: ReloadMedia takes a reference
    LOG_INFO("browser: slideshow of %zu file(s) from %zu, %d cloud-only left out", folderFiles_.size(), start,
             skippedCloud);
    startingBrowserList_ = true;
    ReloadMedia(first);  // an open, not a walk: the 2D/3D switch starts at the file's own default
    startingBrowserList_ = false;
    if (currentMediaPath_ != first) {
        // It did not open (the load toasted why): back to the browser rather than a stale picture.
        playlistFixed_ = false;
        fromBrowserList_ = false;
        ShowBrowser();
        return;
    }
    fromBrowserList_ = true;
    SetSlideshow(true);
    char t[96];
    if (skippedCloud > 0)
        std::snprintf(t, sizeof(t), "Slideshow: %zu items (%d online-only skipped)", folderFiles_.size(), skippedCloud);
    else
        std::snprintf(t, sizeof(t), "Slideshow: %zu items", folderFiles_.size());
    ShowToast(t);  // replaces SetSlideshow's "Slideshow on"
}

void App::BackToBrowser() {
#if MEDIAPLAYER_BROWSER
    const int64_t id = fromBrowserList_ && folderIndex_ < playlistIds_.size() &&
                               playlistIds_.size() == folderFiles_.size()
                           ? playlistIds_[folderIndex_]
                           : -1;
    LOG_INFO("browser: Esc in its slideshow - back to the browser");
    if (uiState_.slideshowActive) SetSlideshow(false);
    // The picture stays paused behind the browser; Open / a pick replaces it.
    ShowBrowser();
    if (browser_ && id >= 0) browser_->FocusItem(id);
#endif
}

void App::ApplyFolderRequests() {
#if MEDIAPLAYER_BROWSER
    browser::MediaBrowser::FolderRequest r;
    if (!browser_ || !browser_->TakeFolderRequest(r)) return;
    // The browser's paths are '/'-separated with a trailing '/': back to a Windows folder.
    std::string path = r.path;
    std::replace(path.begin(), path.end(), '/', '\\');
    while (path.size() > 3 && path.back() == '\\') path.pop_back();
    using Verb = browser::MediaBrowser::FolderRequest::Verb;
    switch (r.verb) {
        case Verb::Pin:
            pinned_.Add(path);
            if (!pinnedFile_.empty()) pinned_.Save(pinnedFile_);
            ShowToast("Pinned");
            break;
        case Verb::Unpin:
            pinned_.Remove(path);
            if (!pinnedFile_.empty()) pinned_.Save(pinnedFile_);
            ShowToast("Removed from Pinned");
            break;
        case Verb::Hide:
            hiddenFolders_.Add(path);
            if (!hiddenFile_.empty()) hiddenFolders_.Save(hiddenFile_);
            ShowToast("Hidden from Media folders");
            break;
    }
    LOG_INFO("browser: folder %s '%s'", r.verb == Verb::Pin ? "pinned" : r.verb == Verb::Unpin ? "unpinned" : "hidden",
             path.c_str());
    browserProvider_->SetPinned(pinned_.Items());
    browserProvider_->SetHidden(hiddenFolders_.Items());
    browser_->Refresh();
#endif
}

void App::ApplyItemRequests() {
#if MEDIAPLAYER_BROWSER
    browser::MediaBrowser::ItemRequest r;
    if (!browser_ || !browser_->TakeItemRequest(r)) return;
    using Verb = browser::MediaBrowser::ItemRequest::Verb;
    if (r.verb == Verb::CopyPath && !r.ids.empty()) {
        // A selection: one path a line.
        std::string text;
        int copied = 0;
        for (int64_t id : r.ids) {
            const std::string p = browserProvider_->PathOf(id);
            if (p.empty()) continue;
            if (!text.empty()) text += "\n";
            text += p;
            ++copied;
        }
        if (copied == 0) return;
        ImGui::SetClipboardText(text.c_str());
        ShowToast(copied == 1 ? std::string("Path copied") : std::to_string(copied) + " paths copied");
        return;
    }
    const std::string path = browserProvider_->PathOf(r.id);
    if (path.empty()) return;
    if (r.verb == Verb::CopyPath) {
        ImGui::SetClipboardText(path.c_str());
        ShowToast("Path copied");
        return;
    }
#if defined(_WIN32)
    // File Explorer, with the file selected.
    const std::wstring args = L"/select,\"" + std::filesystem::u8path(path).wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    LOG_INFO("browser: show in File Explorer '%s'", path.c_str());
#endif
#endif
}

void App::PollCloudFetch() {
#if defined(_WIN32)
    std::string path;
    float progress = 0.0f;
    using State = browser::win::CloudFetch::State;
    const State s = cloudFetch_.Poll(path, progress);
    if (s == State::Idle || s == State::Running) return;
    cloudFetch_.Clear();
    const OpenIntent intent = cloudIntent_;
    cloudIntent_ = OpenIntent::Other;
    const std::string name = std::filesystem::u8path(path).filename().u8string();
    if (s == State::Cancelled) {
        ShowToast("Download cancelled");
        return;
    }
    if (s == State::Failed || browser::win::IsCloudOnlyPath(path)) {
        ShowToast("Could not download " + name);
        return;
    }
    ReloadMedia(path);
    if (currentMediaPath_ != path) return;
    if (intent != OpenIntent::Other) NoteRecent(path);
    if (intent == OpenIntent::Browser) browserNav_ = true;
#endif
}

// --- DeoVR libraries -------------------------------------------------------------------

void App::StartDeoVr(const std::string& source) {
    const std::string url = deovr::ToFetchUrl(source);
    deovrJob_ = deovr::FetchJob::Start(source, url);  // replaces (and so ignores) an older read
    LOG_INFO("DeoVR: reading '%s'", stream::RedactUrl(url).c_str());
    ShowToast("Opening DeoVR library");
}

const deovr::Item* App::DeoVrHint(const std::string& key) const {
    if (key.empty()) return nullptr;
    auto it = deovrHints_.find(key);
    return it == deovrHints_.end() ? nullptr : &it->second;
}

void App::PollDeoVr() {
    if (!deovrJob_) return;
    std::string text, err;
    if (!deovrJob_->Done(text, err)) return;
    const std::shared_ptr<deovr::FetchJob> job = std::move(deovrJob_);
    const std::string shown = stream::RedactUrl(job->Url());
    if (!err.empty()) {
        LOG_WARN("DeoVR: '%s': %s", shown.c_str(), err.c_str());
        ShowToast(err);
        deovrDepth_ = 0;
        return;
    }
    // The tallest encoding the decoder is expected to take; libraries list 1080p .. 8K.
    int maxHeight = 4096;
    if (const char* v = std::getenv("MEDIAPLAYER_DEOVR_MAX_HEIGHT")) maxHeight = std::atoi(v);
    const deovr::Result r = deovr::Parse(text, job->Url(), maxHeight);
    if (!r.ok) {
        LOG_WARN("DeoVR: '%s': %s", shown.c_str(), r.error.c_str());
        ShowToast(r.error);
        deovrDepth_ = 0;
        return;
    }
    // Is this read one entry of a library already being walked? Then the walk goes on.
    const bool inList =
        playlistFixed_ && std::find(folderFiles_.begin(), folderFiles_.end(), job->Source()) != folderFiles_.end();
    if (r.items.size() == 1 && r.items[0].url.empty()) {
        // A short entry: its video's own JSON says where the video is.
        if (++deovrDepth_ > 3) {
            LOG_WARN("DeoVR: '%s': too many video_url hops", shown.c_str());
            ShowToast("The DeoVR library links in a loop");
            deovrDepth_ = 0;
            return;
        }
        deovrJob_ = deovr::FetchJob::Start(inList ? job->Source() : r.items[0].jsonUrl, r.items[0].jsonUrl);
        return;
    }
    deovrDepth_ = 0;
    for (const deovr::Item& it : r.items) {
        if (it.url.empty()) continue;
        deovrHints_[it.url] = it;
        LOG_INFO("DeoVR: '%s' -> %s, packing %d, fisheye %.0f deg, %dp%s", it.title.c_str(),
                 it.projectionStated ? vr::ProjectionName(it.projection) : "(projection not stated)", it.packing,
                 it.fisheyeFovDeg, it.pickedHeight, it.chapters.empty() ? "" : ", chapters");
    }
    auto open = [this](const std::string& u, bool keep) {
        if (stream::IsNetworkUrl(u) && !deovr::IsHttpFile(u)) LoadUrl(u, keep);  // HLS / DASH
        else ReloadMedia(u);  // a file, local or http(s)
    };
    if (r.items.size() == 1) {
        const deovr::Item& it = r.items[0];
        open(it.url, inList);
        if (!it.title.empty()) ShowToast(it.title);
        return;
    }
    // A library: its entries become the arrow-key list, in the library's order.
    std::vector<std::string> list;
    for (const deovr::Item& it : r.items) list.push_back(!it.url.empty() ? it.url : it.jsonUrl);
    folderFiles_ = list;
    folderIndex_ = 0;
    playlistFixed_ = true;
    LOG_INFO("DeoVR: library '%s', %zu video(s)", r.sceneName.c_str(), list.size());
    char t[160];
    std::snprintf(t, sizeof(t), "%s: %zu videos", r.sceneName.empty() ? "DeoVR" : r.sceneName.c_str(), list.size());
    ReloadMedia(list.front());  // a URL, a file or a short entry's JSON: ReloadMedia routes each
    ShowToast(t);
}

void App::BuildCloudFetchPanel() {
#if defined(_WIN32)
    std::string path;
    float progress = 0.0f;
    if (cloudFetch_.Poll(path, progress) != browser::win::CloudFetch::State::Running) return;
    // A card in the bottom right corner (#252 desktop design): the player and the browser
    // stay usable under it. Cancel, or Esc, stops the download.
    const std::string name = std::filesystem::u8path(path).filename().u8string();
    const ImGuiIO& io = ImGui::GetIO();
    const float margin = ui::Px(16.0f);
    const float w = std::min(io.DisplaySize.x - 2.0f * margin, ui::Px(360.0f));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - margin, io.DisplaySize.y - margin), ImGuiCond_Always,
                            ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(w, 0.0f));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ui::Px(14.0f), ui::Px(12.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui::Px(10.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, ui::Px(1.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.118f, 0.133f, 0.169f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.16f));
    if (ImGui::Begin("##cloud_fetch", nullptr, flags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float inner = ImGui::GetContentRegionAvail().x;
        const char* cancel = "Cancel";
        const float cancelW = ImGui::CalcTextSize(cancel).x + ui::Px(24.0f);
        const float textW = inner - cancelW - ui::Px(12.0f);
        ImGui::BeginGroup();
        ImGui::PushFont(ui::DeskFont(ui::DeskText::Label));
        ImGui::TextUnformatted(ui::FitText("Downloading \"" + name + "\"", textW).c_str());
        ImGui::PopFont();
        ImGui::PushFont(ui::DeskFont(ui::DeskText::Meta));
        char sub[96];
        const int64_t size = cloudFetch_.Size();
        if (size > 0 && progress >= 0.0f)
            std::snprintf(sub, sizeof(sub), "%.0f MB of %.0f MB  \xC2\xB7  opens when done",
                          (double)size * progress / 1e6, (double)size / 1e6);
        else
            std::snprintf(sub, sizeof(sub), "Downloading...  \xC2\xB7  opens when done");
        ImGui::TextDisabled("%s", ui::FitText(sub, textW).c_str());
        ImGui::PopFont();
        ImGui::EndGroup();
        const float groupBottom = ImGui::GetItemRectMax().y;
        ImGui::SameLine(inner - cancelW + ImGui::GetStyle().WindowPadding.x);
        ImGui::PushFont(ui::DeskFont(ui::DeskText::Label));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ui::Px(6.0f));
        if (ImGui::Button(cancel, ImVec2(cancelW, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            cloudFetch_.Cancel();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Stop the download (Esc)");
        ImGui::PopStyleVar();
        ImGui::PopFont();
        // A 4 px bar along the bottom; a sliding one while the size is not known.
        const ImVec2 wp = ImGui::GetWindowPos();
        const float x0 = wp.x + ImGui::GetStyle().WindowPadding.x, x1 = x0 + inner;
        const float y0 = std::max(groupBottom, ImGui::GetItemRectMax().y) + ui::Px(10.0f), y1 = y0 + ui::Px(4.0f);
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 255, 255, 41), ui::Px(2.0f));
        if (progress >= 0.0f) {
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + (x1 - x0) * std::min(1.0f, progress), y1),
                              IM_COL32(51, 166, 255, 255), ui::Px(2.0f));
        } else {
            const float t = (float)std::fmod(ImGui::GetTime() * 0.6, 1.0);
            const float a = x0 + (x1 - x0) * t * 0.75f;
            dl->AddRectFilled(ImVec2(a, y0), ImVec2(a + (x1 - x0) * 0.25f, y1), IM_COL32(51, 166, 255, 255),
                              ui::Px(2.0f));
        }
        ImGui::Dummy(ImVec2(inner, y1 - ImGui::GetCursorScreenPos().y));
    }
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
#endif
}

void App::RequestBrowserMode() {
#if MEDIAPLAYER_BROWSER
    if (startMode_ >= 0 || !xr_.HasRenderingModes()) return;  // a test pin owns the mode
    // Pro (#267) keeps the panel's mode: a monitoring station does not switch the display
    // for an Open dialog. The browser goes out as a flat layer instead (BuildBrowser).
    if (MEDIAPLAYER_PRO) return;
    const bool only3D = browser_ && browser_->WantsStereo() && gridReady_;
    const int32_t want = browser::BrowserMode(only3D, xr_.FindFlatMode(), xr_.FindStereoMode());
    const int32_t req = browserMode_.Borrow(want, (int32_t)xr_.CurrentModeIndex());
    if (req < 0) return;
    pendingModeRequest_ = req;
    silentModeTarget_ = req;  // no mode chip for the borrow
    LOG_INFO("browser: borrowing %s mode %d (active %u)", only3D ? "3D" : "flat", req, xr_.CurrentModeIndex());
#endif
}

void App::EndBrowserMode(bool keep) {
#if MEDIAPLAYER_BROWSER
    const int32_t back = keep ? -1 : browserMode_.Return((int32_t)xr_.CurrentModeIndex());
    browserMode_ = browser::ModeBorrow();
    if (browser_) browser_->SetStereo(false, 0.0f);
    if (back < 0) return;
    pendingModeRequest_ = back;
    silentModeTarget_ = back;
    LOG_INFO("browser: handing back mode %d", back);
#else
    (void)keep;
#endif
}

bool App::GridStereo(uint32_t viewCount) const {
#if MEDIAPLAYER_BROWSER
    return gridReady_ && browser_ && browser_->WantsStereo() && !xr_.CurrentModeIsFlat() && viewCount >= 2;
#else
    (void)viewCount;
    return false;
#endif
}

bool App::BrowserNext(int delta, std::string& path) const {
#if MEDIAPLAYER_BROWSER
    int64_t id = 0;
    if (!browser_ || !browser_->NextId(delta, id)) return false;
    path = browserProvider_->PathOf(id);
    return !path.empty();
#else
    (void)delta;
    (void)path;
    return false;
#endif
}

void App::BuildBrowser() {
#if MEDIAPLAYER_BROWSER
    if (!browser_) {
        browsing_ = false;
        BuildTransportUI();
        return;
    }
#if MEDIAPLAYER_PRO
    browser_->SetStatusReserve(liveChipW_);  // last frame's chip, at the status bar's right end
    // Capture first (#267): no thumbnail work while a DeckLink input or the test signal runs.
    if (browserGate_.Update(pro_.GetStation().CaptureActive(), LiveProducer::NowSeconds()))
        LOG_INFO("browser: thumbnails %s", browserGate_.Paused() ? "paused - a capture runs" : "resumed");
    browser_->SetBackgroundPaused(browserGate_.Paused(), browser::BackgroundGate::Notice());
#endif
    const auto buildT0 = std::chrono::steady_clock::now();
    const browser::MediaBrowser::Action action = browser_->Build();
    {
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - buildT0).count();
        if (ms > 100.0) LOG_WARN("browser: a frame's Build() took %.0f ms", ms);
    }
    ApplyFolderRequests();
    ApplyItemRequests();
    // The view changed (and the size slider is let go): keep it for the next launch.
    if (!browserPrefsFile_.empty() && !ImGui::IsMouseDown(ImGuiMouseButton_Left) &&
        browser_->ViewPrefs() != browserPrefsSaved_) {
        browserPrefsSaved_ = browser_->ViewPrefs();
        std::ofstream out(std::filesystem::u8path(browserPrefsFile_), std::ios::binary | std::ios::trunc);
        if (out) out << browser::FormatDeskViewPrefs(browserPrefsSaved_);
        if (!out) LOG_WARN("browser: could not write '%s'", browserPrefsFile_.c_str());
    }
    ui::BuildTransportToast(uiState_);
#if MEDIAPLAYER_PRO
    BuildLiveChip();
    // A flat (2D) layer over the whole HUD where the runtime takes one, as the pinned panels
    // are: crisp text without borrowing a 2D mode.
    if (xr_.HasLocal2D()) pro_.AddFlatRect({0.0f, 0.0f, ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y});
#endif
    browser_->RecordUploads(renderer_.FrameCmd());
    // The browser has the keyboard: no player hotkeys. Esc backs out (a sheet, a folder),
    // then closes; Backspace and Alt+Left back out.
    window_.SetKeyboardCaptured(true);
    const ImGuiIO& io = ImGui::GetIO();
    // ImGui reads the keys that arrived since its last frame. With the player's controls hidden
    // that last frame was before the Ctrl+O that opened the browser, so this first frame sees that
    // Ctrl+O again and would swap the browser for the desktop dialog at once (#276).
    const bool firstFrame = browserFirstFrame_;
    browserFirstFrame_ = false;
    if (action == browser::MediaBrowser::Action::None && !io.WantTextInput) {
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_O, false) && !firstFrame) {
            // Ctrl+O: the Windows file dialog, always one key away (#252 desktop design).
            LOG_INFO("browser: Ctrl+O - desktop file dialog");
            CloseBrowser();
            ShowNativeOpenDialog();
        } else if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (CloudFetchBusy()) {
                // The download card's Cancel has Esc.
            } else if (!browser_->Back()) {
                LOG_INFO("browser: Esc - closed");
                CloseBrowser();
            }
        } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) {
            browser_->FocusSearch();
        } else if (io.KeyAlt && (ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false) ||
                                 ImGui::IsKeyPressed(ImGuiKey_MouseX1, false))) {
            // Back through the places shown; with none, up a folder.
            if (!browser_->HistoryStep(-1)) browser_->Back();
        } else if (ImGui::IsKeyPressed(ImGuiKey_MouseX1, false)) {
            if (!browser_->HistoryStep(-1)) browser_->Back();
        } else if ((io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_RightArrow, false)) ||
                   ImGui::IsKeyPressed(ImGuiKey_MouseX2, false)) {
            browser_->HistoryStep(1);
        } else if (ImGui::IsKeyPressed(ImGuiKey_Backspace, false) ||
                   (io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_UpArrow, false))) {
            browser_->Back();
        }
    }
    switch (action) {
        case browser::MediaBrowser::Action::Opened: {
            std::string path;
            if (!browserProvider_->TakeOpen(path)) break;
            browsing_ = false;
            // Opened from the 3D grid: a 3D file, so the panel stays in 3D for it.
            EndBrowserMode(browser_->WantsStereo());
            resumeAfterBrowse_ = false;  // a new file plays from its start
            LOG_INFO("browser: open '%s'", path.c_str());
            openIntent_ = OpenIntent::Browser;
            ReloadMedia(path);
            openIntent_ = OpenIntent::Other;
            if (currentMediaPath_ == path) {
                NoteRecent(path);
                browserNav_ = true;  // up/down walk the grid it came from
                playlistFixed_ = false;  // ... not a playlist left from a drop or a slideshow
            }
            break;
        }
        case browser::MediaBrowser::Action::Slideshow: {
            // Play a folder, the place shown or the grid from a file (#252).
            std::vector<int64_t> ids;
            size_t start = 0;
            int skipped = 0;
            if (!browser_->TakePlaylist(ids, start, skipped)) break;
            std::vector<std::string> paths;
            std::vector<int64_t> kept;
            size_t keptStart = 0;
            for (size_t i = 0; i < ids.size(); ++i) {
                std::string p = browserProvider_->PathOf(ids[i]);
                if (p.empty()) continue;
                if (i == start) keptStart = paths.size();
                paths.push_back(std::move(p));
                kept.push_back(ids[i]);
            }
            if (paths.empty()) {
                // Stay in the browser: nothing it could play.
                ShowToast(skipped > 0 ? "Nothing local to play (online-only files are not downloaded)"
                                      : "Nothing to play here");
                break;
            }
            browsing_ = false;
            // From the 3D grid: 3D files, so the panel stays in 3D for them.
            EndBrowserMode(browser_->WantsStereo());
            resumeAfterBrowse_ = false;
            StartBrowserSlideshow(std::move(paths), std::move(kept), keptStart, skipped);
            break;
        }
        case browser::MediaBrowser::Action::OtherFiles:
            CloseBrowser();
            ShowNativeOpenDialog();
            break;
        case browser::MediaBrowser::Action::Closed:
            CloseBrowser();
            break;
        case browser::MediaBrowser::Action::AddFolder:
            if (!openFilePending_ && !pinPickPending_) {
                pinPickPending_ = true;
                nativeDialogUp_ = true;  // Esc must not quit before the dialog window is up (#276)
                SDL_ShowOpenFolderDialog((SDL_DialogFileCallback)&App::NativeFileCallback, this, window_.SdlWindow(),
                                         nullptr, false);
            }
            break;
        case browser::MediaBrowser::Action::None:
            break;
    }
#endif
}

#if MEDIAPLAYER_BROWSER
// Pro (#267): the feed stays in sight over the browser, which covers the station panels.
// A chip at the right end of the browser's status bar: "LIVE: <input>  <timecode>".
void App::BuildLiveChip() {
#if MEDIAPLAYER_PRO
    liveChipW_ = 0.0f;
    if (!isLive_) return;
    const pro::Station& station = pro_.GetStation();
    std::string name = station.InputName();
    if (name.empty()) name = live_->DeviceName();
    std::string text = "LIVE: " + name;
    if (!station.Timecode().empty()) text += "  " + station.Timecode();
    const ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImGui::PushFont(ui::DeskFont(ui::DeskText::Meta));
    const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
    const float padX = ui::Px(8.0f), dot = ui::Px(4.0f), bandH = ui::Px(24.0f);
    const float w = padX * 2.0f + dot * 2.0f + ui::Px(6.0f) + ts.x, h = std::min(bandH - ui::Px(4.0f), ts.y + ui::Px(6.0f));
    const float x = io.DisplaySize.x - ui::Px(8.0f) - w, y = io.DisplaySize.y - bandH + (bandH - h) * 0.5f;
    liveChipW_ = w + ui::Px(8.0f);
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), IM_COL32(40, 14, 14, 255), h * 0.5f);
    dl->AddCircleFilled(ImVec2(x + padX + dot, y + h * 0.5f), dot, IM_COL32(235, 60, 50, 255));
    ui::AddTabularText(dl, ImVec2(x + padX + dot * 2.0f + ui::Px(6.0f), y + (h - ts.y) * 0.5f),
                       IM_COL32(235, 238, 242, 255), text.c_str());
    ImGui::PopFont();
#endif
}
#endif

#if MEDIAPLAYER_PRO
// ---------------------------------------------------------------------------
// Media Player Pro glue: the only place App hands trunk state to src/pro/.
// ---------------------------------------------------------------------------

void App::InitPro() {
    // A/B switches for the render thread's optional per-frame work (pro/PerfSwitches.h,
    // docs/PRO.md first check 7): read once, logged once each when set.
    proPerf_ = pro::ReadPerfSwitches([](const char* name) { return std::getenv(name); },
                                     [](const char* name, const char* value, bool on, const char* what) {
                                         LOG_INFO("Pro A/B: %s=%s: %s %s", name, value, what, on ? "on" : "OFF");
                                     });
    pro::Host h;
    h.getAvOffsetMs = [this] { return avOffsetMs_.load(); };
    h.setAvOffsetMs = [this](int ms) { SetAvOffsetMs(ms); };
    h.getSoloChannel = [this] { return soloChannel_; };
    h.setSoloChannel = [this](int ch) { SetSoloChannel(ch); };
    h.getVolume = [this] { return volume_; };
    h.setVolume = [this](float v) { SetVolume(v); };
    h.getMuted = [this] { return muted_; };
    h.toggleMute = [this] { ToggleMute(); };
    h.fileHasAudio = [this] { return audio_.HasAudio(); };
    h.audioMeter = &audioMeter_;
    h.getConvergence = [this] { return convergence_; };
    h.setConvergence = [this](float c) {
        convergence_ = std::clamp(c, -kConvergenceMax, kConvergenceMax);
    };
    h.getSwapEyes = [this] { return swapEyes_; };
    h.setSwapEyes = [this](bool s) { swapEyes_ = s; };
    h.toast = [this](const std::string& t) { ShowToast(t); };
    h.pointToContent = [this](float x, float y, float& u, float& v) {
        if (proPicW_ < 1.f || proPicH_ < 1.f) return false;
        u = (x - proPicX_) / proPicW_;
        v = (y - proPicY_) / proPicH_;
        return u >= 0.f && u <= 1.f && v >= 0.f && v <= 1.f;
    };
    h.contentSizePoints = [this](float& w, float& hh) {
        w = proPicW_;
        hh = proPicH_;
        return w > 1.f && hh > 1.f;
    };
    h.oneToOneZoom = [this] {
        // One source pixel per tile pixel: the eye's source width over its on-tile width.
        // An SBS eye is half the frame wide; a TB or mono eye spans the full width.
        const float eyeW = (float)mediaW_ * packing::Eye(layout_, true).w;
        return proTileContentW_ > 1.f ? std::max(1.0f, eyeW / proTileContentW_) : 1.0f;
    };
    h.pictureInHud = [this](float& x, float& y, float& w, float& hh) {
        // The (unzoomed) picture as fractions of the HUD layer, where ImGui draws.
        uint32_t pw = 0, ph = 0;
        window_.PointSize(pw, ph);
        if (pw == 0 || ph == 0 || proPicW_ < 1.f || proHud_[2] <= 0.f || proHud_[3] <= 0.f) return false;
        x = (proPicX_ / (float)pw - proHud_[0]) / proHud_[2];
        y = (proPicY_ / (float)ph - proHud_[1]) / proHud_[3];
        w = (proPicW_ / (float)pw) / proHud_[2];
        hh = (proPicH_ / (float)ph) / proHud_[3];
        return true;
    };
    // A/B compare (Pro, B): reload the other clip at the same position.
    h.currentMedia = [this] { return (isLive_ || isStream_) ? std::string() : currentMediaPath_; };
    h.reloadMedia = [this](const std::string& path) {
        ReloadMedia(path);
        return currentMediaPath_ == path;
    };
    h.mediaPosition = [this] { return isVideo_ ? video_.PositionSeconds() : -1.0; };
    h.mediaPaused = [this] { return isVideo_ && video_.Paused(); };
    h.mediaFrameStats = [this](uint64_t& shown, uint64_t& dropped, uint64_t& late) {
        if (!isVideo_) return false;
        shown = video_.FramesPublished();
        dropped = video_.FramesDropped();
        late = video_.FramesLate();
        return true;
    };
    h.seekMedia = [this](double s, bool paused) {
        if (!isVideo_) return;
        video_.Seek(s);
        AutoConvNewPicture(/*newMedia=*/false);
        ResetConvertStream();  // a jump: no pre-seek result may land after it
        // Video paces itself on the audio clock, so audio must jump too. Without this a
        // Resolve-link / A-B seek left audio where it was and the video fast-forwarded
        // (2-4x, ~1,000 frames dropped or late) or froze until the clocks met again.
        audio_.Seek(s);
        if (paused && !video_.Paused()) TogglePlayback();
    };
    h.mediaStart = [this] { return isVideo_ ? video_.StartSeconds() : 0.0; };
    h.setMediaPaused = [this](bool paused) {
        if (isVideo_ && video_.Paused() != paused) TogglePlayback();
    };
    h.isFullscreen = [this] { return window_.IsFullscreen(); };
    h.toggleFullscreen = [this] { window_.ToggleFullscreen(); };
    h.openSettings = [this] { OpenSettings("station"); };
    h.setDesqueeze = [this](float f) { proDesqueeze_ = f > 0.1f ? f : 1.0f; };
    h.mediaFps = [this] { return isVideo_ ? video_.FrameRate() : 0.0; };
    h.setTargetScreen = [this](float widthM, float distanceM) {
        proTargetW_ = widthM > 0.0f ? widthM : 0.0f;
        proTargetD_ = distanceM > 0.0f ? distanceM : 0.0f;
    };
    h.pictureScale = [this] { return proPictureScale_; };
    h.previewLimited = [this] { return proPreviewLimited_; };
    h.parallaxOffsetPct = [this] { return proParallaxOffsetPct_; };
    h.viewerDistance = [this] { return proViewerDistM_ > 0.0f ? proViewerDistM_ : xr_.NominalViewerDistance(); };
    h.panelGeometry = [this](float& widthM, float& viewerM) {
        widthM = xr_.DisplayWidthMeters();
        viewerM = xr_.NominalViewerDistance();
        return widthM > 0.0f && viewerM > 0.0f;
    };
    h.displayDeviceName = [this] { return xr_.DisplayDeviceName(); };
    h.panelIdentity = [this](std::string& key, std::string& deviceName) { return PanelIdentity(key, deviceName); };
    h.displaysChanged = [this] { return xr_.TakeDisplaysChanged(); };
    // Scope pictures: one ImGui texture per slot, (re)made when the size changes.
    auto scopeIds = std::make_shared<std::vector<std::array<int, 3>>>(4, std::array<int, 3>{-1, 0, 0});
    h.userTexture = [this, scopeIds](int slot, int w, int hh, const uint8_t* rgba) -> void* {
        if (slot < 0 || slot >= (int)scopeIds->size() || !imgui_.Ready() || w < 1 || hh < 1) return nullptr;
        auto& e = (*scopeIds)[slot];  // {id, w, h}; id -1 not made, -2 failed (never retried)
        if (e[0] >= 0 && (e[1] != w || e[2] != hh)) e[0] = -1;  // size changed: a new texture
        if (e[0] == -1 && rgba) {
            e[0] = imgui_.CreateTexture((uint32_t)w, (uint32_t)hh);
            if (e[0] < 0) e[0] = -2;
            e[1] = w;
            e[2] = hh;
        }
        if (e[0] < 0) return nullptr;
        if (rgba) imgui_.UpdateTexture(e[0], rgba);
        return imgui_.TextureId(e[0]);
    };
    pro_.Init(&renderer_, window_.SdlWindow(), std::move(h));
    pro_.SetFlatPanelsAvailable(xr_.HasLocal2D());

    // Pro input rides the same SDL event hook as ImGui, after ImGui has seen the event.
    const bool imguiOk = imgui_.Ready();
    window_.SetEventHook([this, imguiOk](void* ev) {
        bool wantMouse = false, wantKeys = false;
        if (imguiOk) {
            imgui_.ProcessEvent(ev);
            wantMouse = imgui_.WantCaptureMouse();
#if defined(MEDIAPLAYER_WITH_IMGUI)
            wantKeys = ImGui::GetIO().WantTextInput || settingsPanel_.IsOpen();  // Settings has the keys (#265)
            if (browsing_) wantKeys = wantMouse = true;  // the browser covers the station (#267)
#endif
        }
#if !(defined(__linux__) && !defined(__ANDROID__))
        // The VR viewer (#155) owns the wheel, drag and double-click while it is on screen.
        if (VrActive()) {
            const uint32_t t = static_cast<const SDL_Event*>(ev)->type;
            if (t == SDL_EVENT_MOUSE_WHEEL || t == SDL_EVENT_MOUSE_BUTTON_DOWN || t == SDL_EVENT_MOUSE_BUTTON_UP ||
                t == SDL_EVENT_MOUSE_MOTION)
                return;
        }
#endif
        pro_.HandleEvent(ev, wantMouse, wantKeys);
    });

    if (launch_.lutPath.empty())
        if (const char* e = std::getenv("MEDIAPLAYER_LUT")) launch_.lutPath = e;
    if (launch_.cdlPath.empty())
        if (const char* e = std::getenv("MEDIAPLAYER_CDL")) launch_.cdlPath = e;
    pro_.ApplyTestEnv();
    if (!launch_.lutPath.empty()) pro_.LoadLut(launch_.lutPath);
    if (!launch_.cdlPath.empty()) pro_.LoadCdl(launch_.cdlPath);
    if (launch_.ocio) {
        ocio::Request req;
        req.config = launch_.ocioConfig;
        req.src = launch_.ocioSrc;
        req.display = launch_.ocioDisplay;
        req.view = launch_.ocioView;
        req.dst = launch_.ocioDst;
        req.looks = launch_.ocioLooks;
        pro_.LoadOcio(req);
    }
    if (!launch_.proCompare.empty()) pro_.SetCompareB(launch_.proCompare);

    // The monitoring station (inputs, timecode / delay, rig checks, snapshots).
    pro::StationHost sh;
    sh.enterLive = [this](LiveProducer* p, const std::string& name) {
        if (isStream_) StopStream(/*showIdleIfEmpty=*/false);
        EnterLive(p, name);
    };
    sh.stopLive = [this] { if (isLive_) StopLive(/*showIdleIfEmpty=*/true); };
    sh.openCamera = [this](const std::string& sel) { return LoadLive(sel); };
    sh.openUrl = [this](const std::string& url) { return LoadUrl(url); };
    sh.capturePrefix = [this](const std::string& stem) {
        return MakeCaptureAtlasPrefix(stem, xr_.ActiveTileColumns(), xr_.ActiveTileRows());
    };
    sh.captureAtlas = [this](const std::string& prefix) {
        return xr_.HasAtlasCapture() && xr_.CaptureAtlas(prefix);
    };
    sh.toast = [this](const std::string& t) { ShowToast(t); };
    sh.displayPeriodMs = [this] { return fps_ > 1.0f ? 1000.0 / fps_ : 1000.0 / 60.0; };
    sh.renderPerf = [this] { return renderer_.LastPerfWindow(); };  // get_rig_status "render", `perf:` log
    // Input-list thumbnails: one small ImGui texture per input slot, created on first use.
    auto thumbIds = std::make_shared<std::vector<int>>(pro::Station::kMaxThumbs, -1);
    sh.thumbTexture = [this, thumbIds](int slot, const uint8_t* rgba) -> void* {
        if (slot < 0 || slot >= (int)thumbIds->size() || !imgui_.Ready()) return nullptr;
        int& id = (*thumbIds)[slot];  // -1 not made yet, -2 creation failed (never retried)
        if (id == -1 && rgba) {
            id = imgui_.CreateTexture(pro::Station::kThumbW, pro::Station::kThumbH);
            if (id < 0) id = -2;
        }
        if (id < 0) return nullptr;
        if (rgba) imgui_.UpdateTexture(id, rgba);
        return imgui_.TextureId(id);
    };
    pro::StationOptions so;
    so.inputs = launch_.proInputs;
    so.budget.nearPct = launch_.proBudget[0];
    so.budget.farPct = launch_.proBudget[1];
    so.budget.maxVerticalPx = launch_.proBudget[2];
    so.budget.maxDeltaE = launch_.proBudget[3];
    so.budget.edgePct = launch_.proBudget[4];
    // #265: the budget kept in settings.txt, except what the command line set for this run.
    pro::ProController::BudgetFromSettings(settings_, so.budget, launch_.proBudgetFromCli);
    so.timecode = launch_.proTimecode;
    so.startFirstInput = !hasMedia_ || isLogo_;  // a file / camera / URL from the command line wins
    so.perf = proPerf_;                          // the station skips the rig check / thumbnails when off
    if (const char* e = std::getenv("MEDIAPLAYER_TEST_VSHIFT")) so.testCfg.vShiftPx = (float)std::atof(e);
    if (const char* e = std::getenv("MEDIAPLAYER_TEST_EYE_DELAY")) so.testCfg.eyeDelay = std::atoi(e);
    if (const char* e = std::getenv("MEDIAPLAYER_TEST_GAIN_R")) so.testCfg.gainR = (float)std::atof(e);
    if (const char* e = std::getenv("MEDIAPLAYER_TEST_DEPTH")) so.testCfg.depthScale = (float)std::atof(e);
    // Audio settings go in BEFORE Station::Init: Init can start a DeckLink capture from the
    // launch args, and its audio sink takes mute, volume, meter and delay when it opens.
    pro_.GetStation().SetLiveAudioMuted(muted_);
    pro_.GetStation().SetLiveAudioVolume(volume_);
    pro_.GetStation().SetLiveAudioMeter(&audioMeter_);
    // A station keeps its sync offset in pro.env (MEDIAPLAYER_AUDIO_OFFSET_MS=<ms>).
    if (const char* e = std::getenv("MEDIAPLAYER_AUDIO_OFFSET_MS")) SetAvOffsetMs(std::atoi(e));
    audio_.SetMeter(&audioMeter_);  // file audio feeds the same meters (Pro only)
    pro_.GetStation().Init(std::move(sh), so);
    pro_.AttachSettings(&settings_, &settingsPanel_);
    LOG_INFO("Media Player Pro: ready (lut=%s cdl=%s)", launch_.lutPath.c_str(), launch_.cdlPath.c_str());
}

pro::Status App::ProStatus() const {
    pro::Status st;
    st.isLogo = isLogo_ || !hasMedia_;
    st.stereo = hasMedia_ && !isLogo_ && layout_ != StereoLayout::Mono && layout_ != StereoLayout::Dual;
    st.layoutName = MediaSource::LayoutName(layout_);
    st.width = mediaW_;
    st.height = mediaH_;
    st.panelFps = fps_;
    st.modeName = xr_.ActiveModeName() ? xr_.ActiveModeName() : "";
    st.live = isLive_;
    st.eyesSwapped = swapEyes_ != mediaEyeSwap_;
    st.hasPicture = hasMedia_ && !isLogo_ && (isLive_ || isStream_ || isVideo_ || st.stereo);  // a stereo still: #266
    st.layout = layout_;
    if (isLive_) {
        st.sourceKind = LiveIsCamera() ? "Camera" : live_->Kind();
        st.sourceLabel = live_->DeviceName();
        st.sourceFps = live_->GetStats().deliveredFps;
        st.frameAgeMs = (float)liveAgeMs_;
    } else if (isStream_) {
        st.sourceKind = "Stream";
        st.sourceLabel = stream::UrlHost(streamUrl_);
        st.sourceFps = video_.GetStreamStats().fpsIn;
    } else if (!currentMediaPath_.empty()) {
        st.sourceKind = isVideo_ ? "Video" : "Image";
        st.sourceLabel = std::filesystem::path(currentMediaPath_).filename().string();
    }
    return st;
}
#endif  // MEDIAPLAYER_PRO

} // namespace mp
