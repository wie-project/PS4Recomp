// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestPrepareTotalUnit: the one total of the work before play, fixed before it starts (counting a pack's texts,
// phases that find work done or meet more than planned, a phase added late) in tests/gnmdriver/prepare_total_unit.cpp.
func TestPrepareTotalUnit(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the host test")
	}
	root := filepath.Dir(filepath.Dir(filepath.Dir(metalTestSource(t, "guest_record.mm"))))
	bin := filepath.Join(t.TempDir(), "prepare-total-unit")
	cmd := exec.Command(clang, "-std=c++20", "-O1", "-I"+filepath.Join(root, "pkg", "runtime", "modules", "libSceGnmDriver"),
		filepath.Join(root, "tests", "gnmdriver", "prepare_total_unit.cpp"), "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build host test: %v\n%s", err, out)
	}
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
}
