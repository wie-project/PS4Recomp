// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// TestMetalIndirectRectList draws indirect RectLists, whose counts only the GPU knows, through both
// backends with the vertex shaders the recompiler makes of a GCN vertex shader.
func TestMetalIndirectRectList(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	source := metalTestSource(t, "rect_indirect.mm")
	root := filepath.Dir(filepath.Dir(filepath.Dir(source)))
	gcn := filepath.Join(root, "3rdparty", "gcn-recompiler")
	libs := []string{filepath.Join(gcn, "libgcn_recompiler.a"), filepath.Join(root, "3rdparty", "spirv-cross", "libspirv-cross.a")}
	for _, l := range libs {
		if _, err := os.Stat(l); err != nil {
			t.Skipf("run scripts/build.sh first: %v", err)
		}
	}
	const dir = "modules/libSceGnmDriver/"
	bin := filepath.Join(t.TempDir(), "rect-indirect")
	args := []string{"-std=c++17", "-fobjc-arc", "-O2", "-Wl,-dead_strip", "-I" + dir, "-Icore",
		"-I" + filepath.Join(gcn, "include"), source, dir + "ps4_gnm_util_passes.mm", dir + "ps4_gnm_backend.mm",
		dir + "ps4_gnm_backend_metal3.mm", dir + "ps4_gnm_backend_metal4.mm", dir + "ps4_gnm_residency.mm"}
	args = append(args, libs...)
	args = append(args, "-framework", "Metal", "-framework", "Foundation", "-o", bin)
	if out, err := exec.Command(clang, args...).CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	// the preparation alone first: the draws run only with arguments it got right
	runMetalTestBinary(t, bin, "prep")
	runMetalTestBinary(t, bin)
}
