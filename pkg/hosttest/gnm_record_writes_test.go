// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"path/filepath"
	"testing"
)

func TestGnmRecordWrites(t *testing.T) {
	if _, err := exec.LookPath("clang++"); err != nil {
		t.Skip("clang++ not found")
	}
	bin := filepath.Join(t.TempDir(), "gnm-record-writes")
	cmd := exec.Command("clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
		"-I../runtime/modules/libSceGnmDriver", "testdata/gnm_record_writes/main.cpp", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("building record write regression: %v\n%s", err, out)
	}
	runHostCases(t, bin, []string{"life", "noted-before-push", "randomized", "threads", "known", "fills", "fill-check", "page-filter", "gaps"})
}
