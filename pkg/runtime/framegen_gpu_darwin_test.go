// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// TestMetalFrameGen builds and runs tests/videoout/framegen_gpu_unit.m: the frame generation GPU part
// (modules/libSceVideoOut/ps4_framegen_metal.m) on synthetic pans. Skipped without a Metal device that
// has MetalFX frame interpolation (macOS 26 or later). The policy part is TestFrameGenPolicy in pkg/hosttest.
func TestMetalFrameGen(t *testing.T) {
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required for the native Metal test")
	}
	dir, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	source := ""
	for ; ; dir = filepath.Dir(dir) {
		if _, err := os.Stat(filepath.Join(dir, "go.mod")); err == nil {
			source = filepath.Join(dir, "tests", "videoout", "framegen_gpu_unit.m")
			if _, err := os.Stat(source); err != nil {
				t.Fatalf("native Metal test source is not present: %v", err)
			}
			break
		}
		if filepath.Dir(dir) == dir {
			t.Skip("no module root above the test: the native Metal test source is not available")
		}
	}
	bin := filepath.Join(t.TempDir(), "framegen-gpu")
	cmd := exec.Command(clang, "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fobjc-arc",
		"-Imodules/libSceVideoOut", source, "modules/libSceVideoOut/ps4_framegen_metal.m",
		"-framework", "Metal", "-framework", "MetalFX", "-framework", "Foundation", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal test: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
