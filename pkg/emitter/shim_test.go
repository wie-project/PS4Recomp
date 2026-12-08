package emitter

import (
	"os"
	"testing"

	"ps4-recomp/pkg/elfloader"
)

func TestLookupShimByNID(t *testing.T) {
	cases := []struct {
		plain string
		nid   string
		shim  string
	}{
		{"pthread_sigmask", "JZKw5+Wrnaw", "shim_pthread_sigmask"},
		{"cpuset_getaffinity", "Pdgml4rbxYk", "shim_cpuset_getaffinity"},
		{"getrlimit", "Wh7HbV7JFqc", "shim_getrlimit"},
		{"sysctl", "DFmMT80xcNI", "shim_sysctl"},
		{"raise", "0t0-MxQNwK4", "shim_raise"},
		{"memcpy", "Q3VBxCXhUHs", "shim_memcpy"},
		{"memset", "8zTFvBIAIN8", "shim_memset"},
		{"strlen", "j4ViWNHEgww", "shim_strlen"},
		{"strncpy", "6sJWiWSRuqk", "shim_strncpy"},
		{"sceUserServiceGetEvent", "yH17Q6NWtVg", "shim_sceUserServiceGetEvent"},
		{"scePlayGoGetProgress", "-RJWNMK3fC8", "shim_scePlayGoGetProgress"},
		{"sceRtcGetCurrentTick", "18B2NS1y9UU", "shim_sceRtcGetCurrentTick"},
		{"sceRandomGetRandomNumber", "PI7jIZj4pcE", "shim_sceRandomGetRandomNumber"},
		{"sceNgs2GetWaveformFrameInfo", "ekGJmmoc8j4", "shim_sceNgs2GetWaveformFrameInfo"},
		{"_sceFiberInitializeImpl", "hVYD7Ou2pCQ", "shim_sceFiberInitializeImpl"},
		{"sceFiberRun", "a0LLrZWac0M", "shim_sceFiberRun"},
		{"sceFiberSwitch", "PFT2S-tJ7Uk", "shim_sceFiberSwitch"},
		{"sceFiberReturnToThread", "B0ZX2hx9DMw", "shim_sceFiberReturnToThread"},
		{"sceImeDialogInit", "NUeBrN7hzf0", "shim_sceImeDialogInit"},
		{"sceImeDialogGetResult", "x01jxu+vxlc", "shim_sceImeDialogGetResult"},
		{"sceSaveDataDialogOpen", "4tPhsP6FpDI", "shim_sceSaveDataDialogOpen"},
		{"sceErrorDialogOpen", "M2ZF-ClLhgY", "shim_sceErrorDialogOpen"},
		{"sceInvitationDialogOpenA", "sAxbHhAWMXM", "shim_sceInvitationDialogOpenA"},
		{"sceNpProfileDialogOpenA", "nrQRlLKzdwE", "shim_sceNpProfileDialogOpenA"},
		{"sceVideoRecordingOpen2", "s28dalBwp2g", "shim_sceVideoRecordingOpen2"},
		{"sceScreenShotEnable", "2xxUtuC-RzE", "shim_sceScreenShotEnable"},
		{"sceSharePlayInitialize", "isruqthpYcw", "shim_sceSharePlayInitialize"},
		{"sceMouseOpen", "RaqxZIf6DvE", "shim_sceMouseOpen"},
		{"sceHttpInit", "", "shim_sceHttpInit"},
		{"sceHttp2Init", "", "shim_sceHttp2Init"},
		{"sceSslInit", "", "shim_sceSslInit"},
		{"sceNpGetState", "", "shim_sceNpGetState"},
		{"sceNpAuthGetAuthorizationCode", "", "shim_sceNpAuthGetAuthorizationCode"},
		{"sceVoiceQoSInit", "", "shim_sceVoiceQoSInit"},
		{"_ZN3sce4Json6StringC1EPKc", "", "shim__ZN3sce4Json6StringC1EPKc"},
		{"sceKernelConfiguredFlexibleMemorySize", "n1-v6FgU7MQ", "shim_sceKernelConfiguredFlexibleMemorySize"},
		{"sceSystemServiceParamGetInt", "fZo48un7LK4", "shim_sceSystemServiceParamGetInt"},
		{"sceSystemServiceHideSplashScreen", "Vo5V8KAwCmk", "shim_sceSystemServiceHideSplashScreen"},
		{"sceAppContentInitialize", "R9lA82OraNs", "shim_sceAppContentInitialize"},
		{"sceAppContentAppParamGetInt", "99b82IKXpH4", "shim_sceAppContentAppParamGetInt"},
		{"sceAppContentTemporaryDataMount2", "buYbeLOGWmA", "shim_sceAppContentTemporaryDataMount2"},
		{"sceAppContentDownloadDataGetAvailableSpaceKb", "Gl6w5i0JokY", "shim_sceAppContentDownloadDataGetAvailableSpaceKb"},
		{"sceAppContentGetAddcontInfo", "m47juOmH0VE", "shim_sceAppContentGetAddcontInfo"},
		{"sceAppContentGetAddcontInfoList", "xnd8BJzAxmk", "shim_sceAppContentGetAddcontInfoList"},
		{"sceAppContentGetEntitlementKey", "XTWR0UXvcgs", "shim_sceAppContentGetEntitlementKey"},
		{"sceSaveDataInitialize3", "TywrFKCoLGY", "shim_sceSaveDataInitialize3"},
		{"sceSaveDataSetupSaveDataMemory2", "oQySEUfgXRA", "shim_sceSaveDataSetupSaveDataMemory2"},
		{"sceSaveDataGetSaveDataMemory2", "QwOO7vegnV8", "shim_sceSaveDataGetSaveDataMemory2"},
		{"sceSaveDataSetSaveDataMemory2", "cduy9v4YmT4", "shim_sceSaveDataSetSaveDataMemory2"},
		{"sceSaveDataSyncSaveDataMemory", "wiT9jeC7xPw", "shim_sceSaveDataSyncSaveDataMemory"},
		{"sceSigninDialogInitialize", "mlYGfmqE3fQ", "shim_sceSigninDialogInitialize"},
		{"sceSigninDialogOpen", "JlpJVoRWv7U", "shim_sceSigninDialogOpen"},
		{"sceSigninDialogUpdateStatus", "Bw31liTFT3A", "shim_sceSigninDialogUpdateStatus"},
		{"sceSigninDialogGetResult", "nqG7rqnYw1U", "shim_sceSigninDialogGetResult"},
		{"sceSigninDialogTerminate", "LXlmS6PvJdU", "shim_sceSigninDialogTerminate"},
		{"sceWebBrowserDialogInitialize", "jqb7HntFQFc", "shim_sceWebBrowserDialogInitialize"},
		{"sceWebBrowserDialogOpen", "FraP7debcdg", "shim_sceWebBrowserDialogOpen"},
		{"sceWebBrowserDialogUpdateStatus", "h1dR-t5ISgg", "shim_sceWebBrowserDialogUpdateStatus"},
		{"sceWebBrowserDialogTerminate", "ocHtyBwHfys", "shim_sceWebBrowserDialogTerminate"},
		{"sceImeKeyboardOpen", "eaFXjfJv3xs", "shim_sceImeKeyboardOpen"},
		{"sceImeKeyboardClose", "PMVehSlfZ94", "shim_sceImeKeyboardClose"},
		{"sceImeKeyboardGetInfo", "VkqLPArfFdc", "shim_sceImeKeyboardGetInfo"},
		{"sceImeKeyboardGetResourceId", "dKadqZFgKKQ", "shim_sceImeKeyboardGetResourceId"},
		{"sceImeUpdate", "-4GCfYdNF1s", "shim_sceImeUpdate"},
		{"sceNpRegisterStateCallbackForToolkit", "0c7HbXRKUt4", "shim_sceNpRegisterStateCallbackForToolkit"},
		{"sceNpUnregisterStateCallbackForToolkit", "YIvqqvJyjEc", "shim_sceNpUnregisterStateCallbackForToolkit"},
		{"sceNpCheckCallbackForLib", "JELHf4xPufo", "shim_sceNpCheckCallbackForLib"},
		{"sceNpCheckCallback", "3Zl8BePTh9Y", "shim_sceNpCheckCallback"},
		{"_ZN3sce4Json5Value11referObjectEv", "-NxEk7XLkDY", "shim__ZN3sce4Json5Value11referObjectEv"},
		{"_ZN3sce4Json5ValueC1El", "0lLK8+kDqmE", "shim__ZN3sce4Json5ValueC1El"},
		{"_ZNK3sce4Json5Value7getRealEv", "3qrge7L-AU4", "shim__ZNK3sce4Json5Value7getRealEv"},
		{"_ZN3sce4Json5ValueC1ERKNS0_6ObjectE", "3xUXnmUkXfo", "shim__ZN3sce4Json5ValueC1ERKNS0_6ObjectE"},
		{"_ZNK3sce4Json5Value10getIntegerEv", "DIxvoy7Ngvk", "shim__ZNK3sce4Json5Value10getIntegerEv"},
		{"_ZNK3sce4Json6String6lengthEv", "EUH+EmT-v9E", "shim__ZNK3sce4Json6String6lengthEv"},
		{"_ZN3sce4Json5Value3setENS0_9ValueTypeE", "IKQimvG9Wqs", "shim__ZN3sce4Json5Value3setENS0_9ValueTypeE"},
		{"_ZNK3sce4Json5Value9getObjectEv", "IlsmvBtMkak", "shim__ZNK3sce4Json5Value9getObjectEv"},
		{"_ZNK3sce4Json5Value8getArrayEv", "ONT8As5R1ug", "shim__ZNK3sce4Json5Value8getArrayEv"},
		{"_ZN3sce4Json5Value9serializeERNS0_6StringE", "R7FDWtcN6f8", "shim__ZN3sce4Json5Value9serializeERNS0_6StringE"},
		{"_ZNK3sce4Json5Value7getTypeEv", "SHtAad20YYM", "shim__ZNK3sce4Json5Value7getTypeEv"},
		{"_ZN3sce4Json5ValueC1Eb", "UeuWT+yNdCQ", "shim__ZN3sce4Json5ValueC1Eb"},
		{"_ZNK3sce4Json5ValueixEm", "XlWbvieLj2M", "shim__ZNK3sce4Json5ValueixEm"},
		{"_ZN3sce4Json5ValueC1EPKc", "b9V6fmppLXY", "shim__ZN3sce4Json5ValueC1EPKc"},
		{"_ZNK3sce4Json5Array4backEv", "bAM9Qwofus0", "shim__ZNK3sce4Json5Array4backEv"},
		{"_ZN3sce4Json6StringaSERKS1_", "cn9svYGWKDQ", "shim__ZN3sce4Json6StringaSERKS1_"},
		{"_ZN3sce4Json5Value10referArrayEv", "nM5XqdeXFPw", "shim__ZN3sce4Json5Value10referArrayEv"},
		{"_ZN3sce4Json6Object5clearEv", "oH8aBmLU+fc", "shim__ZN3sce4Json6Object5clearEv"},
		{"_ZN3sce4Json6StringC1Ev", "qSmqLXXCPas", "shim__ZN3sce4Json6StringC1Ev"},
		{"_ZNK3sce4Json5Array4sizeEv", "rQGJeNjOuUk", "shim__ZNK3sce4Json5Array4sizeEv"},
		{"_ZN3sce4Json5ValueC1Ed", "sOmU4vnx3s0", "shim__ZN3sce4Json5ValueC1Ed"},
		{"_ZN3sce4Json6ObjectaSERKS1_", "urOpESTBZmo", "shim__ZN3sce4Json6ObjectaSERKS1_"},
		{"_ZN3sce4Json5Array9push_backERKNS0_5ValueE", "zQtLRTqceMY", "shim__ZN3sce4Json5Array9push_backERKNS0_5ValueE"},
		{"sceNetEpollAbort", "w21YgGGNtBk", "shim_sceNetEpollAbort"},
		{"sceNetResolverGetError", "J5i3hiLJMPk", "shim_sceNetResolverGetError"},
		{"sceNetGetMemoryPoolStats", "rMyh97BU5pY", "shim_sceNetGetMemoryPoolStats"},
		{"sceNetCtlInit", "gky0+oaNM4k", "shim_sceNetCtlInit"},
		{"sceNetCtlGetInfo", "obuxdTiwkF8", "shim_sceNetCtlGetInfo"},
		{"sceNetCtlGetState", "uBPlr0lbuiI", "shim_sceNetCtlGetState"},
		{"sceNetCtlGetNatInfo", "JO4yuTuMoKI", "shim_sceNetCtlGetNatInfo"},
		{"sceNetCtlRegisterCallbackForNpToolkit", "wIsKy+TfeLs", "shim_sceNetCtlRegisterCallbackForNpToolkit"},
		{"sceNetCtlUnregisterCallbackForNpToolkit", "2oUqKR5odGc", "shim_sceNetCtlUnregisterCallbackForNpToolkit"},
		{"sceNetCtlCheckCallbackForNpToolkit", "u5oqtlIP+Fw", "shim_sceNetCtlCheckCallbackForNpToolkit"},
		{"sceHttpUriEscape", "YuOW3dDAKYc", "shim_sceHttpUriEscape"},
		{"sceHttpCreateConnection", "Kiwv9r4IZCc", "shim_sceHttpCreateConnection"},
		{"sceHttpCreateRequest2", "rGNm+FjIXKk", "shim_sceHttpCreateRequest2"},
		{"sceHttpSetConnectTimeOut", "0S9tTH0uqTU", "shim_sceHttpSetConnectTimeOut"},
		{"sceHttpSetSendTimeOut", "xegFfZKBVlw", "shim_sceHttpSetSendTimeOut"},
		{"sceHttpSetRecvTimeOut", "yigr4V0-HTM", "shim_sceHttpSetRecvTimeOut"},
		{"sceHttpSetRequestContentLength", "PTiFIUxCpJc", "shim_sceHttpSetRequestContentLength"},
		{"sceHttpSetChunkedTransferEnabled", "PDxS48xGQLs", "shim_sceHttpSetChunkedTransferEnabled"},
		{"sceHttpSetAuthEnabled", "qFg2SuyTJJY", "shim_sceHttpSetAuthEnabled"},
		{"sceHttpCookieFlush", "seCvUt91WHY", "shim_sceHttpCookieFlush"},
		{"sceHttpSetRedirectCallback", "h9wmFZX4i-4", "shim_sceHttpSetRedirectCallback"},
		{"sceHttpGetMemoryPoolStats", "16sMmVuOvgU", "shim_sceHttpGetMemoryPoolStats"},
		{"sceHttpsEnableOption", "f42K37mm5RM", "shim_sceHttpsEnableOption"},
		{"sceHttpsDisableOption", "mSQCxzWTwVI", "shim_sceHttpsDisableOption"},
		{"sceHttpsSetSslCallback", "htyBOoWeS58", "shim_sceHttpsSetSslCallback"},
		{"sceSslGetMemoryPoolStats", "-PoIzr3PEk0", "shim_sceSslGetMemoryPoolStats"},
		{"sceSslGetNameEntryInfo", "7RBSTKGrmDA", "shim_sceSslGetNameEntryInfo"},
		{"sceSslGetIssuerName", "7whYpYfHP74", "shim_sceSslGetIssuerName"},
		{"sceSslGetSerialNumber", "DOwXL+FQMEY", "shim_sceSslGetSerialNumber"},
		{"sceSslGetNameEntryCount", "R1ePzopYPYM", "shim_sceSslGetNameEntryCount"},
		{"sceSslFreeSslCertName", "RwXD8grHZHM", "shim_sceSslFreeSslCertName"},
		{"sceSslGetSubjectName", "dQReuBX9sD8", "shim_sceSslGetSubjectName"},
		{"sceSslGetPem", "kLB5aGoUJXg", "shim_sceSslGetPem"},
		{"sceSslFreeCaCerts", "qIvLs0gYxi0", "shim_sceSslFreeCaCerts"},
		{"_ZNK3sce4Json5Value10getBooleanEv", "zTwZdI8AZ5Y", "shim__ZNK3sce4Json5Value10getBooleanEv"},
		{"sceAjmInitialize", "dl+4eHSzUu4", "shim_sceAjmInitialize"},
		{"sceAjmFinalize", "MHur6qCsUus", "shim_sceAjmFinalize"},
		{"sceAjmModuleRegister", "Q3dyFuwGn64", "shim_sceAjmModuleRegister"},
		{"sceAjmModuleUnregister", "Wi7DtlLV+KI", "shim_sceAjmModuleUnregister"},
		{"sceAjmInstanceCreate", "AxoDrINp4J8", "shim_sceAjmInstanceCreate"},
		{"sceAjmInstanceDestroy", "RbLbuKv8zho", "shim_sceAjmInstanceDestroy"},
		{"sceAjmBatchStartBuffer", "fFFkk0xfGWs", "shim_sceAjmBatchStartBuffer"},
		{"sceAjmBatchWait", "-qLsfDAywIY", "shim_sceAjmBatchWait"},
		{"sceAudioInOpen", "5NE8Sjc7VC8", "shim_sceAudioInOpen"},
		{"sceAudioInClose", "Jh6WbHhnI68", "shim_sceAudioInClose"},
		{"sceAudioOutGetPortState", "GrQ9s4IrNaQ", "shim_sceAudioOutGetPortState"},
		{"sceAudioOutSetVolume", "b+uAV89IlxE", "shim_sceAudioOutSetVolume"},
		{"_sceUlobjmgrRegisterObject", "BG26hBGiNlw", "shim__sceUlobjmgrRegisterObject"},
		{"_sceUlobjmgrUnregisterObject", "Smf+fUNblPc", "shim__sceUlobjmgrUnregisterObject"},
	}
	for _, tc := range cases {
		nid := elfloader.CalculateNID(tc.plain)
		if tc.nid != "" && nid != tc.nid {
			t.Fatalf("%s NID=%s want %s", tc.plain, nid, tc.nid)
		}
		encoded := nid + "#B#B"
		shim, ok := LookupShim(encoded)
		if !ok || shim != tc.shim {
			t.Fatalf("LookupShim(%s)=%q ok=%v want %s", encoded, shim, ok, tc.shim)
		}
	}
	if shim, ok := LookupShim("fJgP+wqifno#A#B"); !ok || shim != "shim_Func_7C980FFB0AA27E7A" {
		t.Fatalf("LookupShim(fJgP+wqifno#A#B) = %q, %v; want shim_Func_7C980FFB0AA27E7A", shim, ok)
	}
}

func TestReportedUnresolvedShims(t *testing.T) {
	cases := []struct{ name, encoded string }{
		{"sceFontGenerateCharGlyph", "C-4Qw5Srlyw#h#g"},
		{"sceFontDeleteGlyph", "LHDoRWVFGqk#h#g"},
		{"sceFontGlyphRefersOutline", "R1T4i+DOhNY#h#g"},
		{"sceNpWebApiAddHttpRequestHeader", "joRjtRXTFoc#L#M"},
		{"sceKernelMunlock", "xQIIfJ860sk#n#d"},
	}
	for _, tc := range cases {
		for _, name := range []string{tc.name, tc.encoded} {
			got, ok := LookupShim(name)
			if want := "shim_" + tc.name; !ok || got != want {
				t.Errorf("LookupShim(%q) = %q, %v; want %q", name, got, ok, want)
			}
		}
	}
}

func TestPRXDynsymBindsMemcpyShim(t *testing.T) {
	path := "../../tools/OpenOrbis/PS4Toolchain/samples/using_library/sce_module/libExample.prx"
	if _, err := os.Stat(path); err != nil {
		t.Skip("libExample.prx not present")
	}
	loaded, err := elfloader.LoadELF(path)
	if err != nil {
		t.Fatal(err)
	}
	e := newTestAsmEmitter(loaded, nil, nil)
	wantNID := elfloader.CalculateNID("memcpy")
	var memcpyAddr uint64
	for _, sym := range loaded.DynSymbols {
		if elfloader.NIDPrefix(sym.Name) == wantNID && sym.Address != 0 {
			memcpyAddr = sym.Address
			break
		}
	}
	if memcpyAddr == 0 {
		t.Fatal("PRX dynsym has no memcpy")
	}
	if e.shimMap[memcpyAddr] != "shim_memcpy" {
		t.Fatalf("shimMap[0x%x]=%q want shim_memcpy", memcpyAddr, e.shimMap[memcpyAddr])
	}
}

func TestLibkernelNewShims(t *testing.T) {
	cases := []struct {
		plain string
		nid   string
		shim  string
	}{
		{"sceKernelSetVirtualRangeName", "DGMG3JshrZU", "shim_sceKernelSetVirtualRangeName"},
		{"sceKernelDirectMemoryQuery", "BHouLQzh0X0", "shim_sceKernelDirectMemoryQuery"},
		{"sceKernelCheckedReleaseDirectMemory", "hwVSPCmp5tM", "shim_sceKernelCheckedReleaseDirectMemory"},
		{"sceKernelMprotect", "vSMAm3cxYTY", "shim_sceKernelMprotect"},
		{"sceKernelCreateSema", "188x57JYp0g", "shim_sceKernelCreateSema"},
		{"sceKernelDeleteSema", "R1Jvn8bSCW8", "shim_sceKernelDeleteSema"},
		{"sceKernelWaitSema", "Zxa0VhQVTsk", "shim_sceKernelWaitSema"},
		{"sceKernelSignalSema", "4czppHBiriw", "shim_sceKernelSignalSema"},
		{"scePthreadSemInit", "GEnUkDZoUwY", "shim_scePthreadSemInit"},
		{"scePthreadSemDestroy", "Vwc+L05e6oE", "shim_scePthreadSemDestroy"},
		{"scePthreadSemWait", "C36iRE0F5sE", "shim_scePthreadSemWait"},
		{"scePthreadSemTrywait", "H2a+IN9TP0E", "shim_scePthreadSemTrywait"},
		{"scePthreadSemTimedwait", "fjN6NQHhK8k", "shim_scePthreadSemTimedwait"},
		{"scePthreadSemPost", "aishVAiFaYM", "shim_scePthreadSemPost"},
		{"scePthreadAttrGetstacksize", "-fA+7ZlGDQs", "shim_scePthreadAttrGetstacksize"},
		{"scePthreadAttrSetstack", "Bvn74vj6oLo", "shim_scePthreadAttrSetstack"},
		{"scePthreadRename", "GBUY7ywdULE", "shim_scePthreadRename"},
		{"scePthreadGetschedparam", "P41kTWUS3EI", "shim_scePthreadGetschedparam"},
		{"scePthreadSetschedparam", "oIRFTjoILbg", "shim_scePthreadSetschedparam"},
		{"sceKernelCancelEventFlag", "PZku4ZrXJqg", "shim_sceKernelCancelEventFlag"},
		{"sceKernelGetEventId", "mJ7aghmgvfc", "shim_sceKernelGetEventId"},
		{"sceKernelGetEventFilter", "23CPPI1tyBY", "shim_sceKernelGetEventFilter"},
		{"sceKernelDeleteUserEvent", "LJDwdSNTnDg", "shim_sceKernelDeleteUserEvent"},
		{"sceKernelClockGettime", "QBi7HCK03hw", "shim_sceKernelClockGettime"},
		{"sceKernelUuidCreate", "Xjoosiw+XPI", "shim_sceKernelUuidCreate"},
		{"sceKernelSetGPO", "ca7v6Cxulzs", "shim_sceKernelSetGPO"},
		{"sceKernelIsProspero", "mpxAdqW7dKY", "shim_sceKernelIsProspero"},
	}
	for _, tc := range cases {
		// Test plain name resolution
		shim, ok := LookupShim(tc.plain)
		if !ok || shim != tc.shim {
			t.Errorf("LookupShim(%s)=%q, ok=%v, want %s", tc.plain, shim, ok, tc.shim)
		}
		// Test NID#lib#mod encoded resolution
		encoded := tc.nid + "#p#O"
		shimNid, okNid := LookupShim(encoded)
		if !okNid || shimNid != tc.shim {
			t.Errorf("LookupShim(%s)=%q, ok=%v, want %s", encoded, shimNid, okNid, tc.shim)
		}
	}
}

func TestBatchKernelAndPthreadShims(t *testing.T) {
	cases := []struct {
		plain string
		nid   string
		shim  string
	}{
		{"scePthreadOnce", "14bOACANTBo", "shim_scePthreadOnce"},
		{"pthread_once", "Z4QosVuAsA0", "shim_pthread_once"},
		{"scePthreadMutexTimedlock", "IafI2PxcPnQ", "shim_scePthreadMutexTimedlock"},
		{"pthread_mutex_timedlock", "Io9+nTKXZtA", "shim_pthread_mutex_timedlock"},
		{"scePthreadAttrGetaffinity", "8+s5BzZjxSg", "shim_scePthreadAttrGetaffinity"},
		{"scePthreadAttrGetdetachstate", "JaRMy+QcpeU", "shim_scePthreadAttrGetdetachstate"},
		{"scePthreadAttrGet", "x1X76arYMxU", "shim_scePthreadAttrGet"},
		{"scePthreadGetname", "How7B8Oet6k", "shim_scePthreadGetname"},
		{"pthread_cancel", "0D4-FVvEikw", "shim_pthread_cancel"},
		{"pthread_mutexattr_setprotocol", "5txKfcMUAok", "shim_pthread_mutexattr_setprotocol"},
		{"sceKernelMkdir", "1-LFLmRFxxM", "shim_mkdir"},
		{"rmdir", "c7ZnT7V1B98", "shim_rmdir"},
		{"sceKernelRename", "52NcYU9+lEo", "shim_rename"},
		{"sceKernelUnlink", "AUXVxWeJU-A", "shim_unlink"},
		{"sceKernelTruncate", "WlyEA-sLDf0", "shim_truncate"},
		{"sceKernelMlock", "3k6kx-zOOSQ", "shim_mlock"},
		{"__pthread_cxa_finalize", "kbw4UHHSYy0", "shim___pthread_cxa_finalize"},
		{"sceKernelConvertUtcToLocaltime", "-o5uEDpN+oY", "shim_sceKernelConvertUtcToLocaltime"},
		{"sceKernelConvertLocaltimeToUtc", "0NTHN1NKONI", "shim_sceKernelConvertLocaltimeToUtc"},
		{"sceKernelInternalMemoryGetModuleSegmentInfo", "-YTW+qXc3CQ", "shim_sceKernelInternalMemoryGetModuleSegmentInfo"},
		{"sceKernelGetModuleInfoForUnwind", "RpQJJVKTiFM", "shim_sceKernelGetModuleInfoForUnwind"},
		{"sceKernelGetModuleInfoFromAddr", "f7KBOafysXo", "shim_sceKernelGetModuleInfoFromAddr"},
		{"sceKernelPrintBacktraceWithModuleInfo", "Wl2o5hOVZdw", "shim_sceKernelPrintBacktraceWithModuleInfo"},
		{"sceKernelDebugRaiseException", "OMDRKKAZ8I4", "shim_sceKernelDebugRaiseException"},
		{"sceKernelDebugRaiseExceptionOnReleaseMode", "zE-wXIZjLoM", "shim_sceKernelDebugRaiseExceptionOnReleaseMode"},
		{"sceKernelRaiseException", "il03nluKfMk", "shim_sceKernelRaiseException"},
		{"sceKernelInstallExceptionHandler", "WkwEd3N7w0Y", "shim_sceKernelInstallExceptionHandler"},
		{"_sceKernelRtldThreadAtexitDecrement", "8OnWXlgQlvo", "shim__sceKernelRtldThreadAtexitDecrement"},
		{"_sceKernelRtldThreadAtexitIncrement", "Tz4RNUCBbGI", "shim__sceKernelRtldThreadAtexitIncrement"},
		{"_sceKernelSetThreadAtexitReport", "WhCc1w3EhSI", "shim__sceKernelSetThreadAtexitReport"},
		{"_sceKernelSetThreadAtexitCount", "pB-yGZ2nQ9o", "shim__sceKernelSetThreadAtexitCount"},
		{"_sceKernelSetThreadDtors", "rNhWz+lvOMU", "shim__sceKernelSetThreadDtors"},
		{"_sceKernelRtldSetApplicationHeapAPI", "p5EcQeEeJAE", "shim__sceKernelRtldSetApplicationHeapAPI"},
		{"bnZxYgAFeA0", "bnZxYgAFeA0", "shim_sceKernelGetSanitizerNewReplaceExternal"},
		{"py6L8jiVAN8", "py6L8jiVAN8", "shim_sceKernelGetSanitizerMallocReplaceExternal"},
		{"sceKernelIsAddressSanitizerEnabled", "jh+8XiK4LeE", "shim_sceKernelIsAddressSanitizerEnabled"},
		{"__elf_phdr_match_addr", "Fjc4-n1+y2g", "shim___elf_phdr_match_addr"},
		{"signal", "VADc3MNQ3cM", "shim_signal"},
		{"_is_signal_return", "crb5j7mkk1c", "shim__is_signal_return"},
		{"__progname", "djxxOmW6-aw", "shim___progname"},
		{"getargv", "FJmglmTMdr4", "shim_getargv"},
		{"getpagesize", "k+AXqu2-eBc", "shim_getpagesize"},
		{"sceDiscMapIsRequestOnHDD", "lbQKqsERhtE", "shim_sceDiscMapIsRequestOnHDD"},
		{"sceRtcGetTime_t", "BtqmpTRXHgk", "shim_sceRtcGetTime_t"},
		{"sceRtcParseDateTime", "NxEI1KByvCI", "shim_sceRtcParseDateTime"},
		{"sceRtcGetCurrentNetworkTick", "zO9UL3qIINQ", "shim_sceRtcGetCurrentNetworkTick"},
	}
	for _, tc := range cases {
		shim, ok := LookupShim(tc.plain)
		if !ok || shim != tc.shim {
			t.Errorf("LookupShim(%s)=%q, ok=%v, want %s", tc.plain, shim, ok, tc.shim)
		}
		encoded := tc.nid + "#A#B"
		shimNid, okNid := LookupShim(encoded)
		if !okNid || shimNid != tc.shim {
			t.Errorf("LookupShim(%s)=%q, ok=%v, want %s", encoded, shimNid, okNid, tc.shim)
		}
	}
}

func TestPack1AudioAndUlobjmgrShims(t *testing.T) {
	pack1 := []struct {
		name string
		nid  string
		shim string
	}{
		{"sceAjmInitialize", "dl+4eHSzUu4", "shim_sceAjmInitialize"},
		{"sceAjmFinalize", "MHur6qCsUus", "shim_sceAjmFinalize"},
		{"sceAjmModuleRegister", "Q3dyFuwGn64", "shim_sceAjmModuleRegister"},
		{"sceAjmModuleUnregister", "Wi7DtlLV+KI", "shim_sceAjmModuleUnregister"},
		{"sceAjmInstanceCreate", "AxoDrINp4J8", "shim_sceAjmInstanceCreate"},
		{"sceAjmInstanceDestroy", "RbLbuKv8zho", "shim_sceAjmInstanceDestroy"},
		{"sceAjmBatchJobRunBufferRa", "ElslOCpOIns", "shim_sceAjmBatchJobRunBufferRa"},
		{"sceAjmBatchJobControlBufferRa", "dmDybN--Fn8", "shim_sceAjmBatchJobControlBufferRa"},
		{"sceAjmBatchStartBuffer", "fFFkk0xfGWs", "shim_sceAjmBatchStartBuffer"},
		{"sceAjmBatchWait", "-qLsfDAywIY", "shim_sceAjmBatchWait"},
		{"sceAjmBatchCancel", "NVDXiUesSbA", "shim_sceAjmBatchCancel"},
		{"sceAjmBatchErrorDump", "WfAiBW8Wcek", "shim_sceAjmBatchErrorDump"},
		{"sceAudioOutGetPortState", "GrQ9s4IrNaQ", "shim_sceAudioOutGetPortState"},
		{"sceAudioOutSetVolume", "b+uAV89IlxE", "shim_sceAudioOutSetVolume"},
		{"sceAudioOutSetMixLevelPadSpk", "wVwPU50pS1c", "shim_sceAudioOutSetMixLevelPadSpk"},
		{"sceAudioInOpen", "5NE8Sjc7VC8", "shim_sceAudioInOpen"},
		{"sceAudioInClose", "Jh6WbHhnI68", "shim_sceAudioInClose"},
		{"sceAudioInInput", "LozEOU8+anM", "shim_sceAudioInInput"},
		{"sceAudioInGetSilentState", "BohEAQ7DlUE", "shim_sceAudioInGetSilentState"},
		{"sceAudioInHqOpen", "nya-R5gDYhM", "shim_sceAudioInHqOpen"},
		{"sceGameCustomDataDialogOpenA", "QHFJB2F0p3k", "shim_sceGameCustomDataDialogOpenA"},
		{"sceGameCustomDataDialogGetResultA", "TWi-wZVp5Pc", "shim_sceGameCustomDataDialogGetResultA"},
		{"sceGameCustomDataDialogGetStatus", "tcm8nRXZwNU", "shim_sceGameCustomDataDialogGetStatus"},
		{"sceJpegDecDecodeWithInputControl", "919MhccOiII", "shim_sceJpegDecDecodeWithInputControl"},
		{"sceFiberGetThreadFramePointerAddress", "0dy4JtMUcMQ", "shim_sceFiberGetThreadFramePointerAddress"},
		{"sceSharePlayGetCurrentConnectionInfoA", "+MCXJlWdi+s", "shim_sceSharePlayGetCurrentConnectionInfoA"},
		{"_sceUlobjmgrRegisterObject", "BG26hBGiNlw", "shim__sceUlobjmgrRegisterObject"},
		{"_sceUlobjmgrUnregisterObject", "Smf+fUNblPc", "shim__sceUlobjmgrUnregisterObject"},
	}

	for _, tc := range pack1 {
		shim, ok := LookupShim(tc.name)
		if !ok || shim != tc.shim {
			t.Errorf("LookupShim(%s)=%q ok=%v, want %s", tc.name, shim, ok, tc.shim)
		}
		encoded := tc.nid + "#lib#mod"
		shimByNid, okByNid := LookupShim(encoded)
		if !okByNid || shimByNid != tc.shim {
			t.Errorf("LookupShim(%s)=%q ok=%v, want %s", encoded, shimByNid, okByNid, tc.shim)
		}
	}
}

func TestVideoOutAndEqueueShims(t *testing.T) {
	cases := []struct {
		name string
		nid  string
		shim string
	}{
		{"sceVideoOutOpen", "Up36PTk687E", "shim_sceVideoOutOpen"},
		{"sceVideoOutClose", "uquVH4-Du78", "shim_sceVideoOutClose"},
		{"sceVideoOutSubmitFlip", "U46NwOiJpys", "shim_sceVideoOutSubmitFlip"},
		{"sceVideoOutAddFlipEvent", "HXzjK9yI30k", "shim_sceVideoOutAddFlipEvent"},
		{"sceVideoOutAddVblankEvent", "Xru92wHJRmg", "shim_sceVideoOutAddVblankEvent"},
		{"sceVideoOutDeleteVblankEvent", "oNOQn3knW6s", "shim_sceVideoOutDeleteVblankEvent"},
		{"sceVideoOutWaitVblank", "j6RaAUlaLv0", "shim_sceVideoOutWaitVblank"},
		{"sceVideoOutGetVblankStatus", "1FZBKy8HeNU", "shim_sceVideoOutGetVblankStatus"},
		{"sceVideoOutGetEventCount", "Mt4QHHkxkOc", "shim_sceVideoOutGetEventCount"},
		{"sceVideoOutGetEventId", "U2JJtSqNKZI", "shim_sceVideoOutGetEventId"},
		{"sceKernelWaitEqueue", "fzyMKs9kim0", "shim_sceKernelWaitEqueue"},
		{"sceKernelAddUserEvent", "4R6-OvI2cEA", "shim_sceKernelAddUserEvent"},
		{"sceKernelAddUserEventEdge", "WDszmSbWuDk", "shim_sceKernelAddUserEventEdge"},
		{"sceKernelTriggerUserEvent", "F6e0kwo4cnk", "shim_sceKernelTriggerUserEvent"},
		{"sceKernelGetEventUserData", "vz+pg2zdopI", "shim_sceKernelGetEventUserData"},
		{"sceKernelGetEventData", "kwGyyjohI50", "shim_sceKernelGetEventData"},
	}

	for _, tc := range cases {
		shim, ok := LookupShim(tc.name)
		if !ok || shim != tc.shim {
			t.Errorf("LookupShim(%s)=%q ok=%v, want %s", tc.name, shim, ok, tc.shim)
		}
		encoded := tc.nid + "#lib#mod"
		shimByNid, okByNid := LookupShim(encoded)
		if !okByNid || shimByNid != tc.shim {
			t.Errorf("LookupShim(%s)=%q ok=%v, want %s", encoded, shimByNid, okByNid, tc.shim)
		}
	}
}

// Guest longjmp binds to the shim that resumes a recorded setjmp (by name and by NID). C++
// throws bind to nothing: libc's __cxa_throw runs recompiled, its unwinder's final RET goes
// through _recomp_ret_mismatch.
func TestNonLocalTransfersAreShimmed(t *testing.T) {
	for name, want := range map[string]string{
		"longjmp":    "shim_guest_nonlocal_jump",
		"_longjmp":   "shim_guest_nonlocal_jump",
		"siglongjmp": "shim_guest_nonlocal_jump",
	} {
		for _, sym := range []string{name, elfloader.CalculateNID(name) + "#D#A"} {
			if got, ok := LookupShim(sym); !ok || got != want {
				t.Errorf("LookupShim(%q) = %q, %v; want %q", sym, got, ok, want)
			}
		}
	}
	for _, name := range []string{"__cxa_throw", "__cxa_rethrow", "_Unwind_RaiseException", "_Unwind_Resume"} {
		for _, sym := range []string{name, elfloader.CalculateNID(name) + "#D#A"} {
			if got, ok := LookupShim(sym); ok {
				t.Errorf("LookupShim(%q) = %q; want the recompiled libc export", sym, got)
			}
		}
	}
	path := "/Volumes/ssd/The Last of Us Remastered Repack/CUSA00557/sce_module/libc.prx"
	if _, err := os.Stat(path); err != nil {
		t.Skip("TLOU libc.prx not present")
	}
	loaded, err := elfloader.LoadELF(path)
	if err != nil {
		t.Fatal(err)
	}
	e := newTestAsmEmitter(loaded, nil, nil)
	found := 0
	for _, sym := range loaded.DynSymbols {
		switch elfloader.NIDPrefix(sym.Name) {
		case elfloader.CalculateNID("longjmp"), elfloader.CalculateNID("_longjmp"):
			found++
			if e.shimMap[sym.Address] != "shim_guest_nonlocal_jump" {
				t.Errorf("libc.prx %s at 0x%x: shim %q", sym.Name, sym.Address, e.shimMap[sym.Address])
			}
		case elfloader.CalculateNID("__cxa_throw"):
			found++
			if shim, ok := e.shimMap[sym.Address]; ok {
				t.Errorf("libc.prx __cxa_throw at 0x%x: shim %q", sym.Address, shim)
			}
		}
	}
	if found != 3 {
		t.Errorf("found %d of longjmp, _longjmp, __cxa_throw in libc.prx", found)
	}
}

// The 23 imports Uncharted 4's eboot needs at boot: each plain name and each NID (as the
// loader encodes it in the relocation, "<nid>#<lib>#<module>") binds to its runtime shim.
func TestUncharted4BootPathShims(t *testing.T) {
	cases := []struct {
		plain string
		nid   string
		shim  string
	}{
		{"", "R3TYO7Tdv5o", "shim_Func_4774D83BB4DDBF9A"},
		{"", "ut57TBmRQN0", "shim_Func_BADE7B4C199140DD"},
		{"sceKernelSetFsstParam", "VjBtg5Btl94", "shim_sceKernelSetFsstParam"},
		{"sceKernelBatchMap", "2SKEx6bSq-4", "shim_sceKernelBatchMap"},
		{"sceKernelMtypeprotect", "9bfdLIyuwCY", "shim_sceKernelMtypeprotect"},
		{"sem_timedwait", "w5IHyvahg-o", "shim_sem_timedwait"},
		{"sceHttpsLoadCert", "DK+GoXCNT04", "shim_sceHttpsLoadCert"},
		{"sceCoredumpAttachMemoryRegionAsUserFile", "MEJ7tc7ThwM", "shim_sceCoredumpAttachMemoryRegionAsUserFile"},
		{"sceCoredumpGetStopInfoGpu", "nsyWCTsI3MY", "shim_sceCoredumpGetStopInfoGpu"},
		{"sceRtcSetTime_t", "bDEVVP4bTjQ", "shim_sceRtcSetTime_t"},
		{"sceRtcFormatRFC3339LocalTime", "DwuHIlLGW8I", "shim_sceRtcFormatRFC3339LocalTime"},
		{"sceNetEtherNtostr", "v6M4txecCuo", "shim_sceNetEtherNtostr"},
		{"sceNetCtlGetResult", "0cBgduPRR+M", "shim_sceNetCtlGetResult"},
		{"sceNpProfileDialogClose", "wkwjz0Xdo2A", "shim_sceNpProfileDialogClose"},
		{"sceNpSignalingSetContextOption", "IHRDvZodPYY", "shim_sceNpSignalingSetContextOption"},
		{"sceNpPartyInitialize", "lhYCTQmBkds", "shim_sceNpPartyInitialize"},
		{"sceNpPartyTerminate", "oLYkibiHqRA", "shim_sceNpPartyTerminate"},
		{"sceNpPartyRegisterHandler", "kA88gbv71ao", "shim_sceNpPartyRegisterHandler"},
		{"sceNpPartyRegisterPrivateHandler", "zo4G5WWYpKg", "shim_sceNpPartyRegisterPrivateHandler"},
		{"sceNpPartyUnregisterPrivateHandler", "zQ7gIvt11Pc", "shim_sceNpPartyUnregisterPrivateHandler"},
		{"sceNpPartyCheckCallback", "3e4k2mzLkmc", "shim_sceNpPartyCheckCallback"},
		{"sceNpPartyGetVoiceChatPriority", "-lc6XZnQXvM", "shim_sceNpPartyGetVoiceChatPriority"},
		{"sceNpPartySetVoiceChatPriority", "nazKyHygHhY", "shim_sceNpPartySetVoiceChatPriority"},
	}
	for _, tc := range cases {
		if tc.plain != "" {
			if shim, ok := LookupShim(tc.plain); !ok || shim != tc.shim {
				t.Errorf("LookupShim(%s)=%q, ok=%v, want %s", tc.plain, shim, ok, tc.shim)
			}
		}
		encoded := tc.nid + "#A#B"
		if shim, ok := LookupShim(encoded); !ok || shim != tc.shim {
			t.Errorf("LookupShim(%s)=%q, ok=%v, want %s", encoded, shim, ok, tc.shim)
		}
	}
}

// The libSceAudio3d imports of Uncharted 4 (NIDs from its eboot) and the three extra entry points
// (NIDs from shadPS4's audio3d.cpp) bind to the shims in libSceAudio3d/ps4_audio3d.c.
func TestAudio3dShimsByNID(t *testing.T) {
	cases := []struct{ plain, nid string }{
		{"sceAudio3dAudioOutClose", "pZlOm1aF3aA"},
		{"sceAudio3dAudioOutOpen", "ucEsi62soTo"},
		{"sceAudio3dAudioOutOutputs", "HbxYY27lK6E"},
		{"sceAudio3dGetDefaultOpenParameters", "Im+jOoa5WAI"},
		{"sceAudio3dInitialize", "UmCvjSmuZIw"},
		{"sceAudio3dObjectReserve", "jO2tec4dJ2M"},
		{"sceAudio3dObjectSetAttributes", "4uyHN9q4ZeU"},
		{"sceAudio3dObjectUnreserve", "1HXxo-+1qCw"},
		{"sceAudio3dPortAdvance", "lw0qrdSjZt8"},
		{"sceAudio3dPortClose", "OyVqOeVNtSk"},
		{"sceAudio3dPortGetAttributesSupported", "9ZA23Ia46Po"},
		{"sceAudio3dPortOpen", "XeDDK0xJWQA"},
		{"sceAudio3dPortPush", "VEVhZ9qd4ZY"},
		{"sceAudio3dPortSetAttribute", "Yq9bfUQ0uJg"},
		{"sceAudio3dTerminate", "WW1TS2iz5yc"},
		{"sceAudio3dPortGetQueueLevel", "YaaDbDwKpFM"},
		{"sceAudio3dBedWrite", "9tEwE0GV0qo"},
		{"sceAudio3dBedWrite2", "xH4Q9UILL3o"},
	}
	for _, tc := range cases {
		if nid := elfloader.CalculateNID(tc.plain); nid != tc.nid {
			t.Fatalf("%s NID=%s want %s", tc.plain, nid, tc.nid)
		}
		encoded := tc.nid + "#BA#4"
		if shim, ok := LookupShim(encoded); !ok || shim != "shim_"+tc.plain {
			t.Fatalf("LookupShim(%s)=%q ok=%v want shim_%s", encoded, shim, ok, tc.plain)
		}
	}
}

// The libSceAudiodec imports of Uncharted 4 (NIDs from its eboot) bind to the shims in
// libSceAudiodec/ps4_audiodec.c.
func TestAudiodecShimsByNID(t *testing.T) {
	cases := []struct{ plain, nid string }{
		{"sceAudiodecInitLibrary", "VjhsmxpcezI"},
		{"sceAudiodecTermLibrary", "h5jSB2QIDV0"},
		{"sceAudiodecCreateDecoder", "O3f1sLMWRvs"},
		{"sceAudiodecDecode", "KHXHMDLkILw"},
		{"sceAudiodecDeleteDecoder", "Tp+ZEy69mLk"},
	}
	for _, tc := range cases {
		if nid := elfloader.CalculateNID(tc.plain); nid != tc.nid {
			t.Fatalf("%s NID=%s want %s", tc.plain, nid, tc.nid)
		}
		encoded := tc.nid + "#u#s"
		if shim, ok := LookupShim(encoded); !ok || shim != "shim_"+tc.plain {
			t.Fatalf("LookupShim(%s)=%q ok=%v want shim_%s", encoded, shim, ok, tc.plain)
		}
	}
}

func TestCatherineFullBodyShimsByNID(t *testing.T) {
	cases := []struct{ plain, nid string }{
		// libSceZlib (5)
		{"sceZlibInitialize", "m1YErdIXCp4"},
		{"sceZlibInflate", "TLar1HULv1Q"},
		{"sceZlibWaitForDone", "uB8VlDD4e0s"},
		{"sceZlibGetResult", "2eDcGHC0YaM"},
		{"sceZlibFinalize", "6na+Sa-B83w"},
		// libSceFont (15)
		{"sceFontRenderCharGlyphImage", "3G4zhgKuxE8"},
		{"sceFontGetScalePixel", "CkVmLoCNN-8"},
		{"sceFontSetResolutionDpi", "I1acwR7Qp8E"},
		{"sceFontOpenFontInstance", "JzCH3SCFnAU"},
		{"sceFontOpenFontMemory", "KXUpebrFk1U"},
		{"sceFontOpenFontFile", "RvXyHMUiLhE"},
		{"sceFontSetEffectSlant", "TMtqoFQjjbA"},
		{"sceFontSetupRenderEffectWeight", "XIGorvLusDQ"},
		{"sceFontGetHorizontalLayout", "imxVx8lm+KM"},
		{"sceFontSetupRenderEffectSlant", "lz9y9UFO2UU"},
		{"sceFontSetScalePoint", "sw65+7wXCKE"},
		{"sceFontSetEffectWeight", "v0phZwa4R5o"},
		{"sceFontRenderSurfaceSetScissor", "vRxf4d0ulPs"},
		{"sceFontGetCharGlyphMetrics", "L97d+3OgMlE"},
		{"sceFontGetKerning", "sDuhHGNhHvE"},
		// libSceVideodec2 (9 from Catherine + extra)
		{"sceVideodec2Decode", "852F5+q6+iM"},
		{"sceVideodec2CreateDecoder", "CNNRoRYd8XI"},
		{"sceVideodec2QueryComputeMemoryInfo", "RnDibcGCPKw"},
		{"sceVideodec2ReleaseComputeQueue", "UvtA3FAiF4Y"},
		{"sceVideodec2AllocateComputeQueue", "eD+X2SmxUt4"},
		{"sceVideodec2DeleteDecoder", "jwImxXRGSKA"},
		{"sceVideodec2Flush", "l1hXwscLuCY"},
		{"sceVideodec2QueryDecoderMemoryInfo", "qqMCwlULR+E"},
		{"sceVideodec2Reset", "wJXikG6QFN8"},
		{"sceVideodec2GetPictureInfo", "NtXRa3dRzU0"},
		{"sceVideodec2GetAvcPictureInfo", "kjrLbcyhEiw"},
		{"sceVideodec2GetHevcPictureInfo", "7M+1UFqWOAI"},
		{"sceVideodec2MapDirectMemory", "hIIZXUsMeI8"},
		// Single-function additions (5)
		{"sceErrorDialogClose", "ekXHb1kDBl0"},
		{"sceGameLiveStreamingSetStandbyScreenResource", "MLvYI86FFAo"},
		{"sceInvitationDialogClose", "WWtCL5lzi7Y"},
		{"sceSaveDataClearProgress", "Wz-4JZfeO9g"},
		{"sceScreenShotSetParam", "G7KlmIYFIZc"},
		// libSceNpFriendListDialog (5 + extra)
		{"sceNpFriendListDialogInitialize", "2L-W-ZYn2Qo"},
		{"sceNpFriendListDialogTerminate", "ECEzk+K9L2k"},
		{"sceNpFriendListDialogUpdateStatus", "frwz3eyuA6w"},
		{"sceNpFriendListDialogGetStatus", "8BVP56JIZuA"},
		{"sceNpFriendListDialogGetResultA", "hK0CCljzJmY"},
		{"sceNpFriendListDialogOpenA", "vN9sTP63WT8"},
		{"sceNpFriendListDialogClose", "+Y1acHGomGQ"},
		// libSceNpScore (9)
		{"sceNpScoreRecordGameDataAsync", "1gL5PwYzrrw"},
		{"sceNpScoreRecordScoreAsync", "ANJssPz3mY0"},
		{"sceNpScoreGetRankingByAccountId", "K9tlODTQx3c"},
		{"sceNpScoreGetGameDataByAccountId", "Lmtc9GljeUA"},
		{"sceNpScoreGetRankingByRangeA", "MA9vSt7JImY"},
		{"sceNpScoreGetGameDataByAccountIdAsync", "PP9jx8s0574"},
		{"sceNpScoreGetRankingByAccountIdAsync", "dRszNNyGWkw"},
		{"sceNpScoreGetFriendsRankingA", "gMbOn+-6eXA"},
		{"sceNpScoreGetRankingByRangeAAsync", "y5ja7WI05rs"},
		// libSceNpMatching2 (10)
		{"sceNpMatching2GetRoomDataExternalList", "26vWrPAWJfM"},
		{"sceNpMatching2GetRoomMemberDataInternal", "5lhvOqheFBA"},
		{"sceNpMatching2RegisterLobbyMessageCallback", "DnPUsBAe8oI"},
		{"sceNpMatching2GetUserInfoListA", "GyI2f9yDUXM"},
		{"sceNpMatching2SendRoomMessage", "Iw2h0Jrrb5U"},
		{"sceNpMatching2CreateJoinRoomA", "V6KSpKv9XJE"},
		{"sceNpMatching2JoinRoomA", "gQ6cUriNpgs"},
		{"sceNpMatching2SignalingGetConnectionInfoA", "nNeC3F8-g+4"},
		{"sceNpMatching2AbortContextStart", "pFzhpCMlJXQ"},
		{"sceNpMatching2RegisterRoomMessageCallback", "uBESzz4CQws"},
		// libSceNpTus (2)
		{"sceNpTusSetDataAAsync", "4u58d6g6uwU"},
		{"sceNpTusGetDataAAsync", "xzG8mG9YlKY"},
		// libSceVoiceQoS (11)
		{"sceVoiceQoSGetRemoteEndpointAttribute", "3vmrvQ4rvgs"},
		{"sceVoiceQoSSetLocalEndpointAttribute", "F7wS7FbfumQ"},
		{"sceVoiceQoSDeleteRemoteEndpoint", "H4zqFaDhHW4"},
		{"sceVoiceQoSReadPacket", "PWokFqab5q4"},
		{"sceVoiceQoSWritePacket", "SpxLratrO1Q"},
		{"sceVoiceQoSGetConnectionAttribute", "XmvdN3atbXY"},
		{"sceVoiceQoSSetRemoteEndpointAttribute", "cpC-zyHoMik"},
		{"sceVoiceQoSGetLocalEndpointAttribute", "eZu2RP0Ma3w"},
		{"sceVoiceQoSCreateRemoteEndpoint", "iqQQW2cBmWU"},
		{"sceVoiceQoSDeleteLocalEndpoint", "kE0kdvcHTiY"},
		{"sceVoiceQoSCreateLocalEndpoint", "lvNClhNHzxI"},
	}
	for _, tc := range cases {
		if nid := elfloader.CalculateNID(tc.plain); nid != tc.nid {
			t.Fatalf("%s NID=%s want %s", tc.plain, nid, tc.nid)
		}
		encoded := tc.nid + "#M#N"
		if shim, ok := LookupShim(encoded); !ok || shim != "shim_"+tc.plain {
			t.Fatalf("LookupShim(%s)=%q ok=%v want shim_%s", encoded, shim, ok, tc.plain)
		}
	}
}

func TestWatchDogs2Symbols(t *testing.T) {
	cases := []struct {
		dynsym string
		plain  string
		shim   string
	}{
		// libSceUlt (10)
		{"1+8t9aHLiz8#O#P", "_sceUltMutexOptParamInitialize", "shim__sceUltMutexOptParamInitialize"},
		{"8hEGkR1pfr8#O#P", "sceUltMutexLock", "shim_sceUltMutexLock"},
		{"WIWV1Qd7PFU#O#P", "sceUltWaitingQueueResourcePoolGetWorkAreaSize", "shim_sceUltWaitingQueueResourcePoolGetWorkAreaSize"},
		{"YiHujOG9vXY#O#P", "_sceUltWaitingQueueResourcePoolCreate", "shim__sceUltWaitingQueueResourcePoolCreate"},
		{"d-kSG2fLrvI#O#P", "sceUltFinalize", "shim_sceUltFinalize"},
		{"h0XebKiMBtk#O#P", "sceUltMutexUnlock", "shim_sceUltMutexUnlock"},
		{"hZIg1EWGsHM#O#P", "sceUltInitialize", "shim_sceUltInitialize"},
		{"jW+HnafeS3Y#O#P", "sceUltMutexDestroy", "shim_sceUltMutexDestroy"},
		{"mmt8Sa6tL6c#O#P", "_sceUltMutexCreate", "shim__sceUltMutexCreate"},
		{"or55417wcDk#O#P", "sceUltWaitingQueueResourcePoolDestroy", "shim_sceUltWaitingQueueResourcePoolDestroy"},

		// libSceHttp (7)
		{"0DT5bP6YzBo#Q#R", "sceNpTusDeleteMultiSlotData", "shim_sceNpTusDeleteMultiSlotData"},
		{"Qq8SfuJJJqE#Q#R", "sceHttpParseStatusLine", "shim_sceHttpParseStatusLine"},
		{"T-mGo9f3Pu4#Q#R", "sceHttpSetAutoRedirect", "shim_sceHttpSetAutoRedirect"},
		{"cRVmNrJDbG8#Q#R", "sceNpTusAddAndGetVariable", "shim_sceNpTusAddAndGetVariable"},
		{"tsGVru3hCe8#Q#R", "sceHttpCreateRequest", "shim_sceHttpCreateRequest"},
		{"ukr6FBSrkJw#Q#R", "sceNpTusAddAndGetVariableVUser", "shim_sceNpTusAddAndGetVariableVUser"},
		{"xutwCvsydkk#Q#R", "sceNpTusDeleteMultiSlotDataVUser", "shim_sceNpTusDeleteMultiSlotDataVUser"},

		// libSceNpParty (3)
		{"F1P+-wpxQow#u#u", "sceNpPartyGetMemberInfo", "shim_sceNpPartyGetMemberInfo"},
		{"T2UOKf00ZN0#u#u", "sceNpPartyGetMembers", "shim_sceNpPartyGetMembers"},
		{"U6VdUe-PNAY#u#u", "sceNpPartySendBinaryMessage", "shim_sceNpPartySendBinaryMessage"},

		// libSceNetCtl / libSceNpTrophy (2)
		{"cqGkYAN-gRw#C#D", "sceNpTrophyCaptureScreenshot", "shim_sceNpTrophyCaptureScreenshot"},
		{"wTUwGfspKic#C#D", "sceNpTrophyGetGroupInfo", "shim_sceNpTrophyGetGroupInfo"},

		// libSceSsl (2)
		{"Eo0S65Jy28Q#P#Q", "sceSslGetNotBefore", "shim_sceSslGetNotBefore"},
		{"xHpt6+2pGYk#P#Q", "sceSslGetNotAfter", "shim_sceSslGetNotAfter"},

		// libSceNpToolkit / libSceNpScore (1)
		{"JjOFRVPdQWc#S#T", "sceNpScoreGetGameDataAsync", "shim_sceNpScoreGetGameDataAsync"},
	}

	for _, tc := range cases {
		if shim, ok := LookupShim(tc.plain); !ok || shim != tc.shim {
			t.Errorf("LookupShim(%q) = %q (ok=%v), want %q", tc.plain, shim, ok, tc.shim)
		}
		if shim, ok := LookupShim(tc.dynsym); !ok || shim != tc.shim {
			t.Errorf("LookupShim(%q) = %q (ok=%v), want %q", tc.dynsym, shim, ok, tc.shim)
		}
	}
}
