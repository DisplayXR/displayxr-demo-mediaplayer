// SPDX-License-Identifier: Apache-2.0
//
// DeoVr: open the content DeoVR players open. DeoVR publishes video libraries as JSON (a file
// named `deovr` at a site's root, or any `.json` URL, documented at deovr.com/doc) and links
// them as `deovr://https://site/x.json`. This module turns that JSON into the sources this
// player opens, each with the projection, packing and fisheye FOV the JSON states, so a
// DeoVR library plays here in 3D with no per-site set-up.
//
// Pure string / JSON work: no FFmpeg, no network, no platform headers. The App fetches the
// text (DeoVrFetch) and hands it here; tests/deovr_test.cpp covers the mapping.
//
// The format, as this module reads it:
//   library  {"scenes":[{"name":..,"list":[ <video> | <short entry> ]}], "authorized":"0"}
//   short    {"title","videoLength","thumbnailUrl","video_url":"<url of a video's JSON>"}
//   video    {"title","id","videoLength","is3d","screenType","stereoMode",
//             "encodings":[{"name":"h264","videoSources":[{"resolution":2160,"url":..}]}],
//             "path": "<an image, or an HLS .m3u8>", "timeStamps":[{"ts":15,"name":..}]}
//   screenType  flat | dome (180 equirect) | sphere (360 equirect) | fisheye (180) |
//               mkx200 (200 deg fisheye) | mkx220 | vrca220 (220) | rf52 (Canon, 190)
//   stereoMode  sbs | tb | off (mono) | cuv (Canon RF5.2's own UV layout: read as SBS)
// Unknown fields are ignored; a field of the wrong type is treated as absent.
#pragma once

#include <string>
#include <vector>

#include "media/VrView.h"

namespace mp::deovr {

// One chapter mark (`timeStamps`).
struct Chapter {
    double seconds = 0.0;
    std::string name;
};

// One playable entry. Either `url` (a media file / stream / image) or `jsonUrl` (a short
// list entry: fetch that JSON to get the video) is set.
struct Item {
    std::string title;
    std::string url;      // the encoding picked for this display, or `path`
    std::string jsonUrl;  // a short entry's `video_url`, still to be resolved
    double lengthSeconds = 0.0;
    vr::Projection projection = vr::Projection::None;
    bool projectionStated = false;  // the JSON named a screenType (flat included)
    int packing = -1;               // -1 not stated, 0 mono, 1 SBS, 2 TB (VrView's packing hint)
    float fisheyeFovDeg = 0.0f;     // > 0 when the screenType names a lens
    int pickedHeight = 0;           // the chosen encoding's `resolution`, 0 for `path`
    std::vector<Chapter> chapters;
};

struct Result {
    bool ok = false;
    std::string error;  // a user-facing sentence when !ok
    std::string sceneName;  // the first scene's name, for a toast ("" for a single video)
    std::vector<Item> items;  // library order: scenes in order, each scene's list in order
};

// True for strings this module should resolve before they are opened: a `deovr://` link,
// a URL or path whose file name is `deovr` (a site root's library), or anything ending in
// `.json` (query / fragment ignored, case-insensitive).
bool IsDeoVrSource(const std::string& s);

// An http(s) URL of a media FILE (not an HLS / DASH manifest): the player opens it like a
// local file (seekable, with audio), rather than as a live stream.
bool IsHttpFile(const std::string& s);

// `deovr://https://x/y.json` -> `https://x/y.json`; a site root (`https://site` or
// `https://site/`) -> `https://site/deovr`, as DeoVR's own browser asks; anything else unchanged.
std::string ToFetchUrl(const std::string& s);

// Resolve `ref` against the URL the JSON came from (a library often lists relative paths).
// Absolute URLs and Windows / POSIX absolute paths are returned unchanged.
std::string ResolveRef(const std::string& base, const std::string& ref);

// Parse a library or a single video. A library fetched over http(s) may only name http(s)
// URLs: any other entry (a local or UNC path, another scheme) is dropped. `maxHeight` caps the encoding picked (the decoder's or
// the display's limit; 0 = no cap): the tallest source <= maxHeight wins, else the shortest.
// `baseUrl` resolves relative URLs.
Result Parse(const std::string& jsonText, const std::string& baseUrl, int maxHeight);

// The screenType / stereoMode vocabulary, exposed for the tests and the MCP tool.
bool ProjectionFromScreenType(const std::string& screenType, vr::Projection& out, float& fisheyeFovDeg);
int PackingFromStereoMode(const std::string& stereoMode);  // -1 unknown

}  // namespace mp::deovr
