// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"testing"
)

var (
	// a GnmBackend virtual with a body of its own (a default the compiler does not make anyone override)
	defaultVirtual = regexp.MustCompile(`virtual\s+[^;{()]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\([^)]*\)\s*(?:const\s*)?\{`)
	overrideOf     = func(name string) *regexp.Regexp {
		return regexp.MustCompile(`\b` + name + `\s*\([^)]*\)\s*(?:const\s*)?override\b`)
	}
)

// replayMisses lists the GnmBackend virtuals with a default body that the Metal 4 backend overrides and
// the replay backend (PS4_GNM_REPLAY, which stands in front of Metal 4) does not: those calls would stop
// at the replay wrapper's empty default and never reach Metal 4.
func replayMisses(backend, metal4, replay string) []string {
	var miss []string
	seen := map[string]bool{}
	for _, m := range defaultVirtual.FindAllStringSubmatch(backend, -1) {
		name := m[1]
		if seen[name] {
			continue
		}
		seen[name] = true
		if overrideOf(name).MatchString(metal4) && !overrideOf(name).MatchString(replay) {
			miss = append(miss, name)
		}
	}
	sort.Strings(miss)
	return miss
}

func TestReplayBackendForwardsMetal4Overrides(t *testing.T) {
	dir := filepath.Join("modules", "libSceGnmDriver")
	read := func(name string) string {
		b, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			t.Fatalf("read %s: %v", name, err)
		}
		return string(b)
	}
	backend, metal4, replay := read("ps4_gnm_backend.h"), read("ps4_gnm_backend_metal4.h"), read("ps4_gnm_backend_replay.h")
	if !defaultVirtual.MatchString(backend) {
		t.Fatal("no default virtuals found in ps4_gnm_backend.h: the pattern is out of date")
	}
	if miss := replayMisses(backend, metal4, replay); len(miss) != 0 {
		t.Fatalf("ReplayBackend does not forward %v to Metal 4", miss)
	}

	// negative control: a replay wrapper without the override is caught; one with it is not
	b := "class B {\n    virtual void NoteThing(uint32_t) {}\n    virtual void Other() = 0;\n};"
	m4 := "    void NoteThing(uint32_t bits) override { x = bits; }"
	if got := replayMisses(b, m4, "    void Other() override {}"); len(got) != 1 || got[0] != "NoteThing" {
		t.Fatalf("missing forward not found: %v", got)
	}
	if got := replayMisses(b, m4, "    void NoteThing(uint32_t b) override { ring(b); }"); len(got) != 0 {
		t.Fatalf("forward not seen: %v", got)
	}
}
