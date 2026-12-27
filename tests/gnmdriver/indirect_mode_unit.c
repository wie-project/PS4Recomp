// SPDX-License-Identifier: GPL-2.0-or-later
// PS4_GNM_INDIRECT_CPU_FINAL is read one way on both sides (ps4_gnm_indirect_mode.h). Run by TestIndirectModeUnit.
#include "ps4_gnm_indirect_mode.h"

#include <stdio.h>

static int failed;
static void check(int got, int want, const char *v) {
    if (got != want) fprintf(stderr, "FAIL: \"%s\": %d, want %d\n", v ? v : "(unset)", got, want), failed = 1;
}

int main(void) {
    check(ps4gnm_indirect_cpu_final_mode(NULL), 0, NULL);
    check(ps4gnm_indirect_cpu_final_mode("1"), 1, "1");
    check(ps4gnm_indirect_cpu_final_mode("census"), 2, "census");
    check(ps4gnm_indirect_cpu_final_mode("0"), 0, "0"); // set, but off: the renderer once took any value as on
    check(ps4gnm_indirect_cpu_final_mode(""), 0, "");
    check(ps4gnm_indirect_cpu_final_mode("yes"), 0, "yes");
    // negative control: the renderer's old test (set at all) disagrees with the CP for "0"
    const char *zero = "0";
    if ((zero != NULL) == (ps4gnm_indirect_cpu_final_mode(zero) != 0)) {
        fprintf(stderr, "FAIL: the old reading of \"0\" should differ\n");
        failed = 1;
    }
    return failed;
}
