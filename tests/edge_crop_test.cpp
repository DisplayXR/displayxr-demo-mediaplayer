// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the common window (media/EdgeCrop.h): a reconverged picture shows only
// where both eyes have picture. Each case lays out the two eyes the way App.cpp draws
// them (enlarge about the window's centre, scale the shift, clip both eyes to the span
// they share) and checks, column by column, that no column has picture in one eye only.

#include "media/EdgeCrop.h"

#include <cmath>
#include <cstdio>

namespace ec = mp::edgecrop;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                            \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

bool Near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

// One case: a picture picW wide centred in a window [0, winW), eyes shifted +-d.
struct Shown {
    float w = 0.0f;           // enlargement
    float clip0 = 0, clip1 = 0;  // the clip both eyes get
    int oneEyeColumns = 0;    // columns with picture in exactly one eye
    int bothColumns = 0;      // columns with picture in both
};

Shown Lay(float picW, float winW, float d) {
    Shown r;
    r.w = ec::CropFor(picW, winW, d);
    const float z = ec::Zoom(r.w);
    const float cx = 0.5f * winW;
    const ec::Span common = ec::Common(cx, picW, r.w, d);
    r.clip0 = std::fmax(0.0f, common.x0);
    r.clip1 = std::fmin(winW, common.x1);
    const float half = 0.5f * picW * z;
    for (int x = 0; x < (int)winW; ++x) {
        const float c = (float)x + 0.5f;
        const bool clipped = c >= r.clip0 && c < r.clip1;
        const bool left = clipped && c >= cx - half + d * z && c < cx + half + d * z;
        const bool right = clipped && c >= cx - half - d * z && c < cx + half - d * z;
        if (left != right) ++r.oneEyeColumns;
        if (left && right) ++r.bothColumns;
    }
    return r;
}

void TestNoShift() {
    std::printf("no shift: nothing changes\n");
    const Shown s = Lay(1000, 1000, 0);
    CHECK(s.w == 0.0f, "w = 0");
    CHECK(s.bothColumns == 1000 && s.oneEyeColumns == 0, "the whole window, both eyes");
}

void TestCovered() {
    std::printf("a shift inside the cap: the window stays full in both eyes\n");
    // d = 40 px each way on a 1000 px picture: c = 2d / W = 0.08 eye widths.
    const Shown s = Lay(1000, 1000, 40);
    CHECK(Near(s.w, 0.08f), "w = |c| (the camera's rule)");
    CHECK(s.oneEyeColumns == 0, "no one-eye column");
    CHECK(s.bothColumns == 1000, "both eyes fill the window edge to edge");
    // Without the crop the same shift leaves 2 x 40 columns with one eye only.
    int oneEye = 0;
    for (int x = 0; x < 1000; ++x) {
        const float c = x + 0.5f;
        const bool l = c >= 40, r = c < 960;
        oneEye += l != r;
    }
    CHECK(oneEye == 80, "(the strips the crop removes: 2d columns)");
}

void TestPastCap() {
    std::printf("past the cap: both eyes narrowed the same, still no one-eye column\n");
    const Shown s = Lay(1000, 1000, 100);  // c = 0.20 > kMax
    CHECK(Near(s.w, ec::kMax), "w capped");
    CHECK(s.oneEyeColumns == 0, "no one-eye column");
    CHECK(s.bothColumns < 1000 && s.bothColumns > 900, "a slightly narrower picture");
    CHECK(Near(s.clip0, 1000.0f - s.clip1, 1.0f), "the black is symmetric");
}

void TestSpareWidth() {
    std::printf("a picture wider than its window: the spare width covers the shift first\n");
    // 1100 px picture in a 1000 px window: 50 px spare at each side.
    CHECK(ec::CropFor(1100, 1000, 40) == 0.0f, "spare 50 >= d 40: no enlargement");
    const Shown s = Lay(1100, 1000, 70);
    CHECK(s.w > 0.0f && s.w < 0.14f / 1.0f, "only what the spare width does not cover");
    CHECK(s.oneEyeColumns == 0 && s.bothColumns == 1000, "the window stays full in both eyes");
}

void TestStreamAllowance() {
    std::printf("live / stream: a fixed window\n");
    CHECK(Near(ec::CropFor(1000, 1000, ec::StreamShiftPx(1000)), ec::kStreamAllowance), "w = the allowance");
}

void TestDegenerate() {
    std::printf("degenerate sizes\n");
    CHECK(ec::CropFor(0, 1000, 10) == 0.0f && ec::CropFor(1000, 0, 10) == 0.0f, "no picture: no crop");
    CHECK(ec::CropFor(1000, 1000, -40) == ec::CropFor(1000, 1000, 40), "the sign of the shift does not matter");
}

}  // namespace

int main() {
    TestNoShift();
    TestCovered();
    TestPastCap();
    TestSpareWidth();
    TestStreamAllowance();
    TestDegenerate();
    if (g_failures) {
        std::fprintf(stderr, "edge_crop_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("edge_crop_test: all passed\n");
    return 0;
}
