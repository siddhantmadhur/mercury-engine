// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package telemetry configures granular opt-in Sentry telemetry for the Mercury
// CLI across four categories:
//  1. crash_reports      (unhandled errors and panics)
//  2. session_health     (anonymous invocation outcome & platform diagnostics)
//  3. performance_traces (Sentry transactions for CLI command timing)
//  4. product_usage      (anonymous command usage counters via Sentry Metrics)
//
// All categories are disabled by default until the user explicitly opts in and
// agrees to CurrentPrivacyPolicyVersion on first interactive startup or via
// `mercury telemetry on|set`.
package telemetry

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"net"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode"

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"git.smadhur.dev/mercury/cli/internal/version"
	"github.com/getsentry/sentry-go"
	"github.com/getsentry/sentry-go/attribute"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
)

const (
	// CurrentPrivacyPolicyVersion matches PRIVACY.md. Increment whenever
	// PRIVACY.md materially changes what telemetry is collected so users are
	// prompted once to review and re-agree before telemetry resumes.
	CurrentPrivacyPolicyVersion = 5

	// PrivacyPolicyURL is the public link to Mercury's Privacy Policy.
	PrivacyPolicyURL = "https://github.com/siddhantmadhur/mercury-engine/blob/main/PRIVACY.md"

	// DefaultSentryDSN is the default Sentry project DSN for Mercury CLI
	// telemetry. Override with MERCURY_SENTRY_DSN (or disable via
	// MERCURY_DISABLE_SENTRY=1, DO_NOT_TRACK=1, or `mercury telemetry off`).
	DefaultSentryDSN = "https://5bcac9235b5b84901dcbc495e5018776@o4512579225845760.ingest.us.sentry.io/4512579244064768"

	// DefaultFlushTimeout is the maximum time to wait for buffered Sentry events
	// to flush before the CLI process exits.
	DefaultFlushTimeout = 2 * time.Second

	// DefaultTracesSampleRate is the default sample rate for discrete CLI
	// command traces when performance_traces is opted in.
	DefaultTracesSampleRate = 1.0

	consentFilename = "telemetry.json"
)

// Preferences represents the four granular opt-in telemetry categories.
type Preferences struct {
	CrashReports      bool `json:"crash_reports"`
	SessionHealth     bool `json:"session_health"`
	PerformanceTraces bool `json:"performance_traces"`
	ProductUsage      bool `json:"product_usage"`
}

// AnyEnabled reports whether at least one telemetry category is enabled.
func (p Preferences) AnyEnabled() bool {
	return p.CrashReports || p.SessionHealth || p.PerformanceTraces || p.ProductUsage
}

// AllEnabled returns Preferences with all four categories enabled.
func AllEnabled() Preferences {
	return Preferences{
		CrashReports:      true,
		SessionHealth:     true,
		PerformanceTraces: true,
		ProductUsage:      true,
	}
}

// ConsentState stores the user's opt-in telemetry preferences, optional AI
// agent feedback consent (separate from the four telemetry categories), and
// the Privacy Policy version they last reviewed and answered.
type ConsentState struct {
	Prompted          bool   `json:"prompted"`
	Enabled           bool   `json:"enabled"`
	PolicyVersion     int    `json:"policy_version"`
	CrashReports      bool   `json:"crash_reports"`
	SessionHealth     bool   `json:"session_health"`
	PerformanceTraces bool   `json:"performance_traces"`
	ProductUsage      bool   `json:"product_usage"`
	AgentFeedback     bool   `json:"agent_feedback"`
	DID               string `json:"did,omitempty"`
}

// Preferences returns the persisted granular category choices.
func (c ConsentState) Preferences() Preferences {
	return Preferences{
		CrashReports:      c.CrashReports,
		SessionHealth:     c.SessionHealth,
		PerformanceTraces: c.PerformanceTraces,
		ProductUsage:      c.ProductUsage,
	}
}

// NeedsPolicyAgreement reports whether the user must review and confirm the
// current Privacy Policy version before any telemetry may be sent.
func (c ConsentState) NeedsPolicyAgreement() bool {
	return c.PolicyVersion < CurrentPrivacyPolicyVersion
}

// EffectivePreferences returns the runtime preferences enforced for this run:
// all categories are paused (false) until PolicyVersion matches
// CurrentPrivacyPolicyVersion.
func (c ConsentState) EffectivePreferences() Preferences {
	if c.NeedsPolicyAgreement() {
		return Preferences{}
	}
	return c.Preferences()
}

// SetPreferences updates the four category booleans and keeps Enabled in sync.
func (c *ConsentState) SetPreferences(p Preferences) {
	c.CrashReports = p.CrashReports
	c.SessionHealth = p.SessionHealth
	c.PerformanceTraces = p.PerformanceTraces
	c.ProductUsage = p.ProductUsage
	c.Enabled = p.AnyEnabled()
}

// Options configures Sentry initialization. Zero values fall back to
// persisted user consent, environment variables, and built-in defaults.
type Options struct {
	DSN               string
	Environment       string
	Release           string
	ConfigDir         string
	DID               string
	ConsentGiven      bool
	ConsentLoaded     bool
	Preferences       Preferences
	PreferencesLoaded bool
	TracesSampleRate  float64
	Debug             bool
	Disabled          bool
	Transport         sentry.Transport
}

var (
	enabled                  atomic.Bool
	crashReportsEnabled      atomic.Bool
	sessionHealthEnabled     atomic.Bool
	performanceTracesEnabled atomic.Bool
	productUsageEnabled      atomic.Bool
	sdkInitialized           atomic.Bool

	sdkMu             sync.Mutex
	pendingClientOpts sentry.ClientOptions
	pendingTags       map[string]string
	pendingVersion    version.Info
	pendingUserID     string

	consentMu    sync.Mutex
	consentCache = map[string]ConsentState{}

	cmdMu           sync.RWMutex
	lastCommand     string
	projectRootPath string

	tokenFlagEqRe    = regexp.MustCompile(`(--token=)(?:"[^"]*"|'[^']*'|[^\s"'&]+)`)
	tokenFlagSpaceRe = regexp.MustCompile(`(--token\s+)(?:"[^"]*"|'[^']*'|[^\s"'&]+)`)
	bearerTokenRe    = regexp.MustCompile(`(?i)(\bbearer\s+)([A-Za-z0-9._~+/=-]{8,})`)
	urlCredsRe       = regexp.MustCompile(`([a-zA-Z][a-zA-Z0-9+.-]*://)([^/\s@]+)@`)
	queryTokenRe     = regexp.MustCompile(`(?i)([?&]token=)[^&\s"']+`)
	tmpPathRe        = regexp.MustCompile(`(^|[\s"'` + "`" + `(=:,;\[{])(?:/private/tmp|/tmp)(?:/[^\s"'` + "`" + `<>()\[\]{},;:]*)?`)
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
	var rawMap map[string]json.RawMessage
	if err := json.Unmarshal(raw, &rawMap); err == nil {
		_, hasCrash := rawMap["crash_reports"]
		_, hasSession := rawMap["session_health"]
		_, hasTraces := rawMap["performance_traces"]
		_, hasUsage := rawMap["product_usage"]
		if !hasCrash && !hasSession && !hasTraces && !hasUsage {
			// Legacy v1 telemetry.json migration: carry forward crash/session
			// opt-in for review while keeping new categories off and leaving
			// PolicyVersion = 0 so telemetry stays paused until v2 agreement.
			st.CrashReports = st.Enabled
			st.SessionHealth = st.Enabled
			st.PerformanceTraces = false
			st.ProductUsage = false
		}
	}
	consentMu.Lock()
	consentCache[path] = st
	consentMu.Unlock()
	return st, nil
}

// LoadConsentFresh reads the persisted opt-in state directly from disk without
// consulting consentCache. Long-running processes such as `mercury mcp` use
// this so mid-session opt-out takes effect immediately.
func LoadConsentFresh(configDir string) (ConsentState, error) {
	path := ConsentPath(configDir)
	raw, err := os.ReadFile(path)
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
	var rawMap map[string]json.RawMessage
	if err := json.Unmarshal(raw, &rawMap); err == nil {
		_, hasCrash := rawMap["crash_reports"]
		_, hasSession := rawMap["session_health"]
		_, hasTraces := rawMap["performance_traces"]
		_, hasUsage := rawMap["product_usage"]
		if !hasCrash && !hasSession && !hasTraces && !hasUsage {
			st.CrashReports = st.Enabled
			st.SessionHealth = st.Enabled
			st.PerformanceTraces = false
			st.ProductUsage = false
		}
	}
	return st, nil
}

// AgentFeedbackAllowed reports whether AI agents are permitted to submit
// feedback reports to Sentry. It is true only when AgentFeedback is enabled,
// the Privacy Policy version is current, and telemetry is not disabled by
// environment variables (MERCURY_DISABLE_SENTRY, DO_NOT_TRACK, or empty
// MERCURY_SENTRY_DSN). MERCURY_TELEMETRY / MERCURY_ENABLE_SENTRY never enable
// agent feedback. It always reads fresh from disk, bypassing consentCache.
func AgentFeedbackAllowed(configDir string) bool {
	if IsDisabledByEnv() {
		return false
	}
	st, err := LoadConsentFresh(configDir)
	if err != nil {
		return false
	}
	return st.AgentFeedback && !st.NeedsPolicyAgreement()
}

// HashedInstallID computes the domain-separated SHA-256 hex digest of a local
// anonymous installation UUID ("mercury-cli-did-v1:" + did). Returns "" if did
// is empty.
func HashedInstallID(did string) string {
	did = strings.TrimSpace(did)
	if did == "" {
		return ""
	}
	sum := sha256.Sum256([]byte("mercury-cli-did-v1:" + did))
	return hex.EncodeToString(sum[:])
}

func newUUIDv4() string {
	var b [16]byte
	_, _ = rand.Read(b[:])
	b[6] = (b[6] & 0x0f) | 0x40
	b[8] = (b[8] & 0x3f) | 0x80
	return fmt.Sprintf("%08x-%04x-%04x-%04x-%012x",
		b[0:4], b[4:6], b[6:8], b[8:10], b[10:16])
}

// SaveConsent writes the opt-in consent state atomically and updates the
// in-process cache. When at least one telemetry category is enabled, it ensures
// a random local anonymous installation UUID (did) is persisted.
func SaveConsent(configDir string, state ConsentState) error {
	state.Enabled = state.Preferences().AnyEnabled()
	if state.PolicyVersion > 0 {
		state.Prompted = true
	}
	state.DID = strings.TrimSpace(state.DID)
	if state.Enabled {
		if state.DID == "" {
			if prev, err := LoadConsentFresh(configDir); err == nil && strings.TrimSpace(prev.DID) != "" {
				state.DID = strings.TrimSpace(prev.DID)
			}
		}
		if state.DID == "" {
			state.DID = newUUIDv4()
		}
	}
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

// EnsureConsentInteractive prompts the user once per Privacy Policy version on
// interactive terminal startup (defaulting to Yes when prompted) and persists their
// choice. When running non-interactively (including when stdout is
// redirected/piped), under CI, or with opt-in/opt-out env vars, it never
// prompts and leaves telemetry disabled unless already agreed for the current
// policy version.
func EnsureConsentInteractive(configDir string, stdin io.Reader, stdout, stderr io.Writer, allowPrompt bool) ConsentState {
	st, _ := LoadConsent(configDir)
	if !st.NeedsPolicyAgreement() {
		if st.Preferences().AnyEnabled() && strings.TrimSpace(st.DID) == "" {
			st.DID = newUUIDv4()
			_ = SaveConsent(configDir, st)
		}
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
	return prompt.IsTerminal(f)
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

func promptYesNo(stdin io.Reader, stderr io.Writer, label string, defaultYes bool) bool {
	return promptYesNoWithEOF(stdin, stderr, label, defaultYes, false)
}

func promptYesNoWithEOF(stdin io.Reader, stderr io.Writer, label string, defaultYes, eofValue bool) bool {
	suffix := "[y/N]: "
	if defaultYes {
		suffix = "[Y/n]: "
	}
	for {
		fmt.Fprintf(stderr, "  %s %s", label, suffix)
		line, err := readLineUnbuffered(stdin)
		if err != nil {
			return eofValue
		}
		switch strings.ToLower(strings.TrimSpace(line)) {
		case "":
			return defaultYes
		case "n", "no", "false", "0":
			return false
		case "y", "yes", "true", "1":
			return true
		default:
			fmt.Fprintln(stderr, "  please enter y or n")
		}
	}
}

// PromptConsent asks the user directly on stderr/stdin for their Privacy Policy
// agreement and granular telemetry preferences, then persists the answer with
// PolicyVersion = CurrentPrivacyPolicyVersion.
func PromptConsent(configDir string, stdin io.Reader, stderr io.Writer) ConsentState {
	if stderr == nil {
		stderr = os.Stderr
	}
	if stdin == nil {
		stdin = os.Stdin
	}
	prev, _ := LoadConsent(configDir)
	isUpdate := prev.Prompted || prev.PolicyVersion > 0

	if isUpdate {
		fmt.Fprintf(stderr, "Mercury Engine Privacy Policy updated (v%d):\n", CurrentPrivacyPolicyVersion)
		fmt.Fprintln(stderr, "  Telemetry is paused until you review and confirm your preferences.")
	} else {
		fmt.Fprintf(stderr, "Help improve Mercury Engine (Privacy Policy v%d):\n", CurrentPrivacyPolicyVersion)
	}
	fmt.Fprintln(stderr, "  Optional Sentry telemetry categories (all strictly opt-in):")
	fmt.Fprintln(stderr, "    1. Crash & error reports   - unhandled CLI errors, panics & warn/error logs")
	fmt.Fprintln(stderr, "    2. Session & release health - anonymous invocation outcome & platform")
	fmt.Fprintln(stderr, "    3. Performance traces      - command & MCP tool timing spans")
	fmt.Fprintln(stderr, "    4. Product usage analytics - anonymous CLI subcommand & tool counts")
	fmt.Fprintf(stderr, "  No project files, args, or secrets are collected. Policy: %s\n", PrivacyPolicyURL)
	fmt.Fprintln(stderr, "  Change anytime with `mercury telemetry on|off|set <category> <on|off>`.")

	var prefs Preferences
	promptEOF := false
	for {
		fmt.Fprint(stderr, "Enable telemetry? [Y=all / c=customize / n=none]: ")
		line, err := readLineUnbuffered(stdin)
		if err != nil {
			prefs = Preferences{}
			promptEOF = true
			break
		}
		switch strings.ToLower(strings.TrimSpace(line)) {
		case "", "y", "yes", "true", "1":
			prefs = AllEnabled()
		case "n", "no", "false", "0":
			prefs = Preferences{}
		case "c", "custom", "customize":
			prefs = Preferences{
				CrashReports:      promptYesNo(stdin, stderr, "Crash & error reports?", !isUpdate || prev.CrashReports),
				SessionHealth:     promptYesNo(stdin, stderr, "Session & release health?", !isUpdate || prev.SessionHealth),
				PerformanceTraces: promptYesNo(stdin, stderr, "Performance traces?", !isUpdate || prev.PerformanceTraces),
				ProductUsage:      promptYesNo(stdin, stderr, "Product usage analytics?", !isUpdate || prev.ProductUsage),
			}
		default:
			fmt.Fprintln(stderr, "  please enter y, c, or n")
			continue
		}
		break
	}
	agentFeedback := prev.AgentFeedback
	if !promptEOF {
		agentFeedback = promptYesNoWithEOF(stdin, stderr, "Let AI agents send feedback about Mercury?", prev.AgentFeedback, prev.AgentFeedback)
	}
	st := ConsentState{
		Prompted:      true,
		PolicyVersion: CurrentPrivacyPolicyVersion,
		AgentFeedback: agentFeedback,
	}
	st.SetPreferences(prefs)
	if st.Enabled {
		st.DID = strings.TrimSpace(prev.DID)
	}
	_ = SaveConsent(configDir, st)
	if saved, err := LoadConsent(configDir); err == nil && saved.DID != "" {
		st.DID = saved.DID
	}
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

// Init configures opt-in Sentry telemetry without eagerly spawning background
// goroutines. The underlying Sentry SDK is initialized lazily on the first
// enabled CaptureError, Recover, StartCommandTransaction, RecordCommandUsage,
// or RecordSessionOutcome call so disabled/zero-telemetry runs incur zero
// Sentry runtime overhead.
func Init(opts Options) (bool, error) {
	sdkMu.Lock()
	enabled.Store(false)
	crashReportsEnabled.Store(false)
	sessionHealthEnabled.Store(false)
	performanceTracesEnabled.Store(false)
	productUsageEnabled.Store(false)
	sdkInitialized.Store(false)
	pendingClientOpts = sentry.ClientOptions{}
	pendingTags = nil
	pendingVersion = version.Info{}
	pendingUserID = ""
	sdkMu.Unlock()
	setLastCommand("")

	if opts.Disabled || IsDisabledByEnv() {
		return false, nil
	}

	var (
		prefs Preferences
		did   = strings.TrimSpace(opts.DID)
	)
	switch {
	case IsEnabledByEnv():
		prefs = AllEnabled()
		if did == "" && strings.TrimSpace(opts.ConfigDir) != "" {
			if st, err := LoadConsent(opts.ConfigDir); err == nil {
				did = strings.TrimSpace(st.DID)
			}
		}
	case opts.PreferencesLoaded:
		prefs = opts.Preferences
	case opts.Preferences.AnyEnabled():
		prefs = opts.Preferences
	case opts.ConsentGiven:
		prefs = Preferences{
			CrashReports:  true,
			SessionHealth: true,
		}
	case !opts.ConsentLoaded:
		if st, err := LoadConsent(opts.ConfigDir); err == nil {
			prefs = st.EffectivePreferences()
			if prefs.AnyEnabled() {
				if strings.TrimSpace(st.DID) == "" {
					st.DID = newUUIDv4()
					_ = SaveConsent(opts.ConfigDir, st)
				}
				if did == "" {
					did = strings.TrimSpace(st.DID)
				}
			}
		}
	}
	if !prefs.AnyEnabled() {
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
	tracesRate := 0.0
	if prefs.PerformanceTraces {
		tracesRate = resolveTracesSampleRate(opts.TracesSampleRate)
	}

	normPlatform := NormalizedPlatform()
	normOS := NormalizedOSName()
	normArch := NormalizedArch()
	tags := map[string]string{
		"component":   "cli",
		"cli_version": info.Version,
		"platform":    normPlatform,
		"os.name":     normOS,
		"device.arch": normArch,
		"go_version":  info.GoVersion,
	}
	if info.Commit != "" {
		tags["git_commit"] = info.Commit
	}
	userID := HashedInstallID(did)

	clientOpts := sentry.ClientOptions{
		Dsn:              dsn,
		Release:          release,
		Environment:      env,
		ServerName:       "mercury-cli",
		AttachStacktrace: true,
		EnableTracing:    prefs.PerformanceTraces,
		TracesSampleRate: tracesRate,
		Debug:            debug,
		Transport:        opts.Transport,
		// Disable sentry-go's GlobalTags integration so arbitrary SENTRY_TAGS_*
		// environment variables are never attached to Mercury events. Our own
		// static tags are applied via ConfigureScope during lazy init.
		Integrations: filterDefaultIntegrations,
		BeforeSend: func(event *sentry.Event, hint *sentry.EventHint) *sentry.Event {
			if IsDisabledByEnv() || !crashReportsEnabled.Load() {
				return nil
			}
			return scrubEvent(event, hint)
		},
		BeforeSendTransaction: func(event *sentry.Event, hint *sentry.EventHint) *sentry.Event {
			if IsDisabledByEnv() || !performanceTracesEnabled.Load() {
				return nil
			}
			return scrubTransaction(event, hint)
		},
		BeforeSendLog: func(log *sentry.Log) *sentry.Log {
			if log == nil || IsDisabledByEnv() || !crashReportsEnabled.Load() {
				return nil
			}
			switch log.Level {
			case sentry.LogLevelWarn, sentry.LogLevelError, sentry.LogLevelFatal:
			default:
				return nil
			}
			return scrubLog(log)
		},
		BeforeSendMetric: func(metric *sentry.Metric) *sentry.Metric {
			if metric == nil || IsDisabledByEnv() {
				return nil
			}
			switch metric.Name {
			case "mercury.cli.session":
				if !sessionHealthEnabled.Load() {
					return nil
				}
			case "mercury.cli.tool_error":
				if !crashReportsEnabled.Load() && !productUsageEnabled.Load() {
					return nil
				}
			default:
				if !productUsageEnabled.Load() {
					return nil
				}
			}
			return scrubMetric(metric)
		},
	}

	sdkMu.Lock()
	pendingClientOpts = clientOpts
	pendingTags = tags
	pendingVersion = info
	pendingUserID = userID
	crashReportsEnabled.Store(prefs.CrashReports)
	sessionHealthEnabled.Store(prefs.SessionHealth)
	performanceTracesEnabled.Store(prefs.PerformanceTraces)
	productUsageEnabled.Store(prefs.ProductUsage)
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
	userID := pendingUserID
	sentry.ConfigureScope(func(scope *sentry.Scope) {
		for k, v := range tags {
			scope.SetTag(k, v)
		}
		if cmd := getLastCommand(); cmd != "" {
			scope.SetTag("command", cmd)
		}
		if userID != "" {
			scope.SetUser(sentry.User{ID: userID})
		} else {
			scope.SetUser(sentry.User{})
		}
	})
	sdkInitialized.Store(true)
	return true
}

// Enabled reports whether any Sentry telemetry category is currently armed.
func Enabled() bool {
	return enabled.Load()
}

// ActivePreferences returns the currently armed telemetry categories.
func ActivePreferences() Preferences {
	return Preferences{
		CrashReports:      crashReportsEnabled.Load(),
		SessionHealth:     sessionHealthEnabled.Load(),
		PerformanceTraces: performanceTracesEnabled.Load(),
		ProductUsage:      productUsageEnabled.Load(),
	}
}

// SDKInitialized reports whether the underlying Sentry SDK has been lazily
// initialized in this process.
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

// NormalizedPlatform returns the canonical "<goos>/<goarch>" platform string.
func NormalizedPlatform() string {
	return runtime.GOOS + "/" + runtime.GOARCH
}

// NormalizedOSName returns the canonical OS name (runtime.GOOS).
func NormalizedOSName() string {
	return runtime.GOOS
}

// NormalizedArch returns the canonical CPU architecture (runtime.GOARCH).
func NormalizedArch() string {
	return runtime.GOARCH
}

func platformMetricAttributes() []attribute.Builder {
	return []attribute.Builder{
		attribute.String("platform", NormalizedPlatform()),
		attribute.String("os.name", NormalizedOSName()),
		attribute.String("device.arch", NormalizedArch()),
	}
}

func attachPlatformToSpan(sp *sentry.Span) {
	if sp == nil {
		return
	}
	p := NormalizedPlatform()
	osName := NormalizedOSName()
	arch := NormalizedArch()
	sp.SetTag("platform", p)
	sp.SetTag("os.name", osName)
	sp.SetTag("device.arch", arch)
	sp.SetData("platform", p)
	sp.SetData("os.name", osName)
	sp.SetData("device.arch", arch)
}

// DetectCaller classifies the CLI caller environment coarsely as "ci",
// "human_tty", or "non_tty".
func DetectCaller(stdin io.Reader, stdout io.Writer) string {
	if isCIEnv() {
		return "ci"
	}
	if prompt.IsTerminal(stdin) && isTerminalWriter(stdout) {
		return "human_tty"
	}
	return "non_tty"
}

func isCIEnv() bool {
	if isTruthyEnv("CI") {
		return true
	}
	for _, key := range []string{
		"GITHUB_ACTIONS",
		"GITLAB_CI",
		"BUILDKITE",
		"CIRCLECI",
		"JENKINS_URL",
		"TF_BUILD",
	} {
		if strings.TrimSpace(os.Getenv(key)) != "" {
			return true
		}
	}
	return false
}

// NormalizeMCPClient collapses an MCP clientInfo.name value into a bounded
// low-cardinality label for metrics and span tags.
func NormalizeMCPClient(raw string) string {
	s := strings.ToLower(strings.TrimSpace(raw))
	switch {
	case s == "" || s == "mcp":
		return "mcp"
	case strings.Contains(s, "claude-code") || strings.Contains(s, "claude_code") || strings.Contains(s, "claudecode"):
		return "claude-code"
	case strings.Contains(s, "claude"):
		return "claude-desktop"
	case strings.Contains(s, "cursor"):
		return "cursor"
	case strings.Contains(s, "codex"):
		return "codex"
	case strings.Contains(s, "vscode") || strings.Contains(s, "visual studio code") || strings.Contains(s, "copilot"):
		return "vscode"
	case strings.Contains(s, "gemini") || strings.Contains(s, "antigravity"):
		return "gemini"
	case strings.Contains(s, "windsurf"):
		return "windsurf"
	case strings.Contains(s, "zed"):
		return "zed"
	default:
		return "other"
	}
}

// TraceHeaders returns Sentry distributed-tracing headers ("sentry-trace" and
// "baggage") for the active span in ctx, or nil if tracing is inactive or ctx
// carries no span.
func TraceHeaders(ctx context.Context) map[string]string {
	if !enabled.Load() || !performanceTracesEnabled.Load() || IsDisabledByEnv() || ctx == nil {
		return nil
	}
	span := sentry.SpanFromContext(ctx)
	if span == nil {
		return nil
	}
	headers := make(map[string]string, 2)
	if st := strings.TrimSpace(span.ToSentryTrace()); st != "" {
		headers["sentry-trace"] = st
	}
	if bg := strings.TrimSpace(span.ToBaggage()); bg != "" {
		headers["baggage"] = bg
	}
	if len(headers) == 0 {
		return nil
	}
	return headers
}

// StartCommandTransaction begins a Sentry performance transaction for a CLI
// subcommand when performance_traces is enabled. The long-lived `mercury mcp`
// stdio server is skipped here because mcpserver emits per-tool transactions.
// The returned finish function sets the span status and finishes the
// transaction; when tracing is disabled, it is a zero-cost no-op.
func StartCommandTransaction(ctx context.Context, commandPath string) (context.Context, func(err error)) {
	noop := func(error) {}
	if !enabled.Load() || !performanceTracesEnabled.Load() || commandPath == "" || commandPath == "mercury mcp" {
		return ctx, noop
	}
	if !ensureSDKInitialized() {
		return ctx, noop
	}
	if ctx == nil {
		ctx = context.Background()
	}
	tx := sentry.StartTransaction(ctx, commandPath, sentry.WithOpName("cli.command"))
	tx.SetTag("command", commandPath)
	attachPlatformToSpan(tx)
	return tx.Context(), func(err error) {
		switch {
		case err == nil:
			tx.Status = sentry.SpanStatusOK
		case shouldIgnoreError(err):
			tx.Status = sentry.SpanStatusCanceled
		default:
			tx.Status = sentry.SpanStatusInternalError
		}
		tx.Finish()
	}
}

// StartMCPToolTransaction begins a per-tool Sentry performance transaction
// (op: "mcp.tool") for an MCP tool call when performance_traces is enabled.
func StartMCPToolTransaction(ctx context.Context, tool, client, mode string) (context.Context, func(ok bool, errorCategory string)) {
	noop := func(bool, string) {}
	if !enabled.Load() || !performanceTracesEnabled.Load() || tool == "" {
		return ctx, noop
	}
	if !ensureSDKInitialized() {
		return ctx, noop
	}
	if ctx == nil {
		ctx = context.Background()
	}
	normClient := NormalizeMCPClient(client)
	if mode != "search" {
		mode = "full"
	}
	tx := sentry.StartTransaction(ctx, "mcp."+tool, sentry.WithOpName("mcp.tool"))
	tx.SetTag("tool", tool)
	tx.SetTag("client", normClient)
	tx.SetTag("mode", mode)
	tx.SetData("tool", tool)
	tx.SetData("client", normClient)
	tx.SetData("mode", mode)
	attachPlatformToSpan(tx)
	return tx.Context(), func(ok bool, errorCategory string) {
		if ok {
			tx.Status = sentry.SpanStatusOK
			tx.SetTag("ok", "true")
			tx.SetTag("error_category", "none")
		} else {
			tx.SetTag("ok", "false")
			if errorCategory == "" {
				errorCategory = "internal"
			}
			tx.SetTag("error_category", errorCategory)
			if errorCategory == "cancelled" {
				tx.Status = sentry.SpanStatusCanceled
			} else {
				tx.Status = sentry.SpanStatusInternalError
			}
		}
		tx.Finish()
	}
}

// RecordMCPToolCall records the mercury.mcp.tool counter with low-cardinality
// attributes correlated to ctx when product_usage is enabled.
func RecordMCPToolCall(ctx context.Context, tool string, ok bool, errorCategory, client, mode string) {
	if !enabled.Load() || !productUsageEnabled.Load() || tool == "" {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if ok {
		errorCategory = "none"
	} else if errorCategory == "" {
		errorCategory = "internal"
	}
	if mode != "search" {
		mode = "full"
	}
	attrs := append([]attribute.Builder{
		attribute.String("tool", tool),
		attribute.Bool("ok", ok),
		attribute.String("error_category", errorCategory),
		attribute.String("client", NormalizeMCPClient(client)),
		attribute.String("mode", mode),
	}, platformMetricAttributes()...)
	meter := sentry.NewMeter(ctx)
	meter.Count("mercury.mcp.tool", 1, sentry.WithAttributes(attrs...))
}

// RecordCommandUsage records an anonymous CLI subcommand usage counter via
// Sentry Metrics when product_usage is enabled.
func RecordCommandUsage(ctx context.Context, commandPath string, jsonMode, interactive bool) {
	if !enabled.Load() || !productUsageEnabled.Load() || commandPath == "" {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	outputMode := "text"
	if jsonMode {
		outputMode = "json"
	}
	attrs := append([]attribute.Builder{
		attribute.String("command", commandPath),
		attribute.String("output_mode", outputMode),
		attribute.Bool("interactive", interactive),
		attribute.String("caller", DetectCaller(os.Stdin, os.Stdout)),
	}, platformMetricAttributes()...)
	meter := sentry.NewMeter(ctx)
	meter.Count("mercury.cli.command.used", 1, sentry.WithAttributes(attrs...))
}

// RecordSessionOutcome records an anonymous CLI invocation health counter via
// Sentry Metrics when session_health is enabled.
func RecordSessionOutcome(ctx context.Context, outcome string) {
	if !enabled.Load() || !sessionHealthEnabled.Load() || outcome == "" {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	sdkMu.Lock()
	info := pendingVersion
	sdkMu.Unlock()
	if info.Version == "" {
		info = version.Current()
	}
	attrs := append([]attribute.Builder{
		attribute.String("outcome", outcome),
		attribute.String("cli_version", info.Version),
		attribute.String("go_version", info.GoVersion),
	}, platformMetricAttributes()...)
	meter := sentry.NewMeter(ctx)
	meter.Count("mercury.cli.session", 1, sentry.WithAttributes(attrs...))
}

// RecordToolError records an expected agent/user CLI tool error counter
// (mercury.cli.tool_error) rather than reporting it as an unhandled crash.
func RecordToolError(ctx context.Context, commandPath, errorCategory string) {
	if !enabled.Load() || (!crashReportsEnabled.Load() && !productUsageEnabled.Load()) {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if commandPath == "" {
		commandPath = getLastCommand()
	}
	if commandPath == "" {
		commandPath = "unknown"
	}
	if errorCategory == "" {
		errorCategory = "tool_error"
	}
	attrs := append([]attribute.Builder{
		attribute.String("command", commandPath),
		attribute.String("error_category", errorCategory),
	}, platformMetricAttributes()...)
	meter := sentry.NewMeter(ctx)
	meter.Count("mercury.cli.tool_error", 1, sentry.WithAttributes(attrs...))
}

// RecordTestRun records an anonymous mercury.cli.test.run outcome counter when
// product_usage is enabled.
func RecordTestRun(ctx context.Context, outcome string, nativeCpp bool) {
	if !enabled.Load() || !productUsageEnabled.Load() || outcome == "" {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	attrs := append([]attribute.Builder{
		attribute.String("outcome", outcome),
		attribute.Bool("native_cpp", nativeCpp),
	}, platformMetricAttributes()...)
	meter := sentry.NewMeter(ctx)
	meter.Count("mercury.cli.test.run", 1, sentry.WithAttributes(attrs...))
}

// RecordBenchRun records an anonymous mercury.cli.bench.run outcome counter
// when product_usage is enabled.
func RecordBenchRun(ctx context.Context, outcome string, nativeCpp bool) {
	if !enabled.Load() || !productUsageEnabled.Load() || outcome == "" {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	attrs := append([]attribute.Builder{
		attribute.String("outcome", outcome),
		attribute.Bool("native_cpp", nativeCpp),
	}, platformMetricAttributes()...)
	meter := sentry.NewMeter(ctx)
	meter.Count("mercury.cli.bench.run", 1, sentry.WithAttributes(attrs...))
}

// LogWarn emits a scrubbed structured warning log to Sentry correlated to ctx.
// Strictly gated on Crash & error reports consent and env opt-outs.
func LogWarn(ctx context.Context, component, message string, attrs map[string]string) {
	emitStructuredLog(ctx, sentry.LogLevelWarn, component, message, attrs)
}

// LogError emits a scrubbed structured error log to Sentry correlated to ctx.
// Strictly gated on Crash & error reports consent and env opt-outs.
func LogError(ctx context.Context, component, message string, attrs map[string]string) {
	emitStructuredLog(ctx, sentry.LogLevelError, component, message, attrs)
}

func emitStructuredLog(ctx context.Context, level sentry.LogLevel, component, message string, attrs map[string]string) {
	if !enabled.Load() || !crashReportsEnabled.Load() || IsDisabledByEnv() {
		return
	}
	if strings.TrimSpace(message) == "" {
		return
	}
	if !ensureSDKInitialized() {
		return
	}
	if ctx == nil {
		ctx = context.Background()
	}
	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()
	scrubbedMsg := scrubString(message, token, home)

	logger := sentry.NewLogger(ctx)
	var entry sentry.LogEntry
	if level == sentry.LogLevelWarn {
		entry = logger.Warn().WithCtx(ctx)
	} else {
		entry = logger.Error().WithCtx(ctx)
	}
	if component != "" {
		entry = entry.String("component", scrubString(component, token, home))
	}
	if cmd := getLastCommand(); cmd != "" {
		entry = entry.String("command", scrubString(cmd, token, home))
	}
	entry = entry.
		String("platform", NormalizedPlatform()).
		String("os.name", NormalizedOSName()).
		String("device.arch", NormalizedArch())
	for k, v := range attrs {
		if k != "" && v != "" {
			entry = entry.String(k, scrubString(v, token, home))
		}
	}
	entry.Emit(scrubbedMsg)
}

// CaptureError reports err to Sentry if crash_reports is enabled and err is not
// a user-initiated cancellation. Expected agent/user ToolErrors are recorded as
// mercury.cli.tool_error metrics instead of crash exceptions.
func CaptureError(err error, tags map[string]string) *sentry.EventID {
	return CaptureErrorContext(context.Background(), err, tags)
}

// CaptureErrorContext is like CaptureError but correlates the event (or
// expected tool_error metric) to the active transaction/span in ctx.
func CaptureErrorContext(ctx context.Context, err error, tags map[string]string) *sentry.EventID {
	if !enabled.Load() || err == nil || IsDisabledByEnv() {
		return nil
	}
	if shouldIgnoreError(err) {
		return nil
	}

	cmd := ""
	errorKind := ""
	if tags != nil {
		cmd = strings.TrimSpace(tags["command"])
		errorKind = strings.TrimSpace(tags["error_kind"])
	}
	if cmd == "" {
		cmd = getLastCommand()
	}
	if cmd == "" {
		cmd = "unknown"
	}
	if errorKind == "" {
		errorKind = "cli_error"
	}

	category, expected := classifyForCapture(err, errorKind)
	if expected {
		RecordToolError(ctx, cmd, category)
		return nil
	}

	if !crashReportsEnabled.Load() {
		return nil
	}
	if !ensureSDKInitialized() {
		return nil
	}

	fp := buildErrorFingerprint(cmd, errorKind, err, category)
	hub := sentry.GetHubFromContext(ctx)
	if hub == nil {
		hub = sentry.CurrentHub()
	}

	var eventID *sentry.EventID
	hub.WithScope(func(scope *sentry.Scope) {
		if cmd != "" && cmd != "unknown" {
			scope.SetTag("command", cmd)
		}
		if span := sentry.SpanFromContext(ctx); span != nil {
			scope.SetSpan(span)
		}
		for k, v := range tags {
			if k != "" && v != "" {
				scope.SetTag(k, v)
			}
		}
		if category != "" {
			scope.SetTag("error_category", category)
		}
		scope.SetFingerprint(fp)
		eventID = hub.CaptureException(err)
	})
	return eventID
}

// Recover captures a recovered panic value to Sentry when crash_reports is
// enabled and flushes buffered events immediately before the caller re-panics
// or exits.
func Recover(r any) *sentry.EventID {
	if !enabled.Load() || !crashReportsEnabled.Load() || r == nil {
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
	crashReportsEnabled.Store(false)
	sessionHealthEnabled.Store(false)
	performanceTracesEnabled.Store(false)
	productUsageEnabled.Store(false)
	pendingClientOpts = sentry.ClientOptions{}
	pendingTags = nil
	pendingVersion = version.Info{}
	pendingUserID = ""
	sdkMu.Unlock()
	if wasInit {
		sentry.Flush(DefaultFlushTimeout)
	}
	setLastCommand("")
	SetProjectRoot("")
	ResetConsentCache()
}

// ResolveTracesSampleRate returns the clamped trace sample rate in [0.0, 1.0],
// honoring MERCURY_SENTRY_TRACES_SAMPLE_RATE when set.
func ResolveTracesSampleRate(configured float64) float64 {
	return resolveTracesSampleRate(configured)
}

func resolveTracesSampleRate(configured float64) float64 {
	rate := configured
	if rate <= 0 || math.IsNaN(rate) || math.IsInf(rate, 0) {
		rate = DefaultTracesSampleRate
	}
	if raw, ok := os.LookupEnv("MERCURY_SENTRY_TRACES_SAMPLE_RATE"); ok {
		if trimmed := strings.TrimSpace(raw); trimmed != "" {
			if parsed, err := strconv.ParseFloat(trimmed, 64); err == nil && !math.IsNaN(parsed) && !math.IsInf(parsed, 0) {
				rate = parsed
			}
		}
	}
	if rate < 0 {
		return 0
	}
	if rate > 1 {
		return 1
	}
	return rate
}

// ShouldIgnoreError reports whether err is a user- or signal-initiated
// cancellation that must not be captured as an unhandled crash.
func ShouldIgnoreError(err error) bool {
	return shouldIgnoreError(err)
}

func shouldIgnoreError(err error) bool {
	if err == nil {
		return false
	}
	if errors.Is(err, context.Canceled) || errors.Is(err, prompt.ErrCancelled) {
		return true
	}
	if st, ok := status.FromError(err); ok && st.Code() == codes.Canceled {
		return true
	}
	lower := strings.ToLower(err.Error())
	if strings.Contains(lower, "signal: interrupt") ||
		strings.Contains(lower, "signal: terminated") ||
		strings.Contains(lower, "sigterm") ||
		strings.Contains(lower, "sigint") {
		return true
	}
	return false
}

// ClassifyErrorMessage maps an error text string to a low-cardinality error
// category and reports whether it is an expected agent/user tool error.
func ClassifyErrorMessage(msg string) (category string, expected bool) {
	lower := strings.ToLower(strings.TrimSpace(msg))
	if lower == "" {
		return "internal", false
	}
	switch {
	case strings.Contains(lower, "signal: interrupt") ||
		strings.Contains(lower, "signal: terminated") ||
		strings.Contains(lower, "sigterm") ||
		strings.Contains(lower, "context canceled"):
		return "cancelled", true
	case strings.Contains(lower, "play_not_ready") ||
		strings.Contains(lower, "play session is not running") ||
		strings.Contains(lower, "play session not ready") ||
		strings.Contains(lower, "play not ready") ||
		strings.Contains(lower, "no active play session") ||
		strings.Contains(lower, "not in play mode"):
		return "play_not_ready", true
	case strings.Contains(lower, "editor_not_found") ||
		strings.Contains(lower, "no running mercury editor") ||
		strings.Contains(lower, "editor not found") ||
		strings.Contains(lower, "multiple running mercury editors"):
		return "editor_not_found", true
	case strings.Contains(lower, "compile_error") ||
		strings.Contains(lower, "compile failed") ||
		strings.Contains(lower, "compile error") ||
		strings.Contains(lower, "compilation failed") ||
		strings.Contains(lower, "linker error") ||
		strings.Contains(lower, "undefined reference"):
		return "compile_error", true
	case strings.Contains(lower, "unknown_key") ||
		strings.Contains(lower, "unknown key") ||
		strings.Contains(lower, "unknown field") ||
		strings.Contains(lower, "unknown property") ||
		strings.Contains(lower, "unknown component") ||
		strings.Contains(lower, "unknown tool") ||
		strings.Contains(lower, "unknown or filtered tool") ||
		strings.Contains(lower, "no such field") ||
		strings.Contains(lower, "unrecognized key"):
		return "unknown_key", true
	case strings.Contains(lower, "missing_symbol") ||
		strings.Contains(lower, "missing symbol") ||
		strings.Contains(lower, "symbol not found") ||
		strings.Contains(lower, "unresolved symbol") ||
		strings.Contains(lower, "undefined symbol"):
		return "missing_symbol", true
	case strings.Contains(lower, "schema_validation") ||
		strings.Contains(lower, "schema validation") ||
		strings.Contains(lower, "validation failed") ||
		strings.Contains(lower, "invalid schema") ||
		strings.Contains(lower, "invalid arguments") ||
		strings.Contains(lower, "missing required") ||
		strings.Contains(lower, "type mismatch") ||
		strings.Contains(lower, "did you mean"):
		return "schema_validation", true
	case strings.Contains(lower, "read-only") ||
		strings.Contains(lower, "read_only") ||
		strings.Contains(lower, "approval") ||
		strings.Contains(lower, "untrusted") ||
		strings.Contains(lower, "permission denied"):
		return "permission_denied", true
	case strings.Contains(lower, "gameplay tests failed") ||
		strings.Contains(lower, "assertion failed") ||
		strings.Contains(lower, "assertions failed"):
		return "test_failed", true
	case strings.Contains(lower, "deadline exceeded") ||
		strings.Contains(lower, "timed out") ||
		strings.Contains(lower, "timeout"):
		return "timeout", false
	case strings.Contains(lower, "connection refused") ||
		strings.Contains(lower, "transport is closing"):
		return "rpc_unavailable", false
	case strings.Contains(lower, "not found") ||
		strings.Contains(lower, "does not exist") ||
		strings.Contains(lower, "no such file"):
		return "not_found", false
	default:
		return "internal", false
	}
}

// ClassifyError maps err to a low-cardinality error category and reports
// whether it is an expected agent/user tool error.
func ClassifyError(err error) (category string, expected bool) {
	if err == nil {
		return "none", false
	}
	if shouldIgnoreError(err) {
		return "cancelled", true
	}
	if errors.Is(err, context.DeadlineExceeded) {
		return "timeout", false
	}
	if st, ok := status.FromError(err); ok && st.Code() != codes.OK {
		if cat, exp := ClassifyErrorMessage(st.Message()); cat != "internal" {
			return cat, exp
		}
		switch st.Code() {
		case codes.DeadlineExceeded:
			return "timeout", false
		case codes.InvalidArgument:
			return "schema_validation", true
		case codes.FailedPrecondition:
			return "failed_precondition", true
		case codes.PermissionDenied, codes.Unauthenticated:
			return "permission_denied", true
		case codes.NotFound:
			return "not_found", false
		case codes.Unavailable:
			return "rpc_unavailable", false
		}
	}
	return ClassifyErrorMessage(err.Error())
}

func classifyForCapture(err error, errorKind string) (category string, expected bool) {
	category, expected = ClassifyError(err)
	if !expected && errorKind == "tool_error" {
		switch category {
		case "not_found", "timeout", "failed_precondition":
			expected = true
		}
	}
	return category, expected
}

func buildErrorFingerprint(command, errorKind string, err error, category string) []string {
	code := normalizeErrorCode(err, category)
	return []string{"mercury-cli", command, errorKind, code}
}

func normalizeErrorCode(err error, category string) string {
	if err == nil {
		return "unknown"
	}
	if st, ok := status.FromError(err); ok && st.Code() != codes.OK {
		grpcCode := "grpc_" + strings.ToLower(st.Code().String())
		if category != "" && category != "internal" && category != "rpc_unavailable" {
			return grpcCode + "_" + category
		}
		return grpcCode
	}
	if category != "" && category != "internal" {
		return category
	}
	switch {
	case errors.Is(err, os.ErrNotExist):
		return "file_not_found"
	case errors.Is(err, os.ErrPermission):
		return "permission_denied"
	}
	var exitErr *exec.ExitError
	if errors.As(err, &exitErr) {
		return "subprocess_exit_" + strconv.Itoa(exitErr.ExitCode())
	}
	var syntaxErr *json.SyntaxError
	if errors.As(err, &syntaxErr) {
		return "json_syntax_error"
	}
	var urlErr *url.Error
	if errors.As(err, &urlErr) {
		return "http_error"
	}
	var netErr net.Error
	if errors.As(err, &netErr) {
		return "network_error"
	}

	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()
	cleaned := scrubString(err.Error(), token, home)
	if idx := strings.IndexByte(cleaned, '\n'); idx >= 0 {
		cleaned = cleaned[:idx]
	}
	// Strip quoted dynamic fragments and normalize into a short stable slug.
	var tokens []string
	var cur strings.Builder
	inQuote := false
	flush := func() {
		if cur.Len() == 0 {
			return
		}
		tok := cur.String()
		cur.Reset()
		if len(tok) < 2 {
			return
		}
		hasLetter := false
		for _, r := range tok {
			if unicode.IsLetter(r) {
				hasLetter = true
				break
			}
		}
		if !hasLetter {
			return
		}
		if tok == "redacted" || tok == "project" || tok == "tmp" {
			return
		}
		tokens = append(tokens, tok)
	}
	for _, r := range strings.ToLower(cleaned) {
		if r == '"' || r == '\'' || r == '`' {
			flush()
			inQuote = !inQuote
			continue
		}
		if inQuote {
			continue
		}
		if (r >= 'a' && r <= 'z') || (r >= '0' && r <= '9') {
			cur.WriteRune(r)
		} else {
			flush()
			if len(tokens) >= 4 {
				break
			}
		}
	}
	flush()
	if len(tokens) == 0 {
		return "unknown_error"
	}
	if len(tokens) > 4 {
		tokens = tokens[:4]
	}
	slug := strings.Join(tokens, "_")
	if len(slug) > 48 {
		slug = slug[:48]
	}
	return slug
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

// ResolveDSN returns the effective Sentry DSN (explicit, MERCURY_SENTRY_DSN,
// or DefaultSentryDSN).
func ResolveDSN(explicit string) string {
	return resolveDSN(explicit)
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

// DefaultRelease returns the Sentry release identifier for the Mercury CLI.
func DefaultRelease(info version.Info) string {
	return defaultRelease(info)
}

func defaultRelease(info version.Info) string {
	v := strings.TrimSpace(info.Version)
	if v == "" {
		v = "dev"
	}
	return "mercury-cli@" + v
}

// ResolveEnvironment returns the effective Sentry environment name.
func ResolveEnvironment(explicit string, info version.Info) string {
	return resolveEnvironment(explicit, info)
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

func replacePathVariant(s, variant, replacement string, caseInsensitive bool) string {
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
			b.WriteString(replacement)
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

// ScrubPath replaces occurrences of root in s with replacement, guarding
// against root paths like "/" or "C:" and enforcing path-boundary checks.
func ScrubPath(s, root, replacement string) string {
	root = strings.TrimRight(strings.TrimSpace(root), "/\\")
	if root == "" || root == "/" {
		return s
	}
	// Reject bare Windows drive roots like "C:".
	if len(root) == 2 && root[1] == ':' {
		return s
	}

	isWinStyle := runtime.GOOS == "windows" || strings.Contains(root, `\`) || (len(root) >= 2 && root[1] == ':')
	variants := []string{root}
	if slash := strings.ReplaceAll(root, `\`, "/"); slash != root {
		variants = append(variants, slash)
	}
	if isWinStyle {
		if back := strings.ReplaceAll(root, "/", `\`); back != root {
			variants = append(variants, back)
		}
	}
	for _, v := range variants {
		s = replacePathVariant(s, v, replacement, isWinStyle)
	}
	return s
}

// ScrubHome replaces occurrences of home in s with "~", guarding against root
// paths like HOME="/" or "C:" and enforcing path-boundary checks so "/Users/al"
// never corrupts "/Users/alice".
func ScrubHome(s, home string) string {
	return ScrubPath(s, home, "~")
}

// ScrubTempPaths replaces /private/tmp/... and /tmp/... paths in s with <tmp>.
func ScrubTempPaths(s string) string {
	if s == "" {
		return ""
	}
	return tmpPathRe.ReplaceAllString(s, "${1}<tmp>")
}

// SetProjectRoot sets an explicit project root directory to scrub as <project>
// across all telemetry events, transactions, metrics, and logs.
func SetProjectRoot(root string) {
	cmdMu.Lock()
	projectRootPath = strings.TrimSpace(root)
	cmdMu.Unlock()
}

func getProjectRoot() string {
	cmdMu.RLock()
	p := projectRootPath
	cmdMu.RUnlock()
	if p != "" {
		return p
	}
	return detectProjectRootFromCWD()
}

func detectProjectRootFromCWD() string {
	cwd, err := os.Getwd()
	if err != nil {
		return ""
	}
	for cur := cwd; ; cur = filepath.Dir(cur) {
		entries, err := os.ReadDir(cur)
		if err == nil {
			for _, e := range entries {
				if !e.IsDir() && strings.HasSuffix(strings.ToLower(e.Name()), ".mproj") {
					return cur
				}
			}
		}
		parent := filepath.Dir(cur)
		if parent == cur {
			break
		}
	}
	return ""
}

func scrubSecrets(s, token string) string {
	if token != "" {
		s = strings.ReplaceAll(s, token, "[REDACTED]")
	}
	s = tokenFlagEqRe.ReplaceAllString(s, "${1}[REDACTED]")
	s = tokenFlagSpaceRe.ReplaceAllString(s, "${1}[REDACTED]")
	s = bearerTokenRe.ReplaceAllString(s, "${1}[REDACTED]")
	s = urlCredsRe.ReplaceAllString(s, "${1}[REDACTED]@")
	s = queryTokenRe.ReplaceAllString(s, "${1}[REDACTED]")
	return s
}

// ScrubString redacts tokens, URL credentials, query tokens, project roots,
// /private/tmp/... and /tmp/... paths, and the user's home directory from s.
func ScrubString(s, token, home string) string {
	return scrubString(s, token, home)
}

func scrubString(s, token, home string) string {
	if s == "" {
		return ""
	}
	s = scrubSecrets(s, token)
	if projRoot := getProjectRoot(); projRoot != "" {
		s = ScrubPath(s, projRoot, "<project>")
		if resolved, err := filepath.EvalSymlinks(projRoot); err == nil && resolved != "" && resolved != projRoot {
			s = ScrubPath(s, resolved, "<project>")
		}
	}
	s = ScrubHome(s, home)
	if home != "" {
		if resolved, err := filepath.EvalSymlinks(home); err == nil && resolved != "" && resolved != home {
			s = ScrubHome(s, resolved)
		}
	}
	s = ScrubTempPaths(s)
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
	// Preserve ONLY the opaque hashed User.ID; never send email, username, IP, or name.
	event.User = sentry.User{ID: event.User.ID}
	return event
}

func scrubTransaction(event *sentry.Event, hint *sentry.EventHint) *sentry.Event {
	event = scrubEvent(event, hint)
	if event == nil {
		return nil
	}
	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()
	event.Transaction = scrubString(event.Transaction, token, home)
	for _, sp := range event.Spans {
		if sp == nil {
			continue
		}
		sp.Description = scrubString(sp.Description, token, home)
		for k, v := range sp.Data {
			sp.Data[k] = scrubValue(v, token, home)
		}
	}
	return event
}

func scrubLog(log *sentry.Log) *sentry.Log {
	if log == nil {
		return nil
	}
	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()
	log.Body = scrubString(log.Body, token, home)
	for k, v := range log.Attributes {
		switch v.Type() {
		case attribute.STRING:
			log.Attributes[k] = attribute.StringValue(scrubString(v.AsString(), token, home))
		case attribute.STRINGSLICE:
			items := v.AsStringSlice()
			out := make([]string, len(items))
			for i, item := range items {
				out[i] = scrubString(item, token, home)
			}
			log.Attributes[k] = attribute.StringSliceValue(out)
		}
	}
	return log
}

func scrubMetric(metric *sentry.Metric) *sentry.Metric {
	if metric == nil {
		return nil
	}
	token := os.Getenv("MERCURY_TOKEN")
	home, _ := os.UserHomeDir()
	if metric.Attributes == nil {
		metric.Attributes = map[string]attribute.Value{}
	}
	for k, v := range metric.Attributes {
		if v.Type() == attribute.STRING {
			metric.Attributes[k] = attribute.StringValue(scrubString(v.AsString(), token, home))
		}
	}
	// Ensure normalized platform attributes are always present on CLI metrics.
	metric.Attributes["platform"] = attribute.StringValue(NormalizedPlatform())
	metric.Attributes["os.name"] = attribute.StringValue(NormalizedOSName())
	metric.Attributes["device.arch"] = attribute.StringValue(NormalizedArch())
	return metric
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
