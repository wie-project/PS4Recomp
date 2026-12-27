// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"path/filepath"
	"testing"
)

func TestGnmFastFit(t *testing.T) {
	if _, err := exec.LookPath("clang++"); err != nil {
		t.Skip("clang++ not found")
	}
	for _, san := range []string{"", "-fsanitize=thread"} {
		bin := filepath.Join(t.TempDir(), "gnm-fast-fit"+san)
		args := []string{"-std=c++17", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
			"-I../runtime/modules/libSceGnmDriver", "testdata/gnm_fast_fit/main.cpp", "-o", bin}
		if san != "" {
			args = append(args, san)
		}
		if out, err := exec.Command("clang++", args...).CombinedOutput(); err != nil {
			t.Fatalf("building fast fit test %s: %v\n%s", san, err, out)
		}
		runHostCases(t, bin, []string{"same", "threads"})
	}
}
