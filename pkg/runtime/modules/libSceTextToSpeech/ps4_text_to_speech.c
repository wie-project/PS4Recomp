// SPDX-License-Identifier: GPL-2.0-or-later

// libSceTextToSpeech. shadPS4 has no implementation of this library: its linker binds every import
// to the generic stub (core/aerolib/stubs.cpp), which logs the call and returns 0 without
// writing any output. The names are the sceTextToSpeech* entries of aerolib.inl.

#include "ps4_hle_stub.h"

PS4_HLE_STUB(sceTextToSpeech2Cancel)
PS4_HLE_STUB(sceTextToSpeech2Close)
PS4_HLE_STUB(sceTextToSpeech2GetSpeechStatus)
PS4_HLE_STUB(sceTextToSpeech2GetSystemStatus)
PS4_HLE_STUB(sceTextToSpeech2Initialize)
PS4_HLE_STUB(sceTextToSpeech2Open)
PS4_HLE_STUB(sceTextToSpeech2RegisterTextConversionItem)
PS4_HLE_STUB(sceTextToSpeech2Speak)
PS4_HLE_STUB(sceTextToSpeech2Terminate)
PS4_HLE_STUB(sceTextToSpeechCancelImpl)
PS4_HLE_STUB(sceTextToSpeechCloseImpl)
PS4_HLE_STUB(sceTextToSpeechGetAudioDataImpl)
PS4_HLE_STUB(sceTextToSpeechGetStatusImpl)
PS4_HLE_STUB(sceTextToSpeechInitImpl)
PS4_HLE_STUB(sceTextToSpeechOpenImpl)
PS4_HLE_STUB(sceTextToSpeechPauseImpl)
PS4_HLE_STUB(sceTextToSpeechResumeImpl)
PS4_HLE_STUB(sceTextToSpeechSpeakContinuousImpl)
PS4_HLE_STUB(sceTextToSpeechSpeakImpl)
PS4_HLE_STUB(sceTextToSpeechTermImpl)
