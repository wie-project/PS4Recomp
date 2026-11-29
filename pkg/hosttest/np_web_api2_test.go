// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import "testing"

// TestNpWebApi2 runs testdata/np_web_api2/main.c: libSceNpWebApi2 against shadPS4's
// np_web_api2 over the real libSceHttp2 and NP handler: context, request and push event
// objects with their errors; push events from the NP handler delivered to guest callbacks by
// the sceNpCheckCallback pump; and (online) a request sent to a local WebAPI server with the
// shadNet bearer token.
func TestNpWebApi2(t *testing.T) {
	bin := buildHostCFlags(t, "np_web_api2",
		[]string{kernelInclude, userServiceInclude, shadNetInclude, netCtlInclude, "-lcurl", linkZlib},
		append([]string{
			"../runtime/modules/libSceNpWebApi2/ps4_np_web_api2.c",
			"../runtime/modules/libSceHttp/ps4_http.c",
			"../runtime/modules/libSceHttp/ps4_http_parse.c",
			"../runtime/modules/libSceHttp/ps4_http_transport.c",
			"../runtime/modules/libSceHttp/ps4_http_overrides.c",
			"../runtime/modules/libSceHttp/ps4_http2.c",
			"../runtime/modules/libSceNetCtl/ps4_netctl.c",
			"../runtime/modules/libkernel/ps4_kernel_time.c",
		}, npHandlerSources...)...,
	)
	runHostCases(t, bin, []string{"objects", "push", shadNetOnlineCase})
}
