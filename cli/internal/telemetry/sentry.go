// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package telemetry configures Sentry error monitoring for the Mercury CLI.
// Only error and panic reporting is enabled (no performance tracing, profiling,
// or log forwarding).
package telemetry

import (
	"context"
	"errors"
	"os"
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
	// monitoring. Override with MERCURY_SENTRY_DSN (or set it to empty / set
	// MERCURY_DISABLE_SENTRY=1 or DO_NOT_TRACK=1 to opt out).
	DefaultSentryDSN = "https://5bcac9235b5b84901dcbc495e5018776@o4512579225845760.ingest.us.sentry.io/4512579244064768"

	// DefaultFlushTimeout is the maximum time to wait for buffered Sentry events
	// to flush before the CLI process exits.
	DefaultFlushTimeout = 2 * time.Second
)

// Options configures Sentry initialization. Zero values fall back to
// environment variables and built-in defaults.
type Options struct {
	DSN         string
	Environment string
	Release     string
	Debug       bool
	Disabled    bool
	Transport   sentry.Transport
}

var (
	enabled atomic.Bool

	cmdMu       sync.RWMutex
	lastCommand string
)

// Init initializes the Sentry Go SDK for error monitoring. It returns (true, nil)
// when Sentry is active, (false, nil) when disabled by configuration or
// environment opt-out, or (false, err) if SDK initialization fails.
func Init(opts Options) (bool, error) {
	enabled.Store(false)
	setLastCommand("")

	if opts.Disabled || isDisabledByEnv() {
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

func isDisabledByEnv() bool {
	if isTruthyEnv("MERCURY_DISABLE_SENTRY") || isTruthyEnv("DO_NOT_TRACK") {
		return true
	}
	if raw, ok := os.LookupEnv("MERCURY_SENTRY_DSN"); ok && strings.TrimSpace(raw) == "" {
		return true
	}
	return false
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
	if raw := strings.TrimSpace(os.Getenv("SENTRY_DSN")); raw != "" {
		return raw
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
	if raw := strings.TrimSpace(os.Getenv("SENTRY_ENVIRONMENT")); raw != "" {
		return raw
	}
	v := strings.ToLower(strings.TrimSpace(info.Version))
	if v == "" || v == "dev" || strings.Contains(v, "-dev") {
		return "development"
	}
	return "production"
}

func scrubEvent(event *sentry.Event, _ *sentry.EventHint) *sentry.Event {
	if event == nil {
		return nil
	}
	token := os.Getenv("MERCURY_TOKEN")
	if token == "" {
		return event
	}
	event.Message = strings.ReplaceAll(event.Message, token, "[REDACTED]")
	for i := range event.Exception {
		event.Exception[i].Value = strings.ReplaceAll(event.Exception[i].Value, token, "[REDACTED]")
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
