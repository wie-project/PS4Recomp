// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestIndirectModeUnit: PS4_GNM_INDIRECT_CPU_FINAL values read by ps4_gnm_indirect_mode.h, which the CP and
// the renderer share (tests/gnmdriver/indirect_mode_unit.c).
func TestIndirectModeUnit(t *testing.T) {
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required for the host test")
	}
	bin := filepath.Join(t.TempDir(), "indirect-mode-unit")
	cmd := exec.Command(clang, "-std=c11", "-Wall", "-Werror", "-I"+filepath.Join("modules", "libSceGnmDriver"),
		filepath.Join("..", "..", "tests", "gnmdriver", "indirect_mode_unit.c"), "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build host test: %v\n%s", err, out)
	}
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("%v\n%s", err, out)
	}
}
