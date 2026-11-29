// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestEqueue runs testdata/equeue/main.c: event queues against shadPS4's kernel/equeue.cpp
// (queue and argument errors, user events with and without EV_CLEAR, timers, high-resolution
// timers, read/write/file events on descriptors, the library-owned events VideoOut and GnmDriver
// register and trigger, kqueue/kevent, and a deleted queue waking its waiters).
func TestEqueue(t *testing.T) {
	bin := buildHostCFlags(t, "equeue", []string{syncInclude, "-I../runtime/modules/libSceNet"},
		"../runtime/kernel/equeue/ps4_equeue.c",
	)
	runHostCases(t, bin, []string{"errors", "user", "timer", "hrtimer", "io", "library", "kevent", "delete"})
}
