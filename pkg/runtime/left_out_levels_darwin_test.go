// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestMetalLeftOutLevels: the levels of a streamed texture that are not loaded are neither in the
// Metal texture nor read; with PS4_GNM_TEX_ALL_LEVELS unset.
func TestMetalLeftOutLevels(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	t.Setenv("PS4_GNM_TEX_ALL_LEVELS", "")
	bin := filepath.Join(t.TempDir(), "left-out-levels")
	cmd := exec.Command(clang, "-std=c++17", "-fobjc-arc", "-O2", "-Wl,-dead_strip",
		"-Imodules/libSceGnmDriver", "-Icore", metalTestSource(t, "left_out_levels.mm"),
		"modules/libSceGnmDriver/ps4_gnm_resources.mm",
		"-framework", "Metal", "-framework", "Foundation", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
