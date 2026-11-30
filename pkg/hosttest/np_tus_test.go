// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestNpTus runs testdata/np_tus/main.c: libSceNpTus against shadPS4's np_tus.cpp and
// np_handler_tus.cpp: title contexts and requests, the variant-specific argument checks of every
// operation family, the signed-out completion of operations, SetData chunk buffering, the shims'
// register and stack arguments, and every operation against a local shadNet server through the
// NP handler (online).
func TestNpTus(t *testing.T) {
	bin := buildHostCFlags(t, "np_tus", []string{kernelInclude, userServiceInclude, shadNetInclude},
		append([]string{"../runtime/modules/libSceNpTus/ps4_np_tus.c"}, npHandlerSources...)...)
	runHostCases(t, bin, []string{"contexts", "checks", "offline", "shim-args", shadNetOnlineCase})
}
