// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package prompt provides lightweight, dependency-free interactive terminal
// prompts (selection menus, text inputs, integers, floats, and confirmations)
// backed by standard io.Reader / io.Writer streams so interactive CLI flows
// work across all platforms and remain straightforward to unit-test.
package prompt

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"
)

// ErrCancelled is returned when the user cancels an interactive prompt (e.g.
// via EOF / Ctrl-D or declining a confirmation).
var ErrCancelled = errors.New("cancelled by user")

// Option describes one selectable choice in a Select menu.
type Option struct {
	Value       string
	Label       string
	Description string
}

// Prompter reads line-oriented interactive responses from a buffered reader
// and writes prompts to an output writer (typically stderr or stdout).
type Prompter struct {
	r *bufio.Reader
	w io.Writer
}

// New creates a Prompter reading from r and writing prompts to w.
func New(r io.Reader, w io.Writer) *Prompter {
	if r == nil {
		r = os.Stdin
	}
	if w == nil {
		w = os.Stderr
	}
	return &Prompter{
		r: bufio.NewReader(r),
		w: w,
	}
}

// IsTerminal reports whether r is an interactive terminal character device
// (excluding non-TTY character devices such as /dev/null).
func IsTerminal(r io.Reader) bool {
	f, ok := r.(*os.File)
	if !ok || f == nil {
		return false
	}
	info, err := f.Stat()
	if err != nil {
		return false
	}
	if (info.Mode() & os.ModeCharDevice) == 0 {
		return false
	}
	return isTTY(f.Fd())
}

// Header prints a section header for a multi-step interactive wizard.
func (p *Prompter) Header(title string) {
	fmt.Fprintf(p.w, "\n%s\n", title)
	fmt.Fprintf(p.w, "%s\n", strings.Repeat("-", len(title)))
}

// Note prints an informational line during an interactive flow.
func (p *Prompter) Note(format string, args ...any) {
	fmt.Fprintf(p.w, format+"\n", args...)
}

func (p *Prompter) readLine() (string, error) {
	line, err := p.r.ReadString('\n')
	if err != nil {
		if errors.Is(err, io.EOF) && len(line) > 0 {
			return strings.TrimRight(line, "\r\n"), nil
		}
		if errors.Is(err, io.EOF) {
			return "", ErrCancelled
		}
		return "", err
	}
	return strings.TrimRight(line, "\r\n"), nil
}

// Input prompts for a string value. Pressing Enter accepts defaultVal.
// When validate is non-nil, invalid entries re-prompt with the validation error.
func (p *Prompter) Input(label, defaultVal string, validate func(string) error) (string, error) {
	for {
		if defaultVal != "" {
			fmt.Fprintf(p.w, "%s [%s]: ", label, defaultVal)
		} else {
			fmt.Fprintf(p.w, "%s: ", label)
		}
		line, err := p.readLine()
		if err != nil {
			return "", err
		}
		val := strings.TrimSpace(line)
		if val == "" {
			val = defaultVal
		}
		if validate != nil {
			if verr := validate(val); verr != nil {
				fmt.Fprintf(p.w, "  invalid: %v\n", verr)
				continue
			}
		}
		return val, nil
	}
}

// NonEmpty returns a validator requiring a non-empty string.
func NonEmpty(fieldName string) func(string) error {
	return func(s string) error {
		if strings.TrimSpace(s) == "" {
			return fmt.Errorf("%s is required", fieldName)
		}
		return nil
	}
}

// Confirm prompts for a yes/no answer. Pressing Enter selects defaultVal.
func (p *Prompter) Confirm(label string, defaultVal bool) (bool, error) {
	hint := "y/N"
	if defaultVal {
		hint = "Y/n"
	}
	for {
		fmt.Fprintf(p.w, "%s [%s]: ", label, hint)
		line, err := p.readLine()
		if err != nil {
			return false, err
		}
		switch strings.ToLower(strings.TrimSpace(line)) {
		case "":
			return defaultVal, nil
		case "y", "yes", "true", "1":
			return true, nil
		case "n", "no", "false", "0":
			return false, nil
		default:
			fmt.Fprintln(p.w, "  please enter y or n")
		}
	}
}

// Int prompts for an integer value in [minVal, maxVal] (when maxVal >= minVal;
// if maxVal < minVal, only minVal is enforced).
func (p *Prompter) Int(label string, defaultVal, minVal, maxVal int) (int, error) {
	for {
		fmt.Fprintf(p.w, "%s [%d]: ", label, defaultVal)
		line, err := p.readLine()
		if err != nil {
			return 0, err
		}
		trimmed := strings.TrimSpace(line)
		if trimmed == "" {
			return defaultVal, nil
		}
		n, err := strconv.Atoi(trimmed)
		if err != nil {
			fmt.Fprintf(p.w, "  invalid integer: %q\n", trimmed)
			continue
		}
		if n < minVal {
			fmt.Fprintf(p.w, "  must be >= %d\n", minVal)
			continue
		}
		if maxVal >= minVal && n > maxVal {
			fmt.Fprintf(p.w, "  must be <= %d\n", maxVal)
			continue
		}
		return n, nil
	}
}

// Float prompts for a floating-point value in [minVal, maxVal] (when maxVal >= minVal).
func (p *Prompter) Float(label string, defaultVal, minVal, maxVal float64) (float64, error) {
	for {
		fmt.Fprintf(p.w, "%s [%g]: ", label, defaultVal)
		line, err := p.readLine()
		if err != nil {
			return 0, err
		}
		trimmed := strings.TrimSpace(line)
		if trimmed == "" {
			return defaultVal, nil
		}
		v, err := strconv.ParseFloat(trimmed, 64)
		if err != nil {
			fmt.Fprintf(p.w, "  invalid number: %q\n", trimmed)
			continue
		}
		if v < minVal {
			fmt.Fprintf(p.w, "  must be >= %g\n", minVal)
			continue
		}
		if maxVal >= minVal && v > maxVal {
			fmt.Fprintf(p.w, "  must be <= %g\n", maxVal)
			continue
		}
		return v, nil
	}
}

// Select displays a numbered list of options and asks the user to pick one by
// 1-based number, option value, or option label. Pressing Enter picks
// defaultIdx (clamped to 0 when out of range).
func (p *Prompter) Select(label string, options []Option, defaultIdx int) (Option, error) {
	if len(options) == 0 {
		return Option{}, errors.New("no options available to select")
	}
	if defaultIdx < 0 || defaultIdx >= len(options) {
		defaultIdx = 0
	}

	fmt.Fprintf(p.w, "%s:\n", label)
	for i, opt := range options {
		name := opt.Label
		if name == "" {
			name = opt.Value
		}
		defMark := ""
		if i == defaultIdx {
			defMark = " (default)"
		}
		if opt.Description != "" {
			fmt.Fprintf(p.w, "  %2d) %s%s - %s\n", i+1, name, defMark, opt.Description)
		} else {
			fmt.Fprintf(p.w, "  %2d) %s%s\n", i+1, name, defMark)
		}
	}

	for {
		fmt.Fprintf(p.w, "Select [1-%d, default %d]: ", len(options), defaultIdx+1)
		line, err := p.readLine()
		if err != nil {
			return Option{}, err
		}
		trimmed := strings.TrimSpace(line)
		if trimmed == "" {
			return options[defaultIdx], nil
		}
		if n, err := strconv.Atoi(trimmed); err == nil {
			if n >= 1 && n <= len(options) {
				return options[n-1], nil
			}
			fmt.Fprintf(p.w, "  please enter a number between 1 and %d\n", len(options))
			continue
		}
		lower := strings.ToLower(trimmed)
		for _, opt := range options {
			if strings.ToLower(opt.Value) == lower || strings.ToLower(opt.Label) == lower {
				return opt, nil
			}
		}
		fmt.Fprintf(p.w, "  unknown selection %q (enter 1-%d or a listed option)\n", trimmed, len(options))
	}
}
