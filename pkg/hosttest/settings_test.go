// SPDX-License-Identifier: GPL-2.0-or-later

package hosttest

import (
	"os/exec"
	"strings"
	"testing"
)

// TestSettings runs testdata/settings/main.c: the languages of the settings window (macOS locale
// to PS4 language, the trophy packs' languages, the translations) and the settings file.
func TestSettings(t *testing.T) {
	bin := buildHostC(t, "settings",
		"../runtime/core/ps4_language.c",
		"../runtime/core/ps4_settings_file.c",
		"../runtime/modules/libSceSystemService/ps4_settings_text.c")
	for _, c := range []string{"pick", "name", "texts", "trp", "file"} {
		t.Run(c, func(t *testing.T) {
			out, err := exec.Command(bin, c, t.TempDir()).CombinedOutput()
			if err != nil || !strings.Contains(string(out), "PASS "+c) {
				t.Fatalf("%v\n%s", err, out)
			}
		})
	}
}
