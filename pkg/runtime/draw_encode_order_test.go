// SPDX-License-Identifier: GPL-2.0-or-later

package recompruntime

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// settleBeforeSubsume checks the order of three steps in DrawEncode (ps4_gnm_draw.mm). The wait for
// indices the CPU reads (SettleCpuIndices) may commit, which ends the open render pass; it must come
// before the draw decides to join that pass (can_subsume_open, which also takes the pass's formats
// for the pipeline) and before BeginPass. After them, the new pass would lack the attachments the
// pipeline was built for.
func settleBeforeSubsume(src string) error {
	start := strings.Index(src, "\nvoid DrawEncode(DrawRec& r) {")
	if start < 0 {
		return errors.New("DrawEncode not found")
	}
	body := src[start:]
	if end := strings.Index(body, "\n}\n"); end >= 0 {
		body = body[:end]
	}
	settle := strings.Index(body, "SettleCpuIndices(args);")
	subsume := strings.Index(body, "const bool can_subsume_open")
	begin := strings.Index(body, "BeginPass(key,")
	switch {
	case settle < 0:
		return errors.New("DrawEncode does not call SettleCpuIndices")
	case subsume < 0 || begin < 0:
		return errors.New("DrawEncode has no can_subsume_open or BeginPass")
	case settle > subsume || settle > begin:
		return errors.New("SettleCpuIndices runs after the open pass was chosen")
	}
	if strings.Count(body, "SettleCpuIndices(") != 1 {
		return errors.New("SettleCpuIndices is called more than once")
	}
	return nil
}

func TestDrawEncodeSettlesIndicesBeforePassChoice(t *testing.T) {
	path := filepath.Join("modules", "libSceGnmDriver", "ps4_gnm_draw.mm")
	src, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read %s: %v", path, err)
	}
	if err := settleBeforeSubsume(string(src)); err != nil {
		t.Fatalf("%s: %v", path, err)
	}

	// negative controls: synthetic bodies in the wrong order must be refused
	late := "\nvoid DrawEncode(DrawRec& r) {\n  const bool can_subsume_open = x;\n  SettleCpuIndices(args);\n  BeginPass(key, clr);\n}\n"
	if settleBeforeSubsume(late) == nil {
		t.Fatal("a settle after can_subsume_open was accepted")
	}
	missing := "\nvoid DrawEncode(DrawRec& r) {\n  const bool can_subsume_open = x;\n  BeginPass(key, clr);\n}\n"
	if settleBeforeSubsume(missing) == nil {
		t.Fatal("a DrawEncode without SettleCpuIndices was accepted")
	}
	good := "\nvoid DrawEncode(DrawRec& r) {\n  SettleCpuIndices(args);\n  const bool can_subsume_open = x;\n  BeginPass(key, clr);\n}\n"
	if err := settleBeforeSubsume(good); err != nil {
		t.Fatalf("the right order was refused: %v", err)
	}
}
