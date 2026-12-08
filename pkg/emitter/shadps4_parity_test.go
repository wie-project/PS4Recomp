// SPDX-License-Identifier: GPL-2.0-or-later

package emitter

import (
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"ps4-recomp/pkg/elfloader"
)

// shadps4Libraries is the shadPS4 reference tree (tools/shadps4) the runtime modules follow.
const shadps4Libraries = "../../tools/shadps4/src/core/libraries"

// auditedShadPS4Libraries are the shadPS4 library directories (or single sources, for a
// directory that holds several libraries) whose runtime modules were compared with shadPS4
// function by function: every function shadPS4 registers has a shim.
var auditedShadPS4Libraries = []string{
	"app_content",
	"audio3d/audio3d.cpp",
	"audio/audioin.cpp",
	"camera",
	"companion",
	"content_export",
	"disc_map",
	"fiber", //nolint:goconst // a shadPS4 directory name, as every entry here
	"game_custom_data_dialog",
	"game_live_streaming",
	"hmd/hmd.cpp",
	"hmd/hmd_distortion.cpp",
	"hmd/hmd_reprojection.cpp",
	"hmd/hmd_setup_dialog.cpp",
	"hmd/vrservicedialog.cpp",
	"ime/error_dialog.cpp",
	"ime/ime.cpp",
	"ime/ime_dialog.cpp",
	"invitation_dialog",
	"jpeg",
	"kernel/coredump",
	"kernel/debug.cpp",
	"kernel/equeue.cpp",
	"kernel/threads/barrier.cpp",
	"kernel/threads/condvar.cpp",
	"kernel/threads/event_flag.cpp",
	"kernel/threads/exception.cpp",
	"kernel/threads/mutex.cpp",
	"kernel/threads/pthread.cpp",
	"kernel/threads/pthread_attr.cpp",
	"kernel/threads/pthread_clean.cpp",
	"kernel/threads/pthread_spec.cpp",
	"kernel/threads/rwlock.cpp",
	"kernel/threads/semaphore.cpp",
	"kernel/time.cpp",
	"keyboard",
	"libpng",
	"mouse",
	// Its LIB_OBJ data exports (in6addr_*) are served by the host data page.
	"net",
	"network/http.cpp",
	"network/http2.cpp",
	"network/netctl.cpp",
	// shadPS4 loads libSceSsl from ssl2.cpp; its ssl.cpp is not registered (libs.cpp).
	"network/ssl2.cpp",
	"move",
	"music",
	"np/np_auth",
	"np/np_commerce",
	"np/np_common.cpp",
	"np/np_manager.cpp",
	"np/np_entitlement_access.cpp",
	"np/np_party.cpp",
	"np/np_partner.cpp",
	"np/np_profile_dialog",
	"np/np_score",
	"np/np_sns_facebook_dialog.cpp",
	"np/np_tus",
	"np/np_utility",
	"np/np_web_api2",
	"playgo",
	"random",
	"razor_cpu",
	"remote_play",
	"rtc",
	"rudp",
	"save_data/dialog",
	"screenshot",
	"share_play",
	"signin_dialog",
	"sysmodule",
	"system/commondialog.cpp",
	"system/msgdialog.cpp",
	"system/userservice.cpp",
	"system_gesture",
	"ulobjmgr",
	// usbd.cpp (libSceUsbd, libusb backend) is not audited yet; usbstorage.cpp is.
	"usbd/usbstorage.cpp",
	"video_recording",
	// videodec.cpp registers libSceVideodec, videodec2.cpp libSceVideodec2, vdecsw.cpp
	// libSceVdecsw, vdeccore.cpp libSceVdecCore.
	"videodec/vdeccore.cpp",
	"videodec/vdecsw.cpp",
	"videodec/videocore_server.cpp",
	"videodec/videodec.cpp",
	"videodec/videodec2.cpp",
	"voice",
	"vr_tracker",
	"web_browser_dialog",
	"zlib",
}

// libExportRe matches a shadPS4 export, lib.Export<&target>("nid") or ExportOrbis. The target
// is a function or a data object.
var libExportRe = regexp.MustCompile(`\.Export(?:Orbis)?<\s*&?\s*([^>]+?)\s*>\(\s*"([^"]+)"`)

// TestAuditedLibrariesCoverShadPS4 reads the export registrations of the audited shadPS4
// libraries and checks that each NID resolves to a runtime shim, or is a data export in the
// host data page (elfloader/hostdata.go).
func TestAuditedLibrariesCoverShadPS4(t *testing.T) {
	if _, err := os.Stat(shadps4Libraries); err != nil {
		t.Skipf("shadPS4 reference tree not present: %v", err)
	}
	for _, lib := range auditedShadPS4Libraries {
		pattern := filepath.Join(shadps4Libraries, lib, "*.cpp")
		if strings.HasSuffix(lib, ".cpp") {
			pattern = filepath.Join(shadps4Libraries, lib)
		}
		files, err := filepath.Glob(pattern)
		if err != nil || len(files) == 0 {
			t.Fatalf("%s: no shadPS4 sources (%v)", lib, err)
		}
		registered := 0
		for _, f := range files {
			src, err := os.ReadFile(f)
			if err != nil {
				t.Fatal(err)
			}
			for _, m := range libExportRe.FindAllSubmatch(src, -1) {
				registered++
				nid := string(m[2])
				if _, ok := LookupShim(nid + "#A#A"); !ok && !elfloader.IsHostDataSymbol(nid+"#A#A") {
					t.Errorf("%s: %s (%s) has no shim", lib, m[1], nid)
				}
			}
		}
		if registered == 0 {
			t.Errorf("%s: no export registrations found", lib)
		}
	}
}

// aerolibStubbedPrefixes are the function prefixes of libraries shadPS4 does not implement:
// its linker binds their imports to the generic stub (core/aerolib/stubs.cpp), so the runtime
// stubs them as well.
var aerolibStubbedPrefixes = []string{"sceBluetoothHid", "sceDeviceService", "sceTextToSpeech"}

var aerolibEntryRe = regexp.MustCompile(`STUB\("([^"]+)",\s*([A-Za-z0-9_]+)\)`)

// TestAerolibStubbedLibrariesHaveShims checks that every aerolib.inl name of those libraries
// resolves to its shim, so that calling it does not abort in shim_unresolved_stub.
func TestAerolibStubbedLibrariesHaveShims(t *testing.T) {
	src, err := os.ReadFile("../../tools/shadps4/src/core/aerolib/aerolib.inl")
	if err != nil {
		t.Skipf("shadPS4 reference tree not present: %v", err)
	}
	entries := aerolibEntryRe.FindAllSubmatch(src, -1)
	for _, prefix := range aerolibStubbedPrefixes {
		found := 0
		for _, m := range entries {
			nid, name := string(m[1]), string(m[2])
			if !strings.HasPrefix(name, prefix) {
				continue
			}
			found++
			if shim, ok := LookupShim(nid + "#A#A"); !ok || shim != "shim_"+name {
				t.Errorf("%s (%s): shim %q, want shim_%s", name, nid, shim, name)
			}
		}
		if found == 0 {
			t.Errorf("%s: no aerolib.inl entries", prefix)
		}
	}
}
