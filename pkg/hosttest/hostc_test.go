// SPDX-License-Identifier: GPL-2.0-or-later

// Package hosttest runs host programs that test pure C parts of the guest runtime
// (pkg/runtime/modules). The programs live here, not under pkg/runtime: the recompiler copies
// that tree into every game build and compiles each C source in it.
package hosttest

import (
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// userServiceInclude puts ps4_user_service.h on the include path of a program whose runtime
// sources use libSceUserService.
const userServiceInclude = "-I../runtime/modules/libSceUserService"

// kernelInclude puts the libkernel headers (ps4_kernel_sys.h) on the include path.
const kernelInclude = "-I../runtime/modules/libkernel"

// threadingInclude and syncInclude add the kernel threading and sync headers.
const (
	threadingInclude = "-I../runtime/kernel/threading"
	syncInclude      = "-I../runtime/kernel/sync"
)

// netCtlInclude puts the libSceNetCtl header (which libSceHttp uses) on the include path.
const netCtlInclude = "-I../runtime/modules/libSceNetCtl"

// shadNetInclude puts the shadNet client headers on the include path.
const shadNetInclude = "-I../runtime/modules/shadnet"

// shadNetOnlineCase is the case of an NP library test that signs in to a local shadNet server.
const shadNetOnlineCase = "online"

// npHandlerSources are what libSceNp/ps4_np_handler.c (which libSceNpManager uses) links
// against: the shadNet client, the generated protobuf tables and its codec, the JSON reader of
// its configuration, the npbind.dat reader (the title's NP communication ids) and the param.sfo
// reader (the title it logs in with; a test program defines ps4_vfs_resolve and
// ps4_vfs_get_app_root).
var npHandlerSources = []string{
	"../runtime/modules/libSceNp/ps4_np_handler.c",
	"../runtime/modules/shadnet/shadnet_client.c",
	"../runtime/modules/shadnet/shadnet_codec.c",
	"../runtime/modules/shadnet/shadnet_pb.c",
	"../runtime/core/ps4_json_object.c",
	"../runtime/core/ps4_npbind.c",
	"../runtime/core/ps4_sfo.c",
}

// linkZlib links the system zlib.
const linkZlib = "-lz"

// buildHostC compiles a host test program from testdata/<name>/main.c and the given runtime
// sources (paths relative to this package, e.g. ../runtime/modules/...), with each source's
// directory on the include path.
func buildHostC(t *testing.T, name string, sources ...string) string {
	t.Helper()
	return buildHostCFlags(t, name, nil, sources...)
}

// buildHostCFlags is buildHostC with extra compiler and linker flags (include directories of
// headers a source uses, frameworks it links).
func buildHostCFlags(t *testing.T, name string, flags []string, sources ...string) string {
	t.Helper()
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	bin := filepath.Join(t.TempDir(), name)
	args := []string{"-O2", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
		"-I../runtime/core",
		"-I../runtime/kernel/vfs",
		filepath.Join("testdata", name, "main.c")}
	seen := map[string]bool{"../runtime/core": true, "../runtime/kernel/vfs": true}
	for _, s := range sources {
		args = append(args, s)
		if d := filepath.Dir(s); !seen[d] {
			seen[d] = true
			args = append(args, "-I"+d)
		}
	}
	args = append(args, flags...)
	args = append(args, "-o", bin)
	if out, err := exec.Command("clang", args...).CombinedOutput(); err != nil {
		t.Fatalf("building %s: %v\n%s", name, err, out)
	}
	return bin
}

// runHostCases runs each case of a host test program (its only argument) as a subtest: the case
// passes when the program exits 0 and prints "PASS <case>".
func runHostCases(t *testing.T, bin string, cases []string) {
	t.Helper()
	for _, c := range cases {
		t.Run(c, func(t *testing.T) {
			out, err := exec.Command(bin, c).CombinedOutput()
			if err != nil || !strings.Contains(string(out), "PASS "+c) {
				t.Fatalf("%s %s: %v\n%s", filepath.Base(bin), c, err, out)
			}
		})
	}
}
