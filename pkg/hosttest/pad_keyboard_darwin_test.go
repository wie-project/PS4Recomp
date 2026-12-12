// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"path/filepath"
	"testing"
)

// TestPadKeyboard runs testdata/pad_keyboard/main.c: the keyboard to pad layout of ps4_pad.m.
func TestPadKeyboard(t *testing.T) {
	if _, err := exec.LookPath("clang"); err != nil {
		t.Skip("clang not found")
	}
	bin := filepath.Join(t.TempDir(), "pad-keyboard")
	const pad = "../runtime/modules/libScePad"
	cmd := exec.Command("clang", "-O2", "-std=gnu11", "-fobjc-arc",
		"-I../runtime/core", "-I"+pad, "-framework", "Cocoa", "-framework", "GameController", "-framework", "CoreHaptics",
		"testdata/pad_keyboard/main.c", pad+"/ps4_pad.m", pad+"/ps4_pad_motion.c", pad+"/ps4_pad_touch.c", pad+"/ps4_pad_map.c", "-o", bin)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("building pad keyboard regression: %v\n%s", err, out)
	}
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("pad keyboard regression: %v\n%s", err, out)
	}
}
