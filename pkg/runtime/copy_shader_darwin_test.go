// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

func TestGcnCopyShaderSelection(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native shader regression")
	}
	source := metalTestSource(t, "copy_shader.cpp")
	root := filepath.Dir(filepath.Dir(filepath.Dir(source)))
	gcn := filepath.Join(root, "3rdparty", "gcn-recompiler")
	libs := []string{filepath.Join(gcn, "libgcn_recompiler.a"), filepath.Join(root, "3rdparty", "spirv-cross", "libspirv-cross.a")}
	for _, lib := range libs {
		if _, err := os.Stat(lib); err != nil {
			t.Skipf("run scripts/build.sh first: %v", err)
		}
	}
	bin := filepath.Join(t.TempDir(), "copy-shader")
	args := append([]string{"-std=c++17", "-O2", "-I" + filepath.Join(gcn, "include"),
		"-Imodules/libSceGnmDriver", source}, libs...)
	if out, err := exec.Command(clang, append(args, "-o", bin)...).CombinedOutput(); err != nil {
		t.Fatalf("build native shader regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
