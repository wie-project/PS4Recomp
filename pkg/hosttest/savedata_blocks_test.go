// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestSaveDataBlocks runs testdata/savedata_blocks/main.c: the sizes libSceSaveData reports for
// saves, which a game adds up against its limit before it saves.
func TestSaveDataBlocks(t *testing.T) {
	bin := buildHostCFlags(t, "savedata_blocks", []string{"-Wno-unused-but-set-variable"},
		"../runtime/modules/libSceSaveData/ps4_savedata.c",
		"../runtime/core/ps4_sfo.c",
		"../runtime/core/ps4_quit.c",
	)
	runHostCases(t, bin, []string{"eight_small_saves", "size_is_kept", "unknown_size_is_small"})
}
