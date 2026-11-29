// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// TestGcnCullDistance: a vertex shader with a cull distance compiles for Metal and drops a
// triangle only when all its vertices are outside.
func TestGcnCullDistance(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	source := metalTestSource(t, "cull_distance.mm")
	root := filepath.Dir(filepath.Dir(filepath.Dir(source)))
	gcn := filepath.Join(root, "3rdparty", "gcn-recompiler")
	libs := []string{filepath.Join(gcn, "libgcn_recompiler.a"), filepath.Join(root, "3rdparty", "spirv-cross", "libspirv-cross.a")}
	for _, l := range libs {
		if _, err := os.Stat(l); err != nil {
			t.Skipf("run scripts/build.sh first: %v", err)
		}
	}
	bin := filepath.Join(t.TempDir(), "cull-distance")
	args := append([]string{"-std=c++17", "-fobjc-arc", "-O2", "-I" + filepath.Join(gcn, "include"),
		"-Imodules/libSceGnmDriver", source}, libs...)
	cmd := exec.Command(clang, append(args, "-framework", "Metal", "-framework", "Foundation", "-o", bin)...)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
