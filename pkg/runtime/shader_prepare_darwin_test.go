// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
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
	// where binary archives do not round-trip (the hosted CI runners' virtualised GPU) the test skips:
	// forced here, so the skip is checked on every Mac
	probe := exec.Command(bin, t.TempDir())
	probe.Env = append(os.Environ(), "PS4_GNM_TEST_NO_ARCHIVE=1")
	out, err := probe.CombinedOutput()
	if exit, ok := err.(*exec.ExitError); !ok || exit.ExitCode() != 77 || !strings.Contains(string(out), "do not round-trip") {
		t.Fatalf("without binary archives the test should skip (exit 77): %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin, t.TempDir())
	// a session's new libraries: in the store after a quit, or at the next start if it was killed
	killed := t.TempDir()
	runMetalTestBinary(t, bin, killed, "killed")
	runMetalTestBinary(t, bin, killed, "next")
	runMetalTestBinary(t, bin, t.TempDir(), "quit")
}
