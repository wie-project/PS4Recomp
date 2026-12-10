// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestPadMap runs testdata/pad_map/main.c: GameController input of a host controller to ScePadData
// buttons, triggers and sticks (both face button layouts, Switch Pro, Joy-Con, DualSense), the stick
// calibration and the choice among several controllers.
func TestPadMap(t *testing.T) {
	bin := buildHostC(t, "pad_map", "../runtime/modules/libScePad/ps4_pad_map.c")
	runHostCases(t, bin, []string{"kind", "faces", "buttons", "triggers", "sticks", "touchpad", "select"})
}
