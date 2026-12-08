// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestKernelFiles runs testdata/kernel_files/main.c: file syscalls of ps4_syscalls.c against
// shadPS4's kernel/file_system.cpp on real host files.
func TestKernelFiles(t *testing.T) {
	bin := buildHostCFlags(t, "kernel_files", []string{kernelInclude,
		"-I../runtime/kernel/syscalls", "-I../runtime/kernel/threading", "-I../runtime/modules/libSceNet",
		// SYS_mprotect in ps4_syscalls.c reads a length it does not use yet
		"-Wno-unused-variable"},
		"../runtime/kernel/syscalls/ps4_syscalls.c",
		"../runtime/kernel/vfs/ps4_vfs.c",
		"../runtime/kernel/vfs/ps4_pak.c",
		"../runtime/kernel/vfs/ps4_datx.c",
	)
	runHostCases(t, bin, []string{"futimes", "munlock"})
}
