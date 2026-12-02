// SPDX-License-Identifier: Apache-2.0
#include "XrSession.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "ColorPolicy.h"      // swapchain encoding choice (#78)
#include "mode_table.h"       // displayxr-common: v27 table-changed event + v28 worst case
#include "platform/Window.h"  // Window::LinuxHandles — the Linux native-handle shape

#if defined(__linux__) && !defined(__ANDROID__)
#include "dxr_linux_window.h"  // displayxr-common: the window's session binding chain
#include "dxr_weave_snap.h"    // ...and the drag's phase snap (XR_DXR_weave)
#endif

#include "media/V210.h"  // v210::Requested (MEDIAPLAYER_ZERO_COPY_UPLOAD)

#include <cstdlib>
#include <cstring>
#include <string>

// The OpenXR / Vulkan application name: the product name the user sees (DXR naming).
#if MEDIAPLAYER_PRO
#define MP_XR_APP_NAME "DXR Media Player Pro"
#else
#define MP_XR_APP_NAME "DXR Media Player"
#endif

namespace mp {

namespace {

const char* SessionStateName(XrSessionState s) {
    switch (s) {
        case XR_SESSION_STATE_IDLE: return "IDLE";
        case XR_SESSION_STATE_READY: return "READY";
        case XR_SESSION_STATE_SYNCHRONIZED: return "SYNCHRONIZED";
        case XR_SESSION_STATE_VISIBLE: return "VISIBLE";
        case XR_SESSION_STATE_FOCUSED: return "FOCUSED";
        case XR_SESSION_STATE_STOPPING: return "STOPPING";
        case XR_SESSION_STATE_LOSS_PENDING: return "LOSS_PENDING";
        case XR_SESSION_STATE_EXITING: return "EXITING";
        default: return "UNKNOWN";
    }
}

} // namespace

XrSession::XrSession() = default;
XrSession::~XrSession() { Shutdown(); }

bool XrSession::Initialize(void* nativeWindowHandle, const PlaceWindowFn& placeWindow) {
#if defined(__linux__) && !defined(__ANDROID__)
    // The binding extension follows the probe's verdict (known before the
    // window exists: the window is created by placeWindow below).
    if (auto* h = static_cast<const Window::LinuxHandles*>(nativeWindowHandle)) linuxWayland_ = h->wayland;
#endif
    if (!InitInstanceAndSystem()) return false;
    // Let the app move its window onto the 3D panel BEFORE the session binding
    // captures the native handle (the DP's phase tracking starts from the settled
    // position). See XrDisplayDesktopPositionDXR / runtime#715.
    if (placeWindow)
        placeWindow(displayDesktopLeft_, displayDesktopTop_,
                    displayPixelWidth_, displayPixelHeight_);
    if (!CreateVulkanDevice()) return false;
    if (!CreateSessionWithWindowBinding(nativeWindowHandle)) return false;
    EnumerateRenderingModes();   // needs the session; informs swapchain sizing
    if (!CreateLocalSpace()) return false;
    if (!CreateSwapchain()) return false;
    CreateHudSwapchain(1920, 1080);  // full-window overlay; App resizes it to the window (ResizeHud)
    LOG_INFO("OpenXR session ready (swapchain %ux%u fmt=%lld, active mode '%s': %u views %ux%u)",
             swapchain_.width, swapchain_.height, (long long)swapchain_.format,
             ActiveModeName(), ActiveViewCount(), ActiveTileColumns(), ActiveTileRows());
    return true;
}

bool XrSession::InitInstanceAndSystem() {
    uint32_t extCount = 0;
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr));
    std::vector<XrExtensionProperties> exts(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, exts.data()));

    bool hasVulkan = false;
#if defined(__APPLE__)
    const char* kWindowBindingExt = XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME;
#elif defined(_WIN32)
    const char* kWindowBindingExt = XR_DXR_WIN32_WINDOW_BINDING_EXTENSION_NAME;
#elif defined(__linux__) && !defined(__ANDROID__)
    // The binding follows the window platform the capability probe chose:
    // native Wayland or X11.
    const char* kWindowBindingExt = linuxWayland_ ? XR_DXR_WAYLAND_SURFACE_BINDING_EXTENSION_NAME
                                                  : XR_DXR_XLIB_WINDOW_BINDING_EXTENSION_NAME;
#else
    const char* kWindowBindingExt = nullptr;
#endif

    for (const auto& e : exts) {
        LOG_DEBUG("  instance ext: %s (v%u)", e.extensionName, e.extensionVersion);
        if (strcmp(e.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) == 0) hasVulkan = true;
        if (kWindowBindingExt && strcmp(e.extensionName, kWindowBindingExt) == 0) hasWindowBindingExt_ = true;
        if (strcmp(e.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) {
            hasDisplayInfoExt_ = true;
            displayInfoSpec_ = e.extensionVersion;  // >= 25: XrViewLocateFixedViewerDXR
        }
        if (strcmp(e.extensionName, XR_DXR_WORKSPACE_FILE_DIALOG_EXTENSION_NAME) == 0)
            hasFilePickerExt_ = true;
        if (strcmp(e.extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0)
            hasAtlasCaptureExt_ = true;
        if (strcmp(e.extensionName, XR_DXR_MCP_TOOLS_EXTENSION_NAME) == 0)
            hasMcpToolsExt_ = true;
        if (strcmp(e.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0)
            cursorDepthSpec_ = e.extensionVersion;
        if (strcmp(e.extensionName, XR_DXR_INPUT_PROVIDERS_EXTENSION_NAME) == 0) {
            inputProvidersSpec_ = e.extensionVersion;
            hasInputProvidersExt_ = e.extensionVersion >= 1;  // spec 1: enumerate + set + event
        }
        // "Convert to 3D" needs the spec-4 task API (VIEWS_MONO streams, CPU images).
        if (strcmp(e.extensionName, XR_DXR_LIFT_EXTENSION_NAME) == 0) {
            liftSpec_ = e.extensionVersion;
            hasLiftExt_ = e.extensionVersion >= 4;
        }
        if (wantLocal2D_ && strcmp(e.extensionName, XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME) == 0)
            hasLocal2DExt_ = true;
#if defined(__linux__) && !defined(__ANDROID__)
        if (strcmp(e.extensionName, XR_DXR_WEAVE_EXTENSION_NAME) == 0) hasWeaveExt_ = true;
        if (strcmp(e.extensionName, XR_DXR_WORKSPACE_CLIENT_INPUT_EXTENSION_NAME) == 0)
            hasWorkspaceInputExt_ = true;
#endif
    }

    LOG_INFO("XR_KHR_vulkan_enable2: %s", hasVulkan ? "yes" : "NO");
    LOG_INFO("window binding (%s): %s",
             kWindowBindingExt ? kWindowBindingExt : "<none>",
             hasWindowBindingExt_ ? "yes" : "no");
    LOG_INFO("XR_DXR_display_info: %s (spec %u)", hasDisplayInfoExt_ ? "yes" : "no", displayInfoSpec_);
    LOG_INFO("XR_DXR_workspace_file_dialog: %s", hasFilePickerExt_ ? "yes" : "no");
    LOG_INFO("XR_DXR_atlas_capture: %s", hasAtlasCaptureExt_ ? "yes" : "no");
    LOG_INFO("XR_DXR_mcp_tools: %s", hasMcpToolsExt_ ? "yes" : "no");
    LOG_INFO("XR_DXR_cursor_depth: %s (spec %u)", cursorDepthSpec_ ? "yes" : "no", cursorDepthSpec_);
    LOG_INFO("XR_DXR_input_providers: %s (spec %u)", hasInputProvidersExt_ ? "yes" : "no",
             inputProvidersSpec_);
    LOG_INFO("XR_DXR_lift: %s (spec %u)", hasLiftExt_ ? "yes" : liftSpec_ ? "too old" : "no",
             liftSpec_);
    if (wantLocal2D_) LOG_INFO("XR_DXR_local_3d_zone: %s", hasLocal2DExt_ ? "yes" : "no");

    if (!hasVulkan) {
        LOG_ERROR("Runtime does not expose XR_KHR_vulkan_enable2");
        return false;
    }

    std::vector<const char*> enabled;
    enabled.push_back(XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME);
    if (hasWindowBindingExt_) enabled.push_back(kWindowBindingExt);
    if (hasDisplayInfoExt_) enabled.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    if (hasFilePickerExt_) enabled.push_back(XR_DXR_WORKSPACE_FILE_DIALOG_EXTENSION_NAME);
    if (hasAtlasCaptureExt_) enabled.push_back(XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME);
    if (hasMcpToolsExt_) enabled.push_back(XR_DXR_MCP_TOOLS_EXTENSION_NAME);
    if (cursorDepthSpec_) enabled.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
    if (hasLiftExt_) enabled.push_back(XR_DXR_LIFT_EXTENSION_NAME);
    if (hasInputProvidersExt_) enabled.push_back(XR_DXR_INPUT_PROVIDERS_EXTENSION_NAME);
    if (hasLocal2DExt_) enabled.push_back(XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME);
#if defined(__linux__) && !defined(__ANDROID__)
    // The window drag's phase snap (xrWeaveSnapWindowRectDXR): the X11 drag
    // lands each step on a phase-correct origin. Optional — identity without.
    if (hasWeaveExt_) enabled.push_back(XR_DXR_WEAVE_EXTENSION_NAME);
    // XR_DXR_workspace_client_input: inside the DisplayXR workspace the window
    // is hidden and the service owns the pointer and keyboard; this lets the
    // window helper drain the app's routed share and deliver it as ordinary
    // window events (displayxr-common's DxrLinuxWindow, armed by
    // attach_session). A no-op outside a workspace, so enable it whenever the
    // runtime advertises it.
    if (hasWorkspaceInputExt_) enabled.push_back(XR_DXR_WORKSPACE_CLIENT_INPUT_EXTENSION_NAME);
    LOG_INFO("XR_DXR_workspace_client_input: %s", hasWorkspaceInputExt_ ? "ENABLED" : "NOT FOUND");
#endif

    XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(ci.applicationInfo.applicationName, MP_XR_APP_NAME,
                 XR_MAX_APPLICATION_NAME_SIZE - 1);
    ci.applicationInfo.applicationVersion = 1;
    std::strncpy(ci.applicationInfo.engineName, "None", XR_MAX_ENGINE_NAME_SIZE - 1);
    ci.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    ci.enabledExtensionCount = (uint32_t)enabled.size();
    ci.enabledExtensionNames = enabled.data();

    XR_CHECK(xrCreateInstance(&ci, &instance_));
    LOG_INFO("OpenXR instance created");
    {
        XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
        if (XR_SUCCEEDED(xrGetInstanceProperties(instance_, &props))) {
            const uint64_t v = props.runtimeVersion;
            LOG_INFO("Runtime: %s %u.%u.%u", props.runtimeName, (unsigned)XR_VERSION_MAJOR(v),
                     (unsigned)XR_VERSION_MINOR(v), (unsigned)XR_VERSION_PATCH(v));
            // A deep panel atlas (Pro --10bit, #143) is honoured end to end from v2.53 (the
            // Vulkan split's deposit carries it); older runtimes keep 8-bit or ignore it.
            const char* fmt = std::getenv("DXR_ATLAS_FORMAT");
            if (fmt && *fmt && v < XR_MAKE_VERSION(2, 53, 0))
                LOG_WARN("DXR_ATLAS_FORMAT=%s needs DisplayXR runtime 2.53 or newer for a 10-bit panel "
                         "picture; this runtime is %u.%u.%u", fmt, (unsigned)XR_VERSION_MAJOR(v),
                         (unsigned)XR_VERSION_MINOR(v), (unsigned)XR_VERSION_PATCH(v));
        }
    }

    // Resolve the file-picker entry point (extension function — must go through
    // xrGetInstanceProcAddr, never the loader's exported symbols).
    if (hasFilePickerExt_) {
        xrGetInstanceProcAddr(instance_, "xrRequestFilePickerDXR",
                              (PFN_xrVoidFunction*)&pfnRequestFilePicker_);
    }
    if (hasDisplayInfoExt_) {  // per-display enumeration (display_info v20+), for Pro's panel key
        xrGetInstanceProcAddr(instance_, "xrEnumerateDisplaysDXR", (PFN_xrVoidFunction*)&pfnEnumerateDisplays_);
    }
    if (hasAtlasCaptureExt_) {
        xrGetInstanceProcAddr(instance_, "xrCaptureAtlasDXR",
                              (PFN_xrVoidFunction*)&pfnCaptureAtlasEXT_);
        LOG_INFO("xrCaptureAtlasDXR: %s", pfnCaptureAtlasEXT_ ? "resolved" : "NULL");
    }
    // Agent-tools entry points (resolve via xrGetInstanceProcAddr like every other
    // extension function). The tools operate on the session, but the PFNs only need the
    // instance, so resolve them here alongside the rest; null PFNs leave HasMcpTools()
    // false and the whole feature inert.
    if (hasMcpToolsExt_) {
        xrGetInstanceProcAddr(instance_, "xrSetMCPAppInfoDXR",
                              (PFN_xrVoidFunction*)&pfnSetMcpAppInfo_);
        xrGetInstanceProcAddr(instance_, "xrRegisterMCPToolDXR",
                              (PFN_xrVoidFunction*)&pfnRegisterMcpTool_);
        xrGetInstanceProcAddr(instance_, "xrGetMCPToolCallArgsDXR",
                              (PFN_xrVoidFunction*)&pfnGetMcpToolCallArgs_);
        xrGetInstanceProcAddr(instance_, "xrSubmitMCPToolResultDXR",
                              (PFN_xrVoidFunction*)&pfnSubmitMcpToolResult_);
        LOG_INFO("XR_DXR_mcp_tools entry points: %s",
                 HasMcpTools() ? "resolved" : "NULL");
    }
    if (hasInputProvidersExt_) {
        xrGetInstanceProcAddr(instance_, "xrEnumerateInputProvidersDXR",
                              (PFN_xrVoidFunction*)&inputApi_.enumerate);
        xrGetInstanceProcAddr(instance_, "xrSetInputProviderPreferenceDXR",
                              (PFN_xrVoidFunction*)&inputApi_.setPreference);
        LOG_INFO("XR_DXR_input_providers entry points: %s",
                 HasInputProviders() ? "resolved" : "NULL");
    }
    // 2D->3D conversion entry points (session-scoped calls, instance-resolved PFNs). An
    // unresolved one leaves HasLift() false and the Convert-to-3D toggle hidden.
    if (hasLiftExt_) {
        auto get = [this](const char* name, auto& pfn) {
            xrGetInstanceProcAddr(instance_, name, (PFN_xrVoidFunction*)&pfn);
        };
        get("xrEnumerateLiftTasksDXR", liftApi_.enumerateTasks);
        get("xrRequestLiftTaskWarmDXR", liftApi_.requestWarm);
        get("xrCreateLiftStreamDXR", liftApi_.createStream);
        get("xrDestroyLiftStreamDXR", liftApi_.destroyStream);
        get("xrSubmitLiftFrameDXR", liftApi_.submitFrame);
        get("xrAcquireLiftResultDXR", liftApi_.acquireResult);
        // Spec 5 (#2178), optional: the provider candidates behind the selector. Only asked
        // for on a spec-5 runtime; absent => no selector.
        if (liftSpec_ >= 5) get("xrEnumerateLiftTaskCandidatesDXR", liftApi_.enumerateCandidates);
        LOG_INFO("XR_DXR_lift entry points: %s (provider candidates: %s)",
                 HasLift() ? "resolved" : "NULL", liftApi_.enumerateCandidates ? "yes" : "no");
    }

    XrSystemGetInfo sysInfo = {XR_TYPE_SYSTEM_GET_INFO};
    sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(instance_, &sysInfo, &systemId_));

    {
        XrSystemProperties props = {XR_TYPE_SYSTEM_PROPERTIES};
        if (XR_SUCCEEDED(xrGetSystemProperties(instance_, systemId_, &props))) {
            LOG_INFO("System: %s", props.systemName);
        }
    }

    // Optional: read display pixel dims so we can size the SBS swapchain to the panel,
    // plus the panel's desktop position so the window can open ON the 3D display.
    // desktopPos is zero-initialized: a pre-v16 runtime ignores the unknown chain
    // entry and we're left with (0, 0) = primary/unknown, the safe default.
    if (hasDisplayInfoExt_) {
        XrSystemProperties props = {XR_TYPE_SYSTEM_PROPERTIES};
        XrDisplayInfoDXR di = {(XrStructureType)XR_TYPE_DISPLAY_INFO_DXR};
        XrDisplayDesktopPositionDXR desktopPos = {};
        desktopPos.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
        // v18: the monitor's stable OS name (Pro's per-panel calibration key, #133). An
        // older runtime ignores the unknown chain entry and leaves it zeroed.
        XrDisplayDesktopInfoDXR desktopInfo = {};
        desktopInfo.type = XR_TYPE_DISPLAY_DESKTOP_INFO_DXR;
        // v28: the instance's rendering worst case (the largest atlas any mode of any
        // claimed screen can ask for); CreateSwapchain sizes no smaller. An older
        // runtime ignores the unknown chain entry and leaves it zeroed.
        XrDisplayRenderingWorstCaseDXR worstCase = {};
        worstCase.type = XR_TYPE_DISPLAY_RENDERING_WORST_CASE_DXR;
        desktopInfo.next = &worstCase;
        desktopPos.next = &desktopInfo;
        di.next = &desktopPos;
        props.next = &di;
        if (XR_SUCCEEDED(xrGetSystemProperties(instance_, systemId_, &props))) {
            worstAtlasWidth_ = worstCase.maxAtlasWidthPixels;
            worstAtlasHeight_ = worstCase.maxAtlasHeightPixels;
            LOG_INFO("Rendering worst case (display_info v28): atlas %ux%u%s", worstAtlasWidth_,
                     worstAtlasHeight_, worstAtlasWidth_ == 0 ? " (none stated: older runtime)" : "");
            displayPixelWidth_ = di.displayPixelWidth;
            displayPixelHeight_ = di.displayPixelHeight;
            displayWidthM_ = di.displaySizeMeters.width;
            nominalViewerZ_ = di.nominalViewerPositionInDisplaySpace.z;
            displayDesktopLeft_ = desktopPos.left;
            displayDesktopTop_ = desktopPos.top;
            displayDeviceName_.assign(desktopInfo.deviceName,
                                      strnlen(desktopInfo.deviceName, sizeof(desktopInfo.deviceName)));
            LOG_INFO("Display: %ux%u px, %.3fx%.3f m, nominal viewer %.3f m, desktop pos (%d, %d)",
                     displayPixelWidth_, displayPixelHeight_,
                     di.displaySizeMeters.width, di.displaySizeMeters.height, nominalViewerZ_,
                     displayDesktopLeft_, displayDesktopTop_);
        }
    }

    // N-view opt-in (runtime #1486/#1500) — MUST come before the first
    // view-configuration-typed call. This player's per-frame view count comes
    // from the active DXR rendering mode (ActiveViewCount()), so under
    // PRIMARY_STEREO the runtime would report 2 views and reject a Quad-mode
    // xrEndFrame carrying 4. DxrSelectViewConfigType returns
    // PRIMARY_MULTIVIEW_DXR only when the runtime enumerates it (needs
    // XR_DXR_display_info, which we always request); it degrades silently to
    // PRIMARY_STEREO on an older runtime, so it is safe to call unconditionally.
    viewConfigType_ = DxrSelectViewConfigType(instance_, systemId_);
    LOG_INFO("View configuration type: %s", DxrViewConfigTypeName(viewConfigType_));

    uint32_t viewCount = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(instance_, systemId_, viewConfigType_,
                                               0, &viewCount, nullptr));
    configViews_.resize(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    XR_CHECK(xrEnumerateViewConfigurationViews(instance_, systemId_, viewConfigType_,
                                               viewCount, &viewCount, configViews_.data()));
    if (viewCount > kMaxViews) {
        LOG_WARN("Runtime reported %u views; clamping to %u", viewCount, kMaxViews);
        viewCount = kMaxViews;
        configViews_.resize(viewCount);
    }
    viewCount_ = viewCount;
    LOG_INFO("View configuration: %u views", viewCount_);
    for (uint32_t i = 0; i < viewCount; ++i) {
        LOG_INFO("  view %u recommended %ux%u", i,
                 configViews_[i].recommendedImageRectWidth,
                 configViews_[i].recommendedImageRectHeight);
    }
    return true;
}

bool XrSession::CreateVulkanDevice() {
    // KHR_vulkan_enable2: the RUNTIME creates the VkInstance/VkDevice on our
    // behalf (xrCreateVulkanInstanceKHR / xrCreateVulkanDeviceKHR), appending
    // whatever instance/device extensions it needs AND enabling the device
    // features it depends on — notably VK_KHR_present_id/present_wait for
    // late-weave presentation pacing (runtime#838/#840, INV-5.9) — with zero
    // app-side feature code. We list only OUR OWN extensions in the create
    // infos; the runtime merges its requirements on top (deduplicated).
    PFN_xrGetVulkanGraphicsRequirements2KHR pfnGetReq2 = nullptr;
    PFN_xrCreateVulkanInstanceKHR pfnCreateVkInstance = nullptr;
    PFN_xrGetVulkanGraphicsDevice2KHR pfnGetDevice2 = nullptr;
    PFN_xrCreateVulkanDeviceKHR pfnCreateVkDevice = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(instance_, "xrGetVulkanGraphicsRequirements2KHR",
                                   (PFN_xrVoidFunction*)&pfnGetReq2));
    XR_CHECK(xrGetInstanceProcAddr(instance_, "xrCreateVulkanInstanceKHR",
                                   (PFN_xrVoidFunction*)&pfnCreateVkInstance));
    XR_CHECK(xrGetInstanceProcAddr(instance_, "xrGetVulkanGraphicsDevice2KHR",
                                   (PFN_xrVoidFunction*)&pfnGetDevice2));
    XR_CHECK(xrGetInstanceProcAddr(instance_, "xrCreateVulkanDeviceKHR",
                                   (PFN_xrVoidFunction*)&pfnCreateVkDevice));

    XrGraphicsRequirementsVulkan2KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    XR_CHECK(pfnGetReq2(instance_, systemId_, &req));
    LOG_INFO("Vulkan API range required: %u.%u - %u.%u",
             XR_VERSION_MAJOR(req.minApiVersionSupported), XR_VERSION_MINOR(req.minApiVersionSupported),
             XR_VERSION_MAJOR(req.maxApiVersionSupported), XR_VERSION_MINOR(req.maxApiVersionSupported));

    // ---- VkInstance: runtime-created; we contribute only the app-side extras —
    // (macOS) portability enumeration + the opt-in validation layer.
    std::vector<const char*> instExtPtrs;
    bool hasPortabilityEnum = false;
#if defined(__APPLE__)
    {
        // MoltenVK is a portability driver; the loader needs the enumeration ext +
        // flag to surface it. (Re-typed from cube_handle_vk_macos.)
        uint32_t availCount = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &availCount, nullptr);
        std::vector<VkExtensionProperties> avail(availCount);
        vkEnumerateInstanceExtensionProperties(nullptr, &availCount, avail.data());
        for (const auto& e : avail) {
            if (strcmp(e.extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0) {
                hasPortabilityEnum = true;
                instExtPtrs.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
                break;
            }
        }
    }
#endif

    VkApplicationInfo appInfo = {};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = MP_XR_APP_NAME;
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "None";
    appInfo.apiVersion = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = (uint32_t)instExtPtrs.size();
    ici.ppEnabledExtensionNames = instExtPtrs.data();
#if defined(__APPLE__)
    // Guarded like the detection block above: only Apple needs the portability
    // flag, and pre-1.3.215 Vulkan headers (Ubuntu 22.04) lack the constant.
    if (hasPortabilityEnum) {
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#else
    (void)hasPortabilityEnum;
#endif
    // Opt-in Vulkan validation for interop debugging (#28): MEDIAPLAYER_VK_VALIDATION=1.
    const char* kValLayer = "VK_LAYER_KHRONOS_validation";
    const bool wantValidation = [] {
        const char* e = std::getenv("MEDIAPLAYER_VK_VALIDATION");
        return e && *e && *e != '0';
    }();
    if (wantValidation) {
        instExtPtrs.push_back("VK_EXT_debug_utils");
        ici.enabledExtensionCount = (uint32_t)instExtPtrs.size();
        ici.ppEnabledExtensionNames = instExtPtrs.data();
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = &kValLayer;
        LOG_INFO("Vulkan validation layer requested (interop debug)");
    }
    for (const char* n : instExtPtrs) LOG_INFO("  VkInstance ext (app): %s", n);

    XrVulkanInstanceCreateInfoKHR xici = {XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xici.systemId = systemId_;
    xici.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xici.vulkanCreateInfo = &ici;

    VkResult vkRes = VK_SUCCESS;
    XrResult xrRes = pfnCreateVkInstance(instance_, &xici, &vkInstance_, &vkRes);
    if (XR_FAILED(xrRes) || vkRes != VK_SUCCESS) {
        LOG_ERROR("xrCreateVulkanInstanceKHR failed: XrResult=%d VkResult=%d",
                  (int)xrRes, (int)vkRes);
        return false;
    }
    LOG_INFO("Vulkan instance created via xrCreateVulkanInstanceKHR (runtime-managed extensions)");
    if (wantValidation) {
        auto pfnCreate = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
            vkInstance_, "vkCreateDebugUtilsMessengerEXT");
        if (pfnCreate) {
            VkDebugUtilsMessengerCreateInfoEXT dci = {
                VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
            dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                  VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            dci.pfnUserCallback = [](VkDebugUtilsMessageSeverityFlagBitsEXT,
                                     VkDebugUtilsMessageTypeFlagsEXT,
                                     const VkDebugUtilsMessengerCallbackDataEXT* d,
                                     void*) -> VkBool32 {
                LOG_ERROR("[vk-validation] %s", d->pMessage);
                return VK_FALSE;
            };
            VkDebugUtilsMessengerEXT msg = VK_NULL_HANDLE;
            pfnCreate(vkInstance_, &dci, nullptr, &msg);
        }
    }

    // ---- VkPhysicalDevice: the one the runtime is using.
    XrVulkanGraphicsDeviceGetInfoKHR devGetInfo = {XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    devGetInfo.systemId = systemId_;
    devGetInfo.vulkanInstance = vkInstance_;
    XR_CHECK(pfnGetDevice2(instance_, &devGetInfo, &physicalDevice_));
    {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physicalDevice_, &props);
        LOG_INFO("Vulkan device: %s", props.deviceName);
    }

    // ---- Graphics queue family.
    {
        uint32_t qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfams(qCount);
        vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &qCount, qfams.data());
        bool found = false;
        for (uint32_t i = 0; i < qCount; ++i) {
            if (qfams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                queueFamilyIndex_ = i;
                found = true;
                break;
            }
        }
        if (!found) {
            LOG_ERROR("No graphics queue family");
            return false;
        }
    }

    // ---- VkDevice: runtime-created (its own required extensions + features are
    // appended by xrCreateVulkanDeviceKHR). We pass only the APP's device
    // extensions — the zero-copy decode interop set on Windows, plus
    // VK_KHR_portability_subset when present (mandatory on MoltenVK) — each
    // filtered to what the physical device actually exposes.
    uint32_t devAvailCount = 0;
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &devAvailCount, nullptr);
    std::vector<VkExtensionProperties> devAvail(devAvailCount);
    vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &devAvailCount, devAvail.data());
    auto deviceHas = [&](const char* name) {
        for (auto& e : devAvail) if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };

    std::vector<const char*> devExtPtrs;
    if (deviceHas("VK_KHR_portability_subset")) {
        devExtPtrs.push_back("VK_KHR_portability_subset");
    }

#if defined(_WIN32)
    // Zero-copy decode (issue #28): import a D3D11VA-decoded NV12 surface straight into
    // Vulkan instead of the per-frame GPU->CPU->GPU round trip. Needs external-memory +
    // its Win32 handle variant; the ycbcr/bind/mem-reqs helpers are core in 1.1 (only
    // listed here if the driver still exposes them as separate extensions). All guarded
    // by deviceHas(), so a driver lacking any of them simply leaves zeroCopyCapable_ off
    // and playback keeps using the CPU-download path.
    for (const char* ext : {"VK_KHR_external_memory", "VK_KHR_external_memory_win32",
                            "VK_KHR_win32_keyed_mutex", "VK_KHR_sampler_ycbcr_conversion",
                            "VK_KHR_bind_memory2", "VK_KHR_get_memory_requirements2"}) {
        if (deviceHas(ext)) devExtPtrs.push_back(ext);
    }
    // Zero-copy needs both external-memory-win32 (import the D3D11 NV12 surface) and
    // win32-keyed-mutex (sync the D3D11 copy against the Vulkan sample).
    zeroCopyCapable_ = deviceHas("VK_KHR_external_memory_win32") &&
                       deviceHas("VK_KHR_win32_keyed_mutex");
    // MEDIAPLAYER_ZEROCOPY_FENCE: the decoder's shared D3D11 fences imported as timeline
    // semaphores, so the zero-copy frame is ordered on the GPU instead of by CPU waits. Only
    // when the switch is on, so the default device is unchanged.
    const char* zcFence = std::getenv("MEDIAPLAYER_ZEROCOPY_FENCE");
    if (zeroCopyCapable_ && zcFence && *zcFence && *zcFence != '0' && deviceHas("VK_KHR_external_semaphore") &&
        deviceHas("VK_KHR_external_semaphore_win32") && deviceHas("VK_KHR_timeline_semaphore")) {
        for (const char* ext : {"VK_KHR_external_semaphore", "VK_KHR_external_semaphore_win32",
                                "VK_KHR_timeline_semaphore"})
            devExtPtrs.push_back(ext);
        zeroCopyFenceCapable_ = true;
    } else if (zcFence && *zcFence && *zcFence != '0') {
        LOG_WARN("MEDIAPLAYER_ZEROCOPY_FENCE is set but the device lacks external / timeline semaphores");
    }
#endif

    // Zero-copy upload of capture rows (#238 phase 3, MEDIAPLAYER_ZERO_COPY_UPLOAD): a producer's host
    // blocks imported as buffers and read in place. Only when the switch is on, so the default
    // device is unchanged (VulkanRenderer::InitZeroCopy decides whether it is used).
    if (v210::Requested(std::getenv("MEDIAPLAYER_ZERO_COPY_UPLOAD")) && deviceHas("VK_EXT_external_memory_host")) {
        bool haveExtMem = false;
        for (const char* n : devExtPtrs) haveExtMem = haveExtMem || strcmp(n, "VK_KHR_external_memory") == 0;
        if (!haveExtMem && deviceHas("VK_KHR_external_memory")) devExtPtrs.push_back("VK_KHR_external_memory");
        devExtPtrs.push_back("VK_EXT_external_memory_host");
    }

    for (const char* n : devExtPtrs) LOG_INFO("  VkDevice ext (app): %s", n);

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = queueFamilyIndex_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)devExtPtrs.size();
    dci.ppEnabledExtensionNames = devExtPtrs.data();
#if defined(_WIN32)
    VkPhysicalDeviceTimelineSemaphoreFeaturesKHR timeline = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR};
    timeline.timelineSemaphore = VK_TRUE;
    if (zeroCopyFenceCapable_) dci.pNext = &timeline;
#endif

    XrVulkanDeviceCreateInfoKHR xdci = {XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xdci.systemId = systemId_;
    xdci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    xdci.vulkanPhysicalDevice = physicalDevice_;
    xdci.vulkanCreateInfo = &dci;

    vkRes = VK_SUCCESS;
    xrRes = pfnCreateVkDevice(instance_, &xdci, &device_, &vkRes);
    if (XR_FAILED(xrRes) || vkRes != VK_SUCCESS) {
        LOG_ERROR("xrCreateVulkanDeviceKHR failed: XrResult=%d VkResult=%d",
                  (int)xrRes, (int)vkRes);
        return false;
    }
    vkGetDeviceQueue(device_, queueFamilyIndex_, 0, &graphicsQueue_);
    LOG_INFO("Vulkan device + graphics queue created via xrCreateVulkanDeviceKHR (family %u)",
             queueFamilyIndex_);

#if defined(_WIN32)
    // Record the physical device's adapter LUID so the D3D11VA decode device can be
    // pinned to the SAME adapter (issue #28); a mismatch (iGPU+dGPU laptops) makes a
    // shared NV12 handle un-importable, in which case we fall back to the CPU path.
    if (zeroCopyCapable_) {
        VkPhysicalDeviceIDProperties idProps = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        props2.pNext = &idProps;
        vkGetPhysicalDeviceProperties2(physicalDevice_, &props2);
        if (idProps.deviceLUIDValid) {
            std::memcpy(deviceLUID_, idProps.deviceLUID, VK_LUID_SIZE);
            deviceLUIDValid_ = true;
        }
        LOG_INFO("Zero-copy decode: interop-capable (external_memory_win32), LUID %s",
                 deviceLUIDValid_ ? "acquired" : "unavailable");
    } else {
        LOG_INFO("Zero-copy decode: unavailable (no VK_KHR_external_memory_win32) — CPU upload path");
    }
#endif
    return true;
}

bool XrSession::CreateSessionWithWindowBinding(void* nativeWindowHandle) {
    XrGraphicsBindingVulkanKHR vkBinding = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    vkBinding.instance = vkInstance_;
    vkBinding.physicalDevice = physicalDevice_;
    vkBinding.device = device_;
    vkBinding.queueFamilyIndex = queueFamilyIndex_;
    vkBinding.queueIndex = 0;

#if defined(__APPLE__)
    XrCocoaWindowBindingCreateInfoDXR windowBinding = {};
    windowBinding.type = (XrStructureType)XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR;
    windowBinding.viewHandle = nativeWindowHandle; // NSView* (CAMetalLayer-backed, from SDL)
    if (hasWindowBindingExt_ && nativeWindowHandle) {
        vkBinding.next = &windowBinding;
        LOG_INFO("Using XR_DXR_cocoa_window_binding (NSView=%p)", nativeWindowHandle);
    }
#elif defined(_WIN32)
    XrWin32WindowBindingCreateInfoDXR windowBinding = {XR_TYPE_WIN32_WINDOW_BINDING_CREATE_INFO_DXR};
    windowBinding.windowHandle = nativeWindowHandle; // HWND
    // Experimental, PARKED — left as scaffolding (default off). MEDIAPLAYER_TRANSPARENT=1
    // asks the runtime/DP to compose the letterbox through to the desktop: the renderer
    // clears those regions to alpha 0 and the runtime honours per-pixel alpha
    // (the legacy chromaKeyColor field was removed by runtime#573, ABI v4). Set only at session creation; cannot toggle.
    //
    // Not finished, for two reasons found on Windows + LeiaSR:
    //   1. WINDOW: this still shows BLACK, not see-through. SDL hands us an ordinary
    //      HWND with an opaque redirection surface that sits on top of the pixels the DP
    //      composes through. Seeing it needs a window created with WS_EX_NOREDIRECTIONBITMAP
    //      + a null background brush (as the model/gauss demos' own Win32 windows do),
    //      then adopted into SDL via SDL_PROP_WINDOW_CREATE_WIN32_HWND_POINTER. SDL's
    //      default SDL_CreateWindow path can't request that extended style.
    //   2. PERF: the DP's background-capture composite ~halves framerate (60 -> ~25 fps
    //      at 4K here) — a poor trade for video. Revisit only if both are acceptable.
    if (const char* t = std::getenv("MEDIAPLAYER_TRANSPARENT"); t && *t && *t != '0') {
        windowBinding.transparentBackgroundEnabled = XR_TRUE;
        transparentBg_ = true;
    }
    if (hasWindowBindingExt_ && nativeWindowHandle) {
        vkBinding.next = &windowBinding;
        LOG_INFO("Using XR_DXR_win32_window_binding (HWND=%p, transparent-bg=%s)",
                 nativeWindowHandle, transparentBg_ ? "ON" : "off");
    }
#elif defined(__linux__) && !defined(__ANDROID__)
    // displayxr-common's window hands over its own binding chain: the xlib
    // binding, or the Wayland binding + XrWaylandSurfaceGeometryDXR (a
    // wl_surface has no size of its own; the helper declares it, and keeps
    // declaring it on every configure once attach_session() has run).
    auto* lh = static_cast<const Window::LinuxHandles*>(nativeWindowHandle);
    DxrLinuxWindow* lw = (hasWindowBindingExt_ && lh) ? lh->win : nullptr;
    const void* sessionChain = &vkBinding;
    if (lw != nullptr) {
        sessionChain = lw->session_binding_chain(&vkBinding);
        LOG_INFO("Using %s (%s)", lw->required_openxr_extension(), lw->describe().c_str());
    }
#else
    (void)nativeWindowHandle;
#endif

    XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &vkBinding;
#if defined(__linux__) && !defined(__ANDROID__)
    sci.next = sessionChain;
#endif
    sci.systemId = systemId_;
    XR_CHECK(xrCreateSession(instance_, &sci, &session_));
    LOG_INFO("OpenXR session created");
#if defined(__linux__) && !defined(__ANDROID__)
    if (lw != nullptr) {
        // The Wayland geometry feed (a no-op on X11), then the drag's phase
        // snap: the X11 drag routes every step through it, the Wayland drag
        // lattice probes it. Identity when the runtime does not serve it.
        lw->attach_session(instance_, session_);
        uint32_t cw = 0, ch = 0;
        lw->current_size(&cw, &ch);
        weaveSnap_ = std::make_unique<DxrWeaveSnap>();
        weaveSnap_->attach(instance_, session_, cw, ch);
        lw->set_snap_provider(&DxrWeaveSnap::callback, weaveSnap_.get());
        linuxWin_ = lw;
        LOG_INFO("xrWeaveSnapWindowRectDXR: %s", weaveSnap_->available()
                                                     ? "RESOLVED — window drags are phase-snapped"
                                                     : "unavailable — drags land on the raw pointer position");
    }
#endif
    return true;
}

void XrSession::EnumerateRenderingModes() {
    if (!hasDisplayInfoExt_) {
        LOG_INFO("No XR_DXR_display_info — using max view count + derived tiling");
        return;
    }
    xrGetInstanceProcAddr(instance_, "xrEnumerateDisplayRenderingModesDXR",
                          (PFN_xrVoidFunction*)&pfnEnumModes_);
    xrGetInstanceProcAddr(instance_, "xrRequestDisplayRenderingModeDXR",
                          (PFN_xrVoidFunction*)&pfnRequestMode_);
    if (!pfnEnumModes_) {
        LOG_WARN("xrEnumerateDisplayRenderingModesDXR unavailable");
        return;
    }

    uint32_t count = 0;
    if (XR_FAILED(pfnEnumModes_(session_, 0, &count, nullptr)) || count == 0) return;
    std::vector<XrDisplayRenderingModeInfoDXR> raw(count, {XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR});
    if (XR_FAILED(pfnEnumModes_(session_, count, &count, raw.data()))) return;

    modes_.clear();
    LOG_INFO("Rendering modes (%u):", count);
    for (uint32_t i = 0; i < count; ++i) {
        RenderingMode m;
        m.modeIndex = raw[i].modeIndex;
        m.viewCount = raw[i].viewCount;
        m.tileColumns = raw[i].tileColumns ? raw[i].tileColumns : 1;
        m.tileRows = raw[i].tileRows ? raw[i].tileRows : 1;
        m.viewScaleX = raw[i].viewScaleX > 0.0f ? raw[i].viewScaleX : 1.0f;
        m.viewScaleY = raw[i].viewScaleY > 0.0f ? raw[i].viewScaleY : 1.0f;
        m.hardware3D = raw[i].hardwareDisplay3D == XR_TRUE;
        m.requestable = raw[i].isRequestable == XR_TRUE;
        std::strncpy(m.name, raw[i].modeName, sizeof(m.name) - 1);
        modes_.push_back(m);
        if (raw[i].isActive == XR_TRUE) currentModeIndex_ = m.modeIndex;
        LOG_INFO("  [%u] '%s' views=%u tiles=%ux%u scale=%.3fx%.3f 3D=%d requestable=%d%s",
                 m.modeIndex, m.name, m.viewCount, m.tileColumns, m.tileRows,
                 m.viewScaleX, m.viewScaleY, m.hardware3D, m.requestable,
                 raw[i].isActive == XR_TRUE ? " (active)" : "");
    }
}

const XrSession::RenderingMode* XrSession::CurrentMode() const {
    for (const auto& m : modes_) {
        if (m.modeIndex == currentModeIndex_) return &m;
    }
    return nullptr;
}

uint32_t XrSession::ActiveViewCount() const {
    const RenderingMode* m = CurrentMode();
    const uint32_t want = m ? m->viewCount : viewCount_;
    uint32_t n = want;
    if (n == 0) n = 1;
    // Safety net, not the mechanism: with the PRIMARY_MULTIVIEW_DXR opt-in
    // viewCount_ IS the device max across modes, so this never fires. It would
    // fire on a runtime that refused the opt-in (viewCount_ == 2) while the
    // active mode is Quad — and silently rendering half a Quad atlas is exactly
    // the wrong-pixels-no-error failure #1486 was about, so say so once.
    if (n > viewCount_ && viewCount_ > 0) {
        if (!warnedViewClamp_) {
            warnedViewClamp_ = true;
            LOG_WARN("Active mode wants %u views but the %s view configuration reports only %u — "
                     "clamping (expect wrong pixels; the runtime did not advertise "
                     "PRIMARY_MULTIVIEW_DXR)",
                     want, DxrViewConfigTypeName(viewConfigType_), viewCount_);
        }
        n = viewCount_;
    }
    if (n > kMaxViews) n = kMaxViews;
    return n;
}

uint32_t XrSession::ActiveTileColumns() const {
    const RenderingMode* m = CurrentMode();
    return m ? m->tileColumns : tileColumns_;
}

uint32_t XrSession::ActiveTileRows() const {
    const RenderingMode* m = CurrentMode();
    return m ? m->tileRows : tileRows_;
}

float XrSession::ActiveViewScaleX() const {
    const RenderingMode* m = CurrentMode();
    return m ? m->viewScaleX : 1.0f;
}

float XrSession::ActiveViewScaleY() const {
    const RenderingMode* m = CurrentMode();
    return m ? m->viewScaleY : 1.0f;
}

uint32_t XrSession::ComputeViewRects(uint32_t canvasPxWidth, uint32_t canvasPxHeight,
                                     ViewRect* rects) const {
    const uint32_t count = ActiveViewCount();
    const uint32_t cols = ActiveTileColumns();
    const uint32_t rows = ActiveTileRows();

    // Per-view atlas size = canvas pixels * mode view-scale, clamped so the grid
    // fits in the swapchain (matches the runtime's reference handle apps).
    const uint32_t maxTileW = swapchain_.width / cols;
    const uint32_t maxTileH = swapchain_.height / rows;
    uint32_t tileW = (uint32_t)((float)canvasPxWidth * ActiveViewScaleX() + 0.5f);
    uint32_t tileH = (uint32_t)((float)canvasPxHeight * ActiveViewScaleY() + 0.5f);
    if (tileW == 0 || tileW > maxTileW) tileW = maxTileW;
    if (tileH == 0 || tileH > maxTileH) tileH = maxTileH;

    for (uint32_t v = 0; v < count; ++v) {
        const uint32_t col = v % cols;
        const uint32_t row = v / cols;
        rects[v].x = (int32_t)(col * tileW);
        rects[v].y = (int32_t)(row * tileH);
        rects[v].w = tileW;
        rects[v].h = tileH;
    }
    return count;
}

const char* XrSession::ActiveModeName() const {
    const RenderingMode* m = CurrentMode();
    return m ? m->name : "default";
}

bool XrSession::RequestNextMode() {
    if (!pfnRequestMode_ || modes_.empty()) {
        LOG_INFO("Mode switch unavailable (no rendering-mode extension)");
        return false;
    }
    // Find the current mode's position, then advance to the next *requestable* one.
    size_t cur = 0;
    for (size_t i = 0; i < modes_.size(); ++i) {
        if (modes_[i].modeIndex == currentModeIndex_) { cur = i; break; }
    }
    for (size_t step = 1; step <= modes_.size(); ++step) {
        const RenderingMode& cand = modes_[(cur + step) % modes_.size()];
        if (cand.requestable) {
            LOG_INFO("Requesting rendering mode [%u] '%s'", cand.modeIndex, cand.name);
            const XrResult r = pfnRequestMode_(session_, cand.modeIndex);
            if (XR_FAILED(r)) {
                LOG_INFO("Rendering mode request refused (XrResult %d)", (int)r);
                return false;
            }
            return true;
        }
    }
    LOG_INFO("No other requestable rendering mode available");
    return false;
}

// The two-mode contract by POSITION (runtime #2766, display_info v27): exactly two
// modes, modeIndex 0 (one view) and 1 — then 0 is the 2D mode and 1 the 3D mode, whatever
// their content. Slot 1 may be a one-view "Same as 2D" entry with hardware 3D off,
// so the 3D mode is never found by viewCount >= 2 / hardware3D under this contract.
// (A template so it takes XrSession's private RenderingMode without naming it.)
template <typename Mode>
static bool IsPositionalTwoMode(const std::vector<Mode>& modes) {
    if (modes.size() != 2) return false;
    bool has0 = false, has1 = false;
    for (const auto& m : modes) {
        has0 = has0 || (m.modeIndex == 0 && m.viewCount == 1);
        has1 = has1 || m.modeIndex == 1;
    }
    return has0 && has1;
}

int32_t XrSession::FindFlatMode() const {
    if (IsPositionalTwoMode(modes_)) {
        for (const auto& m : modes_)
            if (m.modeIndex == 0) return m.requestable ? 0 : -1;
    }
    // Older multi-mode runtime: prefer a mode that is mono AND drives the hardware to 2D; a mono mode that
    // leaves the lens on is the second-best answer and still beats a stereo one.
    const RenderingMode* fallback = nullptr;
    for (const auto& m : modes_) {
        if (!m.requestable || m.viewCount != 1) continue;
        if (!m.hardware3D) return (int32_t)m.modeIndex;
        if (fallback == nullptr) fallback = &m;
    }
    return fallback ? (int32_t)fallback->modeIndex : -1;
}

int32_t XrSession::FindStereoMode() const {
    if (IsPositionalTwoMode(modes_)) {
        for (const auto& m : modes_)
            if (m.modeIndex == 1) return m.requestable ? 1 : -1;
    }
    // Older multi-mode runtime: the first requestable mode that drives the hardware to 3D with two or more views
    // (the runtime lists them in its own preference order).
    for (const auto& m : modes_)
        if (m.requestable && m.hardware3D && m.viewCount >= 2) return (int32_t)m.modeIndex;
    return -1;
}

bool XrSession::CurrentModeIsFlat() const {
    const RenderingMode* m = CurrentMode();
    return m && m->viewCount == 1 && !m->hardware3D;
}

void XrSession::RequestMode(uint32_t modeIndex) {
    if (!pfnRequestMode_) return;
    for (const auto& m : modes_) {
        if (m.modeIndex == modeIndex && m.requestable) {
            LOG_INFO("Requesting rendering mode [%u] '%s'", m.modeIndex, m.name);
            pfnRequestMode_(session_, m.modeIndex);
            return;
        }
    }
    LOG_WARN("Rendering mode %u not found or not requestable", modeIndex);
}

bool XrSession::CreateLocalSpace() {
    XrReferenceSpaceCreateInfo ci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    ci.poseInReferenceSpace.orientation.w = 1.0f; // identity
    XR_CHECK(xrCreateReferenceSpace(session_, &ci, &localSpace_));
    return true;
}

bool XrSession::CreateSwapchain() {
    uint32_t formatCount = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(session_, 0, &formatCount, nullptr));
    std::vector<int64_t> formats(formatCount);
    XR_CHECK(xrEnumerateSwapchainFormats(session_, formatCount, &formatCount, formats.data()));
    if (formats.empty()) {
        LOG_ERROR("Runtime reported no swapchain formats");
        return false;
    }
    // Colour-encoding choice (#78). The runtime's first format is UNORM today, which
    // DECLARES linear pixels — but everything this app writes is display-referred
    // (encoded video / images). Prefer an _SRGB format so the declaration matches the
    // bytes; DXR_SWAPCHAIN_ENCODING=unorm restores the old formats[0] behaviour.
    // See src/ColorPolicy.h.
    const color::Encoding encoding = color::EncodingFromEnv();
    const char* why = nullptr;
    const int64_t selectedFormat = color::ChooseColorFormat(formats, encoding, &why);
    LOG_INFO("Colour swapchain format: %lld (%s) [DXR_SWAPCHAIN_ENCODING=%s] — %s",
             (long long)selectedFormat, color::IsSrgb8(selectedFormat) ? "sRGB" : "UNORM",
             color::EncodingName(encoding), why);

    // Size the swapchain to the display panel (the sim display's max atlas across
    // modes). Each active mode then tiles it as swapchain/(tileColumns x tileRows);
    // since every view's clear rect equals its declared projection rect, the runtime
    // samples exactly what we wrote regardless of the per-mode tile size.
    uint32_t width, height;
    if (displayPixelWidth_ > 0 && displayPixelHeight_ > 0) {
        width = displayPixelWidth_;
        height = displayPixelHeight_;
    } else {
        width = configViews_[0].recommendedImageRectWidth * 2;
        height = configViews_[0].recommendedImageRectHeight;
    }
    // display_info v28: never smaller than the runtime's stated worst case, so a live
    // 3D-mode switch (the v27 table-changed event) or a move to another screen always
    // fits without recreating the swapchain (ComputeViewRects clamps the tiles to it on
    // an older runtime). All zero on an older runtime: the size above stands.
    {
        XrDisplayRenderingWorstCaseDXR wc = {};
        wc.maxAtlasWidthPixels = worstAtlasWidth_;
        wc.maxAtlasHeightPixels = worstAtlasHeight_;
        const uint32_t cw = width, ch = height;
        dxr::SizeFromWorstCase(wc, false, cw, ch, &width, &height);
        LOG_INFO("Swapchain sizing: computed %ux%u, runtime worst case %ux%u -> %ux%u", cw, ch,
                 worstAtlasWidth_, worstAtlasHeight_, width, height);
    }

    XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = selectedFormat;
    ci.sampleCount = configViews_[0].recommendedSwapchainSampleCount;
    ci.width = width;
    ci.height = height;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(session_, &ci, &swapchain_.handle));
    swapchain_.format = selectedFormat;
    swapchain_.width = width;
    swapchain_.height = height;

    // Derive the tile grid the N views pack into: columns/rows = swapchain size
    // divided by the per-view recommended size. For a 2-view HMD this is 2x1
    // (classic SBS); for a 4-view light-field panel it's 2x2. Falls back so the
    // tiles always cover the image and there are at least viewCount_ of them.
    const uint32_t perViewW = configViews_[0].recommendedImageRectWidth;
    const uint32_t perViewH = configViews_[0].recommendedImageRectHeight;
    tileColumns_ = (perViewW > 0) ? (width / perViewW) : 1;
    tileRows_ = (perViewH > 0) ? (height / perViewH) : 1;
    if (tileColumns_ == 0) tileColumns_ = 1;
    if (tileRows_ == 0) tileRows_ = 1;
    while (tileColumns_ * tileRows_ < viewCount_) {
        // Prefer growing columns (horizontal parallax) before rows.
        if (tileColumns_ <= tileRows_) ++tileColumns_; else ++tileRows_;
    }
    LOG_INFO("Tile grid: %ux%u (%u views, per-view %ux%u)",
             tileColumns_, tileRows_, viewCount_, perViewW, perViewH);

    uint32_t imageCount = 0;
    XR_CHECK(xrEnumerateSwapchainImages(swapchain_.handle, 0, &imageCount, nullptr));
    std::vector<XrSwapchainImageVulkanKHR> images(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(swapchain_.handle, imageCount, &imageCount,
                                        (XrSwapchainImageBaseHeader*)images.data()));
    swapchain_.imageCount = imageCount;
    swapchainVkImages_.clear();
    for (auto& img : images) swapchainVkImages_.push_back(img.image);
    LOG_INFO("SBS swapchain: %u images", imageCount);
    return true;
}

bool XrSession::ResizeHud(uint32_t width, uint32_t height) {
    if (hudSwapchain_.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(hudSwapchain_.handle);
        hudSwapchain_.handle = XR_NULL_HANDLE;
    }
    hasHud_ = false;
    CreateHudSwapchain(width, height);
    return hasHud_;
}

void XrSession::CreateHudSwapchain(uint32_t width, uint32_t height) {
    uint32_t formatCount = 0;
    if (XR_FAILED(xrEnumerateSwapchainFormats(session_, 0, &formatCount, nullptr)) || !formatCount)
        return;
    std::vector<int64_t> formats(formatCount);
    if (XR_FAILED(xrEnumerateSwapchainFormats(session_, formatCount, &formatCount, formats.data())))
        return;
    // Same encoding choice as the colour swapchain (#78), but the CHANNEL ORDER is
    // load-bearing here and the generic first-_SRGB scan is not: what lands in this image
    // is always encoded bytes (the CPU text HUD's RGBA raster via a straight
    // vkCmdCopyBufferToImage, or ImGui's display-referred output copied across), and both
    // producers — and DumpExternalImage — assume R,G,B,A byte order. So the order is
    // R8G8B8A8_SRGB (43, honest AND 1:1) -> R8G8B8A8_UNORM (37, what this app used before
    // #78) -> the runtime's first. Under =unorm, 37 first so the legacy path is unchanged.
    const color::Encoding encoding = color::EncodingFromEnv();
    const char* why = "runtime's first format";
    const int64_t order[3] = {encoding == color::Encoding::Unorm ? color::kR8G8B8A8_UNORM
                                                                : color::kR8G8B8A8_SRGB,
                              encoding == color::Encoding::Unorm ? color::kR8G8B8A8_SRGB
                                                                 : color::kR8G8B8A8_UNORM,
                              0};
    int64_t fmt = formats[0];
    for (int64_t want : order) {
        if (want == 0) break;
        bool found = false;
        for (int64_t f : formats) if (f == want) { found = true; break; }
        if (found) {
            fmt = want;
            why = color::IsSrgb8(want) ? "encoding-honest, RGBA order (CPU upload stays 1:1)"
                                       : "legacy passthrough, exactly as before #78";
            break;
        }
    }

    XrSwapchainCreateInfo ci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                    XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = fmt;
    ci.sampleCount = 1;
    ci.width = width;
    ci.height = height;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(session_, &ci, &hudSwapchain_.handle))) {
        LOG_WARN("HUD swapchain creation failed — HUD unavailable");
        return;
    }
    hudSwapchain_.format = fmt;
    hudSwapchain_.width = width;
    hudSwapchain_.height = height;

    uint32_t imageCount = 0;
    xrEnumerateSwapchainImages(hudSwapchain_.handle, 0, &imageCount, nullptr);
    std::vector<XrSwapchainImageVulkanKHR> images(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    xrEnumerateSwapchainImages(hudSwapchain_.handle, imageCount, &imageCount,
                               (XrSwapchainImageBaseHeader*)images.data());
    hudSwapchain_.imageCount = imageCount;
    hudVkImages_.clear();
    for (auto& im : images) hudVkImages_.push_back(im.image);
    hasHud_ = true;
    LOG_INFO("HUD swapchain: %ux%u, %u images, format=%lld (%s) "
             "[DXR_SWAPCHAIN_ENCODING=%s] — %s",
             width, height, imageCount, (long long)fmt,
             color::IsSrgb8(fmt) ? "sRGB" : "UNORM", color::EncodingName(encoding), why);
}

bool XrSession::AcquireHudImage(uint32_t& imageIndex) {
    if (!hasHud_) return false;
    XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(hudSwapchain_.handle, &acq, &imageIndex))) return false;
    XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(hudSwapchain_.handle, &wait))) {
        XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(hudSwapchain_.handle, &rel);
        return false;
    }
    return true;
}

bool XrSession::ReleaseHudImage() {
    if (!hasHud_) return false;
    XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    return XR_SUCCEEDED(xrReleaseSwapchainImage(hudSwapchain_.handle, &rel));
}

bool XrSession::EnumerateDisplays(std::vector<DisplayEntry>& out) const {
    out.clear();
    if (!pfnEnumerateDisplays_ || instance_ == XR_NULL_HANDLE) return false;
    uint32_t n = 0;
    if (XR_FAILED(pfnEnumerateDisplays_(instance_, systemId_, 0, &n, nullptr)) || n == 0) return false;
    std::vector<XrDisplayDXR> d(n);
    std::vector<XrDisplayStableKeyDXR> k(n);
    for (uint32_t i = 0; i < n; ++i) {
        k[i] = {};
        k[i].type = XR_TYPE_DISPLAY_STABLE_KEY_DXR;  // v24; an older runtime leaves key ""
        d[i] = {};
        d[i].type = XR_TYPE_DISPLAY_DXR;
        d[i].next = &k[i];
    }
    if (XR_FAILED(pfnEnumerateDisplays_(instance_, systemId_, n, &n, d.data()))) return false;
    for (uint32_t i = 0; i < n && i < d.size(); ++i) {
        DisplayEntry e;
        e.key.assign(k[i].key, strnlen(k[i].key, sizeof(k[i].key)));
        e.deviceName.assign(d[i].deviceName, strnlen(d[i].deviceName, sizeof(d[i].deviceName)));
        e.x = d[i].desktopRect.offset.x;
        e.y = d[i].desktopRect.offset.y;
        e.w = (uint32_t)std::max(0, d[i].desktopRect.extent.width);
        e.h = (uint32_t)std::max(0, d[i].desktopRect.extent.height);
        e.systemDefault = (d[i].flags & XR_DISPLAY_SYSTEM_DEFAULT_BIT_DXR) != 0;
        out.push_back(e);
    }
    return !out.empty();
}

void XrSession::PollEvents() {
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance_, &event) == XR_SUCCESS) {
        switch (event.type) {
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                auto* e = reinterpret_cast<XrEventDataSessionStateChanged*>(&event);
                LOG_INFO("Session state: %s -> %s",
                         SessionStateName(sessionState_), SessionStateName(e->state));
                sessionState_ = e->state;
                switch (sessionState_) {
                    case XR_SESSION_STATE_READY: {
                        XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
                        bi.primaryViewConfigurationType = viewConfigType_;
                        if (XR_SUCCEEDED(xrBeginSession(session_, &bi))) {
                            sessionRunning_ = true;
                            LOG_INFO("Session running");
                        }
                        break;
                    }
                    case XR_SESSION_STATE_STOPPING:
                        xrEndSession(session_);
                        sessionRunning_ = false;
                        break;
                    case XR_SESSION_STATE_EXITING:
                    case XR_SESSION_STATE_LOSS_PENDING:
                        exitRequested_ = true;
                        break;
                    default:
                        break;
                }
                break;
            }
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                exitRequested_ = true;
                break;
            case (XrStructureType)XR_TYPE_EVENT_DATA_FILE_PICKER_COMPLETE_DXR: {
                auto* e = reinterpret_cast<XrEventDataFilePickerCompleteDXR*>(&event);
                if (e->requestId != pendingPickerId_) break;  // stale / not ours
                pendingPickerId_ = XR_NULL_ASYNC_REQUEST_ID_DXR;
                hasPickedFile_ = true;  // latched even on cancel (App clears its busy flag)
                pickedFile_ = (e->result == XR_FILE_PICKER_RESULT_SUCCESS_DXR) ? e->path : "";
                LOG_INFO("File picker complete: result=%d path='%s'", (int)e->result,
                         pickedFile_.c_str());
                break;
            }
            case (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR: {
                auto* e = reinterpret_cast<XrEventDataRenderingModeChangedDXR*>(&event);
                currentModeIndex_ = e->currentModeIndex;
                modeChanged_ = true;
                LOG_INFO("Rendering mode changed: %u -> %u ('%s': %u views %ux%u)",
                         e->previousModeIndex, e->currentModeIndex, ActiveModeName(),
                         ActiveViewCount(), ActiveTileColumns(), ActiveTileRows());
                break;
            }
            case (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR: {
                // display_info v27: the 3D mode was switched live — the table changed,
                // the index did not. Re-read it: the per-frame view count, tile grid and
                // view scale (ActiveViewCount / ComputeViewRects) and the mode name follow
                // from modes_. Latched like a mode change so the app names the new mode.
                dxr::RenderingModeTableChange change;
                if (dxr::DecodeRenderingModeTableChanged(
                        reinterpret_cast<const XrEventDataBaseHeader*>(&event), &change)) {
                    EnumerateRenderingModes();
                    currentModeIndex_ = change.activeModeIndex;
                    modeChanged_ = true;
                    LOG_INFO("Rendering mode table changed: mode %u is now '%s': %u views %ux%u",
                             change.activeModeIndex, ActiveModeName(), ActiveViewCount(),
                             ActiveTileColumns(), ActiveTileRows());
                    if (change.recreateSwapchains)
                        LOG_WARN("Rendering mode table change asks for swapchain recreation; not "
                                 "implemented — keeping the swapchain (the runtime resamples)");
                }
                break;
            }
            case (XrStructureType)XR_TYPE_EVENT_DATA_DISPLAYS_CHANGED_DXR:
                displaysChanged_ = true;  // Pro looks up its panel again (#133)
                break;
            case (XrStructureType)XR_TYPE_EVENT_DATA_INPUT_PROVIDERS_CHANGED_DXR:
                if (inputEventHandler_)
                    inputEventHandler_(reinterpret_cast<const XrEventDataBaseHeader*>(&event));
                break;
            case (XrStructureType)XR_TYPE_EVENT_DATA_LIFT_TASK_STATE_CHANGED_DXR:
            case (XrStructureType)XR_TYPE_EVENT_DATA_LIFT_PROVIDERS_CHANGED_DXR:
                // "Convert to 3D": the app's LiftClient follows the task's readiness.
                if (liftEventHandler_)
                    liftEventHandler_(reinterpret_cast<const XrEventDataBaseHeader*>(&event));
                break;
            case (XrStructureType)XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR: {
                // An agent invoked one of our registered tools. We're on the main loop, so
                // dispatch + answer here where player state is consistent (no locking).
                HandleMcpToolCall(reinterpret_cast<const XrEventDataMCPToolCallDXR*>(&event));
                break;
            }
            default:
                break;
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

bool XrSession::SetMcpAppId(const std::string& appId) {
    if (!HasMcpTools() || !pfnSetMcpAppInfo_) return false;
    XrMCPAppInfoDXR info = {XR_TYPE_MCP_APP_INFO_DXR};
    std::strncpy(info.appId, appId.c_str(), sizeof(info.appId) - 1);
    XrResult r = pfnSetMcpAppInfo_(session_, &info);
    if (XR_FAILED(r)) {
        LOG_WARN("xrSetMCPAppInfoDXR('%s') failed: XrResult=%d", appId.c_str(), (int)r);
        return false;
    }
    return true;
}

bool XrSession::RegisterMcpTool(const std::string& name, const std::string& description,
                               const std::string& schemaJson) {
    if (!HasMcpTools()) return false;
    XrMCPToolInfoDXR tool = {XR_TYPE_MCP_TOOL_INFO_DXR};
    tool.name = name.c_str();
    tool.description = description.c_str();
    tool.inputSchemaJson = schemaJson.empty() ? nullptr : schemaJson.c_str();
    XrResult r = pfnRegisterMcpTool_(session_, &tool);
    if (XR_FAILED(r)) {
        LOG_WARN("xrRegisterMCPToolDXR('%s') failed: XrResult=%d", name.c_str(), (int)r);
        return false;
    }
    LOG_INFO("Registered MCP tool '%s'", name.c_str());
    return true;
}

void XrSession::HandleMcpToolCall(const XrEventDataMCPToolCallDXR* call) {
    // Fetch the JSON arguments via the two-call idiom — the event's argsSize is the exact
    // capacity needed (incl. NUL). A no-arg tool reports argsSize 0; treat that as "{}".
    std::string args;
    if (pfnGetMcpToolCallArgs_ && call->argsSize > 0) {
        std::vector<char> buf(call->argsSize);
        uint32_t needed = 0;
        if (XR_SUCCEEDED(pfnGetMcpToolCallArgs_(session_, call->callId,
                                                (uint32_t)buf.size(), &needed, buf.data())))
            args.assign(buf.data());
    }

    // Dispatch to the app's handler (runs here, on the main loop). Answer EVERY call —
    // an unanswered call fails to the agent after ~5 s.
    bool success = true;
    std::string result;
    if (mcpToolHandler_) {
        result = mcpToolHandler_(call->toolName, args, success);
    } else {
        success = false;
        result = "{\"error\":\"no tool handler installed\"}";
    }
    if (pfnSubmitMcpToolResult_) {
        pfnSubmitMcpToolResult_(session_, call->callId,
                                success ? XR_TRUE : XR_FALSE, result.c_str());
    }
}

XrSession::PickerStatus XrSession::RequestFilePicker() {
    if (!pfnRequestFilePicker_) return PickerStatus::Unsupported;  // ext absent

    XrFilePickerInfoDXR info = {XR_TYPE_FILE_PICKER_INFO_DXR};
    info.mode = XR_FILE_PICKER_MODE_OPEN_DXR;
    info.flags = XR_FILE_PICKER_FLAG_NONE_DXR;
    std::strncpy(info.title, "Open media", sizeof(info.title) - 1);
    info.filterCount = 2;
    std::strncpy(info.filters[0].description, "Stereo media", XR_MAX_FILE_PICKER_FILTER_LENGTH_DXR - 1);
    std::strncpy(info.filters[0].extensions,
                 "*.mp4;*.mkv;*.mov;*.jpg;*.jpeg;*.png", XR_MAX_FILE_PICKER_FILTER_LENGTH_DXR - 1);
    std::strncpy(info.filters[1].description, "All files", XR_MAX_FILE_PICKER_FILTER_LENGTH_DXR - 1);
    std::strncpy(info.filters[1].extensions, "*.*", XR_MAX_FILE_PICKER_FILTER_LENGTH_DXR - 1);

    XrAsyncRequestIdDXR id = XR_NULL_ASYNC_REQUEST_ID_DXR;
    const XrResult r = pfnRequestFilePicker_(session_, &info, &id);
    if (r == XR_SUCCESS) {
        pendingPickerId_ = id;
        return PickerStatus::Pending;  // result arrives via the completion event
    }
    if (r == (XrResult)XR_FILE_PICKER_FALLBACK_TIER0_DXR) return PickerStatus::FallbackTier0;
    if (r == XR_ERROR_FEATURE_UNSUPPORTED) return PickerStatus::Unsupported;
    LOG_WARN("xrRequestFilePickerDXR failed: XrResult=%d", (int)r);
    return PickerStatus::Error;
}

bool XrSession::TakePickedFile(std::string& path) {
    if (!hasPickedFile_) return false;
    hasPickedFile_ = false;
    path = pickedFile_;
    pickedFile_.clear();
    return true;
}

bool XrSession::CaptureAtlas(const std::string& pathPrefix) {
    if (!pfnCaptureAtlasEXT_ || session_ == XR_NULL_HANDLE) return false;
    XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
    info.next = nullptr;
    // POST_COMPOSE = the full atlas handed to the display processor (our projection
    // tiles plus any window-space HUD) — i.e. exactly what gets woven to the panel.
    info.stage = XR_ATLAS_CAPTURE_STAGE_POST_COMPOSE_DXR;
    std::strncpy(info.pathPrefix, pathPrefix.c_str(), XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
    const XrResult r = pfnCaptureAtlasEXT_(session_, &info, nullptr);
    if (XR_FAILED(r)) {
        LOG_WARN("xrCaptureAtlasDXR failed: XrResult=%d", (int)r);
        return false;
    }
    LOG_INFO("Atlas capture requested -> %s_atlas.png", pathPrefix.c_str());
    return true;
}

bool XrSession::BeginFrame(Frame& frame) {
    frame.frameState = {XR_TYPE_FRAME_STATE};
    XrFrameWaitInfo waitInfo = {XR_TYPE_FRAME_WAIT_INFO};
    // The display's pacing, timed alone for the render loop's perf window (rhi/RenderPerf.h).
    const auto wait0 = std::chrono::steady_clock::now();
    const XrResult waited = xrWaitFrame(session_, &waitInfo, &frame.frameState);
    frame.waitFrameMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait0).count();
    if (XR_FAILED(waited)) {
        exitRequested_ = true;
        return false;
    }
    XrFrameBeginInfo beginInfo = {XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(session_, &beginInfo))) return false;

    frame.shouldRender = frame.frameState.shouldRender == XR_TRUE;
    // Only the active rendering mode's views are valid/used; the located array is
    // always sized to the max-over-all-modes capacity.
    frame.viewCount = ActiveViewCount();
    frame.locatedCount = 0;
    if (!frame.shouldRender) return true;

    // Locate with the *max* capacity (the runtime requires it); use [0, viewCount).
    XrViewLocateInfo locate = {XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = viewConfigType_;
    locate.displayTime = frame.frameState.predictedDisplayTime;
    locate.space = localSpace_;
    XrViewState viewState = {XR_TYPE_VIEW_STATE};
    for (uint32_t i = 0; i < kMaxViews; ++i) frame.views[i] = {XR_TYPE_VIEW};
    uint32_t viewCountOut = 0;
    // Viewer-independent content (display_info v25): the nominal viewer's fixed views,
    // and no viewer tracker started on our account (see SetViewerIndependentContent).
    XrViewLocateFixedViewerDXR fixedViewer = {XR_TYPE_VIEW_LOCATE_FIXED_VIEWER_DXR};
    fixedViewer.fixedViewer = XR_TRUE;
    if (FixedViewerLocates()) locate.next = &fixedViewer;
    // Depth cursor: prepends the hint (+ the measured-disparity request) and the draw
    // state to the two chains. A no-op unless the App enabled the helper.
    cursor_.chain(locate, viewState);
    if (XR_FAILED(xrLocateViews(session_, &locate, &viewState, viewCount_,
                               &viewCountOut, frame.views))) {
        frame.shouldRender = false;
        return true;
    }
    if ((viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) == 0 ||
        (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) == 0) {
        frame.shouldRender = false;
        return true;
    }
    frame.locatedCount = viewCountOut < kMaxViews ? viewCountOut : kMaxViews;
    // Hides the OS cursor exactly while the runtime draws the depth cursor.
    cursor_.afterLocate(frame.views, frame.viewCount < frame.locatedCount ? frame.viewCount : frame.locatedCount);
    // Never submit a view we did not locate. Clamp rather than drop the frame:
    // a short locate still yields a correct (if narrower) projection layer,
    // whereas layerCount 0 is a black panel with no error anywhere.
    if (viewCountOut < frame.viewCount) {
        if (!warnedViewClamp_) {
            warnedViewClamp_ = true;
            LOG_WARN("xrLocateViews returned %u views, active mode wants %u — submitting %u",
                     viewCountOut, frame.viewCount, viewCountOut);
        }
        frame.viewCount = viewCountOut;
        if (frame.viewCount == 0) {
            frame.shouldRender = false;
            return true;
        }
    }

    // Acquire + wait the SBS swapchain image the renderer will clear.
    XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(swapchain_.handle, &acq, &frame.imageIndex))) {
        frame.shouldRender = false;
        return true;
    }
    XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(swapchain_.handle, &wait))) {
        XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchain_.handle, &rel);
        frame.shouldRender = false;
        return true;
    }
    return true;
}

bool XrSession::EndFrame(Frame& frame, const ViewRect* rects, const HudSubmit* hud) {
    XrCompositionLayerProjectionView projViews[kMaxViews];
    XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};

    if (frame.shouldRender) {
        // Release the image we rendered into before submitting the layer.
        XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchain_.handle, &rel);

        // Each active view declares the same tile rect the renderer cleared, so the
        // runtime samples exactly what we wrote.
        for (uint32_t v = 0; v < frame.viewCount; ++v) {
            projViews[v] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            projViews[v].pose = frame.views[v].pose;
            projViews[v].fov = frame.views[v].fov;
            projViews[v].subImage.swapchain = swapchain_.handle;
            projViews[v].subImage.imageArrayIndex = 0;
            projViews[v].subImage.imageRect.offset = {rects[v].x, rects[v].y};
            projViews[v].subImage.imageRect.extent = {(int32_t)rects[v].w, (int32_t)rects[v].h};
        }
        // ADR-041 (runtime #1612): under PRIMARY_MULTIVIEW_DXR the layer must carry
        // EVERY located view, not just the active mode's. A 2D mode renders one
        // view; submitting only that one is rejected by xrEndFrame
        // (XR_ERROR_VALIDATION_FAILURE) and the panel keeps the last woven 3D
        // frame. Alias the unrendered tail onto view 0's tile — the runtime
        // ignores inactive views' pixels.
        uint32_t layerViews = frame.viewCount;
        if (frame.locatedCount > layerViews) {
            DxrAliasInactiveViews(projViews, frame.views, frame.locatedCount, frame.viewCount);
            layerViews = frame.locatedCount;
        }
        layer.space = localSpace_;
        layer.viewCount = layerViews;
        layer.views = projViews;
    }

    // Optional window-space HUD overlay on top of the projection layer.
    XrCompositionLayerWindowSpaceDXR hudLayer = {};
    const bool submitHud = frame.shouldRender && hud && hud->enabled && hasHud_;
    if (submitHud) {
        hudLayer.type = (XrStructureType)XR_TYPE_COMPOSITION_LAYER_WINDOW_SPACE_DXR;
        hudLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        hudLayer.subImage.swapchain = hudSwapchain_.handle;
        hudLayer.subImage.imageRect.offset = {0, 0};
        hudLayer.subImage.imageRect.extent = {
            hud->srcW > 0 ? hud->srcW : (int32_t)hudSwapchain_.width,
            hud->srcH > 0 ? hud->srcH : (int32_t)hudSwapchain_.height};
        hudLayer.subImage.imageArrayIndex = 0;
        hudLayer.x = hud->x;
        hudLayer.y = hud->y;
        hudLayer.width = hud->width;
        hudLayer.height = hud->height;
        hudLayer.disparity = hud->disparity;
    }

    // Flat regions of the HUD (Pro's panels) as Local2D layers: the same HUD image,
    // placed at the client-window rect its pixels land on. Inside those rects the runtime
    // shows the 2D layer instead of the weave (the implicit mask), so the panel reads as
    // crisp 2D and nothing is woven under it.
    XrCompositionLayerLocal2DDXR flatLayers[HudSubmit::kMaxFlat];
    uint32_t flatCount = 0;
    if (submitHud && hasLocal2DExt_ && hud->flatCount > 0 && hud->windowPxW > 0 && hud->windowPxH > 0) {
        const float srcW = (float)hudLayer.subImage.imageRect.extent.width;
        const float srcH = (float)hudLayer.subImage.imageRect.extent.height;
        const float sx = hud->width * (float)hud->windowPxW / srcW;  // HUD px -> window px
        const float sy = hud->height * (float)hud->windowPxH / srcH;
        const float ox = hud->x * (float)hud->windowPxW, oy = hud->y * (float)hud->windowPxH;
        for (int i = 0; i < hud->flatCount && i < HudSubmit::kMaxFlat; ++i) {
            HudSubmit::Rect r = hud->flat[i];
            // Clamp to the HUD image; skip what is empty after clamping.
            const int32_t x0 = std::max<int32_t>(0, r.x), y0 = std::max<int32_t>(0, r.y);
            const int32_t x1 = std::min<int32_t>((int32_t)srcW, r.x + r.w), y1 = std::min<int32_t>((int32_t)srcH, r.y + r.h);
            if (x1 <= x0 || y1 <= y0) continue;
            XrCompositionLayerLocal2DDXR& l = flatLayers[flatCount++];
            l = {};
            l.type = XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR;
            l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            l.subImage = hudLayer.subImage;
            l.subImage.imageRect.offset = {x0, y0};
            l.subImage.imageRect.extent = {x1 - x0, y1 - y0};
            const int32_t wx0 = (int32_t)std::floor(ox + x0 * sx), wy0 = (int32_t)std::floor(oy + y0 * sy);
            const int32_t wx1 = (int32_t)std::ceil(ox + x1 * sx), wy1 = (int32_t)std::ceil(oy + y1 * sy);
            l.rect.offset = {wx0, wy0};
            l.rect.extent = {wx1 - wx0, wy1 - wy0};
        }
    }

    const XrCompositionLayerBaseHeader* layers[2 + HudSubmit::kMaxFlat] = {
        reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer),
        reinterpret_cast<XrCompositionLayerBaseHeader*>(&hudLayer)};
    uint32_t layerCount = submitHud ? 2u : 1u;
    for (uint32_t i = 0; i < flatCount; ++i)
        layers[layerCount++] = reinterpret_cast<XrCompositionLayerBaseHeader*>(&flatLayers[i]);

    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = frame.frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = frame.shouldRender ? layerCount : 0u;
    endInfo.layers = frame.shouldRender ? layers : nullptr;

    return XR_SUCCEEDED(xrEndFrame(session_, &endInfo));
}

void XrSession::Shutdown() {
    if (device_ != VK_NULL_HANDLE) vkDeviceWaitIdle(device_);
#if defined(__linux__) && !defined(__ANDROID__)
    if (linuxWin_ != nullptr) {
        linuxWin_->set_snap_provider(nullptr, nullptr);  // the snap dies with the session
        linuxWin_ = nullptr;
    }
    weaveSnap_.reset();
#endif
    if (hudSwapchain_.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(hudSwapchain_.handle);
        hudSwapchain_.handle = XR_NULL_HANDLE;
    }
    if (swapchain_.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(swapchain_.handle);
        swapchain_.handle = XR_NULL_HANDLE;
    }
    if (localSpace_ != XR_NULL_HANDLE) {
        xrDestroySpace(localSpace_);
        localSpace_ = XR_NULL_HANDLE;
    }
    if (session_ != XR_NULL_HANDLE) {
        xrDestroySession(session_);
        session_ = XR_NULL_HANDLE;
    }
    if (device_ != VK_NULL_HANDLE) {
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (vkInstance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(vkInstance_, nullptr);
        vkInstance_ = VK_NULL_HANDLE;
    }
    if (instance_ != XR_NULL_HANDLE) {
        xrDestroyInstance(instance_);
        instance_ = XR_NULL_HANDLE;
    }
}

} // namespace mp
