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
	"regexp"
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
	DSN           string
	Environment   string
	Release       string
	ConfigDir     string
	ConsentGiven  bool
	ConsentLoaded bool
	Debug         bool
	Disabled      bool
	Transport     sentry.Transport
}

var (
	enabled        atomic.Bool
	sdkInitialized atomic.Bool

	sdkMu             sync.Mutex
	pendingClientOpts sentry.ClientOptions
	pendingTags       map[string]string

	consentMu    sync.Mutex
	consentCache = map[string]ConsentState{}

	cmdMu       sync.RWMutex
	lastCommand string

	tokenFlagEqRe    = regexp.MustCompile(`(--token=)(?:"[^"]*"|'[^']*'|[^\s"'&]+)`)
	tokenFlagSpaceRe = regexp.MustCompile(`(--token\s+)(?:"[^"]*"|'[^']*'|[^\s"'&]+)`)
	urlCredsRe       = regexp.MustCompile(`([a-zA-Z][a-zA-Z0-9+.-]*://)([^/\s@]+)@`)
	queryTokenRe     = regexp.MustCompile(`(?i)([?&]token=)[^&\s"']+`)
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

// LoadConsent reads the persisted opt-in state (caching the result per path
// within the process to avoid repeated disk reads). A missing file returns
// ConsentState{Prompted: false, Enabled: false} (strictly opt-in).
func LoadConsent(configDir string) (ConsentState, error) {
	path := ConsentPath(configDir)
	consentMu.Lock()
	if st, ok := consentCache[path]; ok {
		consentMu.Unlock()
		return st, nil
	}
	consentMu.Unlock()

	raw, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			st := ConsentState{}
			consentMu.Lock()
			consentCache[path] = st
			consentMu.Unlock()
			return st, nil
		}
		return ConsentState{}, err
	}
	var st ConsentState
	if err := json.Unmarshal(raw, &st); err != nil {
		return ConsentState{}, err
	}
	consentMu.Lock()
	consentCache[path] = st
	consentMu.Unlock()
	return st, nil
}

// SaveConsent writes the opt-in consent state atomically and updates the
// in-process cache.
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
	if err := os.Rename(tmp, path); err != nil {
		return err
	}
	consentMu.Lock()
	consentCache[path] = state
	consentMu.Unlock()
	return nil
}

// ResetConsentCache clears the in-process consent cache.
func ResetConsentCache() {
	consentMu.Lock()
	clear(consentCache)
	consentMu.Unlock()
}

// EnsureConsentInteractive prompts the user once on first interactive terminal
// startup (defaulting to No / opt-in) and persists their choice. When running
// non-interactively (including when stdout is redirected/piped), under CI, or
// with opt-in/opt-out env vars, it never prompts and leaves telemetry disabled
// unless already opted in.
func EnsureConsentInteractive(configDir string, stdin io.Reader, stdout, stderr io.Writer, allowPrompt bool) ConsentState {
	st, _ := LoadConsent(configDir)
	if st.Prompted {
		return st
	}
	if !allowPrompt || IsDisabledByEnv() || IsEnabledByEnv() || isTruthyEnv("CI") {
		return st
	}
	if !prompt.IsTerminal(stdin) || !isTerminalWriter(stdout) || !isTerminalWriter(stderr) {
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

// readLineUnbuffered reads a single line byte-by-byte without a bufio.Reader so
// any subsequent bytes already buffered on stdin remain available to later prompts.
func readLineUnbuffered(r io.Reader) (string, error) {
	if r == nil {
		return "", io.EOF
	}
	var line []byte
	var buf [1]byte
	for {
		n, err := r.Read(buf[:])
		if n > 0 {
			if buf[0] == '\n' {
				return strings.TrimRight(string(line), "\r"), nil
			}
			line = append(line, buf[0])
		}
		if err != nil {
			if errors.Is(err, io.EOF) && len(line) > 0 {
				return strings.TrimRight(string(line), "\r"), nil
			}
			return "", err
		}
	}
}

// PromptConsent asks the user directly on stderr/stdin and persists the answer.
func PromptConsent(configDir string, stdin io.Reader, stderr io.Writer) ConsentState {
	if stderr == nil {
		stderr = os.Stderr
	}
	if stdin == nil {
		stdin = os.Stdin
	}
	fmt.Fprintln(stderr, "Help improve Mercury Engine:")
	fmt.Fprintln(stderr, "  Share crash/error reports and basic anonymous telemetry (OS, architecture, CLI version)?")
	fmt.Fprintln(stderr, "  No project files or secrets are collected. Change anytime with `mercury telemetry on|off`.")

	ok := false
	for {
		fmt.Fprint(stderr, "Enable error reporting & basic telemetry? [y/N]: ")
		line, err := readLineUnbuffered(stdin)
		if err != nil {
			ok = false
			break
		}
		switch strings.ToLower(strings.TrimSpace(line)) {
		case "", "n", "no", "false", "0":
			ok = false
		case "y", "yes", "true", "1":
			ok = true
		default:
			fmt.Fprintln(stderr, "  please enter y or n")
			continue
		}
		break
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

// IsEnabledByEnv reports whether environment variables explicitly enable
// Sentry reporting (subject to IsDisabledByEnv taking precedence).
func IsEnabledByEnv() bool {
	return isTruthyEnv("MERCURY_ENABLE_SENTRY") || isTruthyEnv("MERCURY_TELEMETRY")
}

// Init configures opt-in Sentry error reporting without eagerly spawning
// background goroutines. The underlying Sentry SDK is initialized lazily on
// the first CaptureError or Recover call so normal CLI invocations incur zero
// Sentry runtime overhead.
func Init(opts Options) (bool, error) {
	sdkMu.Lock()
	enabled.Store(false)
	sdkInitialized.Store(false)
	pendingClientOpts = sentry.ClientOptions{}
	pendingTags = nil
	sdkMu.Unlock()
	setLastCommand("")

	if opts.Disabled || IsDisabledByEnv() {
		return false, nil
	}

	consented := opts.ConsentGiven || IsEnabledByEnv()
	if !consented && !opts.ConsentLoaded {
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
	if dsn != "" {
		if _, err := sentry.NewDsn(dsn); err != nil {
			return false, err
		}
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

	clientOpts := sentry.ClientOptions{
		Dsn:              dsn,
		Release:          release,
		Environment:      env,
		ServerName:       "mercury-cli",
		AttachStacktrace: true,
		EnableTracing:    false,
		Debug:            debug,
		Transport:        opts.Transport,
		// Disable sentry-go's GlobalTags integration so arbitrary SENTRY_TAGS_*
		// environment variables are never attached to Mercury events. Our own
		// static tags are applied via ConfigureScope during lazy init.
		Integrations: filterDefaultIntegrations,
		BeforeSend:   scrubEvent,
	}

	sdkMu.Lock()
	pendingClientOpts = clientOpts
	pendingTags = tags
	enabled.Store(true)
	sdkMu.Unlock()
	return true, nil
}

func filterDefaultIntegrations(integrations []sentry.Integration) []sentry.Integration {
	out := make([]sentry.Integration, 0, len(integrations))
	for _, integ := range integrations {
		if integ != nil && integ.Name() == "GlobalTags" {
			continue
		}
		out = append(out, integ)
	}
	return out
}

func ensureSDKInitialized() bool {
	if !enabled.Load() {
		return false
	}
	if sdkInitialized.Load() {
		return true
	}
	sdkMu.Lock()
	defer sdkMu.Unlock()
	if !enabled.Load() {
		return false
	}
	if sdkInitialized.Load() {
		return true
	}
	if err := sentry.Init(pendingClientOpts); err != nil {
		enabled.Store(false)
		return false
	}
	tags := pendingTags
	sentry.ConfigureScope(func(scope *sentry.Scope) {
		for k, v := range tags {
			scope.SetTag(k, v)
		}
		if cmd := getLastCommand(); cmd != "" {
			scope.SetTag("command", cmd)
		}
	})
	sdkInitialized.Store(true)
	return true
}

// Enabled reports whether Sentry error monitoring is currently armed/active.
func Enabled() bool {
	return enabled.Load()
}

// SDKInitialized reports whether the underlying Sentry SDK has been lazily
// initialized in this process (true only after an error or panic is captured).
func SDKInitialized() bool {
	return sdkInitialized.Load()
}

// SetCommand records the currently executing CLI command path (e.g.
// "mercury editor ping") so errors and panics include it without leaking raw
// CLI arguments or flag values.
func SetCommand(commandPath string) {
	setLastCommand(commandPath)
	if !sdkInitialized.Load() || commandPath == "" {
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
	if !ensureSDKInitialized() {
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
	if !ensureSDKInitialized() {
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
	if !sdkInitialized.Load() {
		return true
	}
	if timeout <= 0 {
		timeout = DefaultFlushTimeout
	}
	return sentry.Flush(timeout)
}

// Shutdown flushes pending events, clears caches, and marks telemetry inactive.
func Shutdown() {
	sdkMu.Lock()
	wasInit := sdkInitialized.Swap(false)
	enabled.Store(false)
	pendingClientOpts = sentry.ClientOptions{}
	pendingTags = nil
	sdkMu.Unlock()
	if wasInit {
		sentry.Flush(DefaultFlushTimeout)
	}
	setLastCommand("")
	ResetConsentCache()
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

func isPathBoundaryAfter(c byte) bool {
	switch c {
	case '/', '\\', ':', '"', '\'', '`', ')', ']', '}', ',', ';', ' ', '\t', '\n', '\r', '?', '#', '&':
		return true
	default:
		return false
	}
}

func replaceHomeVariant(s, variant string, caseInsensitive bool) string {
	if variant == "" {
		return s
	}
	var haystack, needle string
	if caseInsensitive {
		haystack = strings.ToLower(s)
		needle = strings.ToLower(variant)
	} else {
		haystack = s
		needle = variant
	}

	var b strings.Builder
	start := 0
	replaced := false
	for {
		rel := strings.Index(haystack[start:], needle)
		if rel < 0 {
			break
		}
		idx := start + rel
		end := idx + len(variant)
		if end == len(s) || isPathBoundaryAfter(s[end]) {
			if !replaced {
				b.Grow(len(s))
				replaced = true
			}
			b.WriteString(s[start:idx])
			b.WriteByte('~')
			start = end
		} else {
			if replaced {
				b.WriteString(s[start : idx+1])
			}
			start = idx + 1
		}
	}
	if !replaced {
		return s
	}
	b.WriteString(s[start:])
	return b.String()
}

// ScrubHome replaces occurrences of home in s with "~", guarding against root
// paths like HOME="/" or "C:" and enforcing path-boundary checks so "/Users/al"
// never corrupts "/Users/alice".
func ScrubHome(s, home string) string {
	home = strings.TrimRight(strings.TrimSpace(home), "/\\")
	if home == "" || home == "/" {
		return s
	}
	// Reject bare Windows drive roots like "C:".
	if len(home) == 2 && home[1] == ':' {
		return s
	}

	isWinStyle := runtime.GOOS == "windows" || strings.Contains(home, `\`) || (len(home) >= 2 && home[1] == ':')
	variants := []string{home}
	if slash := strings.ReplaceAll(home, `\`, "/"); slash != home {
		variants = append(variants, slash)
	}
	if isWinStyle {
		if back := strings.ReplaceAll(home, "/", `\`); back != home {
			variants = append(variants, back)
		}
	}
	for _, v := range variants {
		s = replaceHomeVariant(s, v, isWinStyle)
	}
	return s
}

func scrubSecrets(s, token string) string {
	if token != "" {
		s = strings.ReplaceAll(s, token, "[REDACTED]")
	}
	s = tokenFlagEqRe.ReplaceAllString(s, "${1}[REDACTED]")
	s = tokenFlagSpaceRe.ReplaceAllString(s, "${1}[REDACTED]")
	s = urlCredsRe.ReplaceAllString(s, "${1}[REDACTED]@")
	s = queryTokenRe.ReplaceAllString(s, "${1}[REDACTED]")
	return s
}

func scrubString(s, token, home string) string {
	if s == "" {
		return ""
	}
	s = scrubSecrets(s, token)
	s = ScrubHome(s, home)
	return s
}

func scrubValue(v any, token, home string) any {
	switch val := v.(type) {
	case string:
		return scrubString(val, token, home)
	case []string:
		out := make([]string, len(val))
		for i, item := range val {
			out[i] = scrubString(item, token, home)
		}
		return out
	case []any:
		out := make([]any, len(val))
		for i, item := range val {
			out[i] = scrubValue(item, token, home)
		}
		return out
	case map[string]string:
		out := make(map[string]string, len(val))
		for k, item := range val {
			out[k] = scrubString(item, token, home)
		}
		return out
	case map[string]any:
		out := make(map[string]any, len(val))
		for k, item := range val {
			out[k] = scrubValue(item, token, home)
		}
		return out
	default:
		return v
	}
}

func scrubStacktrace(st *sentry.Stacktrace, token, home string) {
	if st == nil {
		return
	}
	for j := range st.Frames {
		st.Frames[j].AbsPath = scrubString(st.Frames[j].AbsPath, token, home)
		st.Frames[j].Filename = scrubString(st.Frames[j].Filename, token, home)
		st.Frames[j].ContextLine = scrubString(st.Frames[j].ContextLine, token, home)
		for k := range st.Frames[j].PreContext {
			st.Frames[j].PreContext[k] = scrubString(st.Frames[j].PreContext[k], token, home)
		}
		for k := range st.Frames[j].PostContext {
			st.Frames[j].PostContext[k] = scrubString(st.Frames[j].PostContext[k], token, home)
		}
	}
}

func scrubEvent(event *sentry.Event, _ *sentry.EventHint) *sentry.Event {
	if event == nil {
		return nil
	}
	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()

	event.Message = scrubString(event.Message, token, home)
	for i := range event.Exception {
		event.Exception[i].Value = scrubString(event.Exception[i].Value, token, home)
		scrubStacktrace(event.Exception[i].Stacktrace, token, home)
	}
	for i := range event.Threads {
		scrubStacktrace(event.Threads[i].Stacktrace, token, home)
	}
	for i := range event.Breadcrumbs {
		event.Breadcrumbs[i].Message = scrubString(event.Breadcrumbs[i].Message, token, home)
		if len(event.Breadcrumbs[i].Data) > 0 {
			for k, v := range event.Breadcrumbs[i].Data {
				event.Breadcrumbs[i].Data[k] = scrubValue(v, token, home)
			}
		}
	}
	for k, v := range event.Tags {
		event.Tags[k] = scrubString(v, token, home)
	}
	for ctxKey, ctxMap := range event.Contexts {
		for k, v := range ctxMap {
			event.Contexts[ctxKey][k] = scrubValue(v, token, home)
		}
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
