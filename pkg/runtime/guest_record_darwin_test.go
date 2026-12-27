// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// TestMetalGuestRecord: shaders and pipelines are known by what the game says they are; what may change
// without compiling anything again, and nothing recorded or compiled is lost.
func TestMetalGuestRecord(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	source := metalTestSource(t, "guest_record.mm")
	root := filepath.Dir(filepath.Dir(filepath.Dir(source)))
	gcn := filepath.Join(root, "3rdparty", "gcn-recompiler")
	const mod = "modules/libSceGnmDriver/"
	args := []string{"-std=c++20", "-fobjc-arc", "-O2", "-I" + filepath.Join(gcn, "include"), "-I" + mod, "-Icore", source,
		mod + "ps4_gnm_guest_record.cpp", mod + "ps4_gnm_prepare.mm", mod + "ps4_gnm_library_store.mm",
		mod + "ps4_gnm_pipeline_archive.mm"}
	// with the recompiler's library (scripts/build.sh), a recorded shader is translated again too
	libs := []string{filepath.Join(gcn, "libgcn_recompiler.a"), filepath.Join(root, "3rdparty", "spirv-cross", "libspirv-cross.a")}
	if _, err := os.Stat(libs[0]); err == nil {
		args = append(append(args, "-DGCN_LIB=1"), libs...)
	}
	bin := filepath.Join(t.TempDir(), "guest-record")
	cmd := exec.Command(clang, append(args, "-framework", "Metal", "-framework", "Foundation", "-framework", "QuartzCore", "-o", bin)...)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin, t.TempDir())
}

// TestShaderGateScript: tools/shader_gate.sh tells from a run's log whether play compiled anything.
func TestShaderGateScript(t *testing.T) {
	root := filepath.Dir(filepath.Dir(filepath.Dir(metalTestSource(t, "guest_record.mm"))))
	if out, err := exec.Command("bash", filepath.Join(root, "tools", "shader_gate_unit.sh")).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
}

// TestMetalShaderCaches: synthetic scenes through the real driver, a process a scene: what one session compiled or
// recorded, the next does not compile. Needs the driver's test rig (RIG, tests/gnmdriver/gpu); skips without.
func TestMetalShaderCaches(t *testing.T) {
	root := filepath.Dir(filepath.Dir(filepath.Dir(metalTestSource(t, "guest_record.mm"))))
	cmd := exec.Command("bash", filepath.Join(root, "tools", "gnm_cache_unit.sh"))
	cmd.Env = append(os.Environ(), "OUT="+t.TempDir())
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
	if strings.Contains(string(out), "SKIP") {
		t.Skip(string(out))
	}
}
