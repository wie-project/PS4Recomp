// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestAudioMastering runs testdata/audio_mastering/main.c: the frequency responses, the levels
// and the parameter layouts of the libSceAudioOut mastering chain.
func TestAudioMastering(t *testing.T) {
	bin := buildHostC(t, "audio_mastering", "../runtime/modules/libSceAudioOut/ps4_audioout_mastering.c")
	runHostCases(t, bin, []string{"eq", "compressor", "volume", "limiter"})
}
