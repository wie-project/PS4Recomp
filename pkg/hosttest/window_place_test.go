// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"testing"
)

// videoOutInclude puts the libSceVideoOut headers on the include path.
const videoOutInclude = "-I../runtime/modules/libSceVideoOut"

// runHostProgram runs a host test program that checks everything in one run and exits 0 on success.
func runHostProgram(t *testing.T, bin string) {
	t.Helper()
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("%s: %v\n%s", bin, err, out)
	}
}

// TestWindowPlace runs testdata/window_place/main.c: PS4_WINDOW_SCREEN, PS4_WINDOW_PERCENT and
// PS4_BACKGROUND_WINDOW parsing and the window frame on a display (ps4_window_place.h).
func TestWindowPlace(t *testing.T) {
	runHostProgram(t, buildHostCFlags(t, "window_place", []string{videoOutInclude}))
}

// TestTitleStats runs testdata/title_stats/main.c: the frame rate and frame time text of the window
// title (ps4_title_stats.h).
func TestTitleStats(t *testing.T) {
	runHostProgram(t, buildHostCFlags(t, "title_stats", []string{videoOutInclude}))
}
