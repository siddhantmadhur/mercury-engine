// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package prompt

import (
	"bytes"
	"errors"
	"os"
	"strings"
	"testing"
)

func TestPrompterSelectInputConfirmIntFloat(t *testing.T) {
	input := strings.Join([]string{
		"99",  // invalid select index -> re-prompts
		"2",   // selects second option
		"",    // accepts default input
		"bad", // fails NonEmpty? no, next is Confirm
		"y",   // confirms yes
		"abc", // invalid int -> re-prompts
		"-1",  // below min -> re-prompts
		"512", // valid int
		"2.5", // valid float
	}, "\n") + "\n"

	var out bytes.Buffer
	p := New(strings.NewReader(input), &out)

	opt, err := p.Select("Target", []Option{
		{Value: "macos", Label: "macOS", Description: ".app bundle"},
		{Value: "web", Label: "WebAssembly", Description: "Browser build"},
	}, 0)
	if err != nil || opt.Value != "web" {
		t.Fatalf("Select = %+v, err=%v", opt, err)
	}

	val, err := p.Input("Version", "1.0.0", NonEmpty("version"))
	if err != nil || val != "1.0.0" {
		t.Fatalf("Input = %q, err=%v", val, err)
	}

	ok, err := p.Confirm("Create zip?", false)
	if err != nil || !ok {
		t.Fatalf("Confirm = %v, err=%v", ok, err)
	}

	n, err := p.Int("Pack size", 256, 0, 4096)
	if err != nil || n != 512 {
		t.Fatalf("Int = %d, err=%v", n, err)
	}

	f, err := p.Float("Duration", 3.0, 0.1, 30.0)
	if err != nil || f != 2.5 {
		t.Fatalf("Float = %v, err=%v", f, err)
	}
}

func TestPrompterSelectByValueAndEOF(t *testing.T) {
	var out bytes.Buffer
	p := New(strings.NewReader("fast\n"), &out)
	opt, err := p.Select("Compression", []Option{
		{Value: "balanced", Label: "Balanced"},
		{Value: "fast", Label: "Fast"},
	}, 0)
	if err != nil || opt.Value != "fast" {
		t.Fatalf("Select by value = %+v, err=%v", opt, err)
	}

	pEOF := New(strings.NewReader(""), &out)
	_, err = pEOF.Input("Name", "", nil)
	if !errors.Is(err, ErrCancelled) {
		t.Fatalf("expected ErrCancelled on EOF, got %v", err)
	}
}

func TestIsTerminalRejectsDevNullAndPipes(t *testing.T) {
	devNull, err := os.Open(os.DevNull)
	if err != nil {
		t.Fatal(err)
	}
	defer devNull.Close()
	if IsTerminal(devNull) {
		t.Fatalf("expected IsTerminal(%s) to be false", os.DevNull)
	}

	r, w, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	defer r.Close()
	defer w.Close()
	if IsTerminal(r) {
		t.Fatal("expected IsTerminal(pipe) to be false")
	}
}
