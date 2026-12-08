// SPDX-License-Identifier: GPL-2.0-or-later

// libSceBluetoothHid. shadPS4 has no implementation of this library: its linker binds every import
// to the generic stub (core/aerolib/stubs.cpp), which logs the call and returns 0 without
// writing any output. The names are the sceBluetoothHid* entries of aerolib.inl.

#include "ps4_hle_stub.h"

PS4_HLE_STUB(sceBluetoothHidDebugGetVersion)
PS4_HLE_STUB(sceBluetoothHidDisconnectDevice)
PS4_HLE_STUB(sceBluetoothHidGetDeviceInfo)
PS4_HLE_STUB(sceBluetoothHidGetDeviceName)
PS4_HLE_STUB(sceBluetoothHidGetFeatureReport)
PS4_HLE_STUB(sceBluetoothHidGetInputReport)
PS4_HLE_STUB(sceBluetoothHidGetReportDescriptor)
PS4_HLE_STUB(sceBluetoothHidInit)
PS4_HLE_STUB(sceBluetoothHidInterruptOutput)
PS4_HLE_STUB(sceBluetoothHidParamInitialize)
PS4_HLE_STUB(sceBluetoothHidRegisterCallback)
PS4_HLE_STUB(sceBluetoothHidRegisterDevice)
PS4_HLE_STUB(sceBluetoothHidSetFeatureReport)
PS4_HLE_STUB(sceBluetoothHidSetOutputReport)
PS4_HLE_STUB(sceBluetoothHidThreadParamInitialize)
PS4_HLE_STUB(sceBluetoothHidUnregisterCallback)
PS4_HLE_STUB(sceBluetoothHidUnregisterDevice)
