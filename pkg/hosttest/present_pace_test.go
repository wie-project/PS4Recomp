// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"testing"
)

// TestPresentPace runs testdata/present_pace/main.c: the presenter's PS4_PRESENT_PACE policies
// (ps4_present_queue.c) against a fake clock. The program checks every case in one run.
func TestPresentPace(t *testing.T) {
	bin := buildHostCFlags(t, "present_pace", []string{"-I../runtime/modules/libSceVideoOut"},
		"../runtime/modules/libSceVideoOut/ps4_present_queue.c")
	if out, err := exec.Command(bin).CombinedOutput(); err != nil {
		t.Fatalf("present_pace: %v\n%s", err, out)
	}
}
