# DXR Media Player

A lightweight, cross-platform **stereo media player** for the
[DisplayXR runtime](https://github.com/DisplayXR/displayxr-runtime). Plays
already-stereo **images** (side-by-side JPG/PNG) and **video** (side-by-side
H.264/H.265/AV1) on a 3D display, with a subtle 3D UI.

It's an OpenXR **client app**: the DisplayXR runtime + display processor do the
weaving. The player just decodes a stereo pair and submits left/right views — no
vendor SR SDK, no weaving, no CUDA dependency. For 2D (mono) content an optional
**Convert to 3D** toggle (Shift+L) asks the runtime's own 2D→3D conversion
(`XR_DXR_lift`) for a stereo pair; the player ships no depth model of its own.

> The minimal, un-bloated counterpart to Leia's `LeiaPlayerWin` — built on
> OpenXR + FFmpeg + SDL3 + Dear ImGui + stb. One Vulkan codebase for Windows,
> Linux, and macOS (Android planned).

## Status

✅ **M0–M6 complete — v1.0.0.** The full milestone arc is in: SDL3 window → OpenXR stereo
session → runtime weave (M0); SBS L/R routing (M1); FFmpeg video decode through a
triple-buffered `FrameRing` with aspect-correct letterboxing (M2); per-OS hardware decode
(VideoToolbox / D3D11VA+NVDEC / VAAPI) with software fallback (M3); a subtle-3D Dear ImGui
transport bar with per-eye parallax, convergence/L-R-swap controls, fullscreen, open-file,
and low-latency frame-exact scrubbing (M4); the macOS Vulkan path (M5); and Windows + macOS
installers with CI release-on-tag (M6).

Stereo images (JPG/PNG via stb_image, LIF and MPO containers, stereo HEIC) and SBS or MV-HEVC
video share the same decode → atlas → submit path; the runtime + display processor do all
weaving.

**Stereo layout resolution**, in priority order:

1. **Filename** — the `*_2x1` / `*_half_2x1` convention for side-by-side, `*_1x2` /
   `*_half_1x2` for top-bottom (left eye on top), and the release tokens `TB` / `OU` /
   `TAB` / `H-OU` as whole words of the file name (half unless the name says `full`).
2. **Container metadata** — a LIF, MPO or stereo HEIC container, an MV-HEVC stream, or
   `AVStereo3D` side data from MKV
   `StereoMode`, MP4 `st3d`, or an H.264 frame-packing SEI (which also says whether the
   eyes are packed R|L). Side-by-side and top-bottom packings are read; the frame aspect
   settles full vs half.
3. **Content** — cross-correlation of the two halves, which may conclude **mono only on
   unambiguous evidence**. Side-by-side only: top-bottom is never guessed from pixels.
4. **Otherwise the file is assumed to be stereo**, with the frame aspect settling
   full-SBS vs half-SBS.

Step 4 is a policy, not a measurement: this is a player for a 3D display, so mono is not a
use case, and *when in doubt, stereo*. That is what finally gets the common case right — a
half-SBS frame is dimensionally identical to a mono one (1920×1080 either way), so no
aspect threshold can tell them apart, and the old `>= 1.9 → full SBS, else mono` rule
therefore showed real half-SBS files flat.

Step 3 exists to rescue genuinely 2D files, and its thresholds are deliberately asymmetric:
mono has to prove itself, stereo is the fallback. They were calibrated on 2,380 real
7680×2160 stereo photographs plus the two variants each yields for free — its left eye
alone (real mono) and its halves squeezed (real half-SBS), 7,140 analyses in all — and
measured at **zero** real stereo images misclassified as 2D, with 2,367/2,380 mono
correctly identified. Correlation runs on a Sobel high-pass so the
match is illumination-invariant, and a mono verdict is vetoed by a systematic discontinuity
at the frame midpoint, which a real SBS frame has and a mono one does not.

The HUD names whichever signal decided, and **L** pins the layout by hand.
`MEDIAPLAYER_STEREO_DETECT=meta` skips step 3 if you want the pure filename/metadata/assume
ladder.

**Verified on macOS (Apple Silicon, MoltenVK)** against a local `displayxr-runtime` dev
build — correct per-eye L/R routing in 2-view (Squeezed SBS) and 4-view (Quad) modes, HUD
compositing, 114 FPS on M1 Pro. See [`docs/M5-NOTES.md`](docs/M5-NOTES.md). Windows builds
in CI; the macOS Vulkan path uses `VK_KHR_portability_enumeration` + `VK_KHR_portability_subset`
over an `XR_DXR_cocoa_window_binding` NSView.

Also in: live (continuous) window resize, an FPS counter in the title bar, and a
window-space stats **HUD** (toggle with **SHIFT+TAB**) showing fps / mode / source /
canvas / per-view tile.

```bash
# play a side-by-side stereo video or image
scripts/run_mediaplayer_handle_vk_macos.sh /path/to/clip_2x1.mp4
scripts/run_mediaplayer_handle_vk_macos.sh assets/test_LR_2x1.png
```

**The 2D | 3D switch** (basic player) sits at the bottom right and says how the file is
shown. Its default comes from the file: a 3D file opens in 3D (2D shows its left eye in the
flat mode), a 2D file opens in 2D (3D converts it, with look-around that eases back to the
centre). The choice is kept while walking the folder (Up / Down, the slideshow) and dropped
by any other open. Mode, Layout, the VR projection and the 2D->3D converter are in the top
bar's "..." menu.

**The top bar's right end** has **?** (the keyboard shortcuts; also **F1** or **?**, Esc
closes it), the slideshow toggle and **full screen** (also **F** / **F11**). While the picture
plays and the bar has faded, the mouse pointer hides too; moving the mouse brings both back.
The pointer never hides over the bar, an open menu, the shortcuts panel or the media browser.

**One player at a time** (Windows): opening a file while the player runs hands it to that
player, which comes to the front; `MEDIAPLAYER_MULTI_INSTANCE=1` allows a second copy.

Keys (the in-app **?** panel lists them all): **Ctrl+Shift+3** flips the 2D | 3D switch, **Ctrl+Shift+2** / **Ctrl+Shift+1** go to 2D / 3D (the DisplayXR-wide 2D/3D keys, the same in every DisplayXR app: the physical digit keys, Control on macOS, never Cmd; in Pro they switch the display's flat / stereo mode, each change showing the new mode's name for a couple of seconds, e.g. "Mode: 2D"). **V** no longer switches: for one release a bare V shows "2D/3D is now Ctrl+Shift+3". **SHIFT+TAB** toggles the HUD, **L** cycles the stereo
layout override (auto / mono / SBS-full / SBS-half / TB-full / TB-half), **Esc** quits (in a slideshow
started from the media browser, it goes back to the browser). Transport follows the
editor convention (Resolve, Premiere, Avid, RV): **Space** play/pause, **Left** / **Right**
one frame back/forward (**Shift** for a 5-frame jump; `[` / `]` do the same), **Up** /
**Down** previous/next asset in the folder. On a still, where there is no frame to step,
Left / Right walk the folder too. With no file argument it falls back to a RED|BLUE
left/right test pattern. See `PRD.md` §11 for the milestone map.

On Linux (X11 or native Wayland) the window is the same one the other DisplayXR demos use.
Move it by its title bar, or **right-drag anywhere in the picture**. Either drag keeps the
3D interlace in phase. **F** / **F11** toggle fullscreen on the 3D panel.

You can also **drag files or a folder onto the window**. Dropping several files at once
loads the first and makes the dropped set the list Up / Down and the slideshow walk.
Dropping a **folder** opens its first asset and starts the slideshow, with the folder as
that list — the same thing as passing the folder on the command line (or opening one with the
player already running), which starts the slideshow too.

The arrow beside **Open** opens a menu: **Open file...** (`Ctrl+O`), **Open folder...**
(`Ctrl+Shift+O`: the folder's first file opens and the folder becomes the Up / Down list) and
**Recent**, the last 12 files and folders you opened (with Open, Open folder, a drop or the
command line; walking a folder does not add to it). The list is kept in
`%APPDATA%\DisplayXR\MediaPlayer\recent.txt` (macOS: `~/Library/Application Support/DisplayXR/MediaPlayer/`,
Linux: `~/.config/displayxr/mediaplayer/`); `MEDIAPLAYER_RECENT_FILE` moves it (`off` keeps none).
One-time hints already shown are kept in `hints_shown.txt` in the same folder.

On **Windows**, **Open** (and `Ctrl+O`) shows the **media browser** outside a workspace: Recents,
Pictures, Videos, Downloads, **Media folders** (every folder Windows Search knows holds photos
or videos) and folders you pin, with thumbnails, 3D badges and an All / 3D / 2D filter. Files
kept online only (OneDrive) show a cloud and are not downloaded until you open one.
**Other files...** opens the system dialog. A click on a folder opens it; to **play a folder as a
slideshow**, right-click it (or long-press it on a touch screen) and pick **Play slideshow**, or
select it and press `Shift+Enter`. The play button in the browser's header (`Ctrl+Enter`) plays
the place shown, and a file's menu has **Play slideshow from here**. A folder's slideshow
includes its sub-folders and loops; **Esc** goes back to the browser. Details:
[docs/BROWSER.md](docs/BROWSER.md#desktop-windows).

## VR180 / VR360 viewer (#155)

VR180 and stereo VR360 files play as a **window into the scene**, steered with the mouse,
instead of a flat, distorted packed frame. Each eye's half of the frame is projected onto the
sphere and seen through a virtual camera window.

- **Projections:** equirectangular half sphere (YouTube VR180) and full sphere (VR360), side by
  side or top-bottom, and dual fisheye (raw VR180 camera files, equidistant, lens FOV 180 by
  default), and 360 cubemaps: the 3x2 cubemap (FFmpeg v360 `c3x2`, Spherical Video V2 `cbmp`
  layout 0, with its face padding) and the equi-angular cubemap (EAC, as YouTube streams 360
  video; FFmpeg v360 `eac`), mono or stereo. Stereo cubemap / EAC uses the same cylindrical
  window as stereo VR360 equirect. Mono 360 / 180 pans in 2D.
- **Detection:** MP4 / MOV / MKV spherical metadata (`sv3d` / `proj` / `equi` or `cbmp`, with
  `st3d` for the packing), then file-name tokens (`vr180`, `180`, `180x180`, `360`, `vr360`,
  `fisheye`, `cubemap` / `c3x2`, `eac`, with
  `3dh` / `sbs` / `lr` and `3dv` / `tb` for the packing; a bare `180` / `360` only counts on a
  frame of the right shape; a cubemap / EAC eye is 3:2). EAC carries no metadata FFmpeg reads
  (YouTube marks it with an sv3d mesh), so it comes from the name or the override. **P**
  cycles the projection override (auto / flat / VR180 / VR360 / fisheye / cubemap / EAC); **L** still sets the packing. MCP: `set_layout {projection, fisheye_fov_deg}`.
- **Projection picker:** while a VR file is on screen (or a detected one is shown flat) the top
  bar has a button naming its projection; it opens the list (Auto shows what was detected) and,
  for fisheye, the **lens FOV** slider (90-250°). The same list is under **Projection** in the
  "..." menu for any file. The first time a VR projection comes on, a hint says how to steer
  it; it is shown once, remembered in `hints_shown.txt` beside the Recent list.
- **Controls:** drag pans and tilts, the wheel zooms, **double-click** or **R** re-centres,
  the arrow keys pan in 5° steps (`[` / `]` step frames and PageUp / PageDown walk the folder
  meanwhile). MCP `get_view` / `set_view {yaw_deg, pitch_deg, fov_deg, recenter}`.
- **Life-size by default:** the window's field of view is the panel's real angular width at
  the nominal viewing distance (`XR_DXR_display_info`). Zooming also scales the disparity;
  auto-convergence (**A**) measures the rendered eye windows, so it keeps working.
- **The stereo pair stays rectified.** The two source cameras sit on a fixed horizontal
  baseline. Pitch is a real rotation about that baseline, so rows stay aligned. Yaw is **not**
  a rotation, which would add vertical disparity off-centre and flatten depth by ~cos(yaw):
  both eyes keep their image plane parallel to the baseline and the view pans as an
  **off-axis (lens-shifted) window** across it, clamped to ±65° (`MEDIAPLAYER_VR_PAN_MAX`)
  where its stretch becomes the trade. Stereo VR360 is omni-directional stereo; its window is
  cylindrical (row = elevation), which keeps the rows aligned at every heading. Convergence
  is a lens shift of the window too, so it never exposes a de-occlusion strip.
  `tests/vr_view_test.cpp` measures the vertical disparity across the whole pan / pitch / zoom
  range on synthetic scenes (≈0.003 px, against ~21 px for a naively rotated pair).
- **Test media:** `tools/vr/make_vr_fixtures.py --assets DIR` renders synthetic VR180,
  dual-fisheye and VR360 stills and clips (needs numpy + ffmpeg). Headless:
  `MEDIAPLAYER_VR=equirect180|equirect360|fisheye|cubemap|eac|flat`, `MEDIAPLAYER_VR_VIEW=yaw,pitch[,fov]`.
- Desktop only for now; Android touch control is a follow-up.

### DeoVR content

Libraries and files published for the DeoVR players ([deovr.com/doc](https://deovr.com/doc))
open here in 3D as they are:

- **File-name flags:** DeoVR's tokens are understood besides the ones above: `_180`, `_360`,
  `_fisheye`, the lens tokens `_fisheye190` / `_rf52` (190°), `_mkx200` (200°), `_mkx220` /
  `_vrca220` (220°), which also set the fisheye lens FOV, and `LR` / `3DH` / `SBS`,
  `TB` / `3DV` / `OverUnder`. `_alpha` and `_FB360` are ignored (no passthrough; spatial audio
  plays as plain audio).
- **DeoVR JSON:** open a `deovr://https://site/x.json` link, a site's root library
  (`https://site` asks for `https://site/deovr`, as DeoVR's own browser does), or any `.json`
  URL or file (the command line, Ctrl+U or a file open). The JSON's `screenType`
  (`flat`, `dome` = VR180, `sphere` = VR360, `fisheye`, `mkx200`, `rf52`, ...) and
  `stereoMode` (`sbs`, `tb`, `off`, `cuv`) set the projection, packing and lens FOV, ahead of
  metadata and the file name (a manual pick still wins). The encoding is the tallest source
  up to 4096 px (`MEDIAPLAYER_DEOVR_MAX_HEIGHT`). A library's `scenes` become the PageUp /
  PageDown list; short entries (`video_url`) are fetched when reached.
- **Playback:** an http(s) file opens like a local file (FFmpeg range requests: seek, audio,
  duration); `path` HLS / DASH entries use the stream path. The JSON is read off the render
  thread, but opening a remote file connects on it, as a network-share file does.
- **Not yet:** Canon RF5.2's custom UV layout (`cuv`) is shown as an equidistant 190° fisheye;
  `timeStamps` are read but not shown; DeoVR logins (`authorized`) and the remote-control
  protocol (TCP 23554) are not implemented.

## Live camera (#90)

A live **stereo camera** can stand in for a file: a side-by-side UVC webcam such as the
Acer **SpatialLabs Eyes**, or an HDMI/SDI rig behind a UVC capture box. Pick it from the
**Camera** menu next to **Open**, press **C**, or launch with `--camera`. The frame is
shown raw, with the left half going to the left eye. The layout is guessed from the frame
aspect (16:9 means SBS-half, so the Eyes' 3840x2160 shows as two 16:9 eyes), and **L**
cycles it as usual. **X** swaps the eyes, **Space** (or a click on the LIVE pill) freezes
the picture, and opening or dropping a file replaces the camera. While live, the top bar
shows the device, the camera and panel frame rates, and the frame age.

```bash
mediaplayer_handle_vk_win.exe --camera-list        # devices + formats; no runtime needed
mediaplayer_handle_vk_win.exe --camera             # default pick (SpatialLabs Eyes first)
mediaplayer_handle_vk_win.exe --camera=webcam      # index or name substring
mediaplayer_handle_vk_win.exe --camera --camera-fps=30
```

| flag / env | meaning |
|---|---|
| `--camera[=<sel>]`, `MEDIAPLAYER_CAMERA=<sel>` | start live. `<sel>` is empty or `auto` for the default pick, a number for an index from `--camera-list`, or a case-insensitive name substring. The CLI wins over the env var. |
| `--camera-fps=<N>`, `MEDIAPLAYER_CAMERA_FPS` | requested rate. The default is the highest rate at or below 60. |
| `MEDIAPLAYER_CAMERA_DENY="a;b"` | extra name substrings that are never opened |

A 3D panel's own **eye-tracking camera** (e.g. "SpatialLabs Tracking Camera") is never
opened: opening it would stop eye tracking. The same applies to IR and depth cameras.
Such devices show as `[blocked]` in `--camera-list` and are absent from the picker.
Capture uses SDL3's camera API and requests NV12. On Windows the Camera Frame Server
decodes the Eyes' MJPG, giving 60 fps at 3840x2160. A device that offers **only** MJPG is
not supported yet (follow-up). The same code builds on macOS; Linux compiles it with SDL's
camera backend off, so there no camera is found. SDL's Windows driver has no hot-plug,
so after an unplug use **Rescan** in the Camera menu (or press `C`): it re-lists the
devices and re-opens the same camera as soon as it is back.

## Auto-convergence (live and files, SBS and TB, #92)

**Off by default**: the picture is shown raw unless you turn this on (stereo stills with
no convergence of their own are the exception, see the last bullet). When on, the
player measures how far apart the subject sits in the two eyes and shifts the eyes in
opposite directions so the subject lands at the display plane. It measures the pixels
(NCC block matching on a downsampled luma plane, ~5 Hz, on a side thread). There is no
face detection and no calibration. Manual `-` / `=` convergence still applies on top.
It works on the live camera, a stream URL, and stereo files: video, image sequences and
stills (SBS JPG/PNG, MPO, LIF, stereo HEIC), and MV-HEVC clips. Side-by-side and top-bottom packings (full and half) are
both measured, on the eyes as shown (`X` and a container's R|L flag are respected).

What it does with each source:
- **Live / stream, or a playing clip**: frames are measured as they arrive, ~5 Hz, and
  the shift is smoothed (below).
- **A paused clip or a still** has one picture. It is measured once, and again only when
  something the measurement depends on changes: the layout, `X`, the subject policy, a
  pinned focus point, or turning auto-conv on.
- **A seek, a frame step or a new file** is a different picture: the shift snaps to the
  new measurement instead of gliding across the cut. A new file starts from 0, so a mono
  file never inherits the previous one's shift. A scene cut found during playback skips
  the rate limit and glides quickly to the new scene.
- **A LIF that carries its own convergence keeps it**: auto-conv stands aside (the HUD
  says `idle (LIF convergence)`) and is never stacked on the baked shift. A LIF without
  one is measured like an MPO.
- **A DisplayXR Camera file keeps its own convergence the same way**: an MPF still or
  `*_sbs.jpg` with `dxr:Convergence`, or a `*_sbs.mp4` with the static value and/or the
  per-frame `mett` track, is shown at the camera's suggested plane, frame by frame for a
  clip. Auto-conv stands aside on it (HUD `idle (file convergence, A re-measures)`): it
  neither re-measures on load nor overrides the track during playback, even with `A` left
  on from another file. **Pressing `A` on the file is an explicit re-measure**: auto-conv
  then measures it, seeded from the file's value, until `A` is turned off (back to the
  file's value) or another file opens. (A LIF differs: `A` stands aside on it.) `0` /
  `Backspace` still turn the file's value off / back on ("Convergence as shot"). With a
  layout other than full SBS pinned the file's value is not applied, and auto-conv
  measures as for any other file. A camera file without `dxr:Convergence` is measured
  like an MPO.
- **Not measured**: mono, the `Dual` two-track layout (this player decodes the first
  track only, so the second eye is not there to compare), a "Convert to 3D" picture,
  and zero-copy (`MEDIAPLAYER_ZEROCOPY=1`, Windows) frames, which carry no CPU pixels.
- **A stereo still with no convergence of its own** (a LIF without the field or with
  `"convergence": null`, a one-view LIF, whose pair is generated from its depth map, an
  MPO, a stereo HEIC) opens auto-converged even with auto-conv
  off, on every platform including Android (#180). The loader measures it once, with the
  same estimator, policy `nearest`; if no subject matches, a coarse whole-picture shift
  stands in. `0` turns it off, `Backspace` turns it back on, and the next file starts with
  it on. Turning `A` on or off hands the value over without a jump. Plain SBS stills stay
  at 0.

| control | effect |
|---|---|
| `A` / the **Auto-conv** button in the top bar (live, or a stereo file) | on / off (turning it off glides the shift back to 0) |
| `Shift+A` | subject policy: nearest -> sharp -> centre |
| `Ctrl+click` on the picture | pin the subject under the cursor (policy `focus`, template-tracked) |
| `--auto-conv[=nearest\|sharp\|centre]`, `MEDIAPLAYER_AUTO_CONV=<policy>` | start with it on. The CLI wins over the env var. `1`/`on` = the default policy, `0`/`off` = off. |
| `MEDIAPLAYER_AUTO_CONV_CLAMP=1`, `MEDIAPLAYER_AUTO_CONV_FRONT` / `_REAR` (percent) | opt-in comfort clamp + its budgets. Off by default: with a deep scene the clamp parks the nearest content at the plane and pushes the subject far behind it; the default keeps the subject at the plane. |
| MCP `set_auto_convergence {enabled, policy, focus_x, focus_y}` | same, for agents; `get_status` reports the `auto_conv_*` fields |

Subject policies:
- **nearest** (default): the nearest strong depth plane. This is right for a person in
  front of the camera, and it is the 3D call's rule.
- **sharp**: the sharpest quarter of the matched blocks. With a shallow depth of field
  the sharp region is the subject. If sharpness is flat across the frame it falls back to
  centre.
- **centre**: blocks weighted towards the middle of the frame.
- **focus**: a point you pinned with Ctrl+click.

On top of that measurement:
- A **comfort clamp** limits the nearest content (95th percentile of the block
  disparities) to 0.5 % of eye width in front of the plane, and the farthest content
  (5th percentile) to 1.5 % behind it. When both limits cannot hold, the front limit wins.
- A median-of-3 hold rides through dropouts such as a hand over the lens.
- A low-pass and a 0.2 %-of-eye-width-per-second rate limit smooth the shift. A scene cut
  is the exception: the shift snaps to the new scene.

The HUD shows `autoconv ON nearest  d=…  conv=…  ncc …  … ms` (for a file, while it is
on), or `autoconv ON  idle (…)` when there is nothing to measure. The log prints the same
once a second (`autoconv: nearest d=… conv=… target=…`), and `get_status` adds
`auto_conv_active`.

The measurement is a port of displayxr-web's `js/call/disparity.js` (the 3D video call's
auto-convergence), and it keeps that file's thresholds so web and native converge the
same way. See `src/media/AutoConvergence.h`.

## Streaming URL (live) (#93)

A **network stream** can stand in for a file or the camera, for example a studio's stereo
camera put online by an encoder. Open it from **Live... > Stream URL...** in the top bar
(or **Ctrl+U**), type or paste the URL and press **Enter**. The field remembers the last
URL. You can also launch with `--url <u>`, pass the URL as the media path, or set
`MEDIAPLAYER_URL`. The stream is played **live**, like the camera: there is no seek, loop
or duration, and every frame is shown as soon as it is decoded, with late ones dropped
rather than queued. The layout is guessed from the frame aspect (16:9 means SBS-half);
**L** cycles it and **X** swaps the eyes. **Space** (or a click on the pill) freezes the
picture while the stream keeps decoding. Opening a file or the camera replaces the stream,
and **Stop live** in the same menu ends it. Audio in a stream is ignored for now.

| scheme | notes |
|---|---|
| `rtsp://` / `rtsps://` | RTSP is forced over **TCP** (no UDP loss or NAT trouble). Put credentials in the URL: `rtsp://user:pass@cam/stream1`. |
| `rtmp://` / `rtmps://` | RTMP pull, for example from a local nginx-rtmp or a media server. |
| `udp://` / `rtp://` | MPEG-TS over UDP (unicast or multicast, `udp://@239.0.0.1:1234`). |
| `http://` / `https://` | progressive MPEG-TS / FLV / fragmented MP4. |
| `*.m3u8` | HLS, local or remote. Its latency is the playlist's (seconds), not the player's. |
| `*.mpd` | MPEG-DASH, VOD or live (dynamic MPD), local or remote (#195). Like HLS, its latency is the manifest's, and the rendition adapts to the network (below). Every desktop build (macOS since #201). |
| `srt://` | SRT (#198), caller by default: `srt://host:9000`. Options go in the query and are FFmpeg's libsrt ones: `mode=caller\|listener`, `streamid=…` (for example a media server's `read:<path>`), `passphrase=…` (AES; redacted in logs and `get_status`) and `latency=` in **microseconds** (`latency=200000` = 200 ms; libsrt's default is 120 ms). As a listener (`srt://0.0.0.0:9000?mode=listener`) the player waits up to 30 s for the sender. Every desktop build (macOS since #201). |

**Latency.** Demuxing runs with `fflags=nobuffer`, a 0.5 s `max_delay`, a small probe
(1 MB / 1.5 s, enough for a 4K SPS/PPS + IDR) and a low-delay decoder. The player adds
about one decoded frame of latency. Most of what remains is the sender's encoder and GOP:
use a zerolatency tune and a short keyframe interval (`-g 30`). The first picture shows at
the next keyframe.

**HLS and DASH play at their own pace (#197).** A segmented source arrives a segment
(2-10 s of media) at a time. The player demuxes it on a second thread up to 10 s ahead of
the picture and shows each frame at its timestamp, so a VOD plays at normal speed and a
live stream plays smoothly instead of in segment-sized bursts. When the network is slower
than the stream the picture waits ("stall", counted in the 5 s `Stream:` log line and in
`get_status` `stream_stalls`), then resumes once a second of media is queued again. Push
protocols (RTSP, SRT, UDP, RTMP) are still shown as soon as each frame decodes.

**Adaptive bitrate (#205).** When an HLS master playlist or a DASH manifest offers several
video renditions, the player starts on the best one within 3 Mbit/s, measures the
download throughput and the media queued ahead of the picture, and moves up or down the
ladder at segment boundaries without a gap or a repeated frame. The STREAM pill and the
`Stream:` log line show the rendition (`720p auto`). Agents fix it with the MCP tool
`set_stream_quality {quality: "auto" | <index> | "1080p"}` (index 0 = lowest bandwidth;
`get_status` lists `stream_renditions` and reports `stream_rendition`,
`stream_estimate_kbps`, `stream_buffer_s` and `stream_switches`);
`MEDIAPLAYER_STREAM_QUALITY=<index>` does the same from the start. A change shows once the
media already queued has played (up to 10 s). FFmpeg cannot abort a segment download, so
a switch also waits for the old rendition's segment in flight; on a sudden collapse of the
network the player drops it instead and skips that part of the segment.

**Reconnect.** A stream that stops (the sender is killed or the network drops) is detected
after 5 s without data (15 s for HLS and DASH). The pill turns amber (RECONNECTING) and the player
retries with a 1, 2, 4, 8 s backoff (capped) until the stream is back. The last picture
stays up in the meantime. A URL that never connects gives up after three attempts
(connect budget 8 s each; 15 s for HLS, 30 s for DASH, which fetches a first segment of every representation while opening) and returns to the idle screen with the error.

While streaming, the top bar shows `STREAM host · fps · Mbit/s`: a blue dot while streaming,
amber while connecting, reconnecting or frozen, grey once the stream has failed. The
SHIFT+TAB text HUD has the same line. Agents drive it with the MCP tool
`open_url {url}`. `get_status` reports `stream`, `stream_state`, `stream_url`
(password redacted), `stream_fps`, `stream_kbps`, `stream_stalls` and `reconnects`, and `close_camera`
stops a stream too.

**FFmpeg must have network input.** The installer's slim FFmpeg (`scripts/build-ffmpeg-slim.sh`,
`scripts/build_ffmpeg_linux.sh`, `scripts/build_ffmpeg_macos.sh`) enables it. An older slim tree used as a local
`-DFFMPEG_ROOT` does not, and every URL then fails with "Protocol not found". For local
work, point `FFMPEG_ROOT` at any full shared FFmpeg 8.x dev build instead; the gitignored
`third_party/ffmpeg-win64-full/` is the conventional place for it.

**Linux: no TLS.** The `.deb` bundles a private FFmpeg whose every library must install on
Ubuntu 22.04, 24.04 and 26.04. Each Linux TLS backend adds a library whose package name
differs across those releases (`libssl3` / `libssl3t64`), so the Linux build has no TLS:
`https://`, `rtsps://`, `rtmps://` and HLS over https are **Windows and macOS only**. Plain
`http`, `rtsp`, `rtmp`, `udp` and `rtp` work everywhere. Windows uses the system SChannel
(no extra DLL), macOS the system Secure Transport (no extra dylib).

Test it with no infrastructure by serving a camera from a second `ffmpeg` on the same box:

```bash
# sender: the Eyes over UDP MPEG-TS (scale keeps a laptop's x264 real-time; check speed>=1x)
ffmpeg -f dshow -rtbufsize 200M -video_size 3840x2160 -framerate 30 -i video="SpatialLabs Eyes" \
       -vf scale=1920:-2 -c:v libx264 -preset ultrafast -tune zerolatency -g 30 -pix_fmt yuv420p \
       -f mpegts "udp://127.0.0.1:5004?pkt_size=1316"
mediaplayer_handle_vk_win.exe --url udp://127.0.0.1:5004

# or over HTTP (the sender serves one client, then exits)
ffmpeg ...same input/encode... -listen 1 -f mpegts http://127.0.0.1:8080
mediaplayer_handle_vk_win.exe --url http://127.0.0.1:8080
```

Kill the sender to watch it reconnect, then start it again and the picture comes back.

| flag / env / key | meaning |
|---|---|
| `--url <u>`, `--url=<u>`, a URL as the path | start on the stream (`--camera` wins if both are given) |
| `MEDIAPLAYER_URL=<u>` | opens at launch when the command line names nothing else, and prefills the Stream URL field |
| **Ctrl+U** | the Stream URL field |

## Settings (#265)

The gear at the right end of the top bar, **Ctrl+,** (Cmd+, on macOS), or "Settings..." in
the "..." menu opens the **Settings** window. Esc closes it. Changes apply at once and are
kept in `settings.txt`, beside the Recent list (`%APPDATA%\DisplayXR\MediaPlayer\` on
Windows, `~/Library/Application Support/DisplayXR/MediaPlayer/` on macOS,
`~/.config/displayxr/mediaplayer/` on Linux). The file is `key=value` lines and may be
edited by hand: comments and keys the player does not know are kept when it saves. With no
file the player behaves as before.

| Key | Default | Row |
|---|---|---|
| `browser.enabled` | `1` | Use the media browser for Open (Windows; off = the system file dialog) |
| `browser.at_start` | `1` | Start in the media browser when opened with no file |
| `browser.source.index` | `1` | Show Media folders (the Windows Search index) |
| `browser.source.libraries` | `1` | Show Pictures, Videos, Downloads |

`MEDIAPLAYER_SETTINGS_FILE=<path>` uses another file (`off` = keep nothing). A browser test
run (`MEDIAPLAYER_SHOW_BROWSER`) leaves the user's file alone unless that variable is set.
Media Player Pro keeps its own file; its rows are in the Pro user guide.

## Media Player Pro (Windows, macOS)

The same source tree also builds **Media Player Pro** (`mediaplayer_pro_handle_vk_<plat>`), a
3D monitoring and review player: everything above plus an inspector panel, QC views (left,
right, eye difference, anaglyph), pan/zoom, and a grade (exposure, ASC CDL, `.cube` 3D
LUT, OpenColorIO). It has its own installers (`DisplayXRMediaPlayerProSetup-*.exe` and
`DisplayXRMediaPlayerPro-*.pkg`, released together on `pro-v*` tags), installs alongside
the Media Player (its own app, bundle id and package id), and is not part of the DisplayXR
bundle. macOS: `./scripts/build_macos.sh --pro --ocio --installer`. See
[`docs/PRO.md`](docs/PRO.md) (developer reference) and
[`docs/PRO-USER-GUIDE.md`](docs/PRO-USER-GUIDE.md) (user guide).

## Requirements

- A working DisplayXR runtime install (or dev build) — this app cannot run without it.
- Vulkan (SDK, or Homebrew `vulkan-loader` + `molten-vk` on macOS), an OpenXR loader,
  CMake ≥ 3.24, a C++17 compiler. SDL3 is fetched and built automatically.
- FFmpeg / Dear ImGui / stb arrive in M1–M4 (not needed for M0).

## Build & run (macOS — verified)

```bash
# Configure + build. The OpenXR loader is auto-found via find_package; if you built
# the Khronos OpenXR-SDK to a custom prefix, hint it with -DCMAKE_PREFIX_PATH.
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=/tmp/openxr-install
cmake --build build

# Run against a local DisplayXR dev runtime (helper sets XR_RUNTIME_JSON to the
# sibling checkout's dev manifest; override XR_RUNTIME_JSON to point elsewhere).
scripts/run_mediaplayer_handle_vk_macos.sh
# equivalently:
XR_RUNTIME_JSON=/path/to/displayxr-runtime/build/openxr_displayxr-dev.json \
    ./build/mediaplayer_handle_vk_macos
```

Press **Esc** or close the window to exit. The two-plus eye views clear to distinct
colors and weave on a 3D display (a single color shows on a 2D-fallback mode).
Set `MEDIAPLAYER_LOG_DEBUG=1` for verbose logs.

> If `find_package(OpenXR)` finds nothing, the build fetches and compiles the
> pinned Khronos OpenXR-SDK loader automatically.

## Supported formats (v1 target)

| Type | Formats | Notes |
|---|---|---|
| Images | SBS JPG/PNG/GIF/BMP, LIF, MPO, HEIC | layout from filename / container / content, else 2D; a GIF shows its first frame |
| DisplayXR Camera files | MPF stereo `.jpg`, `*_sbs.jpg`, `*_sbs.mp4` (DisplayXR stereo media format v1) | layout from the file's `dxr:` XMP; opens at the file's own convergence (`dxr:Convergence`, per-frame `mett` track for clips), which wins over auto-convergence like a LIF's. Desktop and Android |
| Phone spatial capture | stereo HEIC photos, MV-HEVC video (`.mov` / `.mp4`), as written by Apple spatial capture and the Samsung Galaxy "3D Capture" mode | detected automatically, no conversion: both views are composed side by side (HUD: `MV-HEVC` / `stereo HEIC`). Eye order from the file: the HEIF `ster` group, the MV-HEVC eye tags, else base view = left. A HEIC with no stereo group shows its primary image flat. Desktop, FFmpeg 7.1+ (the shipped builds); MV-HEVC decodes in software. Not on Android yet |
| Video | SBS H.264 / H.265 / AV1 / VP8 / VP9 / MPEG-4 (MP4/MKV/MOV/M4V/WEBM/3GP) | hardware decode via FFmpeg, CPU fallback; `AVStereo3D` side data honoured incl. eye order |
| 2D (mono) stills, video, live | anything above that is mono, or pinned Mono with `L` | optional **Convert to 3D** (Shift+L / top-bar toggle / MCP `set_convert_3d`): the runtime's `XR_DXR_lift` `VIEWS_MONO` task returns a side-by-side pair that replaces the picture. Off on every load. Hidden when the runtime has no `XR_DXR_lift`; greyed with the reason when the task cannot serve this session |

## Runtime compatibility

<!-- Covenant: which displayxr-runtime versions this demo is verified against.
     Updated on each release per docs/roadmap/demo-distribution.md. -->
| Media player | Verified against runtime |
|---|---|
| v1.0.0 | v1.10.2 |

v1.0.0 is verified against the DisplayXR runtime **v1.10.2** release line (the
current `versions.json[runtime]` pin). Coupling is **extension-wire-protocol only** —
the demo needs the runtime's window-binding + stereo-session extensions
(`XR_DXR_win32_window_binding` / `XR_DXR_cocoa_window_binding`, `XR_DXR_display_info`),
so any runtime exposing that protocol should work, but v1.10.2 is the combination this
release was validated against.

**Convert to 3D** needs `XR_DXR_lift` **spec 4** with CPU image transport: runtime
**v2.45.0** or later, and only for sessions the runtime opens that transport to. On
v2.45–v2.47 that means a Windows IPC session (the player under the shell, or
`XRT_FORCE_MODE=ipc`); an in-process Vulkan session — the player's default — sees the
task with no transport and shows the toggle disabled until the runtime adds it. Older
runtimes simply hide the toggle. Test hook: `MEDIAPLAYER_CONVERT=1` switches it on
headlessly. On a runtime with `XR_DXR_lift` **spec 5** (provider candidates, runtime #2178) a
small selector beside the toggle lists the runtime's converters by their own names and
state; a pick applies to this session only and is never saved (the default stays in
DisplayXR's settings / `displayxr-cli conv use`).

**Media Player Pro** needs runtime **v2.61.0** or later: from 2.61 the runtime keys display
calibration by the display's stable key, and older runtimes fall back to the device name, so a
calibration can land on the wrong panel. The Pro Windows installer warns below 2.61 and lets you
go on; the Pro `.deb` declares `Depends: displayxr-runtime (>= 2.61.0)` (#169).

**Input** (top bar, runtimes with `XR_DXR_input_providers`): pick which of the runtime's
input providers drives this app's controllers / hands / gamepad, by the providers' own names; the
pick is a request for this run only unless you tick *Remember for this app*, which saves
the same per-app setting DisplayXR's settings edit. Hidden on runtimes without it.

## License

Apache-2.0 — see `LICENSE`. Bundled media samples carry their own licenses.
