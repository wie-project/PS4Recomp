// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"path/filepath"
	"regexp"
	"testing"
)

// A weak definition of a gcn-recompiler function in the renderer satisfies the reference, so the linker
// never takes the archive member with the real one: gcn_fit.o (PS4_GNM_FAST_FIT, PS4_GNM_FLAT_FAST=2)
// was never linked into a game. weakGcnDefinitions finds such definitions.
var weakGcnDefinition = regexp.MustCompile(`__attribute__\(\((?:[^()]|\([^()]*\))*\bweak\b(?:[^()]|\([^()]*\))*\)\)\s*(?:int|void|bool|uint32_t|size_t)\s+(gcn_[A-Za-z0-9_]+)\s*\([^;{]*\)\s*\{`)

func weakGcnDefinitions(src string) []string {
	var names []string
	for _, m := range weakGcnDefinition.FindAllStringSubmatch(src, -1) {
		names = append(names, m[1])
	}
	return names
}

func TestRendererHasNoWeakGcnStandIns(t *testing.T) {
	path := filepath.Join("modules", "libSceGnmDriver", "ps4_gnm_draw.mm")
	src, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read %s: %v", path, err)
	}
	if names := weakGcnDefinitions(string(src)); len(names) != 0 {
		t.Fatalf("%s defines weak stand-ins for %v: the real ones in libgcn_recompiler.a are then never linked", path, names)
	}
	// negative control: the old stand-in is found; a plain declaration is not
	old := `extern "C" __attribute__((weak, visibility("default"))) int gcn_shader_sharps_fit(const gcn_shader*, const uint32_t*, size_t) {
    return -2;
}`
	if got := weakGcnDefinitions(old); len(got) != 1 || got[0] != "gcn_shader_sharps_fit" {
		t.Fatalf("the old weak stand-in was not found: %v", got)
	}
	if got := weakGcnDefinitions(`extern "C" int gcn_shader_sharps_fit(const gcn_shader*, const uint32_t*, size_t);`); len(got) != 0 {
		t.Fatalf("a declaration was taken for a definition: %v", got)
	}
}
