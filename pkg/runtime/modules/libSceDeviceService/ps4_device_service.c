// SPDX-License-Identifier: GPL-2.0-or-later

// libSceDeviceService. shadPS4 has no implementation of this library: its linker binds every import
// to the generic stub (core/aerolib/stubs.cpp), which logs the call and returns 0 without
// writing any output. The names are the sceDeviceService* entries of aerolib.inl.

#include "ps4_hle_stub.h"

PS4_HLE_STUB(sceDeviceServiceGetEventState)
PS4_HLE_STUB(sceDeviceServiceGetGeneration)
PS4_HLE_STUB(sceDeviceServiceInitialize)
PS4_HLE_STUB(sceDeviceServiceQueryDeviceInfo_)
PS4_HLE_STUB(sceDeviceServiceTerminate)
