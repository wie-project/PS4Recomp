// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// TestGcnWaveWaterfall: a wave64 waterfall loop over more than two values ends; it used to hang
// the GPU because the lane to read came from a lane that had already left the loop.
func TestGcnWaveWaterfall(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	source := metalTestSource(t, "wave_waterfall.mm")
	root := filepath.Dir(filepath.Dir(filepath.Dir(source)))
	gcn := filepath.Join(root, "3rdparty", "gcn-recompiler")
	libs := []string{filepath.Join(gcn, "libgcn_recompiler.a"), filepath.Join(root, "3rdparty", "spirv-cross", "libspirv-cross.a")}
	for _, l := range libs {
		if _, err := os.Stat(l); err != nil {
			t.Skipf("run scripts/build.sh first: %v", err)
		}
	}
	bin := filepath.Join(t.TempDir(), "wave-waterfall")
	args := append([]string{"-std=c++17", "-fobjc-arc", "-O2", "-I" + filepath.Join(gcn, "include"),
		"-Imodules/libSceGnmDriver", source}, libs...)
	cmd := exec.Command(clang, append(args, "-framework", "Metal", "-framework", "Foundation", "-o", bin)...)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
