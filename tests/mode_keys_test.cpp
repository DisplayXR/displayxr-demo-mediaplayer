// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the 2D/3D keys (platform/ModeKeys.h): Ctrl+Shift+3/2/1 on the physical
// digit, exact modifiers, the one-release bare-V hint, and the legacy "V" chord. No UI.

#include "platform/ModeKeys.h"

#include <cstdio>
#include <string>

using mp::ClassifyModeKey;
using mp::ModeChord;
using mp::ModeKey;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                            \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "  FAIL: %s  (%s:%d)\n", msg, __FILE__, __LINE__); \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

// digit, isV, ctrl, shift, alt, gui
ModeKey K(const ModeChord& c, int d, bool v, bool ctrl, bool shift, bool alt = false, bool gui = false) {
    return ClassifyModeKey(c, d, v, ctrl, shift, alt, gui);
}

void TestChord() {
    const ModeChord c;
    CHECK(K(c, 3, false, true, true) == ModeKey::Toggle, "Ctrl+Shift+3 toggles");
    CHECK(K(c, 2, false, true, true) == ModeKey::Go2D, "Ctrl+Shift+2 goes to 2D");
    CHECK(K(c, 1, false, true, true) == ModeKey::Go3D, "Ctrl+Shift+1 goes to 3D");
    CHECK(K(c, 3, false, true, false) == ModeKey::None, "Ctrl+3 is not the chord");
    CHECK(K(c, 3, false, false, true) == ModeKey::None, "Shift+3 is not the chord");
    CHECK(K(c, 3, false, true, true, true) == ModeKey::None, "Ctrl+Alt+Shift+3 is not the chord");
    CHECK(K(c, 3, false, true, true, false, true) == ModeKey::None, "Cmd held: never (macOS screenshot)");
    CHECK(K(c, 0, false, true, true) == ModeKey::None, "Ctrl+Shift+other key: none");
}

void TestBareKeysStayFree() {
    const ModeChord c;
    // Pro's bare 1-9 inspection views and the base player's bare 0 are not display-mode keys.
    for (int d = 1; d <= 3; ++d) CHECK(K(c, d, false, false, false) == ModeKey::None, "bare digit is free");
}

void TestVHint() {
    ModeChord c;
    CHECK(K(c, 0, true, false, false) == ModeKey::VHint, "bare V shows the hint");
    CHECK(K(c, 0, true, true, false) == ModeKey::None, "Ctrl+V is paste, not the hint");
    CHECK(K(c, 0, true, false, true) == ModeKey::None, "Shift+V: no hint");
    c.vHint = false;
    CHECK(K(c, 0, true, false, false) == ModeKey::None, "after the hint release, bare V does nothing");
}

void TestLegacyV() {
    ModeChord c;
    c.legacyV = true;
    CHECK(K(c, 0, true, false, false) == ModeKey::Toggle, "legacy chord: bare V toggles");
    CHECK(K(c, 3, false, true, true) == ModeKey::None, "legacy chord: Ctrl+Shift+3 is off");
    CHECK(K(c, 1, false, true, true) == ModeKey::None, "legacy chord: no direct keys");
    CHECK(K(c, 0, true, true, false) == ModeKey::None, "legacy chord: Ctrl+V stays paste");
    CHECK(std::string(mp::ModeChordLabel(c)) == "V", "legacy label");
    CHECK(std::string(mp::ModeChordLabel(ModeChord{})) == "Ctrl+Shift+3", "default label");
}

}  // namespace

int main() {
    TestChord();
    TestBareKeysStayFree();
    TestVHint();
    TestLegacyV();
    if (g_failures) {
        std::fprintf(stderr, "mode_keys_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("mode_keys_test: all passed\n");
    return 0;
}
