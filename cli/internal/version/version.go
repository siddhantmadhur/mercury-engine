// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package version holds build-time version metadata injected via -ldflags.
package version

import "runtime"

var (
	// Version is set by cmake/Go.cmake (-X .../version.Version=...).
	Version = "dev"
	// Commit is the short git commit hash set at build time.
	Commit = ""
)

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
