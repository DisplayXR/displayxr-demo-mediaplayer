// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the DeoVR library reader (media/DeoVr): which strings are DeoVR sources,
// deovr:// and site-root URLs, relative references, the screenType / stereoMode mapping and
// the encoding picked per display. Pure string / JSON work: no FFmpeg, no network.

#include "media/DeoVr.h"

#include <cstdio>
#include <string>

using namespace mp;
using namespace mp::deovr;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                            \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

void TestSources() {
    CHECK(IsDeoVrSource("deovr://https://example.com/v.json"), "deovr:// link");
    CHECK(IsDeoVrSource("DEOVR://https://example.com/v"), "scheme is case-insensitive");
    CHECK(IsDeoVrSource("https://example.com/deovr"), "a site's root library");
    CHECK(IsDeoVrSource("https://example.com/lib/video.JSON?sig=1"), ".json with a query");
    CHECK(IsDeoVrSource("C:\\media\\deovr"), "a local library file named deovr");
    CHECK(!IsDeoVrSource("https://example.com/clip_180_LR.mp4"), "a video is not a library");
    CHECK(!IsDeoVrSource("C:\\media\\mydeovr.mp4"), "deovr only as the whole file name");

    CHECK(IsHttpFile("https://cdn.e.com/v_2160p.mp4?sig=abc"), "an https mp4 is a file");
    CHECK(!IsHttpFile("https://cdn.e.com/live/index.m3u8?x"), "HLS is a stream");
    CHECK(!IsHttpFile("https://cdn.e.com/a.mpd"), "DASH is a stream");
    CHECK(!IsHttpFile("rtsp://cam/stream"), "rtsp is a stream");
    CHECK(!IsHttpFile("C:\\v.mp4"), "a local file is not http");
    CHECK(ToFetchUrl("deovr://https://example.com/v.json") == "https://example.com/v.json", "strip deovr://");
    CHECK(ToFetchUrl("https://example.com") == "https://example.com/deovr", "bare site -> /deovr");
    CHECK(ToFetchUrl("https://example.com/") == "https://example.com/deovr", "site root -> /deovr");
    CHECK(ToFetchUrl("https://example.com/a.json") == "https://example.com/a.json", "a JSON URL is kept");

    CHECK(ResolveRef("https://e.com/lib/deovr", "v/a.mp4") == "https://e.com/lib/v/a.mp4", "relative");
    CHECK(ResolveRef("https://e.com/lib/deovr?x=1", "/v/a.mp4") == "https://e.com/v/a.mp4", "root-relative");
    CHECK(ResolveRef("https://e.com/lib/deovr", "//cdn.e.com/a.mp4") == "https://cdn.e.com/a.mp4", "scheme-relative");
    CHECK(ResolveRef("https://e.com/deovr", "http://o.com/a.mp4") == "http://o.com/a.mp4", "absolute");
    CHECK(ResolveRef("C:\\lib\\deovr", "a_180_LR.mp4") == "C:\\lib\\a_180_LR.mp4", "a local library");
    CHECK(ResolveRef("C:\\lib\\deovr", "D:\\v.mp4") == "D:\\v.mp4", "a drive path is absolute");
}

void TestVocabulary() {
    vr::Projection p;
    float fov = -1.f;
    CHECK(ProjectionFromScreenType("dome", p, fov) && p == vr::Projection::Equirect180 && fov == 0.f, "dome = VR180");
    CHECK(ProjectionFromScreenType("Sphere", p, fov) && p == vr::Projection::Equirect360, "sphere = VR360");
    CHECK(ProjectionFromScreenType("flat", p, fov) && p == vr::Projection::None, "flat");
    CHECK(ProjectionFromScreenType("fisheye", p, fov) && p == vr::Projection::Fisheye && fov == 180.f, "fisheye 180");
    CHECK(ProjectionFromScreenType("mkx200", p, fov) && fov == 200.f, "mkx200");
    CHECK(ProjectionFromScreenType("rf52", p, fov) && fov == 190.f, "rf52 (Canon)");
    CHECK(ProjectionFromScreenType("vrca220", p, fov) && fov == 220.f, "vrca220");
    CHECK(!ProjectionFromScreenType("cylinder", p, fov), "unknown screenType");
    CHECK(PackingFromStereoMode("sbs") == 1 && PackingFromStereoMode("TB") == 2, "sbs / tb");
    CHECK(PackingFromStereoMode("off") == 0 && PackingFromStereoMode("cuv") == 1, "off / cuv");
    CHECK(PackingFromStereoMode("") == -1, "unstated");
}

// The full-format example from deovr.com/doc, trimmed.
const char* kVideo = R"({
  "encodings": [{ "name": "h264", "videoSources": [
      { "resolution": 1080, "url": "https://e.com/v_1080p.mp4" },
      { "resolution": 2160, "url": "https://e.com/v_2160p.mp4" },
      { "resolution": 3840, "url": "https://e.com/v_3840p.mp4" } ] }],
  "title": "Example", "id": 123, "videoLength": 60,
  "is3d": true, "screenType": "dome", "stereoMode": "sbs", "skipIntro": 0,
  "timeStamps": [{ "ts": 15, "name": "Wall" }, { "ts": 40, "name": "Gate" }]
})";

void TestVideo() {
    Result r = Parse(kVideo, "https://e.com/v.json", 2400);
    CHECK(r.ok && r.items.size() == 1, "one video");
    if (r.items.size() != 1) return;
    const Item& it = r.items[0];
    CHECK(it.url == "https://e.com/v_2160p.mp4" && it.pickedHeight == 2160, "tallest source under the cap");
    CHECK(it.projection == vr::Projection::Equirect180 && it.projectionStated && it.packing == 1, "dome SBS");
    CHECK(it.title == "Example" && it.lengthSeconds == 60.0, "title / length");
    CHECK(it.chapters.size() == 2 && it.chapters[1].seconds == 40.0 && it.chapters[1].name == "Gate", "chapters");

    r = Parse(kVideo, "", 0);
    CHECK(r.ok && r.items[0].pickedHeight == 3840, "no cap = the tallest");
    r = Parse(kVideo, "", 720);
    CHECK(r.ok && r.items[0].pickedHeight == 1080, "everything over the cap = the shortest");

    r = Parse(R"({"title":"m","path":"m.jpg","screenType":"sphere","stereoMode":"tb","is3d":false})",
              "https://e.com/lib/x.json", 0);
    CHECK(r.ok && r.items[0].url == "https://e.com/lib/m.jpg", "path, resolved");
    CHECK(r.items[0].projection == vr::Projection::Equirect360 && r.items[0].packing == 0, "is3d false = mono");

    r = Parse(R"({"title":"f","encodings":[{"name":"h265","videoSources":[{"resolution":"2880","url":"f.mp4"}]}],
                 "screenType":"mkx200","stereoMode":"sbs"})", "https://e.com/x.json", 4096);
    CHECK(r.ok && r.items[0].pickedHeight == 2880 && r.items[0].fisheyeFovDeg == 200.f, "quoted resolution, mkx200");
}

void TestLibrary() {
    const char* lib = R"({
      "scenes": [
        { "name": "Library", "list": [
            { "title": "A", "videoLength": 10, "thumbnailUrl": "a.jpg", "video_url": "/videos/a.json" },
            { "title": "B", "path": "https://e.com/b.m3u8", "screenType": "sphere", "stereoMode": "tb" },
            { "title": "no source" } ] },
        { "name": "More", "list": [ { "title": "C", "video_url": "c.json" } ] } ],
      "authorized": "0"
    })";
    Result r = Parse(lib, "https://e.com/deovr", 2160);
    CHECK(r.ok && r.items.size() == 3, "three playable entries, the empty one dropped");
    if (r.items.size() != 3) return;
    CHECK(r.sceneName == "Library", "first scene name");
    CHECK(r.items[0].jsonUrl == "https://e.com/videos/a.json" && r.items[0].url.empty(), "short entry");
    CHECK(r.items[1].url == "https://e.com/b.m3u8" && r.items[1].packing == 2, "HLS path");
    CHECK(r.items[2].jsonUrl == "https://e.com/c.json", "second scene, relative");

    r = Parse(R"({"scenes":[],"authorized":"-1"})", "", 0);
    CHECK(!r.ok && !r.error.empty(), "auth refused");
    r = Parse("<html>", "", 0);
    CHECK(!r.ok, "not JSON");
    r = Parse(R"({"scenes":[{"name":"x","list":[]}]})", "", 0);
    CHECK(!r.ok, "empty library");
}

}  // namespace

// A remote library is untrusted: it may only name http(s) URLs (no local / UNC paths, no
// FFmpeg pseudo-protocols), while the user's own local library may name anything.
void TestRemoteLibraryStaysOnTheWeb() {
    const char* kHostile = R"({"scenes":[{"name":"s","list":[
        {"title":"unc","screenType":"dome","stereoMode":"sbs",
         "encodings":[{"videoSources":[{"resolution":2160,"url":"\\\\evil.example\\share\\a.mp4"}]}]},
        {"title":"drive","path":"C:\\Users\\me\\secret.mp4"},
        {"title":"posix","path":"/etc/passwd"},
        {"title":"proto","path":"concat:/etc/a|/etc/b"},
        {"title":"hop","video_url":"file:///etc/x.json"},
        {"title":"mixed","encodings":[{"videoSources":[
            {"resolution":4320,"url":"\\\\evil.example\\s\\8k.mp4"},
            {"resolution":1080,"url":"https://cdn.e.com/ok_1080.mp4"}]}]},
        {"title":"rel","path":"v/ok.mp4"}]}]})";
    Result r = Parse(kHostile, "https://e.com/lib/deovr", 0);
    CHECK(r.ok, "the safe entries still parse");
    // unc, drive and the file:// hop are dropped. "/etc/passwd" and "concat:..." are
    // RELATIVE references: they resolve onto the library's own site, which is safe.
    CHECK(r.items.size() == 4, "the three off-web entries are dropped");
    for (const Item& it : r.items)
        CHECK(it.url.rfind("https://", 0) == 0, "every surviving entry is a web URL");
    if (r.items.size() == 4) {
        CHECK(r.items[0].url == "https://e.com/etc/passwd", "a root-relative path stays on the site");
        CHECK(r.items[1].url == "https://e.com/lib/concat:/etc/a|/etc/b", "no FFmpeg protocol, a URL on the site");
        CHECK(r.items[2].url == "https://cdn.e.com/ok_1080.mp4", "an unsafe 8K source is skipped, the safe one picked");
        CHECK(r.items[3].url == "https://e.com/lib/v/ok.mp4", "a relative path resolves onto the web");
    }
    r = Parse(R"({"title":"t","path":"\\\\evil.example\\s\\a.mp4"})", "https://e.com/v.json", 0);
    CHECK(!r.ok, "a remote single video naming a UNC path is refused");

    r = Parse(R"({"title":"t","path":"D:\\v_180_LR.mp4"})", "C:\\lib\\deovr", 0);
    CHECK(r.ok && r.items.size() == 1 && r.items[0].url == "D:\\v_180_LR.mp4", "a local library may name local files");
}

int main() {
    TestSources();
    TestVocabulary();
    TestVideo();
    TestLibrary();
    TestRemoteLibraryStaysOnTheWeb();
    if (g_failures) {
        std::fprintf(stderr, "deovr_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("deovr_test: all passed\n");
    return 0;
}
