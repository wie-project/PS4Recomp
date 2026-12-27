// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"path/filepath"
	"testing"
)

func TestGnmPrepPool(t *testing.T) {
	if _, err := exec.LookPath("clang++"); err != nil {
		t.Skip("clang++ not found")
	}
	for _, san := range []string{"", "-fsanitize=thread"} {
		bin := filepath.Join(t.TempDir(), "gnm-prep-pool"+san)
		args := []string{"-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
			"-I../runtime/modules/libSceGnmDriver", "testdata/gnm_prep_pool/main.cpp", "-o", bin}
		if san != "" {
			args = append(args, san)
		}
		if out, err := exec.Command("clang++", args...).CombinedOutput(); err != nil {
			t.Fatalf("building prep pool test %s: %v\n%s", san, err, out)
		}
		runHostCases(t, bin, []string{"stream", "one-worker", "no-workers", "reuse", "stopped"})
	}
}
