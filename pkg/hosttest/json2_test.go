// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestJson2 runs testdata/json2/main.c: libSceJson2 parsing, reading, building and serializing
// with the object sizes and the allocator of guest code.
func TestJson2(t *testing.T) {
	bin := buildHostC(t, "json2", "../runtime/modules/libSceJson2/ps4_json2.c")
	runHostCases(t, bin, []string{"read", "write", "invalid", "null-access"})
}
