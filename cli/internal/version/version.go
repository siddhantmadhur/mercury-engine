// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package version holds build-time version metadata injected via -ldflags or
// populated from Go module build info (e.g. `go install`).
package version

import (
	"runtime"
	"runtime/debug"
	"strings"
)

var (
	// Version is set by cmake/Go.cmake (-X .../version.Version=...) or
	// populated automatically from Go module build info on `go install`.
	Version = "dev"
	// Commit is the short git commit hash set at build time.
	Commit = ""
)

func init() {
	info, ok := debug.ReadBuildInfo()
	if !ok {
		return
	}
	if Version == "" || Version == "dev" {
		if v := strings.TrimSpace(info.Main.Version); v != "" && v != "(devel)" {
			Version = strings.TrimPrefix(v, "v")
		}
	}
	if Commit == "" {
		for _, s := range info.Settings {
			if s.Key == "vcs.revision" && s.Value != "" {
				rev := s.Value
				if len(rev) > 8 {
					rev = rev[:8]
				}
				Commit = rev
				break
			}
		}
	}
}

// Info describes the running CLI binary.
type Info struct {
	Version   string `json:"version"`
	Commit    string `json:"commit,omitempty"`
	GoVersion string `json:"go_version"`
	Platform  string `json:"platform"`
}

// Current returns the CLI build version info.
func Current() Info {
	return Info{
		Version:   Version,
		Commit:    Commit,
		GoVersion: runtime.Version(),
		Platform:  runtime.GOOS + "/" + runtime.GOARCH,
	}
}
