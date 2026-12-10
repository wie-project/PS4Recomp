// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestMetalShaderPrepare: a pack of shader texts fills the library store before play and recorded
// pipeline states the pipeline archive, and the game finds the entries.
func TestMetalShaderPrepare(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	source := metalTestSource(t, "shader_prepare.mm")
	bin := filepath.Join(t.TempDir(), "shader-prepare")
	cmd := exec.Command(clang, "-std=c++20", "-fobjc-arc", "-O2", "-Imodules/libSceGnmDriver", "-Icore", source,
		"modules/libSceGnmDriver/ps4_gnm_prepare.mm", "modules/libSceGnmDriver/ps4_gnm_library_store.mm",
		"modules/libSceGnmDriver/ps4_gnm_pipeline_archive.mm",
		"-framework", "Metal", "-framework", "Foundation", "-framework", "QuartzCore", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin, t.TempDir())
	// a session's new libraries: in the store after a quit, or at the next start if it was killed
	killed := t.TempDir()
	runMetalTestBinary(t, bin, killed, "killed")
	runMetalTestBinary(t, bin, killed, "next")
	runMetalTestBinary(t, bin, t.TempDir(), "quit")
}
