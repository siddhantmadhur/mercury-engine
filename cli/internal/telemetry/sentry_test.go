// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package telemetry

import (
	"bytes"
	"context"
	"errors"
	"os"
	"strings"
	"sync"
	"testing"
	"time"

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"github.com/getsentry/sentry-go"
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
	offBytes := []byte(`{"prompted":true,"enabled":false,"policy_version":3,"agent_feedback":false}`)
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
