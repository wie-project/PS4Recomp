// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestPrepareThreadsUnit: the thread count of the work before play (start rule, hill climbing on synthetic
// throughput curves, the per-machine memory file) in the host test tests/gnmdriver/prepare_threads_unit.cpp.
func TestPrepareThreadsUnit(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the host test")
	}
	root := filepath.Dir(filepath.Dir(filepath.Dir(metalTestSource(t, "guest_record.mm"))))
	bin := filepath.Join(t.TempDir(), "prepare-threads-unit")
	cmd := exec.Command(clang, "-std=c++20", "-O1", "-I"+filepath.Join(root, "pkg", "runtime", "modules", "libSceGnmDriver"),
		filepath.Join(root, "tests", "gnmdriver", "prepare_threads_unit.cpp"), "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build host test: %v\n%s", err, out)
	}
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
}
