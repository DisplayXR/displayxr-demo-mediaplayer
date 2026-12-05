// SPDX-License-Identifier: Apache-2.0
//
// The DisplayXR 2D/3D keys, the same in every DisplayXR app (spec approved 2026-12-04):
//   Ctrl+Shift+3  toggle 2D / 3D
//   Ctrl+Shift+2  go to 2D   (not 0: Windows can claim Ctrl+Shift+0 for the input language)
//   Ctrl+Shift+1  go to 3D
// The digits are the PHYSICAL top-row keys (the SDL scancode, the X11 keycode), so the
// chord is the same key on every layout. With Shift held, SDL's keycode for the 3 key is
// '#' on a US layout and something else on AZERTY, so a keycode check would never fire.
// Exactly Ctrl+Shift: no Alt, and never Cmd on macOS (Cmd+Shift+3 is the screenshot).
// Ctrl+Shift+4 is reserved for lift / convert and not bound yet.
//
// Bare V used to toggle. For ONE release a bare V only shows a hint ("2D/3D is now
// Ctrl+Shift+3") and does not toggle; the release after drops the hint. A user who chose
// the legacy chord "V" (the runtime's DXR_TOGGLE_3D_CHORD) keeps V as the toggle and
// gets no direct keys. The chord arrives from the runtime once XR_DXR_display_info carries
// it; until then (and on an older runtime) the compiled-in default applies.
//
// Pure, so tests/mode_keys_test.cpp covers it.
#pragma once

namespace mp {

// Pass: not a 2D/3D key, it goes on to the other bindings. (Not "None": X11 #defines it.)
enum class ModeKey { Pass, Toggle, Go2D, Go3D, VHint };

struct ModeChord {
    bool legacyV = false;  // the runtime's chord setting is "V": bare V toggles
    bool vHint = true;     // this release only: a bare V shows the new chord
};

// The label the help panel, the menus and the hint show.
inline const char* ModeChordLabel(const ModeChord& c) { return c.legacyV ? "V" : "Ctrl+Shift+3"; }

// One key-down. digit: 1, 2 or 3 for that physical top-row key, else 0. isV: the V key.
// The modifiers as held. Returns what the key means for the display mode; Pass leaves the
// key to the player's other bindings (bare 0 convergence reset, Pro's bare 1-9 views).
inline ModeKey ClassifyModeKey(const ModeChord& c, int digit, bool isV, bool ctrl, bool shift, bool alt,
                               bool gui) {
    const bool bare = !ctrl && !shift && !alt && !gui;
    if (c.legacyV) return (isV && bare) ? ModeKey::Toggle : ModeKey::Pass;
    if (ctrl && shift && !alt && !gui) {
        if (digit == 3) return ModeKey::Toggle;
        if (digit == 2) return ModeKey::Go2D;
        if (digit == 1) return ModeKey::Go3D;
    }
    if (isV && bare && c.vHint) return ModeKey::VHint;
    return ModeKey::Pass;
}

}  // namespace mp
