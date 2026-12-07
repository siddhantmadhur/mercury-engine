// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package setup

import (
	"bytes"
	"testing"
)

func TestSetupUnsupportedOS(t *testing.T) {
	_, err := Run(Options{
		OS:     "plan9",
		DryRun: true,
	})
	if err == nil || err.Error() != "OS not supported" {
		t.Fatalf("expected OS not supported, got %v", err)
	}
}

func TestSetupDryRunMacOSAndLinux(t *testing.T) {
	root := FindRepoRoot("")
	var buf bytes.Buffer
	rep, err := Run(Options{
		OS:       "darwin",
		Arch:     "arm64",
		DryRun:   true,
		Web:      true,
		RepoRoot: root,
		Stdout:   &buf,
	})
	if err != nil {
		t.Fatalf("macOS dry-run failed: %v", err)
	}
	if !rep.DryRun || len(rep.Steps) == 0 {
		t.Fatalf("expected planned steps in dry-run, got %+v", rep)
	}

	buf.Reset()
	repLinux, err := Run(Options{
		OS:                 "linux",
		Arch:               "amd64",
		DryRun:             true,
		SkipSystemPackages: true,
		RepoRoot:           root,
		Stdout:             &buf,
	})
	if err != nil {
		t.Fatalf("Linux dry-run failed: %v", err)
	}
	if len(repLinux.Steps) == 0 {
		t.Fatalf("expected steps for Linux dry-run, got %+v", repLinux)
	}
}

func TestDoctorRuns(t *testing.T) {
	rep := Doctor("")
	if len(rep.Checks) == 0 {
		t.Fatal("expected doctor checks")
	}
}
