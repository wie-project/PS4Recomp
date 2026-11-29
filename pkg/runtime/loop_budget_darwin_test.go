// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestMetalShaderLoopBudget: a translated shader loop that never ends is left once the
// invocation's budget is used up, and the shader is logged, instead of hanging the GPU.
func TestMetalShaderLoopBudget(t *testing.T) {
	clang, err := exec.LookPath("clang++")
	if err != nil {
		t.Skip("clang++ is required for the native Metal regression")
	}
	source := metalTestSource(t, "loop_budget.mm")
	bin := filepath.Join(t.TempDir(), "loop-budget")
	cmd := exec.Command(clang, "-std=c++17", "-fobjc-arc", "-O2", "-Imodules/libSceGnmDriver", source,
		"-framework", "Metal", "-framework", "Foundation", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build native Metal regression: %v\n%s", err, out)
	}
	runMetalTestBinary(t, bin)
}
