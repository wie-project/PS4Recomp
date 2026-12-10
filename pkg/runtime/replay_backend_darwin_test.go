// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestMetalReplayBackend runs random scripts of backend calls on the Metal 4 backend and through the
// replay thread (PS4_GNM_REPLAY), and requires identical buffers and textures.
func TestMetalReplayBackend(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	bin := filepath.Join(t.TempDir(), "replay")
	cmd := exec.Command(clang, "-std=c++17", "-fobjc-arc", "-O2",
		"-Imodules/libSceGnmDriver", "-Icore", metalTestSource(t, "replay.mm"),
		"modules/libSceGnmDriver/ps4_gnm_backend.mm", "modules/libSceGnmDriver/ps4_gnm_backend_metal4.mm",
		"modules/libSceGnmDriver/ps4_gnm_residency.mm",
		"-framework", "Metal", "-framework", "Foundation", "-framework", "CoreGraphics", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
