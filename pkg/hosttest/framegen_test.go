// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestFrameGenPolicy runs testdata/framegen/main.c: the frame generation words, working size, the presentation
// plan (60 Hz, ProMotion, flip-rate floor, cuts), the locked-rate plan (PS4_FRAMEGEN_TARGET, simulated display), the on/off hold, the interpolator history and the 10 s line
// (pkg/runtime/modules/libSceVideoOut/ps4_framegen.h). The GPU part: TestMetalFrameGen in pkg/runtime.
func TestFrameGenPolicy(t *testing.T) {
	bin := buildHostCFlags(t, "framegen", []string{"-I../runtime/modules/libSceVideoOut"})
	runHostCases(t, bin, []string{"words", "size", "plan-60hz", "plan-120hz", "cuts", "mode", "history", "line", "dump", "target"})
}
