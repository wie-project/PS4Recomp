// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestMutexPoll runs testdata/mutex_poll/main.c: PS4_MUTEX_POLL_US (ps4_mutex_poll.h), the throttle of
// a guest thread that polls one contended mutex in a tight loop: when it arms, what disarms it, that a
// single thread relocking its own mutex is never slowed, and four real polling threads with and without it.
func TestMutexPoll(t *testing.T) {
	bin := buildHostCFlags(t, "mutex_poll", []string{"-I../runtime/kernel/sync"})
	runHostCases(t, bin, []string{"poll-arms", "uncontended-never", "gap-disarms", "other-mutex", "first-lock", "should-wake", "park", "threads"})
}
