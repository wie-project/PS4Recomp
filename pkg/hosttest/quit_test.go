// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestQuit runs testdata/quit/main.c: a quit waits for a save that is being written, for at most some
// seconds, and SIGTERM quits that way; a second one ends the process at once.
func TestQuit(t *testing.T) {
	bin := buildHostC(t, "quit", "../runtime/core/ps4_quit.c")
	runHostCases(t, bin, []string{"rule", "files", "idle", "mounted", "fresh", "stuck", "term", "term-twice"})
}
