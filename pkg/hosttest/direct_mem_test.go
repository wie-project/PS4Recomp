// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestDirectMem runs testdata/direct_mem/main.c: releasing direct memory frees exactly the
// released range and unmaps its guest mappings, as shadPS4's DmemManager::Free, and
// sceKernelVirtualQuery reports reserved, direct and flexible mappings as shadPS4 does.
func TestDirectMem(t *testing.T) {
	bin := buildHostCFlags(t, "direct_mem", []string{kernelInclude},
		"../runtime/kernel/memory/ps4_direct_mem.c")
	runHostCases(t, bin, []string{"release", "query"})
}
