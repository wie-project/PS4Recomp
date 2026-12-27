// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestGnmPackets runs testdata/gnm_packets/main.c: every packet writer of libSceGnmDriver answers 0 (or the
// size it wrote) as the guest's command buffer expects, and what it wrote is whole packets of that size.
func TestGnmPackets(t *testing.T) {
	bin := buildHostCFlags(t, "gnm_packets",
		[]string{"-I../runtime/modules/libSceVideoOut", "-I../runtime/kernel/equeue", kernelInclude, threadingInclude, syncInclude},
		"../runtime/modules/libSceGnmDriver/ps4_gnmdriver.c")
	runHostCases(t, bin, []string{"writers", "compute-wait", "refused"})
}

// TestGnmWaitLimit runs testdata/gnm_wait_limit/main.cpp: how long a queue stays at a wait.
func TestGnmWaitLimit(t *testing.T) {
	if _, err := exec.LookPath("clang++"); err != nil {
		t.Skip("clang++ not found")
	}
	bin := filepath.Join(t.TempDir(), "gnm-wait-limit")
	args := []string{"-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-I../runtime/modules/libSceGnmDriver",
		"testdata/gnm_wait_limit/main.cpp", "-o", bin}
	if out, err := exec.Command("clang++", args...).CombinedOutput(); err != nil {
		t.Fatalf("building the wait limit test: %v\n%s", err, out)
	}
	runHostCases(t, bin, []string{"parse", "queue"})
}
