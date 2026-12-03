// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestImeDialog runs testdata/ime_dialog/main.c: libSceImeDialog against shadPS4's
// ime_dialog.cpp and ImeDialogState: the Init parameter checks, the panel size and position
// queries, the status and result state machine, Abort / ForceClose / Term, the guest text
// filter and the answer without a window.
func TestImeDialog(t *testing.T) {
	bin := buildHostCFlags(t, "ime_dialog", []string{kernelInclude},
		"../runtime/modules/libSceImeDialog/ps4_ime_dialog.c",
	)
	runHostCases(t, bin, []string{"panel-size", "init-errors", "flow", "filter", "position", "headless", "shims"})
}
