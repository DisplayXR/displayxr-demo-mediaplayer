// SPDX-License-Identifier: Apache-2.0
#include "media/DeoVr.h"

#include <algorithm>
#include <cctype>

#include <nlohmann/json.hpp>

namespace mp::deovr {

namespace {

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

bool StartsWithNoCase(const std::string& s, const char* prefix) {
    const std::string p(prefix);
    return s.size() >= p.size() && Lower(s.substr(0, p.size())) == p;
}

// The path part: query and fragment cut off.
std::string PathPart(const std::string& s) {
    const size_t q = s.find_first_of("?#");
    return q == std::string::npos ? s : s.substr(0, q);
}

// "scheme://host" for a URL, "" when `s` has no `scheme://`.
std::string Origin(const std::string& s) {
    const size_t sep = s.find("://");
    if (sep == std::string::npos || sep < 2) return "";
    const size_t slash = s.find('/', sep + 3);
    return slash == std::string::npos ? s : s.substr(0, slash);
}

bool IsAbsolute(const std::string& ref) {
    const size_t sep = ref.find("://");
    if (sep != std::string::npos && sep >= 2) return true;                       // URL
    if (ref.size() >= 2 && std::isalpha((unsigned char)ref[0]) && ref[1] == ':') return true;  // C:\x
    return ref.rfind("\\\\", 0) == 0;                                            // \\server\share
}

bool IsHttp(const std::string& s) { return StartsWithNoCase(s, "http://") || StartsWithNoCase(s, "https://"); }

// `ref` resolved against `base`, or "" when a library fetched from the web points off the web.
// A remote library is untrusted: it may only name http(s) URLs. Otherwise it could open a
// local file, an FFmpeg pseudo-protocol (file:, concat:, subfile:) or, on Windows, a UNC
// path (\\host\share\x.mp4), whose SMB connection hands the host the user's NTLM hash.
// A local library (the user's own file) may name anything.
std::string SafeRef(const std::string& base, const std::string& ref) {
    if (ref.empty()) return "";
    const std::string r = ResolveRef(base, ref);
    if (IsHttp(base) && !IsHttp(r)) return "";
    return r;
}

std::string Str(const nlohmann::json& o, const char* key) {
    auto it = o.find(key);
    return (it != o.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

double Num(const nlohmann::json& o, const char* key) {
    auto it = o.find(key);
    if (it == o.end()) return 0.0;
    if (it->is_number()) return it->get<double>();
    if (it->is_string()) {  // some libraries quote numbers
        try {
            return std::stod(it->get<std::string>());
        } catch (...) {
        }
    }
    return 0.0;
}

// The encoding for this display: the tallest source <= maxHeight, else the shortest one.
// Encodings are tried in order, so a library listing h265 before h264 keeps that preference
// at equal height.
bool PickSource(const nlohmann::json& encodings, const std::string& base, int maxHeight, std::string& url,
                int& height) {
    if (!encodings.is_array()) return false;
    std::string bestUrl, lowUrl;
    int best = -1, low = 0x7fffffff;
    for (const auto& enc : encodings) {
        if (!enc.is_object()) continue;
        auto vs = enc.find("videoSources");
        if (vs == enc.end() || !vs->is_array()) continue;
        for (const auto& src : *vs) {
            if (!src.is_object()) continue;
            const std::string u = SafeRef(base, Str(src, "url"));
            if (u.empty()) continue;
            int h = (int)Num(src, "resolution");
            if (h <= 0) h = (int)Num(src, "height");
            if ((maxHeight <= 0 || h <= maxHeight) && h > best) best = h, bestUrl = u;
            if (h < low) low = h, lowUrl = u;
        }
    }
    if (!bestUrl.empty()) {
        url = bestUrl;
        height = best;
        return true;
    }
    if (!lowUrl.empty()) {
        url = lowUrl;
        height = low;
        return true;
    }
    return false;
}

void ReadVideo(const nlohmann::json& v, const std::string& base, int maxHeight, Item& it) {
    it.title = Str(v, "title");
    it.lengthSeconds = Num(v, "videoLength");
    std::string url;
    int h = 0;
    if (PickSource(v.value("encodings", nlohmann::json()), base, maxHeight, url, h)) {
        it.url = url;
        it.pickedHeight = h;
    } else if (!SafeRef(base, Str(v, "path")).empty()) {
        it.url = SafeRef(base, Str(v, "path"));
    } else if (!SafeRef(base, Str(v, "video_url")).empty()) {
        it.jsonUrl = SafeRef(base, Str(v, "video_url"));
    }
    const std::string st = Str(v, "screenType");
    float fov = 0.0f;
    if (!st.empty() && ProjectionFromScreenType(st, it.projection, fov)) {
        it.projectionStated = true;
        it.fisheyeFovDeg = fov;
    }
    it.packing = PackingFromStereoMode(Str(v, "stereoMode"));
    // `is3d: false` forces mono playback in DeoVR, whatever stereoMode says.
    auto is3d = v.find("is3d");
    if (is3d != v.end() && is3d->is_boolean() && !is3d->get<bool>()) it.packing = 0;
    auto ts = v.find("timeStamps");
    if (ts != v.end() && ts->is_array())
        for (const auto& t : *ts)
            if (t.is_object()) it.chapters.push_back({Num(t, "ts"), Str(t, "name")});
}

}  // namespace

bool IsDeoVrSource(const std::string& s) {
    if (StartsWithNoCase(s, "deovr://")) return true;
    const std::string p = Lower(PathPart(s));
    if (p.size() >= 5 && p.compare(p.size() - 5, 5, ".json") == 0) return true;
    const size_t slash = p.find_last_of("/\\");
    return (slash == std::string::npos ? p : p.substr(slash + 1)) == "deovr";
}

bool IsHttpFile(const std::string& s) {
    if (!StartsWithNoCase(s, "http://") && !StartsWithNoCase(s, "https://")) return false;
    const std::string p = Lower(PathPart(s));
    auto ends = [&](const char* e) {
        const size_t n = std::char_traits<char>::length(e);
        return p.size() >= n && p.compare(p.size() - n, n, e) == 0;
    };
    return !ends(".m3u8") && !ends(".mpd");
}

std::string ToFetchUrl(const std::string& s) {
    std::string u = StartsWithNoCase(s, "deovr://") ? s.substr(8) : s;
    // DeoVR's browser asks a bare site for its root library.
    const std::string origin = Origin(u);
    if (!origin.empty() && (u == origin || u == origin + "/")) u = origin + "/deovr";
    return u;
}

std::string ResolveRef(const std::string& base, const std::string& ref) {
    if (ref.empty() || IsAbsolute(ref)) return ref;
    if (ref.rfind("//", 0) == 0) {  // scheme-relative
        const size_t sep = base.find("://");
        return sep == std::string::npos ? "https:" + ref : base.substr(0, sep + 1) + ref;
    }
    if (ref[0] == '/') {
        const std::string origin = Origin(base);
        if (!origin.empty()) return origin + ref;
        return ref;  // a POSIX absolute path
    }
    const std::string b = PathPart(base);
    const size_t slash = b.find_last_of("/\\");
    return slash == std::string::npos ? ref : b.substr(0, slash + 1) + ref;
}

bool ProjectionFromScreenType(const std::string& screenType, vr::Projection& out, float& fov) {
    const std::string t = Lower(screenType);
    fov = 0.0f;
    if (t == "flat") out = vr::Projection::None;
    else if (t == "dome") out = vr::Projection::Equirect180;
    else if (t == "sphere") out = vr::Projection::Equirect360;
    else if (t == "fisheye") out = vr::Projection::Fisheye, fov = 180.0f;
    else if (t == "fisheye190" || t == "rf52") out = vr::Projection::Fisheye, fov = 190.0f;
    else if (t == "mkx200") out = vr::Projection::Fisheye, fov = 200.0f;
    else if (t == "mkx220" || t == "vrca220") out = vr::Projection::Fisheye, fov = 220.0f;
    else return false;
    return true;
}

int PackingFromStereoMode(const std::string& stereoMode) {
    const std::string m = Lower(stereoMode);
    if (m == "sbs" || m == "lr" || m == "cuv") return 1;  // cuv: Canon RF5.2, two circles side by side
    if (m == "tb" || m == "ou") return 2;
    if (m == "off" || m == "mono") return 0;
    return -1;
}

Result Parse(const std::string& jsonText, const std::string& baseUrl, int maxHeight) {
    Result r;
    nlohmann::json j = nlohmann::json::parse(jsonText, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        r.error = "Not a DeoVR library (the file is not JSON)";
        return r;
    }
    if (Str(j, "authorized") == "-1") {
        r.error = "The DeoVR library refused the login";
        return r;
    }
    auto scenes = j.find("scenes");
    if (scenes != j.end() && scenes->is_array()) {
        for (const auto& sc : *scenes) {
            if (!sc.is_object()) continue;
            if (r.sceneName.empty()) r.sceneName = Str(sc, "name");
            auto list = sc.find("list");
            if (list == sc.end() || !list->is_array()) continue;
            for (const auto& v : *list) {
                if (!v.is_object()) continue;
                Item it;
                ReadVideo(v, baseUrl, maxHeight, it);
                if (!it.url.empty() || !it.jsonUrl.empty()) r.items.push_back(std::move(it));
            }
        }
    } else {
        Item it;
        ReadVideo(j, baseUrl, maxHeight, it);
        if (!it.url.empty() || !it.jsonUrl.empty()) r.items.push_back(std::move(it));
    }
    if (r.items.empty()) {
        r.error = "The DeoVR library lists no playable video";
        return r;
    }
    r.ok = true;
    return r;
}

}  // namespace mp::deovr
