// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

// Decoder initialization rewrites tables used by every decoder.
extern pthread_mutex_t ps4_atrac9_lock;

#ifdef __cplusplus
}
#endif
