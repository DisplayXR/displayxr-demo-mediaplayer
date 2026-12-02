// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
//
// mediaplayer_vk_android entry point. Android leg of displayxr-demo-mediaplayer
// (stereo SBS image/video player): reuses the cube_handle/model_viewer
// OpenXR-Android harness (loader → instance → Vulkan device → stereo
// swapchains → session), but the renderer is a minimal SBS blit — each eye
// gets one UV half of the source via fullscreen.vert + sbs.frag. The runtime's
// vendor DP weaves the two views to the 3D panel. Vendor-neutral +
// out-of-process (ADR-025): no CNSDK, binds to the installed runtime via the
// Khronos loader broker.
//
// Media: SBS video (AMediaCodec → YUV → GPU BT.709 convert) with a touch
// transport bar, falling back to the bundled SBS test image (stb). Audio
// (AAudio) is Stage 3 — video paces to the wall clock for now.

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android_native_app_glue.h>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#define VK_USE_PLATFORM_ANDROID_KHR  // vulkan_android.h: AHardwareBuffer import (zero-copy video)
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_display_info.h>  // display rendering-mode enumerate/request
#include <dxr_view_config.h>             // displayxr-common: DxrSelectViewConfigType (#1486) + DxrAliasInactiveViews (ADR-041)
#include <openxr/XR_DXR_view_rig.h>      // minimal display rig (OOP valid-views contingency)
// XrCompositionLayerWindowSpaceDXR — the shared window-space layer struct is
// declared (ifndef-guarded) in the window-binding headers; the cocoa one is plain
// C with no platform deps, so it serves as the decl source on Android. Same
// approach as displayxr-demo-modelviewer's Android leg.
#include <openxr/XR_DXR_cocoa_window_binding.h>

// XR_DXR_android_surface_binding (runtime#1037, ADR-036 D2/D6). When the runtime
// advertises it we hand it THIS activity's own ANativeWindow at xrCreateSession
// and republish it across every surface destroy/recreate, so the runtime never
// spawns a SurfaceView of its own. That is what makes background -> resume
// survivable: the runtime-spawned SurfaceView republish path double-releases the
// published ANativeWindow and SIGSEGVs in android_globals_set_window
// (displayxr-runtime#1146) — which is why opening an asset "failed" here, the
// SAF picker being the only thing that backgrounds this activity (#50).
#if __has_include(<openxr/XR_DXR_android_surface_binding.h>)
#define MP_HAVE_ANDROID_SURFACE_BINDING 1
#include <openxr/XR_DXR_android_surface_binding.h>
#endif

#include <atomic>
#include <vector>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <jni.h>
#include <string>
#include <sys/system_properties.h>
#include <thread>
#include <unistd.h>

#include "sbs_renderer.h"
#include "rhi/StereoGridRenderer.h"
#include "video_decoder.h"
#include "audio_player.h"
#include "ColorPolicy.h"  // swapchain encoding policy, shared with the desktop leg (#78)
#include "ui/Icons.h"
#include "ui/ImGuiLayer.h"
#include "ui/TapHandler.h"
#include "ui/TransportUI.h"
#include "ui/UiScale.h"
#include "ui/ZoomGesture.h"
#include "imgui_internal.h"  // FindHoveredWindowEx: is a touch over the chrome
#include "xr/DisplayModeSwitch.h"
#include "mode_table.h"  // displayxr-common: v27 table-changed event + v28 worst case
#include "browser/AndroidMediaProvider.h"
#include "browser/MediaBrowser.h"
#include "browser/SlideGesture.h"
#include "neighbour_stills.h"
#include "stb_image.h"  // declarations only; impl is in stb_impl.cpp
#include "still_image.h"
#include "MediaSource.h"   // SHARED layered stereo-layout resolver (#45)
#include "StereoDetect.h"
#include "video_stereo_probe_android.h"
#include "lvf_probe_android.h"  // two-track ("LVF v2") container detection + convergence
#include "dxr_video_android.h"  // DisplayXR Camera clips: sbs-lr + per-frame convergence

#include <media/NdkImage.h>  // AImage_delete (deferred decoder-image retirement)
#include <mutex>
#include <strings.h>

#define LOG_TAG "mediaplayer_vk_android"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#ifdef XRT_DEBUG_ANDROID_VERBOSE
#define DXR_HW_DBG(...)      __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "HW_DBG_APP: " __VA_ARGS__)
#define DXR_HW_DBG_ONCE(...) do {                                                                  \
		static bool _logged = false;                                                                \
		if (!_logged) { __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "HW_DBG_APP[once]: " __VA_ARGS__); _logged = true; } \
	} while (0)
#else
#define DXR_HW_DBG(...)      ((void)0)
#define DXR_HW_DBG_ONCE(...) ((void)0)
#endif

namespace {

// Format seconds as "M:SS" (or "H:MM:SS" past an hour) into buf (>=12 bytes).
void
fmt_time(double seconds, char *buf)
{
	if (seconds < 0.0 || seconds > 360000.0) {
		std::strcpy(buf, "0:00");
		return;
	}
	int total = (int)(seconds + 0.5);
	int h = total / 3600, m = (total % 3600) / 60, s = total % 60;
	if (h > 0) {
		std::snprintf(buf, 12, "%d:%02d:%02d", h, m, s);
	} else {
		std::snprintf(buf, 12, "%d:%02d", m, s);
	}
}

const char *
xr_result_str(XrResult r)
{
	switch (r) {
	case XR_SUCCESS:                       return "XR_SUCCESS";
	case XR_ERROR_RUNTIME_FAILURE:         return "XR_ERROR_RUNTIME_FAILURE";
	case XR_ERROR_RUNTIME_UNAVAILABLE:     return "XR_ERROR_RUNTIME_UNAVAILABLE";
	case XR_ERROR_INSTANCE_LOST:           return "XR_ERROR_INSTANCE_LOST";
	case XR_ERROR_INITIALIZATION_FAILED:   return "XR_ERROR_INITIALIZATION_FAILED";
	case XR_ERROR_API_VERSION_UNSUPPORTED: return "XR_ERROR_API_VERSION_UNSUPPORTED";
	case XR_ERROR_EXTENSION_NOT_PRESENT:   return "XR_ERROR_EXTENSION_NOT_PRESENT";
	default:                               return nullptr;
	}
}

void
log_xr_result(const char *what, XrResult r)
{
	const char *name = xr_result_str(r);
	if (name != nullptr) {
		LOGI("%s -> %s", what, name);
	} else {
		LOGI("%s -> XrResult(%d)", what, (int)r);
	}
}

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system_id = XR_NULL_SYSTEM_ID;
XrVersion g_required_vk_version = XR_MAKE_VERSION(1, 1, 0);

VkInstance g_vk_instance = VK_NULL_HANDLE;
VkPhysicalDevice g_vk_phys_device = VK_NULL_HANDLE;
VkDevice g_vk_device = VK_NULL_HANDLE;
VkQueue g_vk_queue = VK_NULL_HANDLE;
uint32_t g_vk_queue_family = UINT32_MAX;

// ── Dear ImGui HUD ───────────────────────────────────────────────────────────
// The player's chrome is the SAME code the desktop runs (src/ui/TransportUI.cpp),
// rendered into its own swapchain and handed to the runtime as a window-space
// layer — the model modelviewer/avatar already ship on Android. Sized to the
// per-eye TILE and submitted at x=0,y=0,w=1,h=1: the runtime's placement
// fractions are of the tile and it ignores subImage.imageRect, so the desktop's
// fixed 1920x1080 + aspect-fit rect would put the transport bar a third of the
// way down the screen in portrait.
XrSwapchain g_hud_swapchain = XR_NULL_HANDLE;
std::vector<XrSwapchainImageVulkanKHR> g_hud_xr_images;
std::vector<VkImage> g_hud_vk_images;
uint32_t g_hud_w = 0, g_hud_h = 0;
VkFormat g_hud_format = VK_FORMAT_UNDEFINED;
int32_t g_density_dpi = 0;  // AConfiguration_getDensity, read in android_main
bool g_hud_ready = false;
mp::ImGuiLayer g_imgui;
// The media browser (#160). Defined after g_imgui: its thumbnails use ImGui's descriptors.
mp::browser::MediaBrowser g_browser;
std::atomic<bool> g_browser_ready{false};  // read by nativeBack on the UI thread
bool g_browsing = false;  // the browser is up; media loading clears it (leave_splash)
// Back in the player, the Load button, a tap on the splash: show_browser() next loop.
std::atomic<bool> g_browser_request{false};
// Back in the browser (#180): MediaBrowser::Back() next loop, if CanGoBack() said it had
// something to do (leave select mode, go up a folder). Else Back goes home.
std::atomic<bool> g_browser_back_request{false};
std::atomic<bool> g_browser_can_back{false};
// The status and nav bars (#180): Java shows them while this is true (the browser, or the
// player's chrome showing) and reports the pixels they cover, which the UI stays clear of.
std::atomic<bool> g_want_system_bars{false};
std::atomic<int> g_system_bar_top{0};
std::atomic<int> g_system_bar_bottom{0};
bool g_paused_for_background = false;  // APP_CMD_PAUSE paused the video; RESUME undoes it
mp::ui::TransportState g_ui_state;
mp::ui::TransportActions g_ui_actions;
// Set once if the runtime rejects the window-space layer. Suppresses the layer AND
// the per-frame acquire, and re-arms the legacy "tap anywhere opens the picker"
// gesture so the app stays usable with no chrome.
std::atomic<bool> g_ws_layer_unsupported{false};
// A tap that ImGui did not consume asks Java for the SAF picker. Poll-don't-push:
// the Kotlin side already polls per Choreographer frame for the window-layout
// request (runtime#507 — JNI callbacks into app classes are classloader-fragile).
std::atomic<bool> g_open_picker_request{false};
// A clean tap (down+up with no drag) that is still waiting to be adjudicated
// against ImGui's WantCaptureMouse on the render thread.
std::atomic<bool> g_pending_tap{false};
// Swiping to the next or previous file (#160). Touches come from the UI thread through
// this queue; the render thread owns the gesture and the neighbours' stills.
struct TouchEvent {
	int action;  // MotionEvent's: 0 down, 1 up, 2 move, the rest end the gesture
	float x, y;  // HUD pixels
	double t;    // seconds
	int pointers;  // fingers down
	float x1, y1;  // the second finger, when pointers >= 2 (the still's pinch, #180)
};
std::mutex g_touch_mx;
std::vector<TouchEvent> g_touches;
mp::browser::SlideGesture g_slide;
NeighbourStills g_stills;
// The file a finished slide asks for (+1 next, -1 previous), opened at the loop's top.
int g_slide_step = 0;
// The image on screen (when it is one), for NeighbourStills to keep when it is swiped away.
NeighbourStills::Adopted g_picture;
// Pinch and double-tap zoom on a still (#180); swiping is for fit zoom only.
mp::ui::ZoomGesture g_zoom;
// The file the slide asked for has arrived: once it is on screen the slide is over.
bool g_slide_arrived = false;
// Design units, through ui::Px(): 8 dp and 64 dp.
constexpr float kDragSlop = 12.0f;
constexpr float kSwipeMin = 96.0f;
constexpr uint32_t kStillMaxSide = 8192;

// Touch metric scale for the shared ImGui style. The ONE sanctioned divergence
// from the desktop: it scales padding/grab sizes only — colours, rounding and every
// icon are identical, so this is the same design at finger size, not a second one.
// Override on-device with `setprop debug.dxr.mp.ui_scale 1.8` (no rebuild).
constexpr float kTouchUiScale = 1.6f;

XrSession g_session = XR_NULL_HANDLE;
XrSessionState g_session_state = XR_SESSION_STATE_UNKNOWN;
bool g_session_running = false;
bool g_exit_requested = false;
XrSpace g_app_space = XR_NULL_HANDLE;

// ── Display rendering-mode + tiled-atlas multiview (XR_DXR_display_info) ─────
// The runtime advertises rendering modes (2D-mono, 3D-stereo) each with a tile
// layout (cols×rows) and per-view scale, plus the native panel pixels. Per
// ADR-026 / runtime#548 the app renders the active mode's views into TILES of a
// SINGLE worst-case atlas swapchain and submits N projection views that all
// reference it with per-tile imageRects. The atlas spans both orientations (the
// swapchain is never recreated on rotation); each frame renders a
// per-orientation sub-rect (current_display × view_scale) so portrait and
// landscape each render at their true per-eye tile. Mirrors
// cube_handle_vk_android.
PFN_xrEnumerateDisplayRenderingModesDXR g_pfnEnumModes = nullptr;
PFN_xrRequestDisplayRenderingModeDXR g_pfnReqMode = nullptr;

constexpr uint32_t kMaxViews = 8;

// The active 3D rendering mode's layout (the media player adopts whatever mode
// the runtime reports active; on Leia SR that's the 2×1 SBS 3D mode at
// 0.75×0.75). Defaults give a single 2-view SBS atlas if XR_DXR_display_info is
// absent.
uint32_t g_tile_columns = 2;
uint32_t g_tile_rows = 1;
uint32_t g_view_count = 2;
float g_view_scale_x = 0.5f;
float g_view_scale_y = 1.0f;
uint32_t g_max_view_count = 2;   // views the view configuration reports (max across modes)

// The view configuration this session runs under. PRIMARY_STEREO is the
// fallback initialiser only -- query_system_and_graphics_reqs() replaces it with
// DxrSelectViewConfigType()'s answer right after xrGetSystem, and every
// view-configuration-typed call below reads THIS variable.
//
// Why it matters here (runtime #1486/#1500): g_view_count comes from the active
// DXR rendering mode (adopt_mode), so on a 4-view panel it becomes 4. Under
// PRIMARY_STEREO the runtime reports exactly 2 views and rejects an xrEndFrame
// carrying 4 -- which used to surface as a SILENT permanent black panel, never
// an error.
XrViewConfigurationType g_view_config_type = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;

// One-shot: we had to submit fewer views than the active mode wants.
bool g_warned_view_clamp = false;
// display_info v28: the instance's rendering worst case (largest atlas any mode can
// ask for); create_swapchains sizes the atlas no smaller. Zero = an older runtime.
XrDisplayRenderingWorstCaseDXR g_render_worst_case = {};
uint32_t g_display_px_w = 0;     // native panel pixels (XR_DXR_display_info)
uint32_t g_display_px_h = 0;
bool g_has_display_info = false;
// XR_DXR_display_info extensionVersion (0 = not advertised). >= 25: every locate
// chains XrViewLocateFixedViewerDXR. This player shows image PAIRS (stereo / flat
// video, stereo photos) whose picture is the same wherever the viewer stands, and
// its SBS blit never reads pose/fov, so it asks the runtime for the nominal
// viewer's fixed views and for no viewer tracking at all (no camera tracker is
// started on its account on a display that does not track by itself).
uint32_t g_display_info_spec = 0;

// ── XR_DXR_view_rig contingency (runtime#540) ───────────────────────────────
// On the OOP runtime the plain xrLocateViews path can return no valid view
// poses (got_eyes=0 → viewStateFlags=0 → black panel); chaining a display rig
// is what makes the runtime return valid views. The stereo lives in the SBS
// image halves, NOT the geometry — the blit never reads pose/fov — so a
// minimal rig (identity pose, factors=1) is all that's ever needed here.
// Start on the plain locate path and auto-enable the rig if the locate stays
// invalid, so the device A/B needs no rebuild.
bool g_view_rig_enabled = false;  // extension negotiated on the instance
bool g_use_rig = false;           // chain XrDisplayRigDXR on xrLocateViews
int g_invalid_locate_count = 0;
constexpr int kInvalidLocateThreshold = 10;

// Single tiled-atlas swapchain shared by all views (sized worst-case across
// modes + orientations in create_swapchains).
struct AtlasSwapchain
{
	XrSwapchain swapchain{XR_NULL_HANDLE};
	uint32_t width{0};
	uint32_t height{0};
	XrSwapchainImageVulkanKHR images[8]{};
	uint32_t image_count{0};
};
AtlasSwapchain g_atlas;

VkFormat g_swapchain_format = VK_FORMAT_UNDEFINED;

// The SBS blit renderer: per eye, one UV half of the source (image RGBA or
// video YUV) plus the 2D transport overlay; the runtime's DP weaves the views.
SbsRenderer g_sbs;
bool g_sbs_ready = false;
// The browser's 3D grid (#180): replaces the atlas pass while the browser shows its tiles
// in stereo. Without it the "3D only" filter keeps the flat mode.
StereoGridRenderer g_grid;
bool g_grid_ready = false;
std::atomic<bool> g_scene_loaded{false};

// Media sources. The app starts on the DisplayXR idle screen (same lockup as
// Windows: displayxr/idle.png over dark grey) — nothing auto-plays. Media is
// opened via the SAF picker: tap the idle/image screen, or the transport bar's
// Load button in video mode. Picked files are sniffed by content: JPEG/PNG/GIF/BMP
// go through the SHARED desktop MpoLoader and LifLoader (stereo MPO or LIF →
// composed full-SBS, a LIF with baked reconvergence; plain image / mono LIF →
// flat 2D), everything else is AMediaCodec video.
VideoDecoder g_video;
// ── Right eye of a two-track stereo file ("LVF v2", #64) ────────────────────
// A second decoder on the SAME file, opened on the `abr` track and put in SLAVE
// mode: it never paces and never drops, it just answers "give me the frame at
// exactly this PTS". All timing stays with g_video, which is the only way the two
// eyes can be guaranteed to be the same instant -- two independently paced
// decoders drift a frame apart and that reads as shimmer, not as depth.
VideoDecoder g_video_right;

// Frames in flight for the render thread's Vulkan frame ring (dxr::VkFrameRing,
// runtime INV-4.10). Default kVideoRenderFramesInFlight (3): on Adreno a
// submit-then-wait frame never looks busy to the GPU governor, which parks the
// clock at ~1/3 (modelviewer #170: 13 -> 30 fps). `setprop
// debug.dxr.mp.frames_in_flight 1` restores the old fully-synchronous loop for an
// A/B on the SAME APK (read once per process). Clamped to the reader-pool headroom:
// each frame in flight can pin one retired decoder image outside the pool.
static uint32_t
frames_in_flight()
{
	static uint32_t n = 0;
	if (n == 0) {
		n = (uint32_t)kVideoRenderFramesInFlight;
		char v[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.dxr.mp.frames_in_flight", v) > 0 && v[0]) {
			const long p = std::strtol(v, nullptr, 10);
			if (p >= 1 && p <= kVideoRenderFramesInFlight) n = (uint32_t)p;
		}
		LOGI("render frames in flight: %u (debug.dxr.mp.frames_in_flight)", n);
	}
	return n;
}

// The renderer keeps frames in flight, so an image the decoder replaces may still
// be sampled by a queued frame. Hand it back to the reader only once the GPU is
// past every frame submitted so far (VideoDecoder::setImageRetirer).
static void
retire_decoder_image(AImage *img)
{
	g_sbs.deferDestroy([img]() { AImage_delete(img); });
}

// Drain the frames in flight and run their deferred releases -- including the
// retired decoder images -- BEFORE a decoder is stopped: stop() destroys the reader
// (a deferred AImage_delete after that is a use-after-free), and its drain-while-
// joining needs every image we hold back in the pool or the codec cannot exit.
static void
quiesce_render()
{
	g_sbs.waitAll();
}
// Set at open when the container really is two-track; cleared on every other open
// path, so nothing else can accidentally take the dual branch.
bool g_stereo_dual = false;
// Convergence curve read from the `mett` metadata track at open (may be empty),
// and whether the filename opted out (`_noreconv`).
std::vector<mp::LvfProbeAndroid::ConvSample> g_convergence;
bool g_apply_convergence = true;
// A DisplayXR Camera clip (`*_sbs.mp4`, dxr_video_android.h): full side-by-side, its
// suggested convergence applied as a per-eye shift of the packed picture (the renderer's
// SBS path), from the per-frame track when the extractor reaches it, else the clip's
// static value. Both are already the player's per-eye shift. Cleared on every open.
bool g_dxr_clip = false;
float g_dxr_static_shift = 0.0f;
mp::dxrfile::ConvergenceCurve g_dxr_curve;
// Master PTS seen on the previous rendered frame, for discontinuity detection in the
// render loop. Reset with the clip (a value left over from the last file would fire a
// spurious resync on the first frame of the next one). Render thread only.
int64_t g_dual_prev_pts = -1;
// Pairing health that only the render loop can count, cumulative for the clip.
//   miss   — the master advanced but the right eye had no twin this tick, so the
//            previously-bound PAIR was held for another frame. A few at warm-up and
//            after each seek are expected; a steadily climbing count means the slave
//            is not keeping up and the two eyes are being shown a frame apart in time.
//   resync — discontinuity re-seeks of the slave (one per loop wrap, one per jump).
// The matched/discard halves come from the decoder itself (pairedFrames/unpairedFrames).
uint32_t g_dual_miss = 0;
uint32_t g_dual_resync = 0;
// The LEFT eye's buffer as of the master's most recent advance, so a tick on which the
// master did NOT advance can still bind a newly-arrived right eye against it.
//
// Lifetime: the master's decoder holds this buffer's AImage until it promotes the next
// frame, and the renderer holds its own AHardwareBuffer_acquire on the import. On a
// tick where the master returned nullptr it did not promote, so this pointer is still
// the frame on screen. It is only ever read on such a tick, and replaced on every tick
// where the master did advance -- so it can never outlive the image backing it.
AHardwareBuffer *g_left_ahb = nullptr;
int g_left_w = 0, g_left_h = 0;
// AMediaCodec audio → AAudio; its playback position is the A/V master clock the
// video decoder paces to (wired via g_video.setMasterClock before each open).
AudioPlayer g_audio;
bool g_is_video = false;
// True from "Load tapped" (picker launching) until the pick fd arrives or the
// picker is cancelled. While pending we keep rendering the clear color instead
// of the previous asset — otherwise the old video flashes for the few frames
// between activity resume and the fd landing.
std::atomic<bool> g_pick_pending{false};
bool g_image_mono = false;  // current image is 2D → both eyes sample the full image
// Per-eye DISPLAY aspect of the current media (w/h). Drives the center-crop
// (cover) fit so content fills the view without stretching — its shorter side
// is matched to the view's shorter side and the longer axis is cropped, the
// same min-to-min rule as the desktop's MatchMinRect/PerEyeAspect. Half-SBS
// video: full-frame aspect (each eye stretched 2×). Full-SBS image: (w/2)/h.
// Mono: w/h.
std::atomic<float> g_content_aspect{1.6f};
// Atlas letterbox/clear color: black for video + images (standard letterbox),
// the idle grey for the splash (so its min-to-min letterbox is one seamless
// grey field). android_main thread only.
float g_clear_rgb[3] = {0.0f, 0.0f, 0.0f};
const char *const kIdleArt = "idle.png";  // bundled asset (repo displayxr/)
// Desktop App.cpp's idle backdrop grey (kIdleBg*).
constexpr uint8_t kIdleBg[3] = {31, 31, 33};  // 0.12,0.12,0.13 * 255

// A file the user picked via SAF: fd + byte range, published from the JNI
// thread and serviced (decoder reopen) on the android_main thread.
std::atomic<int> g_pick_fd{-1};
std::mutex g_pick_name_mx;
std::string g_pick_name;  // display name of the picked document (filename layer)
// The system font scale (Configuration.fontScale) as Java last reported it (#180).
std::atomic<float> g_font_scale{1.0f};
// The browser's file could not be opened at all: g_pick_name names it (#180).
std::atomic<bool> g_open_failed{false};
// True while the idle splash (the DisplayXR logo) is the scene. It is uploaded like
// any image, so g_scene_loaded alone cannot tell "nothing loaded" from "an image is
// loaded" — and that is the one distinction tap-to-open and the HUD both need.
std::atomic<bool> g_showing_splash{false};

// ── Rendering-mode table + the idle-screen mode borrow (#64, Android leg) ──
// The idle splash is a flat lockup; on a 3D panel the lens stays on over it and
// the mark reads soft. Mirror the desktop: while the splash is up, borrow a mode
// that is mono AND drives the hardware to 2D, and hand the previous mode back on
// the first user media load -- but only if the borrowed mode is still the active
// one (the user may have changed it meanwhile). Requests are deferred until the
// session is running: one issued during init is dropped by the runtime.
XrDisplayRenderingModeInfoDXR g_modes[kMaxViews] = {};
uint32_t g_mode_count = 0;
int32_t g_active_mode = -1;             // modeIndex of the mode the runtime reports active
// What the idle screen and the browser borrowed, and what to hand back: flat, or the 3D
// mode under the browser's "3D only" filter (the 3D grid, #180).
mp::browser::ModeBorrow g_mode_borrow;
int32_t g_pending_mode_request = -1;    // issued from the frame loop once running
mp::DisplayModeSwitch g_mode_switch;    // the player's 2D/3D switch (#180); its Flat() is the borrow's
// The switch follows the file (#252, desktop parity): a 3D file opens in the stereo mode, a
// 2D one in the flat mode. A user flip of a 3D file to 2D sticks while the list is walked
// (swipe next/prev), so the next 3D files open in 2D too; a fresh open (a grid pick, the SAF
// picker) clears it and the switch follows the file again. android_main thread only.
bool g_stick_2d = false;
// apply_layout() arms it, leave_splash() spends it: the load's content mode is asked for once,
// after the borrow's hand-back, so the content's mode wins over what the borrow returns.
bool g_content_mode_due = false;
int32_t g_handed_back = -1;  // the mode leave_splash() last handed back, until the content's is asked

static void
adopt_mode(const XrDisplayRenderingModeInfoDXR &m)
{
	g_active_mode = (int32_t)m.modeIndex;
	g_mode_switch.SetActive(m.modeIndex);
	g_view_count = m.viewCount ? m.viewCount : 1;
	g_tile_columns = m.tileColumns ? m.tileColumns : 1;
	g_tile_rows = m.tileRows ? m.tileRows : 1;
	g_view_scale_x = m.viewScaleX > 0.0f ? m.viewScaleX : 1.0f;
	g_view_scale_y = m.viewScaleY > 0.0f ? m.viewScaleY : 1.0f;
}

static void
request_flat_mode_for_splash()
{
	const int32_t flat = g_mode_switch.Flat();
	const int32_t want = g_mode_borrow.Borrow(flat, g_active_mode);
	if (want < 0) return;
	g_pending_mode_request = want;
	LOGI("splash: borrowing flat mode %d (was %d)", flat, g_active_mode);
}

// While the browser shows: the flat mode, or the 3D mode under its "3D only" filter (the
// 3D grid, #180). Never from what the grid happens to show, so a scroll cannot flip modes.
static void
request_browser_mode()
{
	const bool only3D = g_browser.WantsStereo() && g_grid_ready;
	const int32_t mode = mp::browser::BrowserMode(only3D, g_mode_switch.Flat(), g_mode_switch.Stereo());
	const int32_t want = g_mode_borrow.Borrow(mode, g_active_mode);
	if (want < 0) return;
	g_pending_mode_request = want;
	LOGI("browser: borrowing %s mode %d (active %d)", only3D ? "3D" : "flat", want, g_active_mode);
}

// The 3D mode's horizontal view scale (the useful size of an eye is a tile times it), from
// the runtime's mode table: the 3D grid makes its pairs that size even before the switch.
static float
stereo_view_scale()
{
	const int32_t stereo = g_mode_switch.Stereo();
	for (uint32_t i = 0; i < g_mode_count; ++i)
		if ((int32_t)g_modes[i].modeIndex == stereo && g_modes[i].viewScaleX > 0.0f) return g_modes[i].viewScaleX;
	return 1.0f;
}

// The 3D grid draws this frame: the "3D only" filter, and the panel already in 3D.
static bool
grid_stereo()
{
	return g_grid_ready && g_browser.WantsStereo() && g_mode_switch.Is3D() && g_view_count >= 2;
}

// The mode a loaded file opens in (#252): a 2D file in the flat mode (Android has no 2D->3D
// conversion, XR_DXR_lift is unsupported in-process, so there is nothing else for it); a 3D
// file in the stereo mode, or flat while a walk keeps the user's flip to 2D. -1 when the
// mode table has no such mode (yet).
static int32_t
content_mode()
{
	const int32_t flat = g_mode_switch.Flat();
	if (g_image_mono) return flat;
	if (g_stick_2d && flat >= 0) return flat;
	return g_mode_switch.Stereo();
}

// A file opened fresh (a grid pick, the SAF picker), not walked to: the switch follows the
// file again (#252).
static void
open_fresh(const char *why)
{
	if (g_stick_2d) LOGI("content: fresh open (%s), the switch follows the file again", why);
	g_stick_2d = false;
}

// Every user-media load goes through here: clears the splash flag and hands the
// borrowed mode back if it is still the one in force.
static void
leave_splash()
{
	g_showing_splash.store(false, std::memory_order_relaxed);
	g_browsing = false;
	const int32_t back = g_mode_borrow.Return(g_active_mode);
	if (back >= 0) {
		g_pending_mode_request = back;
		g_handed_back = back;
		LOGI("splash: handing mode %d back", back);
	}
	// The loaded file's own mode (#252), once per load and after the hand-back, so it wins.
	// Video calls this every bound frame; g_content_mode_due keeps it to one request.
	if (!g_content_mode_due) return;
	const int32_t want = content_mode();
	if (want < 0) return;  // the mode table is not known yet: ask on a later call
	g_content_mode_due = false;
	// Ask unless it is already in force. A hand-back in flight (this call's, or the video
	// path's earlier one, made before its layout was known) may still move the panel off it.
	if (want != g_active_mode || g_handed_back >= 0) {
		g_pending_mode_request = want;
		LOGI("content: %s file -> mode %d%s", g_image_mono ? "2D" : "3D", want,
		     !g_image_mono && g_stick_2d ? " (kept in 2D while walking)" : "");
	}
	g_handed_back = -1;
}

// ── Stereo layout (desktop parity, #45) ─────────────────────────────────────
// The renderer has two knobs a layout maps onto: `mono` (both eyes sample the
// whole source) and the per-eye display aspect. Full SBS packs two full-width
// eyes, so each eye's aspect is (w/2)/h; half SBS squeezes them, so each eye is
// stretched back and its aspect is the whole frame's w/h. Before this the video
// path assumed half SBS unconditionally and images only knew LIF/MPO-vs-flat.
mp::StereoLayout g_layout = mp::StereoLayout::SbsHalf;

static void
apply_layout(mp::StereoLayout layout, int w, int h)
{
	g_layout = layout;
	g_image_mono = layout == mp::StereoLayout::Mono;
	g_content_mode_due = true;  // leave_splash() asks for this file's mode (#252)
	if (w > 0 && h > 0) {
		// Per-eye display aspect. Full SBS is the only layout that packs two eyes
		// across ONE frame's width, so it is the only one that halves. Dual carries a
		// full view per TRACK, so w/h already IS one eye -- same arithmetic as mono,
		// for the opposite reason.
		const float a = layout == mp::StereoLayout::SbsFull ? ((float)w * 0.5f) / (float)h
		                                                     : (float)w / (float)h;
		g_content_aspect.store(a, std::memory_order_relaxed);
	}
}

// Tear down the right-eye decoder and forget the dual state. Safe to call when
// nothing dual is open. android_main thread only (it joins the decode thread).
static void
stop_dual()
{
	quiesce_render();  // the right eye's retired images go back before its reader dies
	if (g_stereo_dual) {
		// Final tally while the numbers still belong to THIS clip: the decoder's
		// counters are zeroed by the next start(), and g_dual_* just below.
		LOGI("[LVF] final pairing: matched=%u miss=%u (held/pending) discard=%u "
		     "(old=%u fut=%u) resync=%u lead=%lldus",
		     g_video_right.pairedFrames(), g_dual_miss, g_video_right.unpairedFrames(),
		     g_video_right.unpairedOld(), g_video_right.unpairedFuture(), g_dual_resync,
		     (long long)g_video_right.slaveLeadUs());
	}
	g_video_right.stop();
	g_stereo_dual = false;
	g_dual_miss = 0;
	g_dual_resync = 0;
	g_convergence.clear();
	g_apply_convergence = true;
	g_dual_prev_pts = -1;
	g_left_ahb = nullptr;
	g_left_w = g_left_h = 0;
}

// ── The container layer of stereo-layout resolution (#64) ───────────────────
// Runs BEFORE everything in resolve_video_layout(). When the file carries one full
// view per track there is nothing left to detect: the CPU cross-correlation probe
// (~100-300 ms at open) is skipped entirely, and so is the filename/aspect guessing
// -- a two-track file that happens to be named `*_2x1` must not be sliced in half.
//
// The three outcomes are distinct because the CALLER's next step differs, and
// collapsing them is how you get a double-open or a two-track file sliced in half:
//   NotLvf   — nothing was opened; open the video the ordinary way and run the
//              filename/content/aspect layers as before.
//   Dual     — both decoders are open; layout is Dual, do NOT reopen or re-resolve.
//   FlatLeft — a two-track file whose RIGHT eye would not open. The left decoder is
//              open on the `abl` track, so the honest layout is Mono (the whole left
//              view to both eyes). Do NOT reopen, and above all do not fall through
//              to the SBS heuristic, which would show each eye half a left view.
enum class LvfOpen { NotLvf, Dual, FlatLeft };
// Result of the bring-up auto-open branch. File-scope only because an `else if`
// condition has nowhere to declare it; android_main thread, written once.
LvfOpen g_lvf_dbg = LvfOpen::NotLvf;

// `name` is the SAF display name or the path; it only decides `_noreconv`.
static LvfOpen
open_dual_if_lvf(const std::string &name, int fd, int64_t off, int64_t len, const char *path)
{
	const mp::LvfProbeAndroid::Result r =
	    path ? mp::LvfProbeAndroid::RunPath(path) : mp::LvfProbeAndroid::RunFd(fd, off, len);
	if (!r.ok) {
		if (r.convTrack >= 0 || r.unnamedTracks > 0) {
			LOGI("[LVF] not a two-track file (video tracks=%d cover=%d convTrack=%d unnamed=%d)",
			     r.videoTracks, r.coverTracks, r.convTrack, r.unnamedTracks);
		}
		return LvfOpen::NotLvf;
	}
	if (r.convTrack < 0 && r.unnamedTracks > 0) {
		LOGE("[LVF] this device's extractor did not name %d track(s) — if one of them is "
		     "the `mett` convergence track we cannot read it; falling back to convergence 0",
		     r.unnamedTracks);
	}

	// EACH decoder needs its OWN fd. AMediaExtractor dups internally and reads with
	// absolute offsets, so sharing the open file description is safe -- but a
	// VideoDecoder CLOSES the fd it was handed in stop(), so handing the same one to
	// both would close it twice. dup()ing for both eyes also leaves the CALLER's fd
	// untouched, which is what lets a failure here fall back to the ordinary open
	// instead of stranding a consumed descriptor. (The path form opens its own.)
	const int lfd = path ? -1 : dup(fd);
	if (!path && lfd < 0) {
		LOGE("[LVF] dup() for the left eye failed");
		return LvfOpen::NotLvf;
	}
	// Dual pairs the eyes on the PTS carried by each buffer, so the legacy
	// sleep-in-the-decode-thread pacing kill switch cannot apply here.
	g_video.requireDisplayLockedPacing();
	const bool masterOk = path ? g_video.openPath(path, r.leftTrack)
	                           : g_video.openFd(lfd, off, len, r.leftTrack);
	if (!masterOk) {
		LOGE("[LVF] left-eye decoder failed to open track %d", r.leftTrack);
		g_video.stop();  // release whatever the partial open left behind (incl. lfd)
		return LvfOpen::NotLvf;  // nothing is open; let the caller try the ordinary path
	}
	g_video_right.setSlave(true);
	// Station-keeping reference. Without it the slave free-runs and laps the master;
	// see setPacingMaster(). Must be set BEFORE open (start() reads it).
	g_video_right.setPacingMaster(&g_video);
	bool slaveOk = false;
	if (path) {
		slaveOk = g_video_right.openPath(path, r.rightTrack);
	} else {
		const int rfd = dup(fd);
		slaveOk = rfd >= 0 && g_video_right.openFd(rfd, off, len, r.rightTrack);
		if (rfd >= 0 && !slaveOk) close(rfd);
	}
	if (!slaveOk) {
		// The left eye is open and correct; showing it in both eyes is flat but not
		// broken, and it is a far better failure than a black screen.
		LOGE("[LVF] right-eye decoder failed to open track %d — playing FLAT (left eye only)",
		     r.rightTrack);
		g_video_right.stop();
		return LvfOpen::FlatLeft;
	}

	g_convergence.clear();
	g_apply_convergence = mp::LvfProbeAndroid::ApplyConvergenceForName(name);
	if (g_apply_convergence) g_convergence = r.convergence;
	g_stereo_dual = true;

	const float first = r.convergence.empty() ? 0.0f : r.convergence.front().value;
	const float last = r.convergence.empty() ? 0.0f : r.convergence.back().value;
	LOGI("[LVF] DUAL stereo: tracks L=%d R=%d (%s) %dx%d fps=%.2f dur=%.2fs | "
	     "convergence: track=%d mime='%s' samples=%zu first=%.4f last=%.4f apply=%d",
	     r.leftTrack, r.rightTrack, r.how, r.width, r.height, (double)r.fps,
	     r.durationUs / 1e6, r.convTrack, r.convMime.c_str(), r.convergence.size(), (double)first,
	     (double)last, (int)g_apply_convergence);
	// The edit-list observable. Convergence is interpolated in the extractor's OWN
	// reported timeline (no elst arithmetic anywhere in this reader), so these two
	// numbers say whether that was sufficient: a v1 file's video traks carry an
	// initial EMPTY edit of ~167.8 ms that its convergence trak does not, and only
	// the device's MPEG4Extractor knows whether it applied it. Equal-ish origins =
	// aligned; video ~167800 with convergence 0 = the two curves are offset by five
	// frames and the first ~0.17 s of convergence is being clamped rather than read.
	LOGI("[LVF] timeline origins: first video sample=%lld us, first convergence sample=%lld us "
	     "(difference %lld us) — if these disagree, convergence is offset by that much",
	     (long long)r.firstVideoPtsUs, (long long)r.firstConvPtsUs,
	     (long long)(r.firstVideoPtsUs >= 0 && r.firstConvPtsUs >= 0
	                     ? r.firstVideoPtsUs - r.firstConvPtsUs
	                     : 0));
	return LvfOpen::Dual;
}

// The layered resolution for a VIDEO: filename > (no container tags via NDK)
// > content vote from a CPU probe of the first frames > aspect. `name` is the
// path or the picker's display name; the probe runs only when the name did not
// already decide (same gate as the desktop: it costs ~100-300 ms at open).
static mp::MediaInfo
resolve_video_layout(const std::string &name, int w, int h, int fd, int64_t off, int64_t len,
                     const char *path)
{
	mp::StereoLayout fromName;
	const mp::StereoDetectResult *content = nullptr;
	mp::StereoDetectResult probe{};
	if (!mp::MediaSource::LayoutFromFilename(name, fromName)) {
		const mp::VideoStereoProbeAndroid::Result pr =
		    path ? mp::VideoStereoProbeAndroid::RunPath(path)
		         : mp::VideoStereoProbeAndroid::RunFd(fd, off, len);
		if (pr.ok && pr.content.decided) {
			probe = pr.content;
			content = &probe;
		}
	}
	return mp::MediaSource::Resolve(name, mp::MediaKind::Video, w, h, nullptr, nullptr, content);
}
std::atomic<long long> g_pick_off{0};
std::atomic<long long> g_pick_len{0};

#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
// ── App-owned Surface (XR_DXR_android_surface_binding) ────────────────────
// Enabled when the runtime advertises the extension AND the kill-switch is not
// set: `adb shell setprop debug.dxr.mp.surface_binding 0` restores the legacy
// runtime-spawned-SurfaceView path without a rebuild (read once, latched).
bool g_has_surface_binding = false;
PFN_xrSetAndroidSurfaceDXR g_pfnSetAndroidSurface = nullptr;
PFN_xrSetAndroidWindowGeometryDXR g_pfnSetAndroidWindowGeometry = nullptr;
// The window this app currently owns: published by the android_main thread on
// APP_CMD_INIT_WINDOW / APP_CMD_TERM_WINDOW, read by create_session.
std::atomic<ANativeWindow *> g_app_window{nullptr};

// Live window geometry, sampled on the UI thread by MainActivity's Choreographer
// callback (Android reports a pure window MOVE to nobody else) and consumed once
// per frame by the render loop. One seq-guarded snapshot so the reader never
// mixes halves of two samples.
struct WindowRectSample
{
	int32_t x = 0, y = 0;
	int32_t w = 0, h = 0;
	int32_t panel_w = 0, panel_h = 0;
	int32_t display_id = 0;
};
std::atomic<uint64_t> g_win_rect_seq{0};  // bumped by the UI thread on any change
WindowRectSample g_win_rect;              // guarded by the seq above (single writer)

/*
 * #1396 mini-window layout hint (XR_DXR_android_surface_binding spec v2).
 *
 * An OEM "window reply" container hands the task a FULL-SIZE logical window and
 * scales the whole thing with a SurfaceFlinger leash, so a woven buffer gets
 * resampled and the interlace dies — the runtime notices and honestly degrades
 * to 2D. Escaping it needs the composed transform to be identity, i.e. a buffer
 * of round(logical * scale) AND a layout whose product lands on a whole pixel.
 * The runtime measures the scale and does the exact-integer search (it shares
 * that code with its own hosted SurfaceView); we own the window, so we apply it:
 * shrink the window to layoutSize, fix the buffer to bufferSize, and publish the
 * PHYSICAL rect from then on.
 *
 * Written by the android_main thread (poll_xr_events), read by the UI thread
 * (nativeGetWindowLayoutRequest) — hence the atomics. The UI thread POLLS rather
 * than being called back: it already runs a Choreographer callback per frame,
 * and JNI callbacks into an app class have been unreliable across classloaders
 * (runtime#507).
 */
std::atomic<bool> g_hint_active{false};
std::atomic<int32_t> g_hint_layout_w{0};
std::atomic<int32_t> g_hint_layout_h{0};
std::atomic<int32_t> g_hint_buf_w{0};
std::atomic<int32_t> g_hint_buf_h{0};

/*
 * What we have actually asked THIS window for. Only the android_main thread
 * touches these — poll_xr_events and push_window_geometry both run on it.
 *
 * TRAP, measured on the NP02J: ANativeWindow_getWidth/Height do NOT report the
 * override. After a successful setBuffersGeometry(723,1129) they still answer
 * the WINDOW size (1079x1685), even though the runtime's VkSurfaceKHR does come
 * back at 723x1129. Deriving "has it taken?" from them therefore never
 * converges: the app re-issues setBuffersGeometry every frame, every call
 * re-creates the compositor's swapchain target, and the weave never gets a
 * frame out (0 weave frames under a storm of "HW_XFORM: surface extent ...
 * recreating target"). So remember the REQUEST instead and re-issue it only
 * when the size or the window changes — a surface recreate hands us a NEW
 * ANativeWindow, so the pointer compare is exactly the "the override was
 * dropped" test.
 */
ANativeWindow *g_hint_applied_win = nullptr;
int32_t g_hint_applied_w = 0;
int32_t g_hint_applied_h = 0;
//! Consecutive setBuffersGeometry failures. A failure cannot be memoised, so
//! without a bound the retry (and its log line) would run every frame.
int32_t g_hint_apply_fails = 0;
constexpr int32_t kHintApplyMaxFails = 30;

//! Forget the override (the hint cleared, or the surface went away).
void
forget_hint_buffer_geometry()
{
	g_hint_applied_win = nullptr;
	g_hint_applied_w = 0;
	g_hint_applied_h = 0;
	g_hint_apply_fails = 0;
}

// Re-assert the fixed buffer size on our own window. Idempotent and cheap, and
// it must be re-applied after any surface recreate (a window resize destroys and
// rebuilds the Surface, which drops the override).
void
apply_hint_buffer_geometry()
{
	if (!g_hint_active.load(std::memory_order_acquire)) {
		return;
	}
	ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
	const int32_t bw = g_hint_buf_w.load(std::memory_order_relaxed);
	const int32_t bh = g_hint_buf_h.load(std::memory_order_relaxed);
	if (win == nullptr || bw <= 0 || bh <= 0) {
		return;
	}
	if (win == g_hint_applied_win && bw == g_hint_applied_w && bh == g_hint_applied_h) {
		return;
	}
	// format 0 = keep whatever the window already has.
	const int32_t rc = ANativeWindow_setBuffersGeometry(win, bw, bh, 0);
	if (rc == 0) {
		g_hint_applied_win = win;
		g_hint_applied_w = bw;
		g_hint_applied_h = bh;
		g_hint_apply_fails = 0;
		// One line per transition; the memo above is what keeps that true.
		LOGI("miniWindow1to1: ANativeWindow_setBuffersGeometry(%d,%d) on %p -> 0", bw, bh, (void *)win);
		return;
	}
	/*
	 * A failure memoises nothing, so it would otherwise be retried — and logged —
	 * on every frame. Say it once, bound the retries, and if it never takes, drop
	 * the hint: the runtime's 2D fallback is the honest place to end up, and it
	 * is what an app that never implemented spec v2 gets anyway.
	 */
	if (g_hint_apply_fails == 0) {
		LOGW("miniWindow1to1: ANativeWindow_setBuffersGeometry(%d,%d) on %p failed (%d) — retrying", bw, bh,
		     (void *)win, (int)rc);
	}
	if (++g_hint_apply_fails >= kHintApplyMaxFails) {
		LOGW("miniWindow1to1: giving up after %d failed setBuffersGeometry attempts — dropping the hint, "
		     "the runtime keeps its 2D fallback",
		     (int)kHintApplyMaxFails);
		g_hint_active.store(false, std::memory_order_release);
		forget_hint_buffer_geometry();
	}
}
#endif

std::atomic<int> g_display_rotation{0};
// True held orientation, from the Android window dims (not the device-dependent
// rotation parity). Drives the per-eye tile dims in active_tile_dims.
std::atomic<bool> g_portrait{false};
std::atomic<bool> g_runtime_unavailable{false};

// Whether the chrome shows (#180). Render thread.
mp::ui::TapHandler g_taps;

int64_t
now_ns()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}
uint64_t g_frame_count = 0;

// ─── Per-frame CPU phase profiler (perf analysis / tuning) ────────────────
// Wall-clock times each render_frame() phase via now_ns(). Since the frame ring
// (INV-4.10) drawAtlas() only RECORDS and the frame's one submit never waits, so
// 'draw' is CPU recording + submit, NOT the GPU blit: GPU time now shows up as
// backpressure in the next ring slot's fence wait (inside 'draw') or in 'end'.
// Run with debug.dxr.mp.frames_in_flight=1 to get the old synchronous breakdown. Phases the runtime owns: 'wait' is the xrWaitFrame pacing
// block (large here = display-rate-bound, not work-bound); 'end' is xrEndFrame
// (can block on the runtime weave). Averaged + logged every 120 frames beside
// the fps line. Phases inside the render block (locate/acquire/draw) only run
// on frames that actually render; on idle/no-view frames their time is not
// attributed anywhere (so the phase sum can be < frame time when idle) rather
// than over-counted onto 'end'. Build with -DMP_PROFILE=0 to compile out.
#ifndef MP_PROFILE
#define MP_PROFILE 1
#endif
#if MP_PROFILE
enum ProfPhase {
	PROF_WAIT,    // xrWaitFrame (frame pacing)
	PROF_BEGIN,   // xrBeginFrame
	PROF_UPLOAD,  // acquireLatest + uploadYUV (decode-frame fetch + GPU YUV upload)
	PROF_LOCATE,  // xrLocateViews
	PROF_ACQUIRE, // xrAcquire + xrWaitSwapchainImage
	PROF_DRAW,    // drawAtlas + HUD record + the frame's ONE submit + releases
	PROF_END,     // xrEndFrame (submit to runtime / weave)
	PROF_COUNT
};
static const char *const kProfNames[PROF_COUNT] = {"wait",   "begin", "upload", "locate",
                                                   "acquire", "draw",  "end"};
static double g_prof_acc[PROF_COUNT] = {0};
static int64_t g_prof_t0 = 0;
#define PROF_RESET() (g_prof_t0 = now_ns())
#define PROF_MARK(phase)                                                                           \
	do {                                                                                       \
		int64_t _t = now_ns();                                                             \
		g_prof_acc[(phase)] += (double)(_t - g_prof_t0) / 1.0e6;                            \
		g_prof_t0 = _t;                                                                     \
	} while (0)
static void
prof_log(uint64_t frame, double frame_ms)
{
	char buf[256];
	int n = 0;
	double sum = 0.0;
	for (int i = 0; i < PROF_COUNT; ++i) {
		double avg = g_prof_acc[i] / 120.0;
		sum += avg;
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, " %s=%.2f", kProfNames[i], avg);
		g_prof_acc[i] = 0.0;
	}
	LOGI("PROF frame %llu  %.1f ms/frame:%s  (phases=%.2f)", (unsigned long long)frame,
	     frame_ms, buf, sum);
}
#else
#define PROF_RESET() ((void)0)
#define PROF_MARK(phase) ((void)0)
#endif

// ─── Cadence probe (#54) ───────────────────────────────────────────────────
// Distribution of DISPLAY PERIODS between successive NEW video frames -- the
// one number that says whether video pacing is healthy, independent of the
// render loop's own fps (which stays a flat 60 even while the picture judders).
// On a 60 Hz panel 30 fps content must be a flat gap of 2, and 24 fps content a
// clean alternation of 3 and 2. Any spread into 1/4/5+ IS the judder. Logged
// beside PROF, once per 120 frames.
namespace {
struct CadenceProbe {
	uint32_t hist[6] = {};  // index = gap in display periods; [5] = 5 or more
	uint32_t frames = 0;
	uint32_t newFrames = 0;
	XrTime lastNew = 0;

	void tick(bool isNewFrame, const XrFrameState &fs)
	{
		frames++;
		if (!isNewFrame) return;
		newFrames++;
		if (lastNew != 0 && fs.predictedDisplayPeriod > 0) {
			const int64_t d = (int64_t)fs.predictedDisplayTime - (int64_t)lastNew;
			int64_t g = (d + fs.predictedDisplayPeriod / 2) / fs.predictedDisplayPeriod;
			if (g < 1) g = 1;
			if (g > 5) g = 5;
			hist[g]++;
		}
		lastNew = fs.predictedDisplayTime;
	}

	// `extra` is appended verbatim (empty for a single-track clip). It carries the
	// dual-track pairing health, which belongs on THIS line rather than a separate one:
	// a right-eye miss and a cadence gap are the same event seen from two ends, and
	// reading them apart is how you mistake one for the other.
	void log_and_reset(uint32_t droppedDelta, const char *extra)
	{
		LOGI("CADENCE %u frames: new=%u  gaps 1=%u 2=%u 3=%u 4=%u 5+=%u  late-drops=%u%s",
		     frames, newFrames, hist[1], hist[2], hist[3], hist[4], hist[5],
		     droppedDelta, extra);
		frames = 0;
		newFrames = 0;
		for (uint32_t &h : hist) h = 0;
	}
};
CadenceProbe g_cadence;
}  // namespace

// ─── OpenXR-Android bring-up (reused verbatim from cube_handle_vk_android) ─
bool
initialize_loader(struct android_app *app)
{
	PFN_xrInitializeLoaderKHR xrInitializeLoaderKHR = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    XR_NULL_HANDLE, "xrInitializeLoaderKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xrInitializeLoaderKHR));
	if (res != XR_SUCCESS || xrInitializeLoaderKHR == nullptr) {
		LOGE("xrGetInstanceProcAddr(xrInitializeLoaderKHR) failed (%d)", (int)res);
		return false;
	}
	XrLoaderInitInfoAndroidKHR loader_init = {};
	loader_init.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
	loader_init.applicationVM = app->activity->vm;
	loader_init.applicationContext = app->activity->clazz;
	res = xrInitializeLoaderKHR(
	    reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&loader_init));
	log_xr_result("xrInitializeLoaderKHR", res);
	return res == XR_SUCCESS;
}

bool
create_instance(struct android_app *app)
{
	g_runtime_unavailable.store(false, std::memory_order_relaxed);
	g_view_rig_enabled = false;  // re-evaluated below (rebuilds reuse these globals)
	g_display_info_spec = 0;     // likewise
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
	// A rebuild (xrDestroyInstance → xrCreateInstance) invalidates these; they are
	// re-resolved in create_session. g_app_window is NOT cleared — the window is
	// ours and survives the XR teardown.
	g_has_surface_binding = false;
	g_pfnSetAndroidSurface = nullptr;
	g_pfnSetAndroidWindowGeometry = nullptr;
#endif
	g_has_display_info = true;   // XR_DXR_display_info is always enabled (below)
	const char *extensions[5] = {
	    XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
	    XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME,
	    XR_DXR_DISPLAY_INFO_EXTENSION_NAME,  // display info + rendering-mode atlas layout
	};
	uint32_t extension_count = 3;

	// Enable XR_DXR_view_rig when the runtime advertises it (see the rig
	// globals above) — enabling is harmless; chaining stays off until needed.
	// XR_DXR_android_surface_binding likewise: enabled when advertised, so this
	// app owns the Surface the runtime weaves into (#50).
	bool surface_binding_advertised = false;
	uint32_t n = 0;
	if (xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr) == XR_SUCCESS && n > 0) {
		std::vector<XrExtensionProperties> props(n);
		for (auto &p : props) {
			p.type = XR_TYPE_EXTENSION_PROPERTIES;
			p.next = nullptr;
		}
		if (xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data()) == XR_SUCCESS) {
			for (uint32_t i = 0; i < n; ++i) {
				if (std::strcmp(props[i].extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) {
					g_display_info_spec = props[i].extensionVersion;
				}
				if (std::strcmp(props[i].extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
					extensions[extension_count++] = XR_DXR_VIEW_RIG_EXTENSION_NAME;
					g_view_rig_enabled = true;
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
				} else if (std::strcmp(props[i].extensionName,
				                       XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME) == 0) {
					surface_binding_advertised = true;
#endif
				}
			}
		}
	}
	LOGI("XR_DXR_view_rig %s", g_view_rig_enabled ? "advertised -> enabled" : "not advertised");
	LOGI("XR_DXR_display_info spec %u (fixed-viewer locates %s)", g_display_info_spec,
	     g_display_info_spec >= 25 ? "on" : "unsupported");
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
	// Kill-switch: debug.dxr.mp.surface_binding=0 forces the legacy
	// runtime-spawned-SurfaceView path (no rebuild needed).
	char sb_prop[PROP_VALUE_MAX] = {};
	const bool sb_allowed =
	    !(__system_property_get("debug.dxr.mp.surface_binding", sb_prop) > 0 && sb_prop[0] == '0');
	g_has_surface_binding = surface_binding_advertised && sb_allowed;
	if (g_has_surface_binding) {
		extensions[extension_count++] = XR_DXR_ANDROID_SURFACE_BINDING_EXTENSION_NAME;
	}
	LOGI("XR_DXR_android_surface_binding advertised=%s allowed=%s -> %s",
	     surface_binding_advertised ? "yes" : "no", sb_allowed ? "yes" : "no",
	     g_has_surface_binding ? "app-owned surface" : "runtime-spawned SurfaceView");
#else
	(void)surface_binding_advertised;
#endif

	XrInstanceCreateInfoAndroidKHR android_info = {};
	android_info.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR;
	android_info.applicationVM = app->activity->vm;
	android_info.applicationActivity = app->activity->clazz;

	XrInstanceCreateInfo create_info = {};
	create_info.type = XR_TYPE_INSTANCE_CREATE_INFO;
	create_info.next = &android_info;
	std::strncpy(create_info.applicationInfo.applicationName,
	             "DXR Media Player", XR_MAX_APPLICATION_NAME_SIZE - 1);
	create_info.applicationInfo.applicationVersion = 1;
	std::strncpy(create_info.applicationInfo.engineName, "displayxr",
	             XR_MAX_ENGINE_NAME_SIZE - 1);
	create_info.applicationInfo.engineVersion = 1;
	create_info.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
	create_info.enabledExtensionCount = extension_count;
	create_info.enabledExtensionNames = extensions;

	XrResult res = XR_ERROR_RUNTIME_UNAVAILABLE;
	for (int attempt = 0; attempt < 5; ++attempt) {
		res = xrCreateInstance(&create_info, &g_instance);
		if (res != XR_ERROR_RUNTIME_UNAVAILABLE) {
			break;
		}
		LOGW("xrCreateInstance: runtime unavailable (attempt %d/5); launch the "
		     "DisplayXR app once if this persists…", attempt + 1);
		usleep(400 * 1000);
	}
	log_xr_result("xrCreateInstance", res);
	if (res != XR_SUCCESS) {
		if (res == XR_ERROR_RUNTIME_UNAVAILABLE) {
			g_runtime_unavailable.store(true, std::memory_order_relaxed);
		}
		return false;
	}
	LOGI("ANDROID_POC_SENTINEL xrCreateInstance=XR_SUCCESS");
	return true;
}

bool
query_system_and_graphics_reqs()
{
	XrSystemGetInfo sys_info = {};
	sys_info.type = XR_TYPE_SYSTEM_GET_INFO;
	sys_info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrResult res = xrGetSystem(g_instance, &sys_info, &g_system_id);
	log_xr_result("xrGetSystem(HMD)", res);
	if (res != XR_SUCCESS) {
		sys_info.formFactor = XR_FORM_FACTOR_HANDHELD_DISPLAY;
		res = xrGetSystem(g_instance, &sys_info, &g_system_id);
		log_xr_result("xrGetSystem(HANDHELD)", res);
		if (res != XR_SUCCESS) {
			return false;
		}
	}

	// N-view opt-in (runtime #1486/#1500) -- MUST precede every
	// view-configuration-typed call (enumerate views / xrBeginSession /
	// xrLocateViews). Returns PRIMARY_MULTIVIEW_DXR only when the runtime
	// enumerates it (needs XR_DXR_display_info, always enabled above) and
	// degrades to PRIMARY_STEREO otherwise, so it is safe unconditionally.
	g_view_config_type = DxrSelectViewConfigType(g_instance, g_system_id);
	LOGI("View configuration type: %s", DxrViewConfigTypeName(g_view_config_type));

	PFN_xrGetVulkanGraphicsRequirements2KHR get_reqs = nullptr;
	res = xrGetInstanceProcAddr(
	    g_instance, "xrGetVulkanGraphicsRequirements2KHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&get_reqs));
	if (res != XR_SUCCESS || get_reqs == nullptr) {
		LOGE("xrGetInstanceProcAddr(GraphicsRequirements2) failed (%d)", (int)res);
		return false;
	}
	XrGraphicsRequirementsVulkanKHR reqs = {};
	reqs.type = XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR;
	res = get_reqs(g_instance, g_system_id, &reqs);
	log_xr_result("xrGetVulkanGraphicsRequirements2KHR", res);
	if (res != XR_SUCCESS) {
		return false;
	}
	g_required_vk_version = reqs.minApiVersionSupported;
	return true;
}

bool
create_vulkan_instance()
{
	PFN_xrCreateVulkanInstanceKHR xr_create_vk_instance = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrCreateVulkanInstanceKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_create_vk_instance));
	if (res != XR_SUCCESS || xr_create_vk_instance == nullptr) {
		LOGE("xrGetInstanceProcAddr(CreateVulkanInstance) failed (%d)", (int)res);
		return false;
	}
	VkApplicationInfo app_info = {};
	app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app_info.pApplicationName = "DXR Media Player";
	app_info.applicationVersion = 1;
	app_info.pEngineName = "displayxr";
	app_info.engineVersion = 1;
	app_info.apiVersion = VK_MAKE_VERSION(
	    XR_VERSION_MAJOR(g_required_vk_version),
	    XR_VERSION_MINOR(g_required_vk_version), 0);

	VkInstanceCreateInfo vk_ci = {};
	vk_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	vk_ci.pApplicationInfo = &app_info;

	XrVulkanInstanceCreateInfoKHR xr_ci = {};
	xr_ci.type = XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR;
	xr_ci.systemId = g_system_id;
	xr_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xr_ci.vulkanCreateInfo = &vk_ci;

	VkResult vk_result = VK_SUCCESS;
	res = xr_create_vk_instance(g_instance, &xr_ci, &g_vk_instance, &vk_result);
	log_xr_result("xrCreateVulkanInstanceKHR", res);
	if (res != XR_SUCCESS || vk_result != VK_SUCCESS) {
		LOGE("xrCreateVulkanInstanceKHR vk_result=%d", (int)vk_result);
		return false;
	}
	return true;
}

bool
pick_physical_device()
{
	PFN_xrGetVulkanGraphicsDevice2KHR xr_get_phys = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrGetVulkanGraphicsDevice2KHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_get_phys));
	if (res != XR_SUCCESS || xr_get_phys == nullptr) {
		LOGE("xrGetInstanceProcAddr(GraphicsDevice2) failed (%d)", (int)res);
		return false;
	}
	XrVulkanGraphicsDeviceGetInfoKHR info = {};
	info.type = XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR;
	info.systemId = g_system_id;
	info.vulkanInstance = g_vk_instance;
	res = xr_get_phys(g_instance, &info, &g_vk_phys_device);
	log_xr_result("xrGetVulkanGraphicsDevice2KHR", res);
	return res == XR_SUCCESS;
}

bool
create_vulkan_device()
{
	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys_device, &qf_count, nullptr);
	if (qf_count == 0) {
		LOGE("No Vulkan queue families");
		return false;
	}
	VkQueueFamilyProperties qf_props[16] = {};
	const uint32_t qf_cap = sizeof(qf_props) / sizeof(qf_props[0]);
	if (qf_count > qf_cap) {
		qf_count = qf_cap;
	}
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk_phys_device, &qf_count, qf_props);

	g_vk_queue_family = UINT32_MAX;
	for (uint32_t i = 0; i < qf_count; ++i) {
		if (qf_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			g_vk_queue_family = i;
			break;
		}
	}
	if (g_vk_queue_family == UINT32_MAX) {
		LOGE("No graphics-capable queue family");
		return false;
	}

	const float priority = 1.0f;
	VkDeviceQueueCreateInfo qci = {};
	qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	qci.queueFamilyIndex = g_vk_queue_family;
	qci.queueCount = 1;
	qci.pQueuePriorities = &priority;

	// Zero-copy video: import the decoder's AHardwareBuffer output straight
	// into Vulkan (no CPU plane upload). Needs VK_ANDROID_external_memory_*
	// (+ VK_EXT_queue_family_foreign for the FOREIGN->graphics ownership
	// transfer) and the samplerYcbcrConversion feature (the imported image is a
	// YUV external format sampled via an immutable ycbcr sampler). The other
	// deps — sampler_ycbcr_conversion, bind_memory2, get_memory_requirements2,
	// external_memory — are core at Vulkan 1.1 (our instance apiVersion), so we
	// don't request them as extensions. The runtime's xrCreateVulkanDeviceKHR
	// MERGES these into its own required set and preserves our pNext chain
	// (oxr_vulkan.c create_vk_device).
	static const char *const kDeviceExts[] = {
	    VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
	    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
	};
	VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr_feat = {};
	ycbcr_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
	ycbcr_feat.samplerYcbcrConversion = VK_TRUE;

	VkDeviceCreateInfo dci = {};
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.pNext = &ycbcr_feat;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.enabledExtensionCount = (uint32_t)(sizeof(kDeviceExts) / sizeof(kDeviceExts[0]));
	dci.ppEnabledExtensionNames = kDeviceExts;

	PFN_xrCreateVulkanDeviceKHR xr_create_vk_device = nullptr;
	XrResult res = xrGetInstanceProcAddr(
	    g_instance, "xrCreateVulkanDeviceKHR",
	    reinterpret_cast<PFN_xrVoidFunction *>(&xr_create_vk_device));
	if (res != XR_SUCCESS || xr_create_vk_device == nullptr) {
		LOGE("xrGetInstanceProcAddr(CreateVulkanDevice) failed (%d)", (int)res);
		return false;
	}
	XrVulkanDeviceCreateInfoKHR xr_ci = {};
	xr_ci.type = XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR;
	xr_ci.systemId = g_system_id;
	xr_ci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
	xr_ci.vulkanPhysicalDevice = g_vk_phys_device;
	xr_ci.vulkanCreateInfo = &dci;

	VkResult vk_result = VK_SUCCESS;
	res = xr_create_vk_device(g_instance, &xr_ci, &g_vk_device, &vk_result);
	log_xr_result("xrCreateVulkanDeviceKHR", res);
	if (res != XR_SUCCESS || vk_result != VK_SUCCESS) {
		LOGE("xrCreateVulkanDeviceKHR vk_result=%d", (int)vk_result);
		return false;
	}
	vkGetDeviceQueue(g_vk_device, g_vk_queue_family, 0, &g_vk_queue);
	LOGI("Vulkan device ready: queue_family=%u", g_vk_queue_family);
	return true;
}

bool
create_session()
{
	XrGraphicsBindingVulkanKHR binding = {};
	binding.type = XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR;
	binding.instance = g_vk_instance;
	binding.physicalDevice = g_vk_phys_device;
	binding.device = g_vk_device;
	binding.queueFamilyIndex = g_vk_queue_family;
	binding.queueIndex = 0;

	XrSessionCreateInfo ci = {};
	ci.type = XR_TYPE_SESSION_CREATE_INFO;
	ci.next = &binding;
	ci.systemId = g_system_id;

#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
	// Hand the runtime OUR window; it takes its own ANativeWindow reference and
	// we keep owning the Surface. The graphics binding stays in the chain behind
	// this struct.
	XrAndroidSurfaceBindingCreateInfoDXR surface_binding = {};
	if (g_has_surface_binding) {
		ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
		surface_binding.type = XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR;
		surface_binding.next = &binding;
		surface_binding.nativeWindow = win;
		// Seed only — MainActivity's Choreographer poll takes over immediately
		// via xrSetAndroidWindowGeometryDXR.
		surface_binding.screenOffsetX = g_win_rect.x;
		surface_binding.screenOffsetY = g_win_rect.y;
		surface_binding.transparentBackgroundEnabled = XR_FALSE;
		ci.next = &surface_binding;
		LOGI("xrCreateSession: chaining XR_DXR_android_surface_binding (window=%p offset=%d,%d)",
		     (void *)win, (int)g_win_rect.x, (int)g_win_rect.y);
	}
#endif

	XrResult res = xrCreateSession(g_instance, &ci, &g_session);
	log_xr_result("xrCreateSession", res);

#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
	if (res == XR_SUCCESS && g_has_surface_binding) {
		xrGetInstanceProcAddr(g_instance, "xrSetAndroidSurfaceDXR",
		                      (PFN_xrVoidFunction *)&g_pfnSetAndroidSurface);
		xrGetInstanceProcAddr(g_instance, "xrSetAndroidWindowGeometryDXR",
		                      (PFN_xrVoidFunction *)&g_pfnSetAndroidWindowGeometry);
		LOGI("surface-binding entry points: set_surface=%p set_geometry=%p",
		     (void *)g_pfnSetAndroidSurface, (void *)g_pfnSetAndroidWindowGeometry);
	}
#endif
	return res == XR_SUCCESS;
}

#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
// Republish (win != nullptr) or drop (nullptr) our Surface. Called from the
// android_main thread on APP_CMD_INIT_WINDOW / APP_CMD_TERM_WINDOW, which is
// exactly where native_app_glue learns of surfaceCreated / surfaceDestroyed.
void
publish_app_surface(ANativeWindow *win)
{
	g_app_window.store(win, std::memory_order_release);
	if (g_pfnSetAndroidSurface == nullptr || g_session == XR_NULL_HANDLE) {
		return;  // pre-session: create_session picks the window up from g_app_window
	}
	XrAndroidSurfaceBindingCreateInfoDXR b = {};
	b.type = XR_TYPE_ANDROID_SURFACE_BINDING_CREATE_INFO_DXR;
	b.nativeWindow = win;
	b.screenOffsetX = g_win_rect.x;
	b.screenOffsetY = g_win_rect.y;
	XrResult res = g_pfnSetAndroidSurface(g_session, win != nullptr ? &b : nullptr);
	LOGI("xrSetAndroidSurfaceDXR(%p) -> %d", (void *)win, (int)res);
}

// Push the latest UI-thread window-rect sample to the runtime, once per frame
// and only when it actually changed — the runtime needs it for BOTH the vendor
// weave phase and the per-window Kooima canvas, and a pure window MOVE is
// reported to nobody but this app (ADR-036 D6).
void
push_window_geometry()
{
	if (g_pfnSetAndroidWindowGeometry == nullptr || g_session == XR_NULL_HANDLE) {
		return;
	}
	// #1396: cheap and idempotent, and it must run even when the rect did not
	// change — a window resize destroys and rebuilds the Surface, which drops the
	// buffer-size override.
	apply_hint_buffer_geometry();

	static uint64_t last_seq = 0;
	static int32_t last_pub_w = -1;
	static int32_t last_pub_h = -1;
	const uint64_t seq = g_win_rect_seq.load(std::memory_order_acquire);
	if (seq == 0) {
		return;
	}
	const WindowRectSample r = g_win_rect;
	if (r.w <= 0 || r.h <= 0) {
		return;
	}
	/*
	 * #1396: while a layout hint is in effect our window is LOGICAL-sized but
	 * its buffer is PHYSICAL-sized, and it is the physical rect the runtime
	 * must weave in — that is the frame the DP's interlace phase, the per-window
	 * Kooima and the compositor's view dims all live in. Substitute it only once
	 * BOTH halves of the hint are in place (see below), so we never claim a
	 * geometry the composition does not actually have. The ORIGIN is the app's,
	 * live: getLocationOnScreen already returns on-screen coordinates in a
	 * scaled container.
	 */
	int32_t pub_w = r.w;
	int32_t pub_h = r.h;
	if (g_hint_active.load(std::memory_order_acquire)) {
		ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
		const int32_t lw = g_hint_layout_w.load(std::memory_order_relaxed);
		const int32_t lh = g_hint_layout_h.load(std::memory_order_relaxed);
		/*
		 * BOTH halves must be in place, not just the buffer. The layout is applied
		 * asynchronously by the UI thread, so there is a window in which the buffer
		 * is already 723x1129 while the window is still 1080 logical — composed
		 * (1080/723) x 0.67 = 1.00083, which is the ~0.4 px drift that reads as a
		 * double image in both eyes. Publishing the physical rect there would tell
		 * the runtime to weave through exactly that. So wait until our own sampled
		 * logical size IS the hinted layout; until then keep publishing the logical
		 * rect, which keeps the runtime on its honest 2D fallback.
		 */
		if (win != nullptr && win == g_hint_applied_win && g_hint_applied_w > 0 && g_hint_applied_h > 0 &&
		    lw > 0 && lh > 0 && r.w == lw && r.h == lh) {
			pub_w = g_hint_applied_w;
			pub_h = g_hint_applied_h;
		}
	}

	// Re-publish when the rect moved OR when the extent we publish flipped between
	// logical and physical (the buffer override taking effect raises no new sample).
	if (seq == last_seq && pub_w == last_pub_w && pub_h == last_pub_h) {
		return;
	}
	last_seq = seq;
	last_pub_w = pub_w;
	last_pub_h = pub_h;

	XrAndroidWindowGeometryDXR g = {};
	g.type = XR_TYPE_ANDROID_WINDOW_GEOMETRY_DXR;
	g.windowRect = XrRect2Di{{r.x, r.y}, {pub_w, pub_h}};
	g.panelExtent = XrExtent2Di{r.panel_w, r.panel_h};
	g.displayId = r.display_id;
	const XrResult res = g_pfnSetAndroidWindowGeometry(g_session, &g);
	// Lifecycle only (the rect actually changed), never every frame.
	LOGI("window screen rect: %d,%d %dx%d (logical %dx%d) panel %dx%d display %d -> %d", r.x, r.y,
	     pub_w, pub_h, r.w, r.h, r.panel_w, r.panel_h, r.display_id, (int)res);
}
#endif

// Query native panel pixels (XR_DXR_display_info) + the active rendering mode's
// tile layout / view scale / view count, and the max view count the runtime
// advertises (xrLocateViews capacity). Feeds the worst-case atlas sizing and
// the per-orientation tile dims. Never fails bring-up — falls back to a single
// 2-view SBS atlas. Mirrors cube_handle_vk_android::query_display_info_and_modes.
static void read_rendering_modes();

bool
query_display_info_and_modes()
{
	uint32_t vc = 0;
	if (xrEnumerateViewConfigurationViews(g_instance, g_system_id, g_view_config_type, 0, &vc,
	                                      nullptr) == XR_SUCCESS &&
	    vc > 0) {
		g_max_view_count = vc > kMaxViews ? kMaxViews : vc;
	}
	LOGI("Runtime advertises %u views (max across modes)", g_max_view_count);

	// Native panel pixels — chain XrDisplayInfoDXR onto the system-properties query.
	if (g_has_display_info) {
		XrDisplayInfoDXR di = {XR_TYPE_DISPLAY_INFO_DXR};
		XrDisplayRenderingWorstCaseDXR wc = {};
		wc.type = XR_TYPE_DISPLAY_RENDERING_WORST_CASE_DXR;
		di.next = &wc;
		XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
		sp.next = &di;
		if (xrGetSystemProperties(g_instance, g_system_id, &sp) == XR_SUCCESS) {
			g_display_px_w = di.displayPixelWidth;
			g_display_px_h = di.displayPixelHeight;
			g_render_worst_case = wc;
			g_render_worst_case.next = nullptr;
			LOGI("Display: %ux%u px; rendering worst case (v28) atlas %ux%u%s", g_display_px_w,
			     g_display_px_h, wc.maxAtlasWidthPixels, wc.maxAtlasHeightPixels,
			     wc.maxAtlasWidthPixels == 0 ? " (none stated)" : "");
		}
	}

	xrGetInstanceProcAddr(g_instance, "xrEnumerateDisplayRenderingModesDXR",
	                      (PFN_xrVoidFunction *)&g_pfnEnumModes);
	xrGetInstanceProcAddr(g_instance, "xrRequestDisplayRenderingModeDXR",
	                      (PFN_xrVoidFunction *)&g_pfnReqMode);
	if (g_pfnEnumModes == nullptr) {
		LOGI("No rendering-mode ext — defaulting to a single 2-view SBS atlas");
		return true;
	}
	read_rendering_modes();
	return true;
}

// Enumerate the rendering modes into g_modes / g_mode_switch and adopt the active one.
// At bring-up (query_display_info_and_modes) and again on
// XrEventDataRenderingModeTableChangedDXR (display_info v27): a live 3D-mode switch remaps
// slot 1 to another entry (view count, tiles, view scale) while the active index stays
// put. The atlas is not resized (it is sized from the v28 worst case and
// active_tile_dims clamps the tile to it).
static void
read_rendering_modes()
{
	uint32_t count = 0;
	if (g_pfnEnumModes(g_session, 0, &count, nullptr) != XR_SUCCESS || count == 0) {
		return;
	}
	if (count > kMaxViews) {
		count = kMaxViews;
	}
	XrDisplayRenderingModeInfoDXR modes[kMaxViews] = {};
	for (uint32_t i = 0; i < count; ++i) {
		modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
	}
	if (g_pfnEnumModes(g_session, count, &count, modes) != XR_SUCCESS) {
		return;
	}
	std::vector<mp::DisplayModeSwitch::Mode> switch_modes;
	for (uint32_t i = 0; i < count; ++i) {
		switch_modes.push_back({modes[i].modeIndex, modes[i].viewCount, modes[i].hardwareDisplay3D == XR_TRUE});
	}
	g_mode_switch.SetModes(std::move(switch_modes));
	LOGI("Rendering modes (%u):", count);
	for (uint32_t i = 0; i < count; ++i) {
		const auto &m = modes[i];
		LOGI("  [%u] %s views=%u tiles=%ux%u scale=%.2fx%.2f 3D=%d active=%d", m.modeIndex,
		     m.modeName, m.viewCount, m.tileColumns, m.tileRows, m.viewScaleX, m.viewScaleY,
		     (int)m.hardwareDisplay3D, (int)m.isActive);
		g_modes[i] = m;
		// Adopt the active mode's layout (the runtime reports which is active).
		if (m.isActive) adopt_mode(m);
	}
	g_mode_count = count;
}

// Per-tile render size + tile grid for the active mode, sized for the CURRENTLY
// HELD orientation (#548 / ADR-026). Each eye renders at current_display ×
// view_scale — landscape e.g. 1920×1200, portrait 1200×1920 — a sub-rect of the
// fixed worst-case atlas. render_w/h drive both the render viewport and the
// submitted subImage.imageRect, so the weave reads the correct per-orientation
// tile.
void
active_tile_dims(uint32_t *render_w, uint32_t *render_h, uint32_t *cols, uint32_t *rows)
{
	const uint32_t c = g_tile_columns ? g_tile_columns : 1;
	const uint32_t r = g_tile_rows ? g_tile_rows : 1;
	// Panel long/short edges are fixed; the held orientation decides which is
	// width vs height. g_display_px is the startup orientation, so derive
	// orientation-independent long/short first.
	uint32_t big = g_display_px_w >= g_display_px_h ? g_display_px_w : g_display_px_h;
	uint32_t small = g_display_px_w >= g_display_px_h ? g_display_px_h : g_display_px_w;
	// True held orientation from Android (not the device-dependent rotation
	// parity): on this panel the natural orientation is portrait, so ROTATION_90
	// is landscape — only the window dims tell wide-vs-tall reliably.
	const bool portrait = g_portrait.load(std::memory_order_relaxed);
	uint32_t disp_w = portrait ? small : big;
	uint32_t disp_h = portrait ? big : small;
	if (disp_w == 0 || disp_h == 0) {  // no display info — fall back to atlas tiles
		disp_w = g_atlas.width / c;
		disp_h = g_atlas.height / r;
	}
	uint32_t rw = (uint32_t)((double)disp_w * g_view_scale_x);
	uint32_t rh = (uint32_t)((double)disp_h * g_view_scale_y);
	if (rw == 0) rw = disp_w;
	if (rh == 0) rh = disp_h;
	const uint32_t max_tw = g_atlas.width / c;
	const uint32_t max_th = g_atlas.height / r;
	if (rw > max_tw) rw = max_tw;
	if (rh > max_th) rh = max_th;
	*render_w = rw;
	*render_h = rh;
	*cols = c;
	*rows = r;
}

bool
browser_showing()
{
	return g_browser_ready.load(std::memory_order_relaxed) && g_browsing;
}

// The format a file's name says it is, for a message ("HEIC"), or "" when it has none.
static std::string
name_format(const std::string &name)
{
	const size_t dot = name.rfind('.');
	if (dot == std::string::npos || dot + 1 >= name.size() || name.size() - dot > 6) return std::string();
	std::string ext = name.substr(dot + 1);
	for (char &c : ext) c = (char)toupper((unsigned char)c);
	return ext;
}

// The info sheet's rows (#180): what the file is, as far as the player knows.
static void
fill_info()
{
	std::vector<std::pair<std::string, std::string>> &rows = g_ui_state.info;
	rows.clear();
	std::string name;
	{
		std::lock_guard<std::mutex> lk(g_pick_name_mx);
		name = g_pick_name;
	}
	const std::string format = name_format(name);
	if (!format.empty()) rows.push_back({"Format", format + (g_is_video ? " video" : " image")});
	const int w = g_is_video ? g_video.width() : g_picture.width;
	const int h = g_is_video ? g_video.height() : g_picture.height;
	if (w > 0 && h > 0) rows.push_back({"Resolution", std::to_string(w) + " \xC3\x97 " + std::to_string(h)});
	const char *layout = "2D (one view)";
	switch (g_layout) {
	case mp::StereoLayout::SbsFull: layout = "3D, side by side (full width)"; break;
	case mp::StereoLayout::SbsHalf: layout = "3D, side by side (half width)"; break;
	case mp::StereoLayout::TbFull: layout = "3D, top and bottom (full height)"; break;
	case mp::StereoLayout::TbHalf: layout = "3D, top and bottom (half height)"; break;
	case mp::StereoLayout::Dual: layout = "3D, one view per video track"; break;
	default: break;
	}
	rows.push_back({"Stereo layout", layout});
	if (g_is_video && g_video.durationSeconds() > 0.0) {
		const int t = (int)g_video.durationSeconds();
		char d[32];
		if (t >= 3600)
			snprintf(d, sizeof(d), "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
		else
			snprintf(d, sizeof(d), "%d:%02d", t / 60, t % 60);
		rows.push_back({"Duration", d});
	}
	mp::browser::MediaItem item;
	if (g_browser_ready.load(std::memory_order_relaxed) && g_browser.OpenedItem(item) && item.dateMs > 0) {
		const time_t secs = (time_t)(item.dateMs / 1000);
		struct tm local = {};
		char d[48];
		if (localtime_r(&secs, &local) && strftime(d, sizeof(d), "%d %b %Y, %H:%M", &local) > 0)
			rows.push_back({"Date", d});
	}
}

// Refresh the shared UI state from live player state. Everything the widgets read
// is plain data — see src/ui/TransportUI.h for the ownership rules (the scrub block
// belongs to the widget code and must not be written here).
void
fill_transport_state()
{
	static int64_t s_last_ns = 0;
	const int64_t now = now_ns();
	const double dt = s_last_ns ? (double)(now - s_last_ns) / 1e9 : 0.0;
	s_last_ns = now;

	g_ui_state.hasMedia = g_scene_loaded.load(std::memory_order_relaxed) &&
	                      !g_showing_splash.load(std::memory_order_relaxed);
	g_ui_state.isVideo = g_is_video;
	// The player's 2D/3D switch (#180), not the idle screen's: that one borrows 2D. It says
	// how THIS file is shown (#252), so a 2D file has none: Android cannot convert 2D to 3D
	// (XR_DXR_lift is unsupported in-process), and there is nothing to switch to.
	g_ui_state.caps.modeSwitch = g_ui_state.hasMedia && !g_image_mono && g_mode_switch.Available();
	// The 10 s skips on a tablet (shortest side 600 dp or more), the info sheet always (#180).
	const float short_side = (float)(g_hud_w < g_hud_h ? g_hud_w : g_hud_h);
	g_ui_state.caps.skip = g_is_video && short_side >= mp::ui::Dp(600.0f);
	g_ui_state.caps.info = g_ui_state.hasMedia;
	g_ui_state.mode3D = g_mode_switch.Is3D();
	{
		// SAF DISPLAY_NAME — already a basename, so no path work is needed here.
		std::lock_guard<std::mutex> lk(g_pick_name_mx);
		g_ui_state.mediaFilename = g_pick_name;
	}
	// Its place in the list browsed, "12 / 112" under the name (#180); none after the picker.
	g_ui_state.mediaPosition.clear();
	int index = 0, count = 0;
	if (g_ui_state.hasMedia && g_browser_ready.load(std::memory_order_relaxed) &&
	    g_browser.OpenedPosition(index, count) && count > 1)
		g_ui_state.mediaPosition = std::to_string(index + 1) + " / " + std::to_string(count);
	g_ui_state.layoutName = mp::MediaSource::LayoutName(g_layout);
	if (g_ui_state.infoOpen) fill_info();
	g_ui_state.positionSeconds = g_is_video ? g_video.positionSeconds() : 0.0;
	g_ui_state.durationSeconds = g_is_video ? g_video.durationSeconds() : 0.0;
	g_ui_state.paused = g_is_video ? g_video.paused() : true;

	// Auto-hide: visible while paused or shortly after a touch. The fade itself is
	// the shared one, so Android now eases in/out like the desktop instead of the
	// old hard on/off.
	g_taps.SetHeld((g_is_video && g_video.paused()) || g_ui_state.infoOpen);
	const bool shown = g_taps.Shown((double)now * 1e-9);
	mp::ui::TickTransportUI(g_ui_state, dt, shown);

	g_want_system_bars.store(browser_showing() || shown, std::memory_order_relaxed);
	mp::ui::g_systemBarTop = (float)g_system_bar_top.load(std::memory_order_relaxed);
	mp::ui::g_systemBarBottom = (float)g_system_bar_bottom.load(std::memory_order_relaxed);
}

// Swapchain colour-encoding choice (#78 on desktop; runtime #1589 / #1623). Since
// runtime v2.21.7 vk_native composes in linear light and takes a UNORM swapchain at its
// word (linear values, encoded on output). Everything this player writes is
// display-referred, so a UNORM swapchain double-encodes it (washed out). Default: prefer
// `_SRGB`. `adb shell setprop debug.dxr.mp.swapchain_encoding unorm` (or the desktop's
// DXR_SWAPCHAIN_ENCODING=unorm) restores the old UNORM choice for A/B. Read once.
mp::color::Encoding
swapchain_encoding()
{
	static const mp::color::Encoding e = [] {
		char prop[PROP_VALUE_MAX] = {};
		if (__system_property_get("debug.dxr.mp.swapchain_encoding", prop) > 0 &&
		    strcasecmp(prop, "unorm") == 0) {
			return mp::color::Encoding::Unorm;
		}
		return mp::color::EncodingFromEnv();
	}();
	return e;
}

// The HUD's size: the window's own pixel size, so the UI draws 1:1 (ui/UiScale.h).
// ANativeWindow_getWidth/Height report the window even under a buffer-size override
// (see the TRAP note above). The per-eye tile is only the fallback.
void
hud_target_size(uint32_t *w, uint32_t *h)
{
	ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
	if (win != nullptr && ANativeWindow_getWidth(win) > 0 && ANativeWindow_getHeight(win) > 0) {
		*w = (uint32_t)ANativeWindow_getWidth(win);
		*h = (uint32_t)ANativeWindow_getHeight(win);
		return;
	}
	uint32_t cols = 0, rows = 0;
	active_tile_dims(w, h, &cols, &rows);
}

// Create (or recreate) the HUD swapchain at hud_target_size, and point ImGui at it.
// Mirrors XrSession::CreateHudSwapchain on the desktop leg.
// Non-fatal: a failure just means no chrome this session.
bool
create_hud_swapchain()
{
	uint32_t render_w = 0, render_h = 0;
	hud_target_size(&render_w, &render_h);
	if (render_w == 0 || render_h == 0) {
		return false;
	}

	uint32_t format_count = 0;
	if (xrEnumerateSwapchainFormats(g_session, 0, &format_count, nullptr) != XR_SUCCESS ||
	    format_count == 0) {
		return false;
	}
	std::vector<int64_t> formats(format_count);
	if (xrEnumerateSwapchainFormats(g_session, format_count, &format_count, formats.data()) !=
	    XR_SUCCESS) {
		return false;
	}
	// Same choice as the desktop XrSession::CreateHudSwapchain: RGBA channel order is
	// load-bearing (ImGui's pipeline + DumpExternalImage assume R,G,B,A bytes), so
	// R8G8B8A8_SRGB (43) -> R8G8B8A8_UNORM (37) -> formats[0]; =unorm swaps the first two.
	// On an _SRGB HUD, ImGuiLayer draws through UNORM views (blending stays in encoded
	// space), hence MUTABLE_FORMAT below. Its staging copy costs Adreno 9-12 ms a frame.
	const bool legacy_unorm = swapchain_encoding() == mp::color::Encoding::Unorm;
	const int64_t order[2] = {legacy_unorm ? mp::color::kR8G8B8A8_UNORM : mp::color::kR8G8B8A8_SRGB,
	                          legacy_unorm ? mp::color::kR8G8B8A8_SRGB : mp::color::kR8G8B8A8_UNORM};
	int64_t fmt = formats[0];
	bool found = false;
	for (int64_t want : order) {
		for (int64_t f : formats) {
			if (f == want) {
				fmt = f;
				found = true;
				break;
			}
		}
		if (found) {
			break;
		}
	}

	XrSwapchainCreateInfo ci = {};
	ci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
	                XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT;
	ci.format = fmt;
	ci.sampleCount = 1;
	ci.width = render_w;
	ci.height = render_h;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	XrSwapchain sc = XR_NULL_HANDLE;
	const bool mutable_hud = xrCreateSwapchain(g_session, &ci, &sc) == XR_SUCCESS;
	if (!mutable_hud) {
		// A runtime may refuse MUTABLE_FORMAT. ImGuiLayer then draws into a staging image
		// and copies it in, as before #174.
		LOGW("HUD swapchain with MUTABLE_FORMAT failed, retrying with a staging copy");
		ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
		                XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
	}
	if (!mutable_hud && xrCreateSwapchain(g_session, &ci, &sc) != XR_SUCCESS) {
		LOGW("HUD swapchain creation failed — no ImGui chrome this session");
		return false;
	}

	uint32_t image_count = 0;
	xrEnumerateSwapchainImages(sc, 0, &image_count, nullptr);
	std::vector<XrSwapchainImageVulkanKHR> images(image_count);
	for (auto &im : images) {
		im.type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
		im.next = nullptr;
	}
	if (xrEnumerateSwapchainImages(sc, image_count, &image_count,
	                               (XrSwapchainImageBaseHeader *)images.data()) != XR_SUCCESS ||
	    image_count == 0) {
		xrDestroySwapchain(sc);
		return false;
	}

	if (g_hud_swapchain != XR_NULL_HANDLE) {
		xrDestroySwapchain(g_hud_swapchain);
	}
	g_hud_swapchain = sc;
	g_hud_xr_images = std::move(images);
	g_hud_vk_images.clear();
	for (const auto &im : g_hud_xr_images) {
		g_hud_vk_images.push_back(im.image);
	}
	g_hud_w = render_w;
	g_hud_h = render_h;
	g_hud_format = (VkFormat)fmt;
	g_imgui.SetMutableHud(mutable_hud);  // read by Init and RecreateTarget
	LOGI("HUD swapchain: %ux%u, %u images, format=%lld (%s)", g_hud_w, g_hud_h, image_count,
	     (long long)fmt, mp::color::IsSrgb8(fmt) ? "sRGB" : "UNORM");
	return true;
}

void
toggle_playback()
{
	g_video.togglePaused();
	// The right eye must pause WITH the master. Left running it would fill its
	// reader pool with frames the paused master will not reach for as long as the
	// pause lasts, and on resume the pairing rule would hold the right eye frozen
	// until the master caught up. Both start unpaused and are only ever toggled
	// here, so they cannot drift out of phase.
	if (g_stereo_dual) g_video_right.togglePaused();
	g_audio.setPaused(g_video.paused());  // mirror play/pause to audio
}

// The system font scale, within what the layout can take: Android's smallest is 0.85, and
// past 1.3 the touch bars no longer fit a phone's width.
static float
clamped_font_scale()
{
	const float v = g_font_scale.load(std::memory_order_relaxed);
	return v < 0.85f ? 0.85f : v > 1.3f ? 1.3f : v;
}

// Bring up the shared ImGui chrome. `debug.dxr.mp.ws_ui=0` disables it (the same
// kill-switch modelviewer ships), leaving a bare projection layer.
bool
hud_init()
{
	char prop[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.mp.ws_ui", prop) > 0 && prop[0] == '0') {
		LOGI("ImGui HUD disabled by debug.dxr.mp.ws_ui=0");
		return false;
	}
	if (!create_hud_swapchain()) {
		return false;
	}
	// The ONE sanctioned divergence from the desktop: metrics scale for fingers.
	// Colours, rounding and every icon are identical — see ApplyMediaPlayerStyle.
	float ui_scale = kTouchUiScale;
	char sprop[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.dxr.mp.ui_scale", sprop) > 0) {
		const float v = (float)atof(sprop);
		if (v > 0.5f && v < 4.0f) ui_scale = v;
	}
	g_imgui.SetMetricScale(ui_scale);  // before Init: the font is rasterized at its size
	g_imgui.SetFontScale(clamped_font_scale());  // the system's font size setting (#180)
	// The touch UI was tuned on the 320 dpi NP02J through a 1920x1200 HUD stretched to the
	// 2560x1600 panel (x1.33). dpi / 240 keeps that size there and follows density elsewhere.
	if (g_density_dpi > 0) g_imgui.SetUiScale((float)g_density_dpi / 240.0f);
	mp::ui::g_iconStroke = mp::ui::Dp(2.0f);  // one 2 dp stroke for every outline icon (#180)
	if (!g_imgui.Init(nullptr, g_vk_instance, g_vk_phys_device, g_vk_device, g_vk_queue,
	                  g_vk_queue_family, g_hud_format, g_hud_w, g_hud_h, g_hud_vk_images,
	                  frames_in_flight())) {
		LOGW("ImGuiLayer init failed, no chrome this session");
		xrDestroySwapchain(g_hud_swapchain);
		g_hud_swapchain = XR_NULL_HANDLE;
		return false;
	}

	// Android can't back these: slideshow and prev/next need to enumerate a folder,
	// and SAF hands us a file descriptor, not a path. Hidden, not disabled — a
	// permanently dead button reads as broken rather than absent.
	g_ui_state.caps.slideshow = false;
	// Wired in follow-ups (see the tracking issue): mute needs a PCM gate in
	// AudioPlayer, loop needs a flag in the Android VideoDecoder. Mode is the 2D/3D
	// switch (caps.modeSwitch, set per frame), not the desktop's cycle button.
	g_ui_state.caps.mute = false;
	g_ui_state.caps.loop = false;
	g_ui_state.caps.mode = false;
	g_ui_state.caps.layout = false;
	g_ui_state.caps.gallery = true;
	g_ui_state.caps.touchLayout = true;  // scrims, left-aligned name, docked 2D | 3D (#180)
	g_ui_state.hitTargetScale = 1.35f;

	g_ui_actions.Open = [] {
		(g_browser_ready.load(std::memory_order_relaxed) ? g_browser_request : g_open_picker_request)
		    .store(true, std::memory_order_relaxed);
	};
	g_ui_actions.NextMode = [] {
		// A flip to 2D sticks while the list is walked (#252); one back to 3D unsticks it.
		g_stick_2d = g_mode_switch.Is3D();
		g_pending_mode_request = g_mode_switch.Flipped();
	};
	g_ui_actions.TogglePlayback = toggle_playback;
	// AMediaExtractor has no cheap keyframe-preview mode here, so `preview` is
	// ignored; the shared machine's follow-up exact seek is idempotent.
	// Both eyes seek together. Their IDRs sit at identical PTS, so SEEK_CLOSEST_SYNC
	// lands them on the same sample; after the flush the pairing rule discards
	// whatever was still queued on either side of it.
	g_ui_actions.Seek = [](float sec, bool /*preview*/) {
		g_video.seekTo((double)sec);
		if (g_stereo_dual) g_video_right.seekTo((double)sec);
	};
	g_ui_actions.Skip = [](float delta) {  // the tablet's 10 s skips (#180)
		const double dur = g_video.durationSeconds();
		double t = g_video.positionSeconds() + (double)delta;
		if (t > dur - 0.5) t = dur - 0.5;
		if (t < 0.0) t = 0.0;
		g_video.seekTo(t);
		if (g_stereo_dual) g_video_right.seekTo(t);
		g_audio.seekTo(t);
	};
	g_ui_actions.ScrubReleased = [](float sec) {
		g_video.seekTo((double)sec);
		if (g_stereo_dual) g_video_right.seekTo((double)sec);
		g_audio.seekTo((double)sec);
	};

	g_hud_ready = true;
	LOGI("ImGui HUD ready (%ux%u, scale %.2f) — shared chrome with the desktop leg",
	     g_hud_w, g_hud_h, ui_scale);
	return true;
}

// Create the SINGLE tiled-atlas swapchain, sized worst-case over all modes AND
// both orientations (the swapchain is never recreated on rotation, so it must
// hold either orientation's largest tile layout; each frame renders a
// per-orientation sub-rect via active_tile_dims). Mirrors
// cube_handle_vk_android::create_swapchains.
bool
create_swapchains()
{
	// Sample count + no-display-info fallback dims from the per-view config.
	XrViewConfigurationView view_config = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
	{
		uint32_t got = 0;
		XrViewConfigurationView buf[kMaxViews] = {};
		for (uint32_t i = 0; i < kMaxViews; ++i) {
			buf[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
		}
		const uint32_t cap = g_max_view_count > kMaxViews ? kMaxViews : g_max_view_count;
		if (xrEnumerateViewConfigurationViews(g_instance, g_system_id, g_view_config_type, cap,
		                                      &got, buf) == XR_SUCCESS &&
		    got > 0) {
			view_config = buf[0];
		}
	}

	uint32_t format_count = 0;
	XrResult res = xrEnumerateSwapchainFormats(g_session, 0, &format_count, nullptr);
	if (res != XR_SUCCESS || format_count == 0) {
		log_xr_result("xrEnumerateSwapchainFormats(count)", res);
		return false;
	}
	int64_t formats[64] = {};
	if (format_count > 64) {
		format_count = 64;
	}
	res = xrEnumerateSwapchainFormats(g_session, format_count, &format_count, formats);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainFormats(fill)", res);
		return false;
	}
	// Prefer an honest `_SRGB` atlas (see swapchain_encoding()): SbsRenderer then decodes
	// its display-referred shader output + clear colour and the attachment re-encodes,
	// so the stored bytes are exactly the ones the UNORM path used to store.
	const bool legacy_unorm = swapchain_encoding() == mp::color::Encoding::Unorm;
	const int64_t preferred_srgb[] = {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB,
	                                  VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
	const int64_t preferred_unorm[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
	                                   VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB};
	for (int64_t pref : legacy_unorm ? preferred_unorm : preferred_srgb) {
		for (uint32_t i = 0; i < format_count && g_swapchain_format == VK_FORMAT_UNDEFINED; ++i) {
			if (formats[i] == pref) {
				g_swapchain_format = (VkFormat)pref;
			}
		}
		if (g_swapchain_format != VK_FORMAT_UNDEFINED) {
			break;
		}
	}
	if (g_swapchain_format == VK_FORMAT_UNDEFINED) {
		g_swapchain_format = (VkFormat)formats[0];
	}
	// One-off WARN (never per frame): tells a washed-out capture apart from a
	// mis-selected format without a rebuild.
	LOGW("[color] atlas format=%d (%s) [swapchain_encoding=%s]", (int)g_swapchain_format,
	     mp::color::IsSrgb8(g_swapchain_format) ? "sRGB" : "UNORM",
	     mp::color::EncodingName(swapchain_encoding()));

	// Atlas = worst case over the active mode × both orientations. (The media
	// player adopts a single active mode; sizing both orientations is what makes
	// the fixed swapchain hold portrait's 1200×1920 and landscape's 1920×1200.)
	uint32_t atlas_w = 0, atlas_h = 0;
	if (g_display_px_w > 0 && g_display_px_h > 0) {
		const uint32_t big = g_display_px_w >= g_display_px_h ? g_display_px_w : g_display_px_h;
		const uint32_t small = g_display_px_w >= g_display_px_h ? g_display_px_h : g_display_px_w;
		atlas_w = big;
		atlas_h = big;  // square lower bound: either orientation's long edge can be w or h
		const uint32_t dims[2][2] = {{big, small}, {small, big}};  // landscape, portrait
		for (uint32_t o = 0; o < 2; ++o) {
			const uint32_t aw =
			    (uint32_t)((double)g_tile_columns * g_view_scale_x * (double)dims[o][0]);
			const uint32_t ah =
			    (uint32_t)((double)g_tile_rows * g_view_scale_y * (double)dims[o][1]);
			if (aw > atlas_w) atlas_w = aw;
			if (ah > atlas_h) atlas_h = ah;
		}
	} else {
		atlas_w = view_config.recommendedImageRectWidth * g_tile_columns;
		atlas_h = view_config.recommendedImageRectHeight * g_tile_rows;
	}
	// display_info v28: never smaller than the runtime's stated worst case, so a live
	// 3D-mode switch (the v27 table-changed event) fits without recreating the atlas.
	// All zero on an older runtime: the size above stands.
	{
		const uint32_t cw = atlas_w, ch = atlas_h;
		dxr::SizeFromWorstCase(g_render_worst_case, false, cw, ch, &atlas_w, &atlas_h);
		LOGI("Atlas sizing: computed %ux%u, runtime worst case %ux%u -> %ux%u", cw, ch,
		     g_render_worst_case.maxAtlasWidthPixels, g_render_worst_case.maxAtlasHeightPixels,
		     atlas_w, atlas_h);
	}
	if (atlas_w == 0 || atlas_h == 0) {
		LOGE("Atlas sizing failed (%ux%u)", atlas_w, atlas_h);
		return false;
	}
	g_atlas.width = atlas_w;
	g_atlas.height = atlas_h;

	XrSwapchainCreateInfo ci = {};
	ci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
	ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
	ci.format = g_swapchain_format;
	ci.sampleCount = view_config.recommendedSwapchainSampleCount
	                     ? view_config.recommendedSwapchainSampleCount
	                     : 1;
	ci.width = atlas_w;
	ci.height = atlas_h;
	ci.faceCount = 1;
	ci.arraySize = 1;
	ci.mipCount = 1;
	res = xrCreateSwapchain(g_session, &ci, &g_atlas.swapchain);
	if (res != XR_SUCCESS) {
		log_xr_result("xrCreateSwapchain", res);
		return false;
	}
	uint32_t img_count = 0;
	res = xrEnumerateSwapchainImages(g_atlas.swapchain, 0, &img_count, nullptr);
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainImages(count)", res);
		return false;
	}
	if (img_count > 8) {
		img_count = 8;
	}
	for (uint32_t j = 0; j < img_count; ++j) {
		g_atlas.images[j].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR;
	}
	res = xrEnumerateSwapchainImages(g_atlas.swapchain, img_count, &img_count,
	                                 reinterpret_cast<XrSwapchainImageBaseHeader *>(g_atlas.images));
	if (res != XR_SUCCESS) {
		log_xr_result("xrEnumerateSwapchainImages(fill)", res);
		return false;
	}
	g_atlas.image_count = img_count;
	LOGI("Atlas swapchain: %ux%u, %u images (active mode views=%u tiles=%ux%u scale=%.2fx%.2f)",
	     atlas_w, atlas_h, img_count, g_view_count, g_tile_columns, g_tile_rows, g_view_scale_x,
	     g_view_scale_y);
	return true;
}

bool
create_reference_space()
{
	XrReferenceSpaceCreateInfo ci = {};
	ci.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
	ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	ci.poseInReferenceSpace.orientation = {0, 0, 0, 1};
	ci.poseInReferenceSpace.position = {0, 0, 0};
	XrResult res = xrCreateReferenceSpace(g_session, &ci, &g_app_space);
	log_xr_result("xrCreateReferenceSpace(LOCAL)", res);
	return res == XR_SUCCESS;
}

// Initialize the SBS blit renderer against the runtime's Vulkan resources.
bool
sbs_init()
{
	if (!g_sbs.init(g_vk_phys_device, g_vk_device, g_vk_queue, g_vk_queue_family,
	                g_swapchain_format, frames_in_flight())) {
		LOGE("SbsRenderer::init failed");
		return false;
	}
	g_video.setImageRetirer(retire_decoder_image);
	g_video_right.setImageRetirer(retire_decoder_image);
	g_sbs_ready = true;
	LOGI("SbsRenderer ready (atlas %ux%u)", g_atlas.width, g_atlas.height);
	g_grid_ready = g_grid.init(g_vk_phys_device, g_vk_device, g_swapchain_format, frames_in_flight());
	if (!g_grid_ready) {
		LOGE("StereoGridRenderer::init failed: the browser's 3D grid stays flat");
		g_grid.cleanup();
	}
	return true;
}

// The DisplayXR idle screen, same as Windows (App::LoadIdleLogo +
// CompositeIdleArt): the transparent idle.png lockup, aspect-preserved, centered
// on a SQUARE dark-grey canvas. The canvas is mono and shown via the atlas's
// min-to-min fit; the atlas clear is set to the SAME idle grey (g_clear_rgb), so
// the letterbox around the square reads as one seamless grey field with the logo
// centered — grey to every border in any orientation, logo never stretched.
bool
load_splash(struct android_app *app)
{
	AAssetManager *mgr = app->activity->assetManager;
	AAsset *asset = AAssetManager_open(mgr, kIdleArt, AASSET_MODE_BUFFER);
	if (asset == nullptr) {
		LOGE("%s not found in assets", kIdleArt);
		return false;
	}
	const uint8_t *buf = (const uint8_t *)AAsset_getBuffer(asset);
	const off_t len = AAsset_getLength(asset);
	int w = 0, h = 0, comp = 0;
	stbi_uc *art = nullptr;
	if (buf != nullptr && len > 0) {
		art = stbi_load_from_memory(buf, (int)len, &w, &h, &comp, 4);  // force RGBA
	}
	AAsset_close(asset);
	if (art == nullptr) {
		LOGE("stbi_load_from_memory failed for %s: %s", kIdleArt, stbi_failure_reason());
		return false;
	}

	// Square grey canvas; the lockup fills ~55% of it, aspect preserved. The
	// atlas clear matches this grey, so the min-to-min letterbox is seamless.
	const int side = (int)std::lround((float)(w > h ? w : h) / 0.55f);
	std::vector<uint8_t> canvas((size_t)side * side * 4);
	for (size_t i = 0; i < canvas.size(); i += 4) {
		canvas[i] = kIdleBg[0];
		canvas[i + 1] = kIdleBg[1];
		canvas[i + 2] = kIdleBg[2];
		canvas[i + 3] = 255;
	}
	const int ox = (side - w) / 2, oy = (side - h) / 2;
	for (int y = 0; y < h; ++y) {
		for (int x = 0; x < w; ++x) {
			const uint8_t *s = &art[((size_t)y * w + x) * 4];
			const float a = s[3] / 255.0f;  // alpha-over the grey backdrop
			uint8_t *d = &canvas[((size_t)(oy + y) * side + (ox + x)) * 4];
			for (int c = 0; c < 3; ++c) {
				d[c] = (uint8_t)(s[c] * a + d[c] * (1.0f - a) + 0.5f);
			}
		}
	}
	stbi_image_free(art);

	const bool ok = g_sbs.uploadTexture(canvas.data(), (uint32_t)side, (uint32_t)side);
	if (ok) {
		g_image_mono = true;        // flat at screen depth, both eyes
		g_content_aspect.store(1.0f, std::memory_order_relaxed);  // square
		g_clear_rgb[0] = kIdleBg[0] / 255.0f;  // letterbox in idle grey
		g_clear_rgb[1] = kIdleBg[1] / 255.0f;
		g_clear_rgb[2] = kIdleBg[2] / 255.0f;
		g_is_video = false;
		g_showing_splash.store(true, std::memory_order_relaxed);
		request_flat_mode_for_splash();
		g_scene_loaded.store(true, std::memory_order_relaxed);
		LOGI("No media — showing the DisplayXR idle screen (%dx%d square)", side, side);
	}
	return ok;
}

// Stop whatever plays, before the next media or the browser replaces it.
void
stop_media()
{
	// ORDER MATTERS. The slave holds a pacingMaster_ pointer to g_video and
	// its decode thread reads that decoder's published state while it waits
	// its turn; stopping the master first leaves the slave keeping station
	// against a decoder that will never advance again. Stop the follower,
	// then the thing it follows.
	LOGI("[LVF] teardown: stop_dual");
	stop_dual();  // right-eye decoder + convergence curve of the OLD clip
	LOGI("[LVF] teardown: g_video.stop");
	g_video.stop();
	LOGI("[LVF] teardown: g_audio.stop");
	g_audio.stop();
	// The old decoder's AImageReader is gone; drop the renderer's
	// imports of its buffers (and the refs keeping them alive) before
	// the new reader hands out a fresh pool. See resetVideoAhb().
	LOGI("[LVF] teardown: resetVideoAhb");
	g_sbs.resetVideoAhb();
	g_dxr_clip = false;  // the camera clip's convergence goes with it
	g_dxr_static_shift = 0.0f;
	g_dxr_curve.Clear();
	g_sbs.setConvergence(0.0f);
	LOGI("[LVF] teardown: complete");
	g_scene_loaded.store(false, std::memory_order_relaxed);
	g_content_mode_due = false;  // the next file's apply_layout() arms its own (#252)
	g_zoom.Reset();
	g_ui_state.infoOpen = false;
	// A seek the old clip's scrubber still waits on must not hold the next clip's knob
	// (the desktop resets these on every open).
	g_ui_state.scrubValue = 0.0f;
	g_ui_state.scrubActive = false;
	g_ui_state.scrubTarget = -1.0f;
}

// The browser sits over the idle screen, which borrows the flat mode while it shows.
void
show_browser(struct android_app *app)
{
	if (!g_showing_splash.load(std::memory_order_relaxed)) {
		stop_media();
		load_splash(app);
	}
	g_browsing = true;
	g_browser.Refresh();
	g_slide.Reset();
	g_slide_step = 0;
	g_slide_arrived = false;
}

// A file that would not open (#180): say so, and go back to the grid it came from. It used
// to fall back to the idle screen without a word, and a failed swipe left black until Back.
static void
open_failed(struct android_app *app, const std::string &name, const std::string &format)
{
	LOGW("could not open '%s' (%s)", name.c_str(), format.empty() ? "format unknown" : format.c_str());
	if (g_browser_ready.load(std::memory_order_relaxed)) {
		show_browser(app);
	} else {
		load_splash(app);
	}
	if (!g_hud_ready) return;
	std::string msg = "Couldn't open " + (name.empty() ? std::string("the file") : name);
	if (!format.empty()) msg += " \xC2\xB7 " + format;
	mp::ui::ShowTransportToast(g_ui_state, msg, 4.0);
}

// The current press began on the chrome (the seek bar), so its drag is the chrome's.
static bool
press_on_chrome()
{
	if (!g_imgui.Ready()) return false;
	const ImGuiIO &io = ImGui::GetIO();
	return io.MouseDown[0] && io.MouseDownOwned[0];
}

// Whether (x, y) is over the chrome as last drawn.
static bool
chrome_at(float x, float y)
{
	if (!g_imgui.Ready()) return false;
	ImGuiWindow *hovered = nullptr, *under_moving = nullptr;
	ImGui::FindHoveredWindowEx(ImVec2(x, y), false, &hovered, &under_moving);
	return hovered != nullptr;
}

// A touch for the chrome. In the player the TapHandler shows or hides it, and ImGui gets
// only the presses made while it showed, so a tap that brings it back presses nothing.
// Elsewhere (the browser, the idle screen) ImGui gets every touch, and each one shows it.
static void
route_touch(const TouchEvent &e, bool in_player)
{
	static bool to_imgui = false;  // the current press's
	if (!in_player || browser_showing()) {
		g_taps.Show(e.t);
		if (e.action == 0) to_imgui = true;
	} else {
		switch (e.action) {
		case 0: to_imgui = g_taps.Press(e.x, e.y, e.t, chrome_at(e.x, e.y)); break;
		case 1: g_taps.Release(e.x, e.y, e.t); break;
		case 2: g_taps.Move(e.x, e.y, e.t); break;
		default: g_taps.Cancel(e.t); break;  // a cancel, or a second finger
		}
	}
	if (to_imgui && g_hud_ready && !g_ws_layer_unsupported.load(std::memory_order_relaxed))
		g_imgui.PushPointer(e.action, e.x, e.y);
}

// Once a frame, before the atlas draw: hand the swipe its touches and neighbours, open the
// file it asks for, and place the picture and the neighbour's page.
static void
run_slide()
{
	const double now = (double)now_ns() * 1e-9;
	if (g_slide_arrived && g_scene_loaded.load(std::memory_order_relaxed)) {
		g_slide.Reset();
		g_slide_arrived = false;
	}
	static std::vector<TouchEvent> touches;  // static: both queues keep their capacity
	static std::vector<TouchEvent> held;     // the swipe's, while one slides or opens
	touches.clear();
	{
		std::lock_guard<std::mutex> lk(g_touch_mx);
		touches.swap(g_touches);
	}
	const bool in_player = !g_showing_splash.load(std::memory_order_relaxed);
	g_taps.SetSlop(mp::ui::Px(kDragSlop));
	// A still zooms (#180). Its size at fit is what the atlas pass draws (fitFraction).
	const bool can_zoom = in_player && !g_is_video && !browser_showing() &&
	                      g_scene_loaded.load(std::memory_order_relaxed) && !g_slide.Busy();
	if (can_zoom) {
		uint32_t tw = 0, th = 0, tc = 0, tr = 0;
		active_tile_dims(&tw, &th, &tc, &tr);
		float fw = 1.0f, fh = 1.0f;
		SbsRenderer::fitFraction(g_content_aspect.load(std::memory_order_relaxed), tw, th, &fw, &fh);
		g_zoom.SetView((float)g_hud_w, (float)g_hud_h, fw * (float)g_hud_w, fh * (float)g_hud_h);
		g_zoom.SetSlop(mp::ui::Px(kDragSlop));
	} else if (!g_slide.Busy()) {
		g_zoom.Reset();
	}
	// A press that begins on the chrome is the chrome's: tapping the 2D | 3D switch or the (i)
	// twice must not also double-tap zoom the picture. The zoom gets a cancel instead, so a
	// tap on the picture just before cannot pair with it.
	static bool zoom_press = true;
	for (const TouchEvent &e : touches) {
		if (e.action == 0) zoom_press = !(g_taps.Shown(e.t) && chrome_at(e.x, e.y));
		route_touch(e, in_player);
		if (!can_zoom) continue;
		if (zoom_press)
			g_zoom.Touch(e.action, e.x, e.y, e.pointers, e.x1, e.y1, e.t);
		else if (e.action == 0)
			g_zoom.Touch(3, e.x, e.y, e.pointers, e.x1, e.y1, e.t);
	}
	if (in_player && can_zoom && (g_zoom.Zoomed() || g_zoom.Active())) {
		// Zoomed, a finger pans: no swipe.
		held.clear();
		g_slide.Cancel(now);
	} else if (in_player) {
		held.insert(held.end(), touches.begin(), touches.end());
	} else {
		held.clear();
	}
	if (held.size() > 256) held.erase(held.begin(), held.end() - 256);  // a long load: keep the latest
	if (!g_slide.Waiting()) {  // the page shown while a file opens must stay
		int64_t prev = -1, next = -1;  // left as -1 when there is none
		const bool has_prev = in_player && g_browser.NextId(-1, prev);
		const bool has_next = in_player && g_browser.NextId(1, next);
		g_slide.SetNeighbours(has_prev, has_next);
		g_stills.Want(prev, next);
	}
	g_slide.SetMetrics((float)g_hud_w, mp::ui::Px(kDragSlop), mp::ui::Px(kSwipeMin));
	// A swipe made while one slides or opens waits its turn, and ends that slide early.
	if (g_slide.Busy()) {
		if (!held.empty()) g_slide.Hurry();
	} else {
		for (const TouchEvent &e : held) {
			switch (e.action) {
			case 0: g_slide.Press(e.x, e.y); break;
			case 1: g_slide.Release(e.t); break;
			case 2: g_slide.Move(e.x, e.y); break;
			default: g_slide.Cancel(e.t); break;  // a cancel, or a second finger
			}
		}
		held.clear();
	}
	const int step = g_slide.Update(now);
	if (step != 0) g_slide_step = step;
	const int side = g_slide.Neighbour();
	g_sbs.setSlide(g_slide.Offset());
	if (g_hud_w > 0 && g_hud_h > 0)
		g_sbs.setZoom(g_zoom.Zoom(), g_zoom.OffsetX() / (float)g_hud_w, g_zoom.OffsetY() / (float)g_hud_h);
	g_stills.ShowPage(side, g_slide.Offset() + (float)side);
}

// The image now in the renderer is the picture: its layout and the player's state.
static void
show_image(const NeighbourStills::Adopted &a)
{
	apply_layout(a.info.layout, a.width, a.height);
	g_picture = a;
	g_zoom.Reset();
	g_clear_rgb[0] = g_clear_rgb[1] = g_clear_rgb[2] = 0.0f;  // black letterbox for media
	g_is_video = false;
	leave_splash();
	g_scene_loaded.store(true, std::memory_order_relaxed);
	LOGI("Loaded image: %s %dx%d layout=%s (%s)%s", a.name.c_str(), a.width, a.height,
	     mp::LayoutName(a.info.layout), mp::SignalName(a.info.signal),
	     a.convergenceBaked ? ", convergence baked" : "");
}

// The file a finished slide asks for. An image whose still is ready becomes the picture at
// once, one whose still is on its way waits for it, and anything else is opened.
static void
open_slide_step()
{
	const int step = g_slide_step;
	const NeighbourStills::Use use = g_stills.ForOpen(step);
	if (use == NeighbourStills::Use::Wait) return;
	g_slide_step = 0;
	int64_t current = -1;  // the picture being swiped away, when it is an image
	if (!g_is_video && !g_showing_splash.load(std::memory_order_relaxed)) g_browser.NextId(0, current);
	NeighbourStills::Adopted a;
	if (use == NeighbourStills::Use::Adopt && g_stills.Adopt(step, a, current, g_picture)) {
		stop_media();  // whatever played: the still is the picture now
		g_browser.StepTo(step);
		{
			std::lock_guard<std::mutex> lk(g_pick_name_mx);
			g_pick_name = a.name;
		}
		show_image(a);
		g_slide.Reset();
		return;
	}
	const bool opening = g_browser.OpenNext(step);
	LOGI("swipe %s -> %s", step > 0 ? "next" : "previous", opening ? "opening" : "none");
	if (!opening) g_slide.Reset();
}

// Run an on-disk image through the SHARED desktop LifLoader — stereo LIF
// composes to full-SBS with baked reconvergence; a plain image (or any parse
// fallback, incl. mono/1-view LIFs, which are not yet synthesized) displays as
// flat 2D. Runs on the android_main thread (uploadTexture submits Vulkan work).
bool
load_image_file(const std::string &path, const std::string &logical_name)
{
	mp::StillImage still;
	if (!mp::StillImage::Decode(path, logical_name, still)) return false;
	const mp::DecodedImage &img = still.image;
	if (!g_sbs.uploadTexture(img.pixels.data(), (uint32_t)img.width, (uint32_t)img.height)) {
		return false;
	}
	show_image(NeighbourStills::Adopted{still.info, img.width, img.height, logical_name,
	                                    still.convergenceBaked});
	return true;
}

// A picked JPEG/PNG fd: stage it to a file (LifLoader reads paths), then load.
bool
load_picked_image(struct android_app *app, int fd, long long off, long long len)
{
	std::string path = std::string(app->activity->internalDataPath) + "/picked_image";
	if (!mp::StillImage::Stage(fd, off, len, path)) return false;
	std::string name;
	{
		std::lock_guard<std::mutex> lk(g_pick_name_mx);
		name = g_pick_name;
	}
	return load_image_file(path, name.empty() ? path : name);
}


void
handle_session_state(XrSessionState new_state)
{
	g_session_state = new_state;
	switch (new_state) {
	case XR_SESSION_STATE_READY: {
		XrSessionBeginInfo begin = {};
		begin.type = XR_TYPE_SESSION_BEGIN_INFO;
		begin.primaryViewConfigurationType = g_view_config_type;
		XrResult res = xrBeginSession(g_session, &begin);
		log_xr_result("xrBeginSession", res);
		if (res == XR_SUCCESS) {
			g_session_running = true;
		}
		break;
	}
	case XR_SESSION_STATE_STOPPING: {
		XrResult res = xrEndSession(g_session);
		log_xr_result("xrEndSession", res);
		g_session_running = false;
		break;
	}
	case XR_SESSION_STATE_EXITING:
	case XR_SESSION_STATE_LOSS_PENDING:
		g_exit_requested = true;
		break;
	default:
		break;
	}
}

void
poll_xr_events()
{
	for (;;) {
		XrEventDataBuffer ev = {};
		ev.type = XR_TYPE_EVENT_DATA_BUFFER;
		XrResult res = xrPollEvent(g_instance, &ev);
		if (res == XR_EVENT_UNAVAILABLE) {
			break;
		}
		if (res != XR_SUCCESS) {
			log_xr_result("xrPollEvent", res);
			break;
		}
		if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
			const auto *e = reinterpret_cast<const XrEventDataSessionStateChanged *>(&ev);
			if (e->session == g_session) {
				LOGI("session state -> %d", (int)e->state);
				handle_session_state(e->state);
			}
#if defined(MP_HAVE_ANDROID_SURFACE_BINDING) && defined(XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR)
		} else if (ev.type == XR_TYPE_EVENT_DATA_ANDROID_WINDOW_LAYOUT_HINT_DXR) {
			// #1396: the runtime measured the OEM container scale and did the
			// exact-integer search; we own the window, so we apply the answer.
			// Layout is applied by the UI thread, which polls
			// nativeGetWindowLayoutRequest once per Choreographer frame; the
			// buffer override is ours to set here (and re-set after any surface
			// recreate, see apply_hint_buffer_geometry).
			const auto *e = reinterpret_cast<const XrEventDataAndroidWindowLayoutHintDXR *>(&ev);
			if (e->session == g_session) {
				if (e->active) {
					g_hint_layout_w.store(e->layoutSize.width, std::memory_order_relaxed);
					g_hint_layout_h.store(e->layoutSize.height, std::memory_order_relaxed);
					g_hint_buf_w.store(e->bufferSize.width, std::memory_order_relaxed);
					g_hint_buf_h.store(e->bufferSize.height, std::memory_order_relaxed);
					g_hint_apply_fails = 0;
					g_hint_active.store(true, std::memory_order_release);
					LOGI("miniWindow1to1 HINT: scale=%.4f layout %dx%d buffer %dx%d "
					     "physical %d,%d %dx%d",
					     (double)e->scale, e->layoutSize.width, e->layoutSize.height,
					     e->bufferSize.width, e->bufferSize.height,
					     e->physicalRect.offset.x, e->physicalRect.offset.y,
					     e->physicalRect.extent.width, e->physicalRect.extent.height);
					apply_hint_buffer_geometry();
				} else {
					g_hint_active.store(false, std::memory_order_release);
					g_hint_layout_w.store(0, std::memory_order_relaxed);
					g_hint_layout_h.store(0, std::memory_order_relaxed);
					g_hint_buf_w.store(0, std::memory_order_relaxed);
					g_hint_buf_h.store(0, std::memory_order_relaxed);
					ANativeWindow *win = g_app_window.load(std::memory_order_acquire);
					if (win != nullptr) {
						// 0,0 hands the buffer size back to the window.
						ANativeWindow_setBuffersGeometry(win, 0, 0, 0);
					}
					forget_hint_buffer_geometry();
					LOGI("miniWindow1to1 HINT: OFF — restoring layout");
				}
			}
#endif
		} else if (ev.type == XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR) {
			// Retile: the atlas is worst-case sized across modes, so only the per-
			// frame tile geometry (view count, grid, scale) changes here.
			const auto *e = reinterpret_cast<const XrEventDataRenderingModeChangedDXR *>(&ev);
			if (e->session == g_session) {
				bool found = false;
				for (uint32_t i = 0; i < g_mode_count; ++i) {
					if (g_modes[i].modeIndex == e->currentModeIndex) {
						adopt_mode(g_modes[i]);
						found = true;
						break;
					}
				}
				LOGI("rendering mode changed %u -> %u (%s): views=%u tiles=%ux%u scale=%.2f",
				     e->previousModeIndex, e->currentModeIndex, found ? "adopted" : "UNKNOWN index",
				     g_view_count, g_tile_columns, g_tile_rows, g_view_scale_x);
				// The window-space HUD layer is accepted per MODE, not per session: the
				// runtime rejected it in the 1-view splash mode and the fallback then
				// disabled the chrome for the whole run, so the HUD never came back once
				// media loaded. Re-arm it on every mode change; a rejection in the new
				// mode simply re-disables it (one resubmitted frame).
				if (g_ws_layer_unsupported.exchange(false, std::memory_order_relaxed)) {
					LOGI("window-space layer re-armed after the mode change");
				}
			}
		} else if (ev.type == (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR) {
			// display_info v27: the 3D mode was switched live — the table changed, the
			// index did not. Re-read it and re-adopt the active entry: view count, grid
			// and view scale follow (the atlas holds them: v28 worst case).
			const auto *e = reinterpret_cast<const XrEventDataRenderingModeTableChangedDXR *>(&ev);
			dxr::RenderingModeTableChange change;
			if (e->session == g_session && g_pfnEnumModes != nullptr &&
			    dxr::DecodeRenderingModeTableChanged(reinterpret_cast<const XrEventDataBaseHeader *>(&ev),
			                                         &change)) {
				read_rendering_modes();
				for (uint32_t i = 0; i < g_mode_count; ++i) {
					if (g_modes[i].modeIndex == change.activeModeIndex) {
						adopt_mode(g_modes[i]);
						break;
					}
				}
				LOGI("rendering mode table changed (active %u): views=%u tiles=%ux%u scale=%.2f%s",
				     change.activeModeIndex, g_view_count, g_tile_columns, g_tile_rows,
				     g_view_scale_x, change.recreateSwapchains ? " (recreate asked: not implemented)" : "");
			}
		} else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
			g_exit_requested = true;
		}
	}
}

bool
render_frame()
{
	PROF_RESET();
	XrFrameWaitInfo wait_info = {};
	wait_info.type = XR_TYPE_FRAME_WAIT_INFO;
	XrFrameState frame_state = {};
	frame_state.type = XR_TYPE_FRAME_STATE;
	XrResult res = xrWaitFrame(g_session, &wait_info, &frame_state);
	if (res != XR_SUCCESS) {
		log_xr_result("xrWaitFrame", res);
		return false;
	}
	PROF_MARK(PROF_WAIT);
	XrFrameBeginInfo begin_info = {};
	begin_info.type = XR_TYPE_FRAME_BEGIN_INFO;
	res = xrBeginFrame(g_session, &begin_info);
	/*
	 * XR_FRAME_DISCARDED is a SUCCESS code (+9), not an error. Testing
	 * `!= XR_SUCCESS` bailed here WITHOUT calling xrEndFrame — and the runtime
	 * clears its `frame_started` flag ONLY in xrEndFrame. So one discarded
	 * frame latched the session permanently: every later xrBeginFrame returned
	 * XR_FRAME_DISCARDED, this branch skipped xrEndFrame again, and the loop
	 * spun at ~375 calls/sec pegging a core with nothing reaching the screen.
	 * Observed on an NP02J as a hard "app froze" with no crash and no error.
	 *
	 * XR_FAILED() tests result < 0, so a discard now falls through and we still
	 * reach xrEndFrame, which is what lets the runtime recover. Rendering is
	 * separately gated on frame_state.shouldRender.
	 */
	if (XR_FAILED(res)) {
		log_xr_result("xrBeginFrame", res);
		return false;
	}
	PROF_MARK(PROF_BEGIN);

	// Pull the latest decoded video frame (if any) and upload its YUV planes —
	// the GPU does the BT.709 convert + per-eye downscale in sbs.frag. First
	// frame flips g_scene_loaded so the render block below engages.
	if (g_is_video) {
		// Zero-copy: import the decoder's latest AHardwareBuffer and sample it via
		// the ycbcr conversion (no CPU plane upload). nullptr = no new frame, keep
		// showing the previous one (the renderer holds the last import).
		// Which video frame belongs on THIS display time is decided against
		// frame_state.predictedDisplayTime (#54), not by a sleep in the decode
		// thread. acquireLatestBuffer() is the pre-fix path, kept behind the
		// kill switch because its buffers carry no usable PTS.
		int vw = 0, vh = 0;
		AHardwareBuffer *ahb =
		    g_video.legacyPacing()
		        ? g_video.acquireLatestBuffer(&vw, &vh)
		        : g_video.acquireFrameForDisplayTime(
		              (int64_t)frame_state.predictedDisplayTime, &vw, &vh);
		g_cadence.tick(ahb != nullptr, frame_state);
		if (g_stereo_dual) {
			// ── Two-track stereo (#64) ──
			// Runs on EVERY tick, not only on ticks where the master advanced. The
			// slave can only advance one frame per acquire (the occupancy gate lets it
			// release only once the consumer has taken the previous frame), so polling
			// it solely on master advances caps its catch-up rate at exactly one frame
			// per master frame -- which means a lag, once opened, NEVER closes. It
			// opens routinely: the first few ticks of a session are slow and the master
			// skips several frames while the slave is still on its first. Calling every
			// tick lets the slave gain ground on the ticks the master idles, and the
			// held-match fast path makes a call with nothing to do nearly free.
			if (ahb) {
				g_left_ahb = ahb;
				g_left_w = vw;
				g_left_h = vh;
			}
			bool bound = false;
			{
				// The master decides the instant; the right eye is fetched by that
				// exact PTS. A miss is NOT a reason to tear: keep whatever right eye
				// is already imported and re-pair next tick.
				const int64_t pts = g_video.lastPresentedPtsUs();
				int rw = 0, rh = 0;
				AHardwareBuffer *ahbR =
				    pts >= 0 ? g_video_right.acquireFrameByPts(pts, &rw, &rh) : nullptr;

				// DISCONTINUITY RESYNC. The master's presented PTS normally steps by
				// one frame; anything bigger means it went somewhere else -- it wrapped
				// at EOF (its own decoder re-seeks itself there, the slave has no clock
				// to notice with), or something moved it that did not go through the
				// transport actions. Re-seek the slave onto the master's CURRENT
				// position rather than to 0: that is right for a wrap (position ~ 0)
				// and right for a jump (position = wherever it landed), whereas a
				// hardcoded 0 would fight a genuine backward seek that the transport
				// had already forwarded correctly.
				//
				// The threshold has to sit above any legitimate frame step (~33 ms at
				// 30 fps) and below a wrap; 500 ms is ~15 frames and is also the
				// keyframe interval of a vendor-camera capture, so the re-seek is cheap.
				constexpr int64_t kResyncJumpUs = 500'000;
				if (g_dual_prev_pts >= 0 && pts >= 0 &&
				    (pts - g_dual_prev_pts > kResyncJumpUs ||
				     g_dual_prev_pts - pts > kResyncJumpUs)) {
					LOGI("[LVF] master jumped %lld -> %lld us — resyncing the right eye",
					     (long long)g_dual_prev_pts, (long long)pts);
					g_video_right.seekTo((double)pts / 1e6);
					++g_dual_resync;
				}
				g_dual_prev_pts = pts;

				if (ahbR != nullptr && g_left_ahb != nullptr) {
					// Pair against the CACHED left, which equals `ahb` whenever the
					// master advanced this tick and is the frame still on screen when
					// it did not -- so a right eye that arrives on an idle tick is
					// shown immediately instead of waiting for the next master frame.
					bound = g_sbs.setVideoAhbStereo(g_left_ahb, (uint32_t)g_left_w,
					                                (uint32_t)g_left_h, ahbR, (uint32_t)rw,
					                                (uint32_t)rh);
				} else if (ahb != nullptr) {
					// Count a miss only when the master actually advanced; an idle tick
					// with no twin is not a dropped pairing, it is just an idle tick.
					++g_dual_miss;
				}
				if (!bound) {
					// Either no twin this tick or the stereo bind failed. Rebinding the
					// left buffer alone would DROP the previously bound right eye
					// (setVideoAhb clears the dual flag), so only do that while no
					// right eye has ever been bound -- otherwise hold the whole pair
					// for one more frame, which shows the previous stereo pair rather
					// than flashing to flat.
					if (!g_sbs.stereoDual() && g_left_ahb != nullptr) {
						bound = g_sbs.setVideoAhb(g_left_ahb, (uint32_t)g_left_w,
						                          (uint32_t)g_left_h);
					} else {
						bound = true;  // keep the pair already bound
					}
				}
				// Convergence rides the master's PTS, sampled fresh every frame so a
				// scrub or a wrap lands on the right value immediately.
				g_sbs.setConvergence(
				    (g_apply_convergence && pts >= 0)
				        ? mp::LvfProbeAndroid::ConvergenceAt(g_convergence, pts)
				        : 0.0f);
				{
					// Once-a-second state line, only under debug.dxr.mp.pair_diag (the
					// [PAIR] trace's prop) — a shipping demo must not log per second.
					static int dualDiagOn = -1;
					if (dualDiagOn < 0) {
						char dp[PROP_VALUE_MAX] = {};
						dualDiagOn = (__system_property_get("debug.dxr.mp.pair_diag", dp) > 0 &&
						              dp[0] == '1') ? 1 : 0;
					}
					static uint32_t dualDiagTick = 0;
					if (dualDiagOn && (++dualDiagTick % 60) == 1) {
						LOGI("[LVF] state: pts=%lld ahbL=%d ahbR=%d bound=%d stereoDual=%d mono=%d "
						     "layout=%s conv=%.4f",
						     (long long)pts, (int)(ahb != nullptr), (int)(ahbR != nullptr), (int)bound,
						     (int)g_sbs.stereoDual(), (int)g_image_mono, mp::LayoutName(g_layout),
						     g_sbs.convergence());
					}
				}
			}
			// Aspect + first-frame gating still belong to the MASTER: they describe the
			// stream, and an idle tick says nothing new about it.
			if (bound && ahb != nullptr) {
				// Per-eye display aspect follows the resolved layout (#45):
				// half SBS stretches each eye back to the full-frame aspect,
				// full SBS is (w/2)/h, mono is w/h with both eyes sampling all,
				// Dual is w/h because each track already carries ONE full view.
				if (vh > 0) {
					g_content_aspect.store(g_layout == mp::StereoLayout::SbsFull
					                           ? ((float)vw * 0.5f) / (float)vh
					                           : (float)vw / (float)vh,
					                       std::memory_order_relaxed);
				}
				leave_splash();
				g_scene_loaded.store(true, std::memory_order_relaxed);
			}
		} else if (ahb) {
			// A camera clip's convergence rides the presented frame's PTS, like a two-track
			// file's; the renderer wants a fraction of the view width, twice the per-eye
			// shift (the unit sbs_renderer.h documents). Every other clip: 0.
			if (g_dxr_clip) {
				const int64_t pts = g_video.lastPresentedPtsUs();
				const float shift = pts >= 0 ? g_dxr_curve.ShiftAt(pts, g_dxr_static_shift) : g_dxr_static_shift;
				g_sbs.setConvergence(2.0f * shift);
			} else {
				g_sbs.setConvergence(0.0f);
			}
			if (g_sbs.setVideoAhb(ahb, (uint32_t)vw, (uint32_t)vh)) {
				if (vh > 0) {
					g_content_aspect.store(g_layout == mp::StereoLayout::SbsFull
					                           ? ((float)vw * 0.5f) / (float)vh
					                           : (float)vw / (float)vh,
					                       std::memory_order_relaxed);
				}
				leave_splash();
				g_scene_loaded.store(true, std::memory_order_relaxed);
			}
		}
		// The transport chrome is the shared ImGui HUD now (fill_transport_state
		// + BuildTransportUI below); nothing to push into the content renderer.
	}
	PROF_MARK(PROF_UPLOAD);

	// ── ImGui chrome ─────────────────────────────────────────────────────
	// Same widget code as the desktop (ui::BuildTransportUI), rendered into the
	// HUD swapchain and composited by the runtime as a window-space layer.
	XrCompositionLayerWindowSpaceDXR hud_layer = {};
	bool hud_active = false;
	// "Available" is about whether the chrome EXISTS this session, not whether we
	// drew it this frame — a frame the runtime told us to skip must not make the
	// app forget it has an Open button.
	const bool chrome_available = g_hud_ready && g_imgui.Ready() &&
	                              !g_ws_layer_unsupported.load(std::memory_order_relaxed);
	// Records the chrome into the FRAME command buffer, right after the atlas pass
	// (INV-4.10: one submit per frame — no second submit+wait for the HUD any more).
	// Called with the atlas image acquired; returns true when it acquired a HUD
	// image, which the caller releases only AFTER g_sbs.endFrame() has submitted.
	auto record_hud = [&]() -> bool {
		if (!chrome_available) return false;
		fill_transport_state();
		const bool browsing = browser_showing();
		// Skip the whole HUD path when nothing is visible — steady playback must
		// cost nothing. Same gate as the desktop.
		const bool anything_visible = browsing || g_ui_state.fadeAlpha > 0.001f ||
		                              g_ui_state.toastAlpha > 0.001f ||
		                              g_ui_state.transitionAlpha > 0.001f;
		if (!anything_visible) return false;
		// Follow the window's pixel size (rotation, freeform resize) so the UI stays 1:1.
		// Rare, so idle the device rather than track which frame still uses the old images.
		uint32_t want_w = 0, want_h = 0;
		hud_target_size(&want_w, &want_h);
		if (want_w != g_hud_w || want_h != g_hud_h) {
			vkDeviceWaitIdle(g_vk_device);
			if (!create_hud_swapchain() ||
			    !g_imgui.RecreateTarget(g_hud_format, g_hud_w, g_hud_h, g_hud_vk_images))
				return false;
		}
		XrSwapchainImageAcquireInfo hacq = {};
		hacq.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
		uint32_t hud_idx = 0;
		if (xrAcquireSwapchainImage(g_hud_swapchain, &hacq, &hud_idx) != XR_SUCCESS) return false;
		XrSwapchainImageWaitInfo hwait = {};
		hwait.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
		hwait.timeout = XR_INFINITE_DURATION;
		if (xrWaitSwapchainImage(g_hud_swapchain, &hwait) == XR_SUCCESS) {
			// The HUD IS the tile, so the remap is the identity rect.
			g_imgui.BeginFrame((float)g_hud_w, (float)g_hud_h, 0.0f, 0.0f, 1.0f, 1.0f);
			if (browsing) {
				const mp::browser::MediaBrowser::Action act = g_browser.Build();
				if (act == mp::browser::MediaBrowser::Action::OtherFiles)
					g_open_picker_request.store(true, std::memory_order_relaxed);
				else if (act == mp::browser::MediaBrowser::Action::Opened)
					open_fresh("grid");  // picked from the browser, not swiped to (#252)
				mp::ui::BuildTransportToast(g_ui_state);  // e.g. a file that would not open
				g_browser.RecordUploads(g_sbs.frameCmd());
			} else {
				mp::ui::BuildTransportUI(g_ui_state, g_ui_actions);
			}
			g_imgui.RenderToHud(hud_idx, g_sbs.frameCmd());
			hud_active = true;
		}
		return true;  // acquired: always released, even if the wait failed
	};

	XrCompositionLayerProjectionView projection_views[kMaxViews] = {};
	uint32_t submit_views = 0;  // views RENDERED (the active mode's, clamped)
	uint32_t layer_views = 0;   // views the layer CARRIES: every located one (ADR-041)
	bool rendered = false;
	if (frame_state.shouldRender && (g_scene_loaded.load(std::memory_order_relaxed) || g_slide.Waiting()) &&
	    !g_pick_pending.load(std::memory_order_relaxed)) {
		XrViewState view_state = {};
		view_state.type = XR_TYPE_VIEW_STATE;
		XrViewLocateInfo locate_info = {};
		locate_info.type = XR_TYPE_VIEW_LOCATE_INFO;
		locate_info.viewConfigurationType = g_view_config_type;
		locate_info.displayTime = frame_state.predictedDisplayTime;
		locate_info.space = g_app_space;

		// Minimal display rig (see the rig globals): identity pose, factors=1 —
		// chained only after the plain locate path proves invalid on this
		// runtime. Exists purely to obtain valid views to submit; the SBS blit
		// itself never reads pose/fov, so no depth/vHeight tuning applies.
		XrDisplayRigDXR rig = {};
		rig.type = XR_TYPE_DISPLAY_RIG_DXR;
		rig.pose.orientation = {0, 0, 0, 1};
		rig.pose.position = {0, 0, 0};
		rig.virtualDisplayHeight = 1.0f;
		rig.ipdFactor = 1.0f;
		rig.parallaxFactor = 1.0f;
		rig.perspectiveFactor = 1.0f;
		// Viewer-independent content (display_info v25): see g_display_info_spec.
		XrViewLocateFixedViewerDXR fixed_viewer = {};
		fixed_viewer.type = XR_TYPE_VIEW_LOCATE_FIXED_VIEWER_DXR;
		fixed_viewer.fixedViewer = XR_TRUE;
		if (g_display_info_spec >= 25) {
			locate_info.next = &fixed_viewer;
		}
		if (g_use_rig) {
			rig.next = locate_info.next;
			locate_info.next = &rig;
		}

		XrView views[kMaxViews] = {};
		for (uint32_t i = 0; i < kMaxViews; ++i) {
			views[i].type = XR_TYPE_VIEW;
		}
		uint32_t located = 0;
		// Capacity is the FULL views[] array (kMaxViews == the runtime's
		// XRT_MAX_VIEWS), never g_max_view_count: the two agreed only by
		// accident, and under-declaring the capacity is how a Quad mode used to
		// come back short.
		res = xrLocateViews(g_session, &locate_info, &view_state, kMaxViews, &located, views);
		PROF_MARK(PROF_LOCATE);
		constexpr XrViewStateFlags kValidFlags =
		    XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
		// A SHORT locate is no longer fatal. It used to be: `located >=
		// g_view_count` failing left submit_views 0 -> layerCount 0 -> a
		// permanently black panel with nothing logged (runtime #1486). Now we
		// submit what we actually have and say so once.
		const bool views_valid = res == XR_SUCCESS && located > 0 &&
		                         (view_state.viewStateFlags & kValidFlags) == kValidFlags;
		if (views_valid) {
			DXR_HW_DBG_ONCE("first valid xrLocateViews (rig=%d)", (int)g_use_rig);
			g_invalid_locate_count = 0;

			// Per-orientation tile dims (ADR-026): a sub-rect of the fixed
			// worst-case atlas. render_w/h drive both the render viewport and the
			// submitted imageRect so the weave reads the correct tile.
			uint32_t render_w = 0, render_h = 0, cols = 0, rows = 0;
			active_tile_dims(&render_w, &render_h, &cols, &rows);

			// Submit min(active mode, located, atlas tiles). Each element is a
			// real ceiling: the mode says what the weave wants, the locate says
			// what poses exist, and cols*rows is how many tiles the single atlas
			// swapchain actually has -- writing past it would alias tile 0.
			const uint32_t tiles = (cols && rows) ? cols * rows : 1u;
			submit_views = g_view_count;
			if (located < submit_views) {
				submit_views = located;
			}
			if (tiles < submit_views) {
				submit_views = tiles;
			}
			if (submit_views > kMaxViews) {
				submit_views = kMaxViews;
			}
			if (submit_views != g_view_count && !g_warned_view_clamp) {
				g_warned_view_clamp = true;
				LOGE("submitting %u views, active mode wants %u (located=%u tiles=%ux%u, "
				     "view config %s) -- the weave will be wrong; this is the #1486 shape",
				     submit_views, g_view_count, located, cols, rows,
				     DxrViewConfigTypeName(g_view_config_type));
			}

			// SINGLE atlas swapchain: one acquire, one tiled render pass (all
			// views), one release.
			XrSwapchainImageAcquireInfo acq = {};
			acq.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
			uint32_t img_idx = 0;
			res = xrAcquireSwapchainImage(g_atlas.swapchain, &acq, &img_idx);
			if (res == XR_SUCCESS) {
				XrSwapchainImageWaitInfo wait_img = {};
				wait_img.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
				wait_img.timeout = XR_INFINITE_DURATION;
				res = xrWaitSwapchainImage(g_atlas.swapchain, &wait_img);
			}
			PROF_MARK(PROF_ACQUIRE);
			if (res == XR_SUCCESS) {
				const float aC = g_content_aspect.load(std::memory_order_relaxed);
				run_slide();
				auto draw_atlas = [&] {
					g_sbs.drawAtlas(g_atlas.images[img_idx].image, g_atlas.width, g_atlas.height,
					                render_w, render_h, cols, rows, submit_views, aC, g_image_mono,
					                g_clear_rgb);
				};
				bool hud_held = false;
				if (browser_showing()) {
					// The browser lays the grid out first, so the 3D grid's tiles are drawn at
					// the rects of THIS frame's HUD (#180). Without its tiles (flat filter, the
					// panel not in 3D yet, no HUD this frame) the atlas is drawn as usual.
					request_browser_mode();
					g_browser.SetStereo(grid_stereo(), stereo_view_scale());
					hud_held = record_hud();
					if (!hud_active ||
					    !g_grid.draw(g_sbs.frameCmd(), g_atlas.images[img_idx].image, g_atlas.width,
					                 g_atlas.height, render_w, render_h, cols, submit_views,
					                 g_browser.Stereo()))
						draw_atlas();
				} else {
					draw_atlas();
					hud_held = record_hud();
				}
				// The frame's ONE vkQueueSubmit (atlas + HUD), no wait — and BEFORE
				// either image is released: the runtime composes on this same queue,
				// so our work must be queued ahead of it (INV-4.10).
				g_sbs.endFrame();
				if (hud_held) {
					XrSwapchainImageReleaseInfo hrel = {};
					hrel.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
					xrReleaseSwapchainImage(g_hud_swapchain, &hrel);
				}

				XrSwapchainImageReleaseInfo rel = {};
				rel.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
				res = xrReleaseSwapchainImage(g_atlas.swapchain, &rel);
			}
			PROF_MARK(PROF_DRAW);
			if (res == XR_SUCCESS) {
				for (uint32_t i = 0; i < submit_views; ++i) {
					const uint32_t tile_x = cols ? (i % cols) : 0;
					const uint32_t tile_y = cols ? (i / cols) : 0;
					projection_views[i].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
					projection_views[i].pose = views[i].pose;
					projection_views[i].fov = views[i].fov;
					projection_views[i].subImage.swapchain = g_atlas.swapchain;
					projection_views[i].subImage.imageRect.offset = {(int32_t)(tile_x * render_w),
					                                                  (int32_t)(tile_y * render_h)};
					projection_views[i].subImage.imageRect.extent = {(int32_t)render_w,
					                                                  (int32_t)render_h};
					projection_views[i].subImage.imageArrayIndex = 0;
				}
				// ADR-041 (runtime #1612): under PRIMARY_MULTIVIEW_DXR the layer
				// must carry EVERY located view. A 2D mode renders one view;
				// submitting only that one is rejected by xrEndFrame and the
				// panel keeps the last woven 3D frame. Alias the unrendered tail
				// onto view 0's tile — the runtime ignores inactive views' pixels.
				layer_views = located < kMaxViews ? located : kMaxViews;
				if (layer_views > submit_views) {
					DxrAliasInactiveViews(projection_views, views, layer_views, submit_views);
				} else {
					layer_views = submit_views;
				}
				rendered = true;
			} else {
				log_xr_result("atlas acquire/wait/release", res);
			}
		} else {
			// Plain locate returning no valid poses is the known OOP gap
			// (runtime#540): auto-enable the minimal rig once, then keep quiet.
			g_invalid_locate_count++;
			if (g_invalid_locate_count <= 3 || (g_invalid_locate_count % 120) == 0) {
				LOGI("xrLocateViews invalid (res=%d located=%u flags=0x%llx rig=%d count=%d)",
				     (int)res, located, (unsigned long long)view_state.viewStateFlags,
				     (int)g_use_rig, g_invalid_locate_count);
			}
			if (!g_use_rig && g_view_rig_enabled &&
			    g_invalid_locate_count >= kInvalidLocateThreshold) {
				g_use_rig = true;
				LOGW("plain xrLocateViews invalid for %d frames -> enabling minimal "
				     "XrDisplayRigDXR (identity pose, factors=1)",
				     kInvalidLocateThreshold);
			}
		}
	}

	if (g_pending_tap.exchange(false, std::memory_order_relaxed)) {
		// A clean tap, adjudicated here because this is where ImGui state is safe to
		// read. Two cases, and the distinction is WHETHER THERE IS ANYTHING TO REVEAL:
		//
		//  * Nothing loaded (the idle splash) — tapping anywhere opens the picker,
		//    which is the pre-chrome behaviour and the only sensible one: the whole
		//    screen is an invitation, and making the user find the Open button inside
		//    a bar that only appears after a first tap is two taps for no reason.
		//    A tap that ImGui claimed (the Open button itself, or any widget) is NOT
		//    ours — firing on it too would launch the picker twice.
		//  * Media loaded: the tap is the TapHandler's (route_touch), which shows or
		//    hides the chrome.
		//
		// chrome_available still gates the no-chrome path so a tap before the first
		// frame (or on a runtime without window-space layers) cannot fire it twice.
		const bool has_media = !g_showing_splash.load(std::memory_order_relaxed) &&
		                       (g_scene_loaded.load(std::memory_order_relaxed) || g_is_video);
		// No WantCaptureMouse gate on the empty splash: g_open_picker_request is a
		// single flag that Java consumes once, so a tap on the Open button setting it
		// twice is harmless, whereas a false-positive capture (any hovered window,
		// a button still held from the trickled DOWN event) swallowed the gesture.
		if (!chrome_available) {
			if (!g_is_video) g_open_picker_request.store(true, std::memory_order_relaxed);
		} else if (!has_media && !browser_showing()) {
			(g_browser_ready.load(std::memory_order_relaxed) ? g_browser_request : g_open_picker_request)
			    .store(true, std::memory_order_relaxed);
		}
		LOGI("tap: has_media=%d chrome=%d imgui_capture=%d -> picker=%d", (int)has_media,
		     (int)chrome_available, (int)g_imgui.WantCaptureMouse(),
		     (int)g_open_picker_request.load(std::memory_order_relaxed));
	}

	// A press on the chrome is the chrome's. Checked after the HUD frame: ImGui has seen the
	// press by now.
	if (press_on_chrome()) g_slide.Cancel((double)now_ns() * 1e-9);

	XrCompositionLayerProjection projection_layer = {};
	projection_layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
	projection_layer.space = g_app_space;
	projection_layer.viewCount = layer_views;
	projection_layer.views = projection_views;
	if (hud_active) {
		hud_layer.type = (XrStructureType)XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
		hud_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
		hud_layer.subImage.swapchain = g_hud_swapchain;
		hud_layer.subImage.imageRect.offset = {0, 0};
		hud_layer.subImage.imageRect.extent = {(int32_t)g_hud_w, (int32_t)g_hud_h};
		hud_layer.subImage.imageArrayIndex = 0;
		// Fractions of the per-eye tile; the HUD IS the tile, so fill it.
		hud_layer.x = 0.0f;
		hud_layer.y = 0.0f;
		hud_layer.width = 1.0f;
		hud_layer.height = 1.0f;
		// Screen plane, matching the desktop's kHudDisparity — so a tap lands on the
		// same pixel in both eyes, and the bar's perceived depth is unchanged from
		// the old in-tile overlay.
		hud_layer.disparity = 0.0f;
	}
	const XrCompositionLayerBaseHeader *layers[2] = {
	    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projection_layer),
	    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&hud_layer)};

	XrFrameEndInfo end_info = {};
	end_info.type = XR_TYPE_FRAME_END_INFO;
	end_info.displayTime = frame_state.predictedDisplayTime;
	end_info.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	end_info.layerCount = rendered ? (hud_active ? 2u : 1u) : 0u;
	end_info.layers = rendered ? layers : nullptr;
	PROF_RESET();  // exclude the trivial projection-layer setup from 'end'
	res = xrEndFrame(g_session, &end_info);
	if (res == XR_ERROR_LAYER_INVALID && hud_active) {
		// The runtime won't take a window-space layer from this session. Disable the
		// chrome for the run and RESUBMIT without it — a skipped xrEndFrame would
		// leave frame_started set and wedge the loop (the #1394 shape).
		g_ws_layer_unsupported.store(true, std::memory_order_relaxed);
		LOGW("window-space layer rejected by the runtime — ImGui chrome disabled this session");
		end_info.layerCount = 1;
		res = xrEndFrame(g_session, &end_info);
	}
	if (res != XR_SUCCESS) {
		log_xr_result("xrEndFrame", res);
		return false;
	}
	PROF_MARK(PROF_END);

	g_frame_count++;
	if ((g_frame_count % 120) == 0) {
		static auto last = std::chrono::steady_clock::now();
		auto now = std::chrono::steady_clock::now();
		double ms = std::chrono::duration<double, std::milli>(now - last).count() / 120.0;
		last = now;
		LOGI("frame %llu  ~%.1f ms/frame (%.1f fps)", (unsigned long long)g_frame_count,
		     ms, ms > 0.0 ? 1000.0 / ms : 0.0);
		// Runtime's own frame-pacing view: predictedDisplayPeriod = the period it
		// THINKS it runs at; dDisplayTime = actual spacing of predicted display
		// times across this 120-frame window (catches a compositor that can't hit
		// its own period). Tells us configured-cap vs work-bound.
		static XrTime s_last_disp = 0;
		const double period_ms = frame_state.predictedDisplayPeriod / 1.0e6;
		const double ddisp_ms = s_last_disp ? (double)(frame_state.predictedDisplayTime - s_last_disp) /
		                                          1.0e6 / 120.0
		                                    : 0.0;
		s_last_disp = frame_state.predictedDisplayTime;
		LOGI("PACE predictedPeriod=%.2f ms (%.1f Hz)  avg dDisplayTime=%.2f ms  shouldRender=%d",
		     period_ms, period_ms > 0 ? 1000.0 / period_ms : 0.0, ddisp_ms,
		     (int)frame_state.shouldRender);
		if (g_is_video) {
			static uint32_t s_last_dropped = 0;
			const uint32_t dropped = g_video.droppedLate();
			char pair[192] = {0};
			if (g_stereo_dual) {
				// discard is split by SIGN because the two halves have opposite
				// causes and opposite fixes: `old` = the twin arrived after the
				// master had passed it (the slave is running BEHIND, decode-limited
				// -- throttling cannot help), `fut` = the twin was a clip-length
				// ahead (the slave lapped the master). `lead` is the slave's current
				// media-time distance ahead of the master, signed.
				std::snprintf(pair, sizeof(pair),
				              "  pair: matched=%u miss=%u (held/pending) discard=%u "
				              "(old=%u fut=%u) resync=%u lead=%lldus q=%d readErr=%u/%u",
				              g_video_right.pairedFrames(), g_dual_miss,
				              g_video_right.unpairedFrames(), g_video_right.unpairedOld(),
				              g_video_right.unpairedFuture(), g_dual_resync,
				              (long long)g_video_right.slaveLeadUs(),
				              g_video_right.queuedUnacquired(), g_video.readErrors(),
				              g_video_right.readErrors());
			} else {
				std::snprintf(pair, sizeof(pair), "  readErr=%u", g_video.readErrors());
			}
			g_cadence.log_and_reset(dropped - s_last_dropped, pair);
			s_last_dropped = dropped;
			LOGI("AUDIO xruns=%d write_errors=%u read_errors=%u watchdog=%u", g_audio.xrunCount(),
			     g_audio.writeErrors(), g_audio.readErrors(), g_audio.watchdogFires());
		}
#if MP_PROFILE
		prof_log(g_frame_count, ms);
#endif
	}
	return true;
}

void
destroy_all()
{
	stop_dual();  // right-eye decoder FIRST: it keeps station against g_video
	g_video.stop();
	g_audio.stop();
	if (g_vk_device != VK_NULL_HANDLE) {
		vkDeviceWaitIdle(g_vk_device);
	}
	// The thumbnail atlas and the HUD live on this VkDevice. A re-entered android_main (same
	// process) initializes both again on the new device. The atlas frees ImGui descriptors,
	// so it goes first.
	g_browser_ready.store(false, std::memory_order_relaxed);
	g_stills.Shutdown();
	g_browser.Shutdown();
	g_imgui.Shutdown();
	g_hud_ready = false;
	g_grid.cleanup();
	g_grid_ready = false;
	if (g_sbs_ready) {
		g_sbs.cleanup();
		g_sbs_ready = false;
	}
	if (g_session != XR_NULL_HANDLE) {
		xrDestroySession(g_session);
		g_session = XR_NULL_HANDLE;
	}
	if (g_atlas.swapchain != XR_NULL_HANDLE) {
		xrDestroySwapchain(g_atlas.swapchain);
		g_atlas.swapchain = XR_NULL_HANDLE;
	}
	if (g_hud_swapchain != XR_NULL_HANDLE) {
		xrDestroySwapchain(g_hud_swapchain);
		g_hud_swapchain = XR_NULL_HANDLE;
	}
	if (g_app_space != XR_NULL_HANDLE) {
		xrDestroySpace(g_app_space);
		g_app_space = XR_NULL_HANDLE;
	}
	if (g_vk_device != VK_NULL_HANDLE) {
		vkDestroyDevice(g_vk_device, nullptr);
		g_vk_device = VK_NULL_HANDLE;
	}
	if (g_vk_instance != VK_NULL_HANDLE) {
		vkDestroyInstance(g_vk_instance, nullptr);
		g_vk_instance = VK_NULL_HANDLE;
	}
	if (g_instance != XR_NULL_HANDLE) {
		xrDestroyInstance(g_instance);
		g_instance = XR_NULL_HANDLE;
	}
	// Reset the per-instance state so a rebuild (picker round-trip) starts
	// clean — destroy_all used to run only on process exit, where this didn't
	// matter.
	g_session_running = false;
	g_session_state = XR_SESSION_STATE_UNKNOWN;
	g_exit_requested = false;
	g_scene_loaded.store(false, std::memory_order_relaxed);
	g_swapchain_format = VK_FORMAT_UNDEFINED;
	g_atlas.width = 0;
	g_atlas.height = 0;
	g_atlas.image_count = 0;
	g_use_rig = false;
	g_invalid_locate_count = 0;
}

// The full bring-up chain, ending on the idle screen (nothing auto-plays).
// Runs on first APP_CMD_INIT_WINDOW and again after a picker-driven teardown.
bool
bring_up(struct android_app *app)
{
	bool ok =
	    create_instance(app) &&
	    query_system_and_graphics_reqs() &&
	    create_vulkan_instance() &&
	    pick_physical_device() &&
	    create_vulkan_device() &&
	    create_session() &&
	    query_display_info_and_modes() &&  // BEFORE create_swapchains (atlas sizing needs it)
	    create_swapchains() &&
	    create_reference_space() &&
	    sbs_init();
	if (ok) {
		// Non-fatal: without it the app plays fine, just with no chrome.
		hud_init();
		if (g_hud_ready && !g_browser_ready.load(std::memory_order_relaxed)) {
			g_browser_ready.store(
			    g_browser.Initialize(&mp::browser::AndroidMediaProvider::Instance(), g_vk_phys_device,
			                         g_vk_device, frames_in_flight(),
			                         std::string(app->activity->internalDataPath) + "/stereo_verdicts.txt"),
			    std::memory_order_relaxed);
			if (g_browser_ready.load(std::memory_order_relaxed))  // View options > "Show file names"
				g_browser.SetNamesPrefsFile(std::string(app->activity->internalDataPath) + "/browser_names.txt");
			if (g_browser_ready.load(std::memory_order_relaxed)) {  // the 3D grid's photo pairs (#180)
				// Kept between launches in Context.getCacheDir()/stereo_thumbs: the files dir's
				// sibling "cache" (both under the app's data dir), which the OS may clear.
				std::string files = app->activity->internalDataPath ? app->activity->internalDataPath : "";
				const size_t slash = files.find_last_of('/');
				const std::string pairDir =
				    slash == std::string::npos ? std::string() : files.substr(0, slash) + "/cache/stereo_thumbs";
				g_browser.SetPairMaker(&mp::browser::AndroidMediaProvider::DecodeJpegScaled,
				                       &mp::browser::AndroidMediaProvider::ReadFileAt,
				                       &mp::browser::AndroidMediaProvider::CloseFile, pairDir);
			}
			if (g_browser_ready.load(std::memory_order_relaxed))
				g_stills.Initialize(&mp::browser::AndroidMediaProvider::Instance(), &g_sbs,
				                    std::string(app->activity->internalDataPath) + "/still_image",
				                    g_hud_w < g_hud_h ? g_hud_w : g_hud_h, kStillMaxSide);
		}
	}
	if (!ok) {
		LOGI("Bring-up failed; see logs.");
		return false;
	}
	// Debug/perf hook: `setprop debug.dxr.mp.file /path/to/clip_2x1.mp4` auto-opens
	// that clip at bring-up (app-readable path, e.g. the externalDataPath), so perf
	// iteration doesn't need the SAF picker round-trip each cycle. Empty (default)
	// → the normal idle splash. NOT a behaviour change for end users.
	char dbgFile[PROP_VALUE_MAX] = {0};
	// Set the A/V master clock BEFORE openPath (it starts the video decode
	// thread, which reads the clock). g_audio is silent if the clip has no audio
	// track; clockSeconds() then stays -1 and the video paces on its wall clock.
	g_video.setMasterClock(AudioPlayer::clockThunk, &g_audio);
	// The hook accepts images too (JPEG/PNG by extension), so the image
	// resolution path can be exercised without the SAF picker.
	auto dbg_is_image = [](const char *f) {
		const size_t n = std::strlen(f);
		auto ends = [&](const char *ext) {
			const size_t e = std::strlen(ext);
			return n >= e && strcasecmp(f + n - e, ext) == 0;
		};
		return ends(".jpg") || ends(".jpeg") || ends(".png");
	};
	if (__system_property_get("debug.dxr.mp.file", dbgFile) > 0 && dbgFile[0] != '\0' &&
	    dbg_is_image(dbgFile)) {
		if (load_image_file(dbgFile, dbgFile)) {
			g_taps.Wake((double)now_ns() * 1e-9);
			LOGI("DEBUG auto-load (image): %s", dbgFile);
		}
	} else if (dbgFile[0] != '\0' && (g_lvf_dbg = open_dual_if_lvf(dbgFile, -1, 0, 0, dbgFile),
	                                  g_lvf_dbg != LvfOpen::NotLvf || g_video.openPath(dbgFile))) {
		g_audio.openPath(dbgFile);  // own fd; no-op if no audio track
		g_is_video = true;
		leave_splash();
		if (g_lvf_dbg == LvfOpen::Dual) {
			apply_layout(mp::StereoLayout::Dual, g_video.width(), g_video.height());
		} else if (g_lvf_dbg == LvfOpen::FlatLeft) {
			apply_layout(mp::StereoLayout::Mono, g_video.width(), g_video.height());
		} else {
			apply_layout(resolve_video_layout(dbgFile, g_video.width(), g_video.height(), -1, 0, 0,
			                                  dbgFile)
			                 .layout,
			             g_video.width(), g_video.height());
		}
		g_clear_rgb[0] = g_clear_rgb[1] = g_clear_rgb[2] = 0.0f;  // black letterbox
		g_taps.Wake((double)now_ns() * 1e-9);
		LOGI("DEBUG auto-load: %s (layout %s)", dbgFile, mp::LayoutName(g_layout));
	} else {
		// Start on the browser, over the idle splash (#180). Without a HUD there is no
		// browser, and a tap on the splash opens the SAF picker.
		load_splash(app);
		if (g_browser_ready.load(std::memory_order_relaxed)) show_browser(app);
	}
	LOGI("Bring-up complete.");
	return true;
}

void
handle_cmd(struct android_app *app, int32_t cmd)
{
	switch (cmd) {
	case APP_CMD_INIT_WINDOW:
		// Bring-up (and rebuild after the picker round-trip) is driven from the
		// loop by state — (no instance) + (window present) + (no teardown in
		// flight) — NOT from this event, whose timing races the off-thread
		// teardown completing. Just log that the window is available.
		LOGI("APP_CMD_INIT_WINDOW (window=%p)", app->window);
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
		// Publish OUR window (#1037): before the bring-up on first launch
		// (create_session reads g_app_window), and on every resume after it,
		// where it goes out as xrSetAndroidSurfaceDXR so the runtime rebuilds
		// its VkSurfaceKHR and the display processor resumes.
		publish_app_surface(app->window);
		// #1396: a brand-new Surface has no buffer-size override, so an active
		// layout hint must be re-asserted on it before the first frame.
		apply_hint_buffer_geometry();
#endif
		break;
	case APP_CMD_TERM_WINDOW:
		LOGI("APP_CMD_TERM_WINDOW");
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
		// Surface lost (backgrounded — e.g. the SAF picker covering us). Tell the
		// runtime BEFORE native_app_glue frees it, so nothing presents into a dead
		// window and the DP pauses instead of holding the panel.
		publish_app_surface(nullptr);
		/*
		 * #1396: the surface is gone, so the buffer-size override went with it.
		 * The memo MUST be dropped here and not left for the next
		 * APP_CMD_INIT_WINDOW to notice: the allocator can hand back the SAME
		 * ANativeWindow address, and then the pointer compare in
		 * apply_hint_buffer_geometry() would read "already applied" for a window
		 * that has no override at all — we would go on publishing the physical
		 * extent for a logical-sized buffer, and the runtime would latch on a
		 * lie, silently and with nothing in the log.
		 */
		forget_hint_buffer_geometry();
#endif
		break;
	case APP_CMD_PAUSE:
		// Home or recents mid-video pauses it; the app icon (RESUME) plays on.
		if (g_is_video && !g_video.paused()) {
			toggle_playback();
			g_paused_for_background = true;
		}
		LOGI("APP_CMD_PAUSE (paused the video: %d)", (int)g_paused_for_background);
		if (g_browser_ready.load(std::memory_order_relaxed)) g_browser.Save();  // it may be killed now
		break;
	case APP_CMD_RESUME:
		LOGI("APP_CMD_RESUME (resuming the video: %d)", (int)g_paused_for_background);
		if (g_paused_for_background && g_is_video && g_video.paused()) toggle_playback();
		g_paused_for_background = false;
		break;
	case APP_CMD_DESTROY:
		LOGI("APP_CMD_DESTROY");
		destroy_all();
		break;
	default:
		break;
	}
}

} // namespace

// ─── JNI bridge to MainActivity ──────────────────────────────────────────
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeSetRotation(
    JNIEnv * /*env*/, jobject /*thiz*/, jint rotation, jboolean portrait)
{
	g_display_rotation.store(rotation & 3, std::memory_order_relaxed);
	g_portrait.store(portrait != JNI_FALSE, std::memory_order_relaxed);
}

#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
// MainActivity's Choreographer poll (ADR-036 D6). Android reports a pure window
// MOVE to nobody: WindowFrames.didFrameSizeChange compares w/h only, so the move
// goes out as a oneway IWindow.moved with no layout, no invalidate and no
// callback, while SurfaceFlinger has already repositioned the layer with the OLD
// buffer. Sampling getLocationOnScreen() per frame is the only way to see it.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeSetWindowRect(
    JNIEnv * /*env*/, jobject /*thiz*/, jint x, jint y, jint w, jint h, jint panelW, jint panelH,
    jint displayId)
{
	// Single writer (the UI thread); the render thread reads after observing the
	// sequence bump, which release-orders these stores.
	g_win_rect.x = (int32_t)x;
	g_win_rect.y = (int32_t)y;
	g_win_rect.w = (int32_t)w;
	g_win_rect.h = (int32_t)h;
	g_win_rect.panel_w = (int32_t)panelW;
	g_win_rect.panel_h = (int32_t)panelH;
	g_win_rect.display_id = (int32_t)displayId;
	g_win_rect_seq.fetch_add(1, std::memory_order_release);
}
#endif

/*
 * #1396: the UI thread asks, once per Choreographer frame, whether the runtime
 * wants our window laid out at a different LOGICAL size (the exact-integer
 * layout that makes the OEM container's composed transform identity). Polled
 * rather than pushed for the same reason the window rect is: the UI thread is
 * already running a per-frame callback, and a JNI callback into an app class is
 * classloader-fragile (runtime#507).
 *
 * @param out int[2] receiving layout width/height when this returns true.
 */
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeGetWindowLayoutRequest(
    JNIEnv *env, jobject /*thiz*/, jintArray out)
{
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
	if (out == nullptr || env->GetArrayLength(out) < 2) {
		return JNI_FALSE;
	}
	if (!g_hint_active.load(std::memory_order_acquire)) {
		return JNI_FALSE;
	}
	jint vals[2] = {g_hint_layout_w.load(std::memory_order_relaxed),
	                g_hint_layout_h.load(std::memory_order_relaxed)};
	if (vals[0] <= 0 || vals[1] <= 0) {
		return JNI_FALSE;
	}
	env->SetIntArrayRegion(out, 0, 2, vals);
	return JNI_TRUE;
#else
	(void)env;
	(void)out;
	return JNI_FALSE;
#endif
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeRuntimeUnavailable(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return g_runtime_unavailable.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeXrReady(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	return (g_instance != XR_NULL_HANDLE) ? JNI_TRUE : JNI_FALSE;
}

// The user picked a file via SAF (Load button → ACTION_OPEN_DOCUMENT). Java
// passes an open, detached file descriptor + its byte range; we publish it and
// the android_main loop reopens the decoder on its own thread (AMediaExtractor
// reads the fd, which native now owns).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeOpenVideoFd(
    JNIEnv *env, jobject /*thiz*/, jint fd, jlong offset, jlong length, jstring name)
{
	{
		std::lock_guard<std::mutex> lk(g_pick_name_mx);
		g_pick_name.clear();
		if (name != nullptr) {
			const char *c = env->GetStringUTFChars(name, nullptr);
			if (c) {
				g_pick_name = c;
				env->ReleaseStringUTFChars(name, c);
			}
		}
	}
	g_pick_off.store((long long)offset, std::memory_order_relaxed);
	g_pick_len.store((long long)length, std::memory_order_relaxed);
	g_pick_fd.store((int)fd, std::memory_order_release);  // publish last
}

// The system's font size setting (Configuration.fontScale), at start and on a change (#180).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeSetFontScale(
    JNIEnv * /*env*/, jobject /*thiz*/, jfloat scale)
{
	if (scale > 0.0f) g_font_scale.store((float)scale, std::memory_order_relaxed);
}

// The browser's file could not be opened at all (no descriptor: gone, or access revoked).
// The player says so and returns to the grid (#180).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeOpenFailed(
    JNIEnv *env, jobject /*thiz*/, jstring name)
{
	{
		std::lock_guard<std::mutex> lk(g_pick_name_mx);
		g_pick_name.clear();
		if (name != nullptr) {
			const char *c = env->GetStringUTFChars(name, nullptr);
			if (c) {
				g_pick_name = c;
				env->ReleaseStringUTFChars(name, c);
			}
		}
	}
	g_open_failed.store(true, std::memory_order_release);
}

// Picker dismissed without a selection: resume showing the previous asset.
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativePickCancelled(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	g_pick_pending.store(false, std::memory_order_relaxed);
}

// Raw touch, normalized to the WINDOW (not the display — see MainActivity).
//
// This runs on the Android UI thread while ImGui is driven from the render thread,
// so it must NEVER touch ImGui state: it only queues the touch for the render
// thread (route_touch hands it to ImGui and the chrome's TapHandler) and records
// that a clean tap is pending, for the idle screen.
//
// Returns void: the SAF picker is now requested through g_open_picker_request and
// polled by Java per Choreographer frame, the same poll-don't-push shape the
// window-layout request already uses (runtime#507 — JNI callbacks into app classes
// are classloader-fragile).
extern "C" JNIEXPORT void JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeTouch(
    JNIEnv * /*env*/, jobject /*thiz*/, jint action, jfloat nx, jfloat ny, jint pointers, jfloat nx1,
    jfloat ny1)
{
	static bool moved = false;
	static float downX = 0.0f, downY = 0.0f;
	constexpr int kDown = 0, kUp = 1, kMove = 2;

	{
		std::lock_guard<std::mutex> lk(g_touch_mx);
		if (g_touches.size() >= 256) g_touches.erase(g_touches.begin());  // a long load: keep the latest
		g_touches.push_back({(int)action, nx * (float)g_hud_w, ny * (float)g_hud_h, (double)now_ns() * 1e-9,
		                     (int)pointers, nx1 * (float)g_hud_w, ny1 * (float)g_hud_h});
	}

	if (action == kDown) {
		downX = nx;
		downY = ny;
		moved = false;
	} else if (action == kMove) {
		if (std::fabs(nx - downX) + std::fabs(ny - downY) > 0.01f) moved = true;
	}

	if (action == kUp && !moved) {
		// A clean tap. Whether it belongs to the chrome or the content is decided
		// on the render thread, where ImGui state is safe to read.
		g_pending_tap.store(true, std::memory_order_relaxed);
	}
}

// MainActivity.onBackPressed (UI thread). In the player, Back returns to the browser; in the
// browser it leaves select mode or goes up a folder. Then this returns true; otherwise it
// returns false and Java sends the app home.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeBack(JNIEnv * /*env*/, jobject /*thiz*/)
{
	if (!g_browser_ready.load(std::memory_order_relaxed)) return JNI_FALSE;
	if (g_showing_splash.load(std::memory_order_relaxed)) {
		if (!g_browser_can_back.load(std::memory_order_relaxed)) return JNI_FALSE;
		g_browser_back_request.store(true, std::memory_order_relaxed);
		return JNI_TRUE;
	}
	g_browser_request.store(true, std::memory_order_relaxed);
	return JNI_TRUE;
}

// Polled by Java once per Choreographer frame with the pixels the status and nav bars cover
// when shown. Returns whether to show them.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeSystemBars(
    JNIEnv * /*env*/, jobject /*thiz*/, jint top, jint bottom)
{
	g_system_bar_top.store((int)top, std::memory_order_relaxed);
	g_system_bar_bottom.store((int)bottom, std::memory_order_relaxed);
	return g_want_system_bars.load(std::memory_order_relaxed) ? JNI_TRUE : JNI_FALSE;
}

// Java polls this once per Choreographer frame; a true result means "launch
// ACTION_OPEN_DOCUMENT" (only Java can). Consumed on read.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_displayxr_mediaplayer_1vk_1android_MainActivity_nativeTakeOpenPickerRequest(
    JNIEnv * /*env*/, jobject /*thiz*/)
{
	if (g_open_picker_request.exchange(false, std::memory_order_relaxed)) {
		g_pick_pending.store(true, std::memory_order_relaxed);
		LOGI("open picker requested");
		return JNI_TRUE;
	}
	return JNI_FALSE;
}

extern "C" void
android_main(struct android_app *app)
{
	LOGI("mediaplayer_vk_android: android_main entered");
	app->onAppCmd = handle_cmd;
	g_density_dpi = AConfiguration_getDensity(app->config);
	// Touch is NOT consumed via app->onInputEvent: on the legacy path the
	// runtime's MonadoView overlay covers our window, so a NativeActivity never
	// sees native input. Gestures arrive via MainActivity.dispatchTouchEvent
	// → nativeTouch JNI, which works on BOTH paths (it is the Activity's own
	// dispatch entry point), so the app-owned-surface migration leaves input
	// untouched.

	if (!initialize_loader(app)) {
		LOGE("OpenXR loader init failed");
	}

	while (true) {
		const int poll_timeout_ms = g_session_running ? 0 : 250;
		int events;
		struct android_poll_source *source;
		while (ALooper_pollAll(poll_timeout_ms, nullptr, &events, (void **)&source) >= 0) {
			if (source != nullptr) {
				source->process(app, source);
			}
			if (app->destroyRequested != 0) {
				destroy_all();
				return;
			}
		}
		// State-driven bring-up: once a window is available and there's no
		// instance yet, bring the stack up (first launch). The instance then
		// lives for the process; backgrounding (e.g. the SAF picker) is handled
		// by the runtime's own session-state events — STOPPING pauses rendering
		// and drops the weave overlay, READY resumes it — with no IPC teardown
		// from our side (that hangs once the runtime has dropped our session).
		if (g_instance == XR_NULL_HANDLE && app->window != nullptr && !g_exit_requested) {
			bring_up(app);
		}
		if (g_instance != XR_NULL_HANDLE) {
			poll_xr_events();
			if (g_exit_requested) {
				destroy_all();
				return;
			}
			// Service a file the user picked (Load button → SAF). Sniff the
			// content: JPEG/PNG/GIF/BMP (incl. LIF and MPO, both JPEGs) go through
			// the image path; everything else reopens the video decoder on
			// this thread (the old decode thread is joined in stop()).
			if (g_pending_mode_request >= 0 && g_session_running && g_pfnReqMode != nullptr) {
				const int32_t want = g_pending_mode_request;
				g_pending_mode_request = -1;
				const XrResult mr = g_pfnReqMode(g_session, (uint32_t)want);
				LOGI("xrRequestDisplayRenderingModeDXR(%d) -> %d", want, (int)mr);
			}
			if (g_hud_ready) g_imgui.SetFontScale(clamped_font_scale());  // a no-op unless it changed
			if (g_browser_request.exchange(false, std::memory_order_relaxed)) show_browser(app);
			if (g_browser_back_request.exchange(false, std::memory_order_relaxed) && browser_showing())
				g_browser.Back();
			g_browser_can_back.store(browser_showing() && g_browser.CanGoBack(), std::memory_order_relaxed);
			if (g_browser_ready.load(std::memory_order_relaxed)) {
				g_stills.Update();
				if (g_slide_step != 0) open_slide_step();
			}
			if (g_open_failed.exchange(false, std::memory_order_acquire)) {
				std::string name;
				{
					std::lock_guard<std::mutex> lk(g_pick_name_mx);
					name = g_pick_name;
				}
				g_pick_pending.store(false, std::memory_order_relaxed);
				open_failed(app, name, name_format(name));
			}
			const int pick = g_pick_fd.exchange(-1, std::memory_order_acquire);
			if (pick >= 0) {
				if (g_slide.Waiting()) g_slide_arrived = true;
				const long long off = g_pick_off.load(std::memory_order_relaxed);
				const long long len = g_pick_len.load(std::memory_order_relaxed);
				uint8_t magic[4] = {};
				const bool have_magic = pread(pick, magic, sizeof(magic), (off_t)off) == 4;
				const bool is_jpeg = have_magic && magic[0] == 0xFF && magic[1] == 0xD8;
				const bool is_png = have_magic && magic[0] == 0x89 && magic[1] == 'P' &&
				                    magic[2] == 'N' && magic[3] == 'G';
				const bool is_gif = have_magic && std::memcmp(magic, "GIF8", 4) == 0;
				const bool is_bmp = have_magic && magic[0] == 'B' && magic[1] == 'M';
				stop_media();
				// Pending only between the SAF picker's launch and its fd (or cancel): a
				// grid pick or a swipe reaches here with it false.
				if (g_pick_pending.load(std::memory_order_relaxed)) open_fresh("picker");
				g_pick_pending.store(false, std::memory_order_relaxed);
				if (is_jpeg || is_png || is_gif || is_bmp) {
					if (!load_picked_image(app, pick, off, len)) {
						LOGE("Failed to load picked image (fd=%d)", pick);
						std::string name;
						{
							std::lock_guard<std::mutex> lk(g_pick_name_mx);
							name = g_pick_name;
						}
						const char *kind = is_jpeg ? "JPEG" : is_png ? "PNG" : is_gif ? "GIF" : "BMP";
						open_failed(app, name, kind);  // never leave nothing on screen
					}
					close(pick);  // image path stages a copy; the fd is done
				} else {
					// Audio gets its own fd via dup() so it can own/close it
					// independently of the video extractor. AMediaExtractor dups the
					// fd internally and reads with absolute offsets (pread), so the
					// shared file offset does NOT cause cross-corruption. (An earlier
					// /proc/self/fd reopen failed for SAF content fds → audio_fd=-1 →
					// no audio on picked clips.) dup before openFd since the video
					// decoder takes ownership of `pick`.
					int audio_fd = dup(pick);
					const int probe_fd = dup(pick);  // the probe's extractor; closed below
					std::string pick_name;
					{
						std::lock_guard<std::mutex> lk(g_pick_name_mx);
						pick_name = g_pick_name;
					}
					g_video.setMasterClock(AudioPlayer::clockThunk, &g_audio);
					const std::string logical =
					    pick_name.empty() ? std::string("picked") : pick_name;
					// Container layer FIRST (#64). A two-track file needs no probe and
					// must not be re-resolved: its layout is a fact, not a guess, and a
					// two-track clip that happens to be named `*_2x1` must not be
					// sliced in half by the filename layer. On the LVF branch the
					// decoders take dup()s, so `pick` survives either outcome and the
					// ordinary openFd() below is still a valid fallback.
					const LvfOpen lvf = open_dual_if_lvf(logical, pick, off, len, nullptr);
					if (lvf != LvfOpen::NotLvf || g_video.openFd(pick, off, len)) {
						if (audio_fd >= 0) g_audio.openFd(audio_fd, off, len);
						g_audio.setPaused(false);  // the decoders start playing; keep audio in step
						g_is_video = true;
		leave_splash();
						if (lvf == LvfOpen::Dual) {
							apply_layout(mp::StereoLayout::Dual, g_video.width(),
							             g_video.height());
						} else if (lvf == LvfOpen::FlatLeft) {
							apply_layout(mp::StereoLayout::Mono, g_video.width(),
							             g_video.height());
						} else {
							// A DisplayXR Camera clip says what it is (full SBS, left first)
							// and where its screen plane is: no pixel probe, no guessing.
							// Read through the probe's descriptor; anything else is not ours
							// and resolves exactly as before.
							mp::DxrVideoAndroid::Result dxr = mp::DxrVideoAndroid::RunFd(probe_fd, off, len);
							if (dxr.info.ours && dxr.info.sbs) {
								g_dxr_clip = dxr.info.hasConvergence || !dxr.curve.Empty();
								g_dxr_static_shift = dxr.info.hasConvergence ? dxr.info.shift : 0.0f;
								g_dxr_curve = std::move(dxr.curve);
								apply_layout(mp::StereoLayout::SbsFull, g_video.width(), g_video.height());
							} else {
								const mp::MediaInfo vinfo =
								    resolve_video_layout(logical, g_video.width(), g_video.height(),
								                         probe_fd, off, len, nullptr);
								apply_layout(vinfo.layout, g_video.width(), g_video.height());
							}
						}
						g_clear_rgb[0] = g_clear_rgb[1] = g_clear_rgb[2] = 0.0f;  // black letterbox
						g_taps.Wake((double)now_ns() * 1e-9);
						LOGI("Opened picked video (fd=%d, audio_fd=%d, layout %s)", pick, audio_fd,
						     mp::LayoutName(g_layout));
						if (g_stereo_dual && g_hud_ready) {
							mp::ui::ShowTransportToast(g_ui_state, "LVF stereo (2 tracks)");
						}
						if (probe_fd >= 0) close(probe_fd);
						// The LVF path dup()s its own descriptors, so on that branch the
						// picker's fd is ours to close; the ordinary openFd() consumed it.
						if (lvf != LvfOpen::NotLvf) close(pick);
					} else {
						if (audio_fd >= 0) close(audio_fd);
						if (probe_fd >= 0) close(probe_fd);
						LOGE("Failed to open picked video (fd=%d)", pick);
						open_failed(app, pick_name, name_format(pick_name));
					}
				}
			}
			// Drive frames from READY (not SYNCHRONIZED+): a CTS-compliant
			// runtime only advances READY->SYNCHRONIZED on the first
			// xrBeginFrame, so gating on SYNCHRONIZED+ deadlocks at READY ->
			// black (David's #507). render_frame honors shouldRender.
			if (app->window != nullptr && g_session_running) {
#ifdef MP_HAVE_ANDROID_SURFACE_BINDING
				push_window_geometry();  // de-duplicated; a no-op unless it moved
#endif
				render_frame();
			}
		}
	}
}
