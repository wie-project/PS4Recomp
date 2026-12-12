//go:build darwin

// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os/exec"
	"path/filepath"
	"testing"
)

func TestMemoryPoolVirtualQuery(t *testing.T) {
	clang, err := exec.LookPath("clang")
	if err != nil {
		t.Skip("clang is required for the native memory pool regression")
	}
	bin := filepath.Join(t.TempDir(), "memory-pool-query")
	cmd := exec.Command(clang, "-std=gnu11", "-O2", "-Wl,-dead_strip",
		"-Icore", "-Ikernel/memory", "-Ikernel/syscalls", "-Ikernel/vfs", "-Imodules/libkernel",
		"../../tests/memory_pool_query_test/main.c", "core/recomp_runtime.c", "core/ps4_quit.c",
		"kernel/memory/ps4_direct_mem.c", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("compile memory pool regression: %v\n%s", err, out)
	}
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("memory pool regression: %v\n%s", err, out)
	}
}
