// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package telemetry

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"github.com/getsentry/sentry-go"
	"github.com/getsentry/sentry-go/attribute"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
)

type mockTransport struct {
	mu      sync.Mutex
	events  []*sentry.Event
	flushed bool
}

func (m *mockTransport) Configure(sentry.ClientOptions) {}

func (m *mockTransport) SendEvent(event *sentry.Event) {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.events = append(m.events, event)
}

func (m *mockTransport) Flush(time.Duration) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.flushed = true
	return true
}

func (m *mockTransport) FlushWithContext(context.Context) bool {
	return m.Flush(0)
}

func (m *mockTransport) Close() {}

func (m *mockTransport) Events() []*sentry.Event {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]*sentry.Event, len(m.events))
	copy(out, m.events)
	return out
}

func TestOptInDefaultAndFirstRunPrompt(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)

	cfgDir := t.TempDir()

	// Without prior consent, Init must remain disabled (opt-in).
	ok, err := Init(Options{ConfigDir: cfgDir, Transport: &mockTransport{}})
	if err != nil {
		t.Fatalf("unexpected Init error: %v", err)
	}
	if ok || Enabled() {
		t.Fatal("expected Sentry to stay disabled before user opts in")
	}

	// Answering Enter (default Yes) enables all categories and persists prompted=true, enabled=true.
	var stderr bytes.Buffer
	st := PromptConsent(cfgDir, strings.NewReader("\n"), &stderr)
	if !st.Prompted || !st.Enabled || !st.CrashReports || !st.SessionHealth || !st.PerformanceTraces || !st.ProductUsage {
		t.Fatalf("expected prompted=true and all categories enabled on default Enter, got %+v", st)
	}
	if !strings.Contains(stderr.String(), "[Y=all / c=customize / n=none]") {
		t.Fatalf("expected prompt with default Y, got stderr=%q", stderr.String())
	}
	loaded, err := LoadConsent(cfgDir)
	if err != nil || !loaded.Prompted || !loaded.Enabled {
		t.Fatalf("persisted consent mismatch: %+v err=%v", loaded, err)
	}
	ok, err = Init(Options{ConfigDir: cfgDir, Transport: &mockTransport{}})
	if err != nil || !ok || !Enabled() {
		t.Fatalf("expected Init to activate after default-Yes prompt: ok=%v err=%v", ok, err)
	}
	Shutdown()

	// Answering "n" declines and persists prompted=true, enabled=false.
	cfgDir2 := t.TempDir()
	stderr.Reset()
	st = PromptConsent(cfgDir2, strings.NewReader("n\n"), &stderr)
	if !st.Prompted || st.Enabled {
		t.Fatalf("expected prompted=true, enabled=false on 'n', got %+v", st)
	}
	loaded, err = LoadConsent(cfgDir2)
	if err != nil || !loaded.Prompted || loaded.Enabled {
		t.Fatalf("persisted declined consent mismatch: %+v err=%v", loaded, err)
	}

	// EOF must still decline without enabling telemetry.
	cfgDirEOF := t.TempDir()
	stderr.Reset()
	st = PromptConsent(cfgDirEOF, strings.NewReader(""), &stderr)
	if !st.Prompted || st.Enabled {
		t.Fatalf("expected prompted=true, enabled=false on EOF, got %+v", st)
	}

	// Fresh-run customize ("c") with Enter on every category defaults all categories to Yes.
	cfgDirCustom := t.TempDir()
	stderr.Reset()
	st = PromptConsent(cfgDirCustom, strings.NewReader("c\n\n\n\n\n"), &stderr)
	if !st.Prompted || !st.Enabled || !st.CrashReports || !st.SessionHealth || !st.PerformanceTraces || !st.ProductUsage {
		t.Fatalf("expected fresh customize Enters to enable all categories, got %+v", st)
	}
}

func TestInitRespectsOptOutEnv(t *testing.T) {
	defer Shutdown()

	t.Setenv("MERCURY_DISABLE_SENTRY", "1")
	ok, err := Init(Options{ConsentGiven: true, Transport: &mockTransport{}})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if ok || Enabled() {
		t.Fatal("expected Sentry to be disabled when MERCURY_DISABLE_SENTRY=1")
	}

	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "true")
	ok, err = Init(Options{ConsentGiven: true, Transport: &mockTransport{}})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if ok || Enabled() {
		t.Fatal("expected Sentry to be disabled when DO_NOT_TRACK=true")
	}

	t.Setenv("DO_NOT_TRACK", "")
	t.Setenv("MERCURY_SENTRY_DSN", "")
	ok, err = Init(Options{ConsentGiven: true, Transport: &mockTransport{}})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if ok || Enabled() {
		t.Fatal("expected Sentry to be disabled when MERCURY_SENTRY_DSN is explicitly empty")
	}
}

func TestCaptureErrorTagsAndIgnoresCancellations(t *testing.T) {
	defer Shutdown()

	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)
	t.Setenv("MERCURY_TOKEN", "super-secret-bearer-token")

	tr := &mockTransport{}
	ok, err := Init(Options{
		DSN:          DefaultSentryDSN,
		Environment:  "test",
		Release:      "mercury-cli@1.0.1-test",
		ConsentGiven: true,
		Transport:    tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init failed: ok=%v err=%v", ok, err)
	}

	SetCommand("mercury editor ping")

	// User cancellations must not be reported.
	if id := CaptureError(prompt.ErrCancelled, nil); id != nil {
		t.Fatalf("expected prompt.ErrCancelled to be ignored, got event %v", *id)
	}
	if id := CaptureError(context.Canceled, nil); id != nil {
		t.Fatalf("expected context.Canceled to be ignored, got event %v", *id)
	}

	// Generic SENTRY_DSN / SENTRY_ENVIRONMENT must not hijack Mercury CLI.
	t.Setenv("SENTRY_DSN", "https://foreign@example.com/999")
	t.Setenv("SENTRY_ENVIRONMENT", "foreign-env")
	t.Setenv("MERCURY_SENTRY_DSN", "")
	if got := resolveDSN(""); got != "" {
		t.Fatalf("expected explicit empty MERCURY_SENTRY_DSN, got %q", got)
	}
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)
	if got := resolveDSN(""); got != DefaultSentryDSN {
		t.Fatalf("expected DefaultSentryDSN, got %q", got)
	}

	// Real errors should be reported with tags, redacted secrets, scrubbed home
	// directory, and fixed ServerName (no machine hostname).
	home, _ := os.UserHomeDir()
	boom := errors.New("rpc failed at " + home + "/secret-project with token super-secret-bearer-token")
	id := CaptureError(boom, map[string]string{"error_kind": "cli_error"})
	if id == nil {
		t.Fatal("expected non-nil event ID for captured error")
	}
	if !Flush(time.Second) {
		t.Fatal("expected Flush to succeed")
	}

	events := tr.Events()
	if len(events) != 1 {
		t.Fatalf("expected 1 event, got %d", len(events))
	}
	ev := events[0]
	if ev.ServerName != "mercury-cli" {
		t.Errorf("expected fixed ServerName=mercury-cli, got %q", ev.ServerName)
	}
	if ev.Environment != "test" {
		t.Errorf("unexpected environment: %q", ev.Environment)
	}
	if ev.Release != "mercury-cli@1.0.1-test" {
		t.Errorf("unexpected release: %q", ev.Release)
	}
	if ev.Tags["component"] != "cli" {
		t.Errorf("expected component=cli tag, got %q", ev.Tags["component"])
	}
	if ev.Tags["command"] != "mercury editor ping" {
		t.Errorf("expected command tag, got %q", ev.Tags["command"])
	}
	if ev.Tags["error_kind"] != "cli_error" {
		t.Errorf("expected error_kind=cli_error tag, got %q", ev.Tags["error_kind"])
	}
	if len(ev.Exception) == 0 {
		t.Fatal("expected captured exception payload")
	}
	if strings.Contains(ev.Exception[0].Value, "super-secret-bearer-token") {
		t.Errorf("expected MERCURY_TOKEN to be scrubbed, got %q", ev.Exception[0].Value)
	}
	if !strings.Contains(ev.Exception[0].Value, "[REDACTED]") {
		t.Errorf("expected [REDACTED] marker in scrubbed error, got %q", ev.Exception[0].Value)
	}
	if home != "" && strings.Contains(ev.Exception[0].Value, home) {
		t.Errorf("expected home directory %q to be scrubbed, got %q", home, ev.Exception[0].Value)
	}
	if home != "" && !strings.Contains(ev.Exception[0].Value, "~/secret-project") {
		t.Errorf("expected scrubbed home path ~/secret-project, got %q", ev.Exception[0].Value)
	}
}

func TestRecoverCapturesPanic(t *testing.T) {
	defer Shutdown()

	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)

	tr := &mockTransport{}
	ok, err := Init(Options{
		DSN:          DefaultSentryDSN,
		ConsentGiven: true,
		Transport:    tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init failed: ok=%v err=%v", ok, err)
	}

	SetCommand("mercury build")

	var eventID *sentry.EventID
	func() {
		defer func() {
			if r := recover(); r != nil {
				eventID = Recover(r)
			}
		}()
		panic("unexpected nil deref")
	}()

	if eventID == nil {
		t.Fatal("expected non-nil event ID for recovered panic")
	}
	events := tr.Events()
	if len(events) != 1 {
		t.Fatalf("expected 1 panic event, got %d", len(events))
	}
	if events[0].Tags["mechanism"] != "panic" {
		t.Errorf("expected mechanism=panic tag, got %q", events[0].Tags["mechanism"])
	}
	if events[0].Tags["command"] != "mercury build" {
		t.Errorf("expected command=mercury build tag, got %q", events[0].Tags["command"])
	}
}

func TestPromptConsentPreservesBufferedStdin(t *testing.T) {
	defer Shutdown()
	cfgDir := t.TempDir()
	r := strings.NewReader("y\nn\nsecond-line\nthird-line\n")
	var stderr bytes.Buffer

	st := PromptConsent(cfgDir, r, &stderr)
	if !st.Prompted || !st.Enabled {
		t.Fatalf("expected prompted=true, enabled=true, got %+v", st)
	}
	var rest bytes.Buffer
	if _, err := rest.ReadFrom(r); err != nil {
		t.Fatalf("reading remaining stdin failed: %v", err)
	}
	if got := rest.String(); got != "second-line\nthird-line\n" {
		t.Fatalf("PromptConsent discarded buffered stdin bytes: got %q", got)
	}
}

func TestEnsureConsentInteractiveRequiresStdoutTerminal(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("CI", "")

	cfgDir := t.TempDir()
	var stdout, stderr bytes.Buffer
	st := EnsureConsentInteractive(cfgDir, strings.NewReader("y\n"), &stdout, &stderr, true)
	if st.Prompted || st.Enabled {
		t.Fatalf("expected non-terminal stdout to skip prompt, got %+v", st)
	}
	if stderr.Len() != 0 {
		t.Fatalf("expected no prompt output when stdout is not a terminal, got %q", stderr.String())
	}
}

func TestLazySentryInitAndNoGlobalEnvTags(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)
	t.Setenv("SENTRY_TAGS_SECRET_LEAK", "do-not-upload")

	tr := &mockTransport{}
	ok, err := Init(Options{
		DSN:          DefaultSentryDSN,
		ConsentGiven: true,
		Transport:    tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init failed: ok=%v err=%v", ok, err)
	}
	if !Enabled() {
		t.Fatal("expected Enabled()=true after Init")
	}
	if SDKInitialized() {
		t.Fatal("expected lazy sentry.Init: SDKInitialized() must be false before any error/panic")
	}

	// Ignored cancellations must not trigger SDK initialization either.
	if id := CaptureError(context.Canceled, nil); id != nil {
		t.Fatalf("expected context.Canceled to be ignored, got %v", *id)
	}
	if SDKInitialized() {
		t.Fatal("expected SDKInitialized() to remain false after ignored error")
	}

	// Real error lazily initializes SDK and captures event without SENTRY_TAGS_*.
	id := CaptureError(errors.New("real boom"), nil)
	if id == nil || !SDKInitialized() {
		t.Fatalf("expected lazy init on real error: id=%v init=%v", id, SDKInitialized())
	}
	Flush(time.Second)

	events := tr.Events()
	if len(events) != 1 {
		t.Fatalf("expected 1 event, got %d", len(events))
	}
	if events[0].Tags["component"] != "cli" {
		t.Errorf("expected component=cli tag, got %+v", events[0].Tags)
	}
	for k, v := range events[0].Tags {
		if strings.Contains(strings.ToUpper(k), "SECRET_LEAK") || v == "do-not-upload" {
			t.Errorf("SENTRY_TAGS_* leaked into event tags: %s=%q", k, v)
		}
	}
}

func TestScrubHomeAndScrubEvent(t *testing.T) {
	// HOME="/" and bare Windows drive root must not corrupt paths.
	if got := ScrubHome("res://Content/Maps/main.mmap", "/"); got != "res://Content/Maps/main.mmap" {
		t.Fatalf("HOME=/ corrupted string: %q", got)
	}
	if got := ScrubHome(`C:\Projects\game`, `C:\`); got != `C:\Projects\game` {
		t.Fatalf("bare drive root corrupted string: %q", got)
	}

	// Path-boundary check: /Users/al must not match /Users/alice.
	if got := ScrubHome("/Users/alice/project", "/Users/al"); got != "/Users/alice/project" {
		t.Fatalf("path boundary violated: %q", got)
	}
	if got := ScrubHome("/Users/al/project", "/Users/al"); got != "~/project" {
		t.Fatalf("expected home scrub: %q", got)
	}

	// Windows mixed slash & case-insensitive matching.
	if got := ScrubHome(`open c:/users/alice/game/main.mproj`, `C:\Users\Alice`); got != `open ~/game/main.mproj` {
		t.Fatalf("expected Windows home scrub: %q", got)
	}

	// Full scrubEvent coverage: stack frames, threads, contexts, --token, URL creds.
	home, _ := os.UserHomeDir()
	ev := sentry.NewEvent()
	ev.Message = "cmd --token super123 --token=super456 https://alice:hunter2@git.example.com/api?token=q789"
	ev.Exception = []sentry.Exception{{
		Value: "failed at " + home + "/work/file.go with --token mytok",
		Stacktrace: &sentry.Stacktrace{
			Frames: []sentry.Frame{{
				AbsPath:  home + "/src/mercury/cli/main.go",
				Filename: home + "/src/mercury/cli/main.go",
			}},
		},
	}}
	ev.Threads = []sentry.Thread{{
		Stacktrace: &sentry.Stacktrace{
			Frames: []sentry.Frame{{
				AbsPath:  home + "/src/mercury/thread.go",
				Filename: home + "/src/mercury/thread.go",
			}},
		},
	}}
	ev.Contexts = map[string]sentry.Context{
		"cli": {
			"endpoint": "https://user:pass@127.0.0.1:9000/?token=abc",
			"nested": map[string]any{
				"path": home + "/secret/proj",
			},
		},
	}

	t.Setenv("MERCURY_TOKEN", "")
	scrubEvent(ev, nil)

	for _, forbidden := range []string{"super123", "super456", "alice:hunter2", "q789", "mytok", "user:pass", "=abc"} {
		if strings.Contains(ev.Message, forbidden) || strings.Contains(ev.Exception[0].Value, forbidden) {
			t.Errorf("secret %q leaked after scrubEvent: msg=%q exc=%q", forbidden, ev.Message, ev.Exception[0].Value)
		}
	}
	if home != "" {
		if strings.Contains(ev.Exception[0].Stacktrace.Frames[0].AbsPath, home) ||
			strings.Contains(ev.Exception[0].Stacktrace.Frames[0].Filename, home) {
			t.Errorf("exception stack frame not scrubbed: %+v", ev.Exception[0].Stacktrace.Frames[0])
		}
		if strings.Contains(ev.Threads[0].Stacktrace.Frames[0].AbsPath, home) ||
			strings.Contains(ev.Threads[0].Stacktrace.Frames[0].Filename, home) {
			t.Errorf("thread stack frame not scrubbed: %+v", ev.Threads[0].Stacktrace.Frames[0])
		}
		nested := ev.Contexts["cli"]["nested"].(map[string]any)
		if strings.Contains(nested["path"].(string), home) {
			t.Errorf("context nested path not scrubbed: %q", nested["path"])
		}
	}
	if strings.Contains(ev.Contexts["cli"]["endpoint"].(string), "user:pass") ||
		strings.Contains(ev.Contexts["cli"]["endpoint"].(string), "=abc") {
		t.Errorf("context endpoint credentials not scrubbed: %q", ev.Contexts["cli"]["endpoint"])
	}
}

func TestPolicyVersionUpgradeMigrationAndCustomizePrompt(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)

	// Legacy v1 telemetry.json (prompted=true, enabled=true, no policy_version).
	cfgDir := t.TempDir()
	path := ConsentPath(cfgDir)
	if err := os.WriteFile(path, []byte(`{"prompted": true, "enabled": true}`), 0o600); err != nil {
		t.Fatalf("write legacy telemetry.json: %v", err)
	}
	ResetConsentCache()

	loaded, err := LoadConsent(cfgDir)
	if err != nil {
		t.Fatalf("LoadConsent failed: %v", err)
	}
	if !loaded.NeedsPolicyAgreement() || loaded.PolicyVersion != 0 {
		t.Fatalf("expected legacy v1 config to require policy v%d agreement, got %+v", CurrentPrivacyPolicyVersion, loaded)
	}
	if !loaded.CrashReports || !loaded.SessionHealth || loaded.PerformanceTraces || loaded.ProductUsage {
		t.Fatalf("expected v1 migration to carry crash+session and keep traces+usage off, got %+v", loaded)
	}
	if loaded.EffectivePreferences().AnyEnabled() {
		t.Fatalf("expected telemetry paused until policy v%d agreement, got %+v", CurrentPrivacyPolicyVersion, loaded.EffectivePreferences())
	}

	// Init with unagreed legacy config must remain disabled.
	ok, err := Init(Options{ConfigDir: cfgDir, Transport: &mockTransport{}})
	if err != nil || ok || Enabled() {
		t.Fatalf("expected Init disabled while policy upgrade is pending: ok=%v err=%v", ok, err)
	}

	// Customize flow ("c"): Enter keeps prior Crash=Y, Session=Y; "y" enables Traces; Enter keeps Usage=N.
	var stderr bytes.Buffer
	st := PromptConsent(cfgDir, strings.NewReader("c\n\n\ny\n\n"), &stderr)
	if st.PolicyVersion != CurrentPrivacyPolicyVersion || st.NeedsPolicyAgreement() {
		t.Fatalf("expected policy_version=%d after customize, got %+v", CurrentPrivacyPolicyVersion, st)
	}
	if !st.CrashReports || !st.SessionHealth || !st.PerformanceTraces || st.ProductUsage {
		t.Fatalf("unexpected customized preferences: %+v", st)
	}
	if !strings.Contains(stderr.String(), "Privacy Policy updated") {
		t.Errorf("expected updated policy notice on stderr, got: %q", stderr.String())
	}

	// Once policy_version is current, Init activates with the chosen categories.
	ok, err = Init(Options{ConfigDir: cfgDir, Transport: &mockTransport{}})
	if err != nil || !ok || !Enabled() {
		t.Fatalf("expected Init to activate after policy agreement: ok=%v err=%v", ok, err)
	}
	active := ActivePreferences()
	if !active.CrashReports || !active.SessionHealth || !active.PerformanceTraces || active.ProductUsage {
		t.Fatalf("unexpected ActivePreferences: %+v", active)
	}
}

func TestGranularTracesOnlyAndTransactionScrubbing(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)
	t.Setenv("MERCURY_TOKEN", "secret-cli-tok")

	tr := &mockTransport{}
	ok, err := Init(Options{
		DSN: DefaultSentryDSN,
		Preferences: Preferences{
			PerformanceTraces: true,
		},
		PreferencesLoaded: true,
		ConsentLoaded:     true,
		TracesSampleRate:  1.0,
		Transport:         tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init traces-only failed: ok=%v err=%v", ok, err)
	}

	// Crash reporting is OFF -> CaptureError must be dropped.
	if id := CaptureError(errors.New("should be blocked"), nil); id != nil {
		t.Fatalf("expected CaptureError blocked when CrashReports=false, got %v", *id)
	}

	// Performance traces are ON -> transaction is captured & scrubbed.
	home, _ := os.UserHomeDir()
	_, finish := StartCommandTransaction(context.Background(), "mercury build "+home+"/proj --token secret-cli-tok")
	finish(nil)
	Flush(time.Second)

	events := tr.Events()
	var foundTx *sentry.Event
	for _, ev := range events {
		if ev.Type == "transaction" {
			foundTx = ev
			break
		}
	}
	if foundTx == nil {
		t.Fatalf("expected a transaction event, got %d events: %+v", len(events), events)
	}
	if strings.Contains(foundTx.Transaction, "secret-cli-tok") {
		t.Errorf("expected token scrubbed from transaction name: %q", foundTx.Transaction)
	}
	if home != "" && strings.Contains(foundTx.Transaction, home) {
		t.Errorf("expected home dir scrubbed from transaction name: %q", foundTx.Transaction)
	}
}

func TestIsTerminalWriterRejectsDevNullAndBuffers(t *testing.T) {
	var buf bytes.Buffer
	if isTerminalWriter(&buf) {
		t.Fatal("expected bytes.Buffer not to be treated as terminal")
	}
	devNull, err := os.OpenFile(os.DevNull, os.O_WRONLY, 0)
	if err != nil {
		t.Skipf("cannot open %s: %v", os.DevNull, err)
	}
	defer devNull.Close()
	if isTerminalWriter(devNull) {
		t.Fatalf("expected %s not to be treated as terminal", os.DevNull)
	}
}

func TestAgentFeedbackConsentRulesAndFreshRead(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)

	if CurrentPrivacyPolicyVersion < 3 {
		t.Fatalf("expected CurrentPrivacyPolicyVersion >= 3, got %d", CurrentPrivacyPolicyVersion)
	}

	cfgDir := t.TempDir()

	// Default: off.
	if AgentFeedbackAllowed(cfgDir) {
		t.Fatal("expected AgentFeedbackAllowed=false by default")
	}

	// MERCURY_TELEMETRY=1 and MERCURY_ENABLE_SENTRY=1 must NOT enable agent feedback.
	t.Setenv("MERCURY_TELEMETRY", "1")
	t.Setenv("MERCURY_ENABLE_SENTRY", "1")
	if AgentFeedbackAllowed(cfgDir) {
		t.Fatal("env telemetry opt-in must not enable agent feedback")
	}
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")

	// PromptConsent "Y=all" + Enter defaults agent feedback to No.
	var stderr bytes.Buffer
	st := PromptConsent(cfgDir, strings.NewReader("y\n\n"), &stderr)
	if !st.Enabled || st.AgentFeedback {
		t.Fatalf("expected Y=all + Enter to enable telemetry but leave agent_feedback=false, got %+v", st)
	}
	if !strings.Contains(stderr.String(), "Let AI agents send feedback about Mercury?") {
		t.Fatalf("expected agent feedback question in prompt, got: %q", stderr.String())
	}
	if AgentFeedbackAllowed(cfgDir) {
		t.Fatal("expected AgentFeedbackAllowed=false after Y=all + Enter")
	}

	// Outdated policy version blocks agent feedback even if agent_feedback=true on disk.
	old := ConsentState{
		Prompted:      true,
		PolicyVersion: CurrentPrivacyPolicyVersion - 1,
		AgentFeedback: true,
	}
	if err := SaveConsent(cfgDir, old); err != nil {
		t.Fatal(err)
	}
	if AgentFeedbackAllowed(cfgDir) {
		t.Fatal("outdated policy version must block agent feedback")
	}

	// Current policy version + agent_feedback=true allows it.
	cur := ConsentState{
		Prompted:      true,
		PolicyVersion: CurrentPrivacyPolicyVersion,
		AgentFeedback: true,
	}
	if err := SaveConsent(cfgDir, cur); err != nil {
		t.Fatal(err)
	}
	if !AgentFeedbackAllowed(cfgDir) {
		t.Fatal("expected AgentFeedbackAllowed=true when opted in at current policy version")
	}

	// Prime cache via LoadConsent, then modify disk directly (simulating another CLI
	// process running `mercury feedback off`). AgentFeedbackAllowed must notice immediately.
	if _, err := LoadConsent(cfgDir); err != nil {
		t.Fatal(err)
	}
	offBytes := []byte(fmt.Sprintf(`{"prompted":true,"enabled":false,"policy_version":%d,"agent_feedback":false}`, CurrentPrivacyPolicyVersion))
	if err := os.WriteFile(ConsentPath(cfgDir), offBytes, 0o600); err != nil {
		t.Fatal(err)
	}
	if AgentFeedbackAllowed(cfgDir) {
		t.Fatal("AgentFeedbackAllowed must bypass consentCache and notice disk opt-out")
	}

	// Restore on, then verify DO_NOT_TRACK=1 blocks it.
	if err := SaveConsent(cfgDir, cur); err != nil {
		t.Fatal(err)
	}
	t.Setenv("DO_NOT_TRACK", "1")
	if AgentFeedbackAllowed(cfgDir) {
		t.Fatal("DO_NOT_TRACK=1 must block agent feedback")
	}
}

func collectMetrics(events []*sentry.Event) []sentry.Metric {
	var out []sentry.Metric
	for _, ev := range events {
		out = append(out, ev.Metrics...)
	}
	return out
}

func collectLogs(events []*sentry.Event) []sentry.Log {
	var out []sentry.Log
	for _, ev := range events {
		out = append(out, ev.Logs...)
	}
	return out
}

func TestCaptureErrorFingerprintSignalsAndExpectedToolErrors(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)

	tr := &mockTransport{}
	ok, err := Init(Options{
		DSN:               DefaultSentryDSN,
		Preferences:       AllEnabled(),
		PreferencesLoaded: true,
		ConsentLoaded:     true,
		TracesSampleRate:  1.0,
		Transport:         tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init failed: ok=%v err=%v", ok, err)
	}
	SetCommand("mercury editor build")

	// Signal interrupt, SIGTERM, and gRPC Canceled must be ignored before SDK init.
	for _, ignored := range []error{
		errors.New("cmake exited: signal: interrupt"),
		errors.New("child process killed: signal: terminated"),
		errors.New("subprocess exited with SIGTERM"),
		status.Error(codes.Canceled, "client canceled"),
	} {
		if id := CaptureError(ignored, map[string]string{"error_kind": "cli_error"}); id != nil {
			t.Fatalf("expected cancellation %v to be ignored, got event %v", ignored, *id)
		}
	}
	if SDKInitialized() {
		t.Fatal("ignored signal cancellations must not trigger lazy SDK init")
	}

	// Expected agent/user ToolErrors must emit mercury.cli.tool_error counters
	// rather than unhandled Sentry crash exceptions.
	expectedCases := []struct {
		err  error
		want string
	}{
		{errors.New("play session is not running (play_not_ready)"), "play_not_ready"},
		{errors.New("C++ compile failed with 2 errors"), "compile_error"},
		{errors.New("unknown key 'gravity_scale' on RigidBody"), "unknown_key"},
		{errors.New("missing symbol MyCustomBehaviour"), "missing_symbol"},
		{errors.New("schema validation failed: missing required field 'path'"), "schema_validation"},
		{errors.New("no running Mercury Editor found (start Mercury Editor or pass --endpoint)"), "editor_not_found"},
	}
	for _, tc := range expectedCases {
		if id := CaptureError(tc.err, map[string]string{"error_kind": "tool_error"}); id != nil {
			t.Fatalf("expected tool error %q to emit metric instead of exception, got event %v", tc.err, *id)
		}
	}

	// Two distinct unexpected CLI errors on the same command must produce
	// explicit, distinct fingerprints.
	id1 := CaptureError(errors.New("manifest checksum mismatch for release"), map[string]string{"error_kind": "cli_error"})
	id2 := CaptureError(errors.New("archive extraction truncated unexpectedly"), map[string]string{"error_kind": "cli_error"})
	if id1 == nil || id2 == nil {
		t.Fatalf("expected non-nil event IDs for unexpected errors: id1=%v id2=%v", id1, id2)
	}
	Flush(time.Second)

	events := tr.Events()
	var excEvents []*sentry.Event
	for _, ev := range events {
		if len(ev.Exception) > 0 {
			excEvents = append(excEvents, ev)
		}
	}
	if len(excEvents) != 2 {
		t.Fatalf("expected exactly 2 exception events (expected tool errors excluded), got %d", len(excEvents))
	}
	fp1 := excEvents[0].Fingerprint
	fp2 := excEvents[1].Fingerprint
	if len(fp1) != 4 || fp1[0] != "mercury-cli" || fp1[1] != "mercury editor build" || fp1[2] != "cli_error" {
		t.Fatalf("unexpected fingerprint 1: %v", fp1)
	}
	if len(fp2) != 4 || fp2[0] != "mercury-cli" || fp2[1] != "mercury editor build" || fp2[2] != "cli_error" {
		t.Fatalf("unexpected fingerprint 2: %v", fp2)
	}
	if fp1[3] == fp2[3] {
		t.Fatalf("distinct errors collapsed to same fingerprint: %v vs %v", fp1, fp2)
	}

	// Verify all 6 expected ToolError categories were emitted as mercury.cli.tool_error metrics.
	metrics := collectMetrics(events)
	seenCategories := map[string]bool{}
	for _, m := range metrics {
		if m.Name != "mercury.cli.tool_error" {
			continue
		}
		if m.Attributes["command"].AsString() != "mercury editor build" {
			t.Errorf("unexpected command attr on tool_error: %q", m.Attributes["command"].AsString())
		}
		if m.Attributes["platform"].AsString() != NormalizedPlatform() ||
			m.Attributes["os.name"].AsString() != NormalizedOSName() ||
			m.Attributes["device.arch"].AsString() != NormalizedArch() {
			t.Errorf("missing normalized platform attrs on tool_error: %+v", m.Attributes)
		}
		seenCategories[m.Attributes["error_category"].AsString()] = true
	}
	for _, tc := range expectedCases {
		if !seenCategories[tc.want] {
			t.Errorf("missing mercury.cli.tool_error metric for category %q (seen: %+v)", tc.want, seenCategories)
		}
	}
}

func TestHardenedPathScrubbingTmpAndProjectRoot(t *testing.T) {
	defer Shutdown()
	projRoot := filepath.Join(t.TempDir(), "SuperSecretGame")
	SetProjectRoot(projRoot)

	input := fmt.Sprintf(
		"open %s/Content/Maps/main.mmap failed; cache=/private/tmp/mercury-run-42/out.bin tmp=/tmp/build_99/a.o home=/Users/alice/docs auth=Bearer eyJhbGciOiJIUzI1NiJ9.payload res://tmp/keep.png",
		projRoot,
	)
	got := ScrubString(input, "", "/Users/alice")
	for _, forbidden := range []string{"SuperSecretGame", "/private/tmp", "/tmp/build_99", "/Users/alice", "eyJhbGciOiJIUzI1NiJ9"} {
		if strings.Contains(got, forbidden) {
			t.Errorf("ScrubString leaked %q in %q", forbidden, got)
		}
	}
	for _, required := range []string{"<project>/Content/Maps/main.mmap", "cache=<tmp>", "tmp=<tmp>", "home=~/docs", "Bearer [REDACTED]", "res://tmp/keep.png"} {
		if !strings.Contains(got, required) {
			t.Errorf("ScrubString missing %q in %q", required, got)
		}
	}
}

func TestMCPTransactionSkipPerToolTracingLogsAndCounters(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)
	t.Setenv("CI", "true")

	tr := &mockTransport{}
	ok, err := Init(Options{
		DSN:               DefaultSentryDSN,
		Preferences:       AllEnabled(),
		PreferencesLoaded: true,
		ConsentLoaded:     true,
		TracesSampleRate:  1.0,
		Transport:         tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init failed: ok=%v err=%v", ok, err)
	}

	// Long-lived `mercury mcp` must NOT start a cli.command latency transaction.
	mcpCtx, finishMCP := StartCommandTransaction(context.Background(), "mercury mcp")
	finishMCP(nil)
	if sentry.SpanFromContext(mcpCtx) != nil {
		t.Fatal("mercury mcp must not create a cli.command transaction")
	}

	// Normal command transaction propagates trace context, headers, logs, and metrics.
	txCtx, finishCmd := StartCommandTransaction(context.Background(), "mercury test")
	cmdSpan := sentry.SpanFromContext(txCtx)
	if cmdSpan == nil {
		t.Fatal("expected active cli.command transaction in txCtx")
	}
	headers := TraceHeaders(txCtx)
	if headers["sentry-trace"] == "" || headers["baggage"] == "" {
		t.Fatalf("expected non-empty sentry-trace and baggage headers, got %+v", headers)
	}
	RecordCommandUsage(txCtx, "mercury test", true, false)
	RecordSessionOutcome(txCtx, "ok")
	RecordTestRun(txCtx, "ok", true)
	RecordBenchRun(txCtx, "failed", false)
	LogWarn(txCtx, "cmake", "cmake configure failed at /private/tmp/build-1/CMakeLists.txt --token=sec999", map[string]string{
		"dir": "/tmp/secret-dir/out",
	})
	// Info logs must be dropped by BeforeSendLog.
	sentry.NewLogger(txCtx).Info().WithCtx(txCtx).Emit("noisy info log that must be dropped")
	finishCmd(nil)

	// Per-tool MCP transaction & counter.
	toolCtx, finishTool := StartMCPToolTransaction(context.Background(), "capture_viewport", "claude-code/1.0", "search")
	if h := TraceHeaders(toolCtx); h["sentry-trace"] == "" {
		t.Fatalf("expected sentry-trace header inside mcp.tool tx, got %+v", h)
	}
	RecordMCPToolCall(toolCtx, "capture_viewport", false, "play_not_ready", "claude-code/1.0", "search")
	finishTool(false, "play_not_ready")

	Flush(time.Second)
	events := tr.Events()

	var cmdTx, mcpTx *sentry.Event
	for _, ev := range events {
		if ev.Type != "transaction" {
			continue
		}
		switch ev.Transaction {
		case "mercury mcp":
			t.Fatal("mercury mcp must never emit a cli.command transaction")
		case "mercury test":
			cmdTx = ev
		case "mcp.capture_viewport":
			mcpTx = ev
		}
	}
	if cmdTx == nil {
		t.Fatal("expected cli.command transaction for mercury test")
	}
	if cmdTx.Tags["platform"] != NormalizedPlatform() || cmdTx.Tags["os.name"] != NormalizedOSName() || cmdTx.Tags["device.arch"] != NormalizedArch() {
		t.Errorf("missing normalized platform tags on cmdTx: %+v", cmdTx.Tags)
	}
	if mcpTx == nil {
		t.Fatal("expected mcp.tool transaction for capture_viewport")
	}
	if mcpTx.Tags["client"] != "claude-code" || mcpTx.Tags["mode"] != "search" || mcpTx.Tags["ok"] != "false" || mcpTx.Tags["error_category"] != "play_not_ready" {
		t.Errorf("unexpected mcp.tool tags: %+v", mcpTx.Tags)
	}

	// Check logs: only warn/error allowed, correlated to cmdSpan.TraceID, scrubbed.
	logs := collectLogs(events)
	if len(logs) != 1 {
		t.Fatalf("expected exactly 1 scrubbed warn log (info dropped), got %d: %+v", len(logs), logs)
	}
	lg := logs[0]
	if lg.TraceID != cmdSpan.TraceID {
		t.Errorf("log TraceID=%s, want cmdSpan TraceID=%s", lg.TraceID, cmdSpan.TraceID)
	}
	if strings.Contains(lg.Body, "/private/tmp") || strings.Contains(lg.Body, "sec999") {
		t.Errorf("log body not scrubbed: %q", lg.Body)
	}
	if strings.Contains(lg.Attributes["dir"].AsString(), "/tmp/secret-dir") {
		t.Errorf("log attribute not scrubbed: %q", lg.Attributes["dir"].AsString())
	}

	// Check metrics: command.used (with caller=ci & trace correlation), session, test.run, bench.run, mcp.tool.
	metricsByName := map[string]sentry.Metric{}
	for _, m := range collectMetrics(events) {
		metricsByName[m.Name] = m
	}
	if m, ok := metricsByName["mercury.cli.command.used"]; !ok {
		t.Error("missing mercury.cli.command.used metric")
	} else {
		if m.Attributes["caller"].AsString() != "ci" {
			t.Errorf("expected caller=ci, got %q", m.Attributes["caller"].AsString())
		}
		if m.Attributes["platform"].AsString() != NormalizedPlatform() || m.Attributes["os.name"].AsString() != NormalizedOSName() || m.Attributes["device.arch"].AsString() != NormalizedArch() {
			t.Errorf("missing normalized platform attrs on command.used: %+v", m.Attributes)
		}
		if m.TraceID != cmdSpan.TraceID {
			t.Errorf("command.used TraceID=%s, want %s", m.TraceID, cmdSpan.TraceID)
		}
	}
	if m, ok := metricsByName["mercury.cli.session"]; !ok {
		t.Error("missing mercury.cli.session metric")
	} else if m.TraceID != cmdSpan.TraceID || m.Attributes["os.name"].AsString() != NormalizedOSName() {
		t.Errorf("unexpected mercury.cli.session metric: %+v", m)
	}
	if m, ok := metricsByName["mercury.cli.test.run"]; !ok {
		t.Error("missing mercury.cli.test.run metric")
	} else if m.Attributes["outcome"].AsString() != "ok" || !m.Attributes["native_cpp"].AsBool() {
		t.Errorf("unexpected mercury.cli.test.run attrs: %+v", m.Attributes)
	}
	if m, ok := metricsByName["mercury.cli.bench.run"]; !ok {
		t.Error("missing mercury.cli.bench.run metric")
	} else if m.Attributes["outcome"].AsString() != "failed" || m.Attributes["native_cpp"].AsBool() {
		t.Errorf("unexpected mercury.cli.bench.run attrs: %+v", m.Attributes)
	}
	if m, ok := metricsByName["mercury.mcp.tool"]; !ok {
		t.Error("missing mercury.mcp.tool metric")
	} else if m.Attributes["tool"].AsString() != "capture_viewport" ||
		m.Attributes["ok"].AsBool() ||
		m.Attributes["error_category"].AsString() != "play_not_ready" ||
		m.Attributes["client"].AsString() != "claude-code" ||
		m.Attributes["mode"].AsString() != "search" {
		t.Errorf("unexpected mercury.mcp.tool attrs: %+v", m.Attributes)
	}

	// Verify LogError is strictly blocked when DO_NOT_TRACK=1 or CrashReports=false.
	t.Setenv("DO_NOT_TRACK", "1")
	LogError(txCtx, "rpc", "must be blocked by DO_NOT_TRACK", nil)
	Flush(time.Second)
	if len(collectLogs(tr.Events())) != 1 {
		t.Fatalf("DO_NOT_TRACK=1 failed to block structured Sentry log")
	}
}

func TestAnonymousInstallDIDAndPolicyV5(t *testing.T) {
	defer Shutdown()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	t.Setenv("MERCURY_SENTRY_DSN", DefaultSentryDSN)

	if CurrentPrivacyPolicyVersion != 5 {
		t.Fatalf("expected CurrentPrivacyPolicyVersion=5, got %d", CurrentPrivacyPolicyVersion)
	}

	// Declining telemetry must NOT persist a DID.
	declinedDir := t.TempDir()
	var stderr bytes.Buffer
	declined := PromptConsent(declinedDir, strings.NewReader("n\nn\n"), &stderr)
	if declined.DID != "" {
		t.Fatalf("declined consent must not persist DID, got %q", declined.DID)
	}

	// Opting in persists a random UUIDv4 DID and preserves it across subsequent saves.
	optInDir := t.TempDir()
	st := PromptConsent(optInDir, strings.NewReader("y\nn\n"), &stderr)
	if len(st.DID) != 36 || strings.Count(st.DID, "-") != 4 {
		t.Fatalf("expected UUIDv4 DID on opt-in, got %q", st.DID)
	}
	origDID := st.DID
	st.ProductUsage = false
	if err := SaveConsent(optInDir, st); err != nil {
		t.Fatal(err)
	}
	reloaded, err := LoadConsentFresh(optInDir)
	if err != nil || reloaded.DID != origDID {
		t.Fatalf("expected DID %q to persist across SaveConsent, got %q (err=%v)", origDID, reloaded.DID, err)
	}

	// Init attaches ONLY User{ID: SHA-256("mercury-cli-did-v1:" + did)} on scope.
	tr := &mockTransport{}
	ok, err := Init(Options{
		ConfigDir: optInDir,
		DSN:       DefaultSentryDSN,
		Transport: tr,
	})
	if err != nil || !ok {
		t.Fatalf("Init failed: ok=%v err=%v", ok, err)
	}
	CaptureError(errors.New("unexpected backend storage failure"), nil)
	Flush(time.Second)

	sum := sha256.Sum256([]byte("mercury-cli-did-v1:" + origDID))
	wantHash := hex.EncodeToString(sum[:])
	if got := HashedInstallID(origDID); got != wantHash {
		t.Fatalf("HashedInstallID = %q, want %q", got, wantHash)
	}

	events := tr.Events()
	if len(events) == 0 {
		t.Fatal("expected captured error event")
	}
	u := events[0].User
	if u.ID != wantHash {
		t.Fatalf("event User.ID = %q, want %q", u.ID, wantHash)
	}
	if u.Email != "" || u.Username != "" || u.IPAddress != "" || u.Name != "" || len(u.Data) != 0 {
		t.Fatalf("event User must contain ONLY ID, got %+v", u)
	}

	// scrubEvent strips any accidental PII fields while preserving User.ID.
	ev := sentry.NewEvent()
	ev.User = sentry.User{
		ID:        wantHash,
		Email:     "alice@example.com",
		Username:  "alice",
		IPAddress: "1.2.3.4",
		Name:      "Alice",
		Data:      map[string]string{"foo": "bar"},
	}
	scrubEvent(ev, nil)
	if ev.User.ID != wantHash || ev.User.Email != "" || ev.User.Username != "" || ev.User.IPAddress != "" || ev.User.Name != "" || ev.User.Data != nil {
		t.Fatalf("scrubEvent did not strip non-ID User fields: %+v", ev.User)
	}

	// Sanity check platform normalizer helpers match runtime.
	if NormalizedPlatform() != runtime.GOOS+"/"+runtime.GOARCH {
		t.Fatalf("NormalizedPlatform() = %q", NormalizedPlatform())
	}
	_ = attribute.String("k", "v")
}
