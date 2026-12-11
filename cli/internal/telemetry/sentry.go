// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package telemetry configures opt-in Sentry error reporting and basic
// anonymous telemetry for the Mercury CLI. Disabled by default until the user
// consents on first interactive startup or via `mercury telemetry on`.
package telemetry

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"git.smadhur.dev/mercury/cli/internal/version"
	"github.com/getsentry/sentry-go"
)

const (
	// DefaultSentryDSN is the default Sentry project DSN for Mercury CLI error
	// reporting. Override with MERCURY_SENTRY_DSN (or disable via
	// MERCURY_DISABLE_SENTRY=1, DO_NOT_TRACK=1, or `mercury telemetry off`).
	DefaultSentryDSN = "https://5bcac9235b5b84901dcbc495e5018776@o4512579225845760.ingest.us.sentry.io/4512579244064768"

	// DefaultFlushTimeout is the maximum time to wait for buffered Sentry events
	// to flush before the CLI process exits.
	DefaultFlushTimeout = 2 * time.Second

	consentFilename = "telemetry.json"
)

// ConsentState stores the user's opt-in decision for CLI error reporting and
// basic anonymous telemetry.
type ConsentState struct {
	Prompted bool `json:"prompted"`
	Enabled  bool `json:"enabled"`
}

// Options configures Sentry initialization. Zero values fall back to
// persisted user consent, environment variables, and built-in defaults.
type Options struct {
	DSN          string
	Environment  string
	Release      string
	ConfigDir    string
	ConsentGiven bool
	Debug        bool
	Disabled     bool
	Transport    sentry.Transport
}

var (
	enabled atomic.Bool

	cmdMu       sync.RWMutex
	lastCommand string
)

// DefaultConfigDir returns the per-user Mercury config directory
// (~/.config/mercury, $XDG_CONFIG_HOME/mercury, or %APPDATA%\Mercury).
func DefaultConfigDir() string {
	if runtime.GOOS == "windows" {
		if appData := os.Getenv("APPDATA"); appData != "" {
			return filepath.Join(appData, "Mercury")
		}
	} else {
		if xdg := os.Getenv("XDG_CONFIG_HOME"); xdg != "" {
			return filepath.Join(xdg, "mercury")
		}
		if home := os.Getenv("HOME"); home != "" {
			return filepath.Join(home, ".config", "mercury")
		}
	}
	return ".mercury"
}

// ConsentPath returns the path to the persisted CLI telemetry consent file.
func ConsentPath(configDir string) string {
	if strings.TrimSpace(configDir) == "" {
		configDir = DefaultConfigDir()
	}
	return filepath.Join(configDir, consentFilename)
}

// LoadConsent reads the persisted opt-in state. A missing file returns
// ConsentState{Prompted: false, Enabled: false} (strictly opt-in).
func LoadConsent(configDir string) (ConsentState, error) {
	raw, err := os.ReadFile(ConsentPath(configDir))
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return ConsentState{}, nil
		}
		return ConsentState{}, err
	}
	var st ConsentState
	if err := json.Unmarshal(raw, &st); err != nil {
		return ConsentState{}, err
	}
	return st, nil
}

// SaveConsent writes the opt-in consent state atomically.
func SaveConsent(configDir string, state ConsentState) error {
	path := ConsentPath(configDir)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(state, "", "  ")
	if err != nil {
		return err
	}
	raw = append(raw, '\n')
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, raw, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

// EnsureConsentInteractive prompts the user once on first interactive terminal
// startup (defaulting to No / opt-in) and persists their choice. When running
// non-interactively, under CI, or with opt-out env vars, it never prompts and
// leaves telemetry disabled unless already opted in.
func EnsureConsentInteractive(configDir string, stdin io.Reader, stderr io.Writer, allowPrompt bool) ConsentState {
	st, _ := LoadConsent(configDir)
	if st.Prompted {
		return st
	}
	if !allowPrompt || IsDisabledByEnv() || isTruthyEnv("CI") {
		return st
	}
	if !prompt.IsTerminal(stdin) || !isTerminalWriter(stderr) {
		return st
	}
	return PromptConsent(configDir, stdin, stderr)
}

func isTerminalWriter(w io.Writer) bool {
	f, ok := w.(*os.File)
	if !ok || f == nil {
		return false
	}
	info, err := f.Stat()
	if err != nil {
		return false
	}
	return (info.Mode() & os.ModeCharDevice) != 0
}

// PromptConsent asks the user directly on stderr/stdin and persists the answer.
func PromptConsent(configDir string, stdin io.Reader, stderr io.Writer) ConsentState {
	if stderr == nil {
		stderr = os.Stderr
	}
	fmt.Fprintln(stderr, "Help improve Mercury Engine:")
	fmt.Fprintln(stderr, "  Share crash/error reports and basic anonymous telemetry (OS, architecture, CLI version)?")
	fmt.Fprintln(stderr, "  No project files or secrets are collected. Change anytime with `mercury telemetry on|off`.")
	p := prompt.New(stdin, stderr)
	ok, err := p.Confirm("Enable error reporting & basic telemetry?", false)
	if err != nil {
		ok = false
	}
	st := ConsentState{Prompted: true, Enabled: ok}
	_ = SaveConsent(configDir, st)
	return st
}

// IsDisabledByEnv reports whether environment variables explicitly disable
// Sentry reporting.
func IsDisabledByEnv() bool {
	if isTruthyEnv("MERCURY_DISABLE_SENTRY") || isTruthyEnv("DO_NOT_TRACK") {
		return true
	}
	if raw, ok := os.LookupEnv("MERCURY_SENTRY_DSN"); ok && strings.TrimSpace(raw) == "" {
		return true
	}
	return false
}

// Init initializes the Sentry Go SDK when the user has opted in. It returns
// (true, nil) when active, (false, nil) when not opted in or disabled, or
// (false, err) if SDK initialization fails.
func Init(opts Options) (bool, error) {
	enabled.Store(false)
	setLastCommand("")

	if opts.Disabled || IsDisabledByEnv() {
		return false, nil
	}

	consented := opts.ConsentGiven || isTruthyEnv("MERCURY_ENABLE_SENTRY") || isTruthyEnv("MERCURY_TELEMETRY")
	if !consented {
		if st, err := LoadConsent(opts.ConfigDir); err == nil && st.Enabled {
			consented = true
		}
	}
	if !consented {
		return false, nil
	}

	dsn := resolveDSN(opts.DSN)
	if dsn == "" && opts.Transport == nil {
		return false, nil
	}

	info := version.Current()
	release := opts.Release
	if release == "" {
		release = defaultRelease(info)
	}
	env := resolveEnvironment(opts.Environment, info)
	debug := opts.Debug || isTruthyEnv("MERCURY_SENTRY_DEBUG")

	tags := map[string]string{
		"component":   "cli",
		"cli_version": info.Version,
		"platform":    info.Platform,
		"go_version":  info.GoVersion,
	}
	if info.Commit != "" {
		tags["git_commit"] = info.Commit
	}

	err := sentry.Init(sentry.ClientOptions{
		Dsn:              dsn,
		Release:          release,
		Environment:      env,
		ServerName:       "mercury-cli",
		AttachStacktrace: true,
		EnableTracing:    false,
		Debug:            debug,
		Transport:        opts.Transport,
		Tags:             tags,
		BeforeSend:       scrubEvent,
	})
	if err != nil {
		return false, err
	}

	enabled.Store(true)
	return true, nil
}

// Enabled reports whether Sentry error monitoring is currently active.
func Enabled() bool {
	return enabled.Load()
}

// SetCommand records the currently executing CLI command path (e.g.
// "mercury editor ping") on the active Sentry scope so both errors and panics
// include it without leaking raw CLI arguments or flag values.
func SetCommand(commandPath string) {
	setLastCommand(commandPath)
	if !enabled.Load() || commandPath == "" {
		return
	}
	sentry.ConfigureScope(func(scope *sentry.Scope) {
		scope.SetTag("command", commandPath)
	})
}

// CaptureError reports err to Sentry if monitoring is enabled and err is not a
// user-initiated cancellation. Optional tags are attached to the event scope.
func CaptureError(err error, tags map[string]string) *sentry.EventID {
	if !enabled.Load() || err == nil {
		return nil
	}
	if shouldIgnoreError(err) {
		return nil
	}

	var eventID *sentry.EventID
	sentry.WithScope(func(scope *sentry.Scope) {
		if cmd := getLastCommand(); cmd != "" {
			scope.SetTag("command", cmd)
		}
		for k, v := range tags {
			if k != "" && v != "" {
				scope.SetTag(k, v)
			}
		}
		eventID = sentry.CaptureException(err)
	})
	return eventID
}

// Recover captures a recovered panic value to Sentry and flushes buffered
// events immediately before the caller re-panics or exits.
func Recover(r any) *sentry.EventID {
	if !enabled.Load() || r == nil {
		return nil
	}

	var eventID *sentry.EventID
	hub := sentry.CurrentHub().Clone()
	hub.WithScope(func(scope *sentry.Scope) {
		scope.SetTag("mechanism", "panic")
		if cmd := getLastCommand(); cmd != "" {
			scope.SetTag("command", cmd)
		}
		eventID = hub.Recover(r)
	})
	hub.Flush(DefaultFlushTimeout)
	return eventID
}

// Flush waits up to timeout for buffered Sentry events to be delivered.
func Flush(timeout time.Duration) bool {
	if !enabled.Load() {
		return true
	}
	if timeout <= 0 {
		timeout = DefaultFlushTimeout
	}
	return sentry.Flush(timeout)
}

// Shutdown flushes pending events and marks telemetry inactive.
func Shutdown() {
	if enabled.Swap(false) {
		sentry.Flush(DefaultFlushTimeout)
	}
	setLastCommand("")
}

func shouldIgnoreError(err error) bool {
	return errors.Is(err, context.Canceled) || errors.Is(err, prompt.ErrCancelled)
}

func isTruthyEnv(key string) bool {
	val, ok := os.LookupEnv(key)
	if !ok {
		return false
	}
	switch strings.ToLower(strings.TrimSpace(val)) {
	case "1", "true", "yes", "on":
		return true
	default:
		return false
	}
}

func resolveDSN(explicit string) string {
	if strings.TrimSpace(explicit) != "" {
		return strings.TrimSpace(explicit)
	}
	if raw, ok := os.LookupEnv("MERCURY_SENTRY_DSN"); ok {
		return strings.TrimSpace(raw)
	}
	return DefaultSentryDSN
}

func defaultRelease(info version.Info) string {
	v := strings.TrimSpace(info.Version)
	if v == "" {
		v = "dev"
	}
	return "mercury-cli@" + v
}

func resolveEnvironment(explicit string, info version.Info) string {
	if strings.TrimSpace(explicit) != "" {
		return strings.TrimSpace(explicit)
	}
	if raw := strings.TrimSpace(os.Getenv("MERCURY_SENTRY_ENVIRONMENT")); raw != "" {
		return raw
	}
	v := strings.ToLower(strings.TrimSpace(info.Version))
	if v == "" || v == "dev" || strings.Contains(v, "-dev") {
		return "development"
	}
	return "production"
}

func scrubString(s, token, home string) string {
	if token != "" {
		s = strings.ReplaceAll(s, token, "[REDACTED]")
	}
	if home != "" {
		s = strings.ReplaceAll(s, home, "~")
	}
	return s
}

func scrubEvent(event *sentry.Event, _ *sentry.EventHint) *sentry.Event {
	if event == nil {
		return nil
	}
	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()
	home = strings.TrimRight(home, "/\\")
	if token == "" && home == "" {
		return event
	}
	event.Message = scrubString(event.Message, token, home)
	for i := range event.Exception {
		event.Exception[i].Value = scrubString(event.Exception[i].Value, token, home)
	}
	for i := range event.Breadcrumbs {
		event.Breadcrumbs[i].Message = scrubString(event.Breadcrumbs[i].Message, token, home)
	}
	for k, v := range event.Tags {
		event.Tags[k] = scrubString(v, token, home)
	}
	return event
}

func setLastCommand(cmd string) {
	cmdMu.Lock()
	lastCommand = cmd
	cmdMu.Unlock()
}

func getLastCommand() string {
	cmdMu.RLock()
	defer cmdMu.RUnlock()
	return lastCommand
}
