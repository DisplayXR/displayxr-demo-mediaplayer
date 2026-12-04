// The common window: how a convergence shift is shown without one-eye edge strips.
//
// Convergence moves the two eyes' pictures against each other: each by d pixels,
// opposite ways. Clipped to the picture's window, that leaves a strip d wide at each
// side with picture in ONE eye and black in the other, which a 3D display shows as a
// doubled black bar. The region where BOTH eyes have picture is the window less 2d.
//
// The player shows only that common region. It enlarges the picture by 1 / (1 - w)
// about its centre, inside the window the picture already had (the same fraction cut
// from the width and the height, so the shape is kept), and scales the shift with the
// picture, so the zero-disparity plane stays where the shift put it. At the w CropFor
// returns, both eyes fill the window edge to edge. The enlargement is capped at kMax;
// past the cap both eyes are clipped to the span they share (Common), so what is left
// over is black on the glass in both eyes, never a strip seen by one eye.
//
// The same rule as the DXR Camera's Review (displayxr-camera src/view_math.h, "The
// common window"), so the two apps show a reconverged picture the same way.
// Display only: files and captures of the source are untouched.

#pragma once

#include <algorithm>
#include <cmath>

namespace mp::edgecrop {

// The largest enlargement, as w of 1 / (1 - w): 15 % less of the picture's width and
// height shown, 1 / 0.85 = 17.6 % larger.
constexpr float kMax = 0.15f;

// A live feed or a stream converges continuously (auto-convergence), so its window
// cannot follow the shift frame by frame: the picture's size would pulse. It is fixed
// instead, sized for this much convergence, in picture widths (2d / picW), the same
// value as the camera's viewfinder. A larger shift narrows the window for the excess.
constexpr float kStreamAllowance = 0.04f;

// The enlargement w for a picture picW pixels wide shown in a window winW wide (the
// part of the picture the tile shows: winW < picW when the picture overflows the tile,
// and that spare width covers the shift first), with the eyes shifted by +-shiftPx
// (before enlarging). 0 when there is no shift or the spare width covers it.
inline float CropFor(float picW, float winW, float shiftPx) {
    if (!(picW > 0.0f) || !(winW > 0.0f)) return 0.0f;
    const float w = 1.0f - (picW - 2.0f * std::fabs(shiftPx)) / winW;
    return std::clamp(w, 0.0f, kMax);
}

// The shift, in pixels, that kStreamAllowance stands for on a picture picW wide.
inline float StreamShiftPx(float picW) { return 0.5f * kStreamAllowance * picW; }

// The enlargement factor 1 / (1 - w).
inline float Zoom(float w) { return 1.0f / (1.0f - std::clamp(w, 0.0f, kMax)); }

struct Span {
    float x0 = 0.0f, x1 = 0.0f;
};

// Where both eyes have picture: a picture picW wide centred at cx, enlarged by
// Zoom(w), its eyes shifted by +-shiftPx * Zoom(w). Empty (x1 <= x0) when the shift
// exceeds the picture.
inline Span Common(float cx, float picW, float w, float shiftPx) {
    const float z = Zoom(w);
    const float half = 0.5f * picW * z - std::fabs(shiftPx) * z;
    return {cx - half, cx + half};
}

}  // namespace mp::edgecrop
