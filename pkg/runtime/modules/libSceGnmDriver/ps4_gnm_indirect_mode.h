// SPDX-License-Identifier: GPL-2.0-or-later
// PS4_GNM_INDIRECT_CPU_FINAL, read one way by the CP (ps4_gnm_metal.mm) and the renderer (ps4_gnm_draw.mm):
// 0 off (unset, "0" or anything else), 1 on ("1..."), 2 census ("census": judged and counted, drained as before).
#pragma once

#include <string.h>

static inline int ps4gnm_indirect_cpu_final_mode(const char *v) {
    if (!v) return 0;
    return strcmp(v, "census") == 0 ? 2 : (v[0] == '1' ? 1 : 0);
}
