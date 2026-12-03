// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestIme runs testdata/ime/main.c: libSceIme against shadPS4's ime.cpp and the ImeState of
// ime_ui.cpp: the panel size, the sceImeOpen parameter checks, the events sceImeUpdate delivers
// to the title's handler (Open, UpdateText with the changed range, UpdateCaret, PressEnter and
// PressClose), sceImeSetText / sceImeSetCaret and the keyboard handler.
func TestIme(t *testing.T) {
	bin := buildHostCFlags(t, "ime", []string{kernelInclude},
		"../runtime/modules/libSceIme/ps4_ime.c",
	)
	runHostCases(t, bin, []string{"panel-size", "open-errors", "events", "set-text", "keyboard", "shims"})
}
