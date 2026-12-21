// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package feedback

import (
	"context"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"runtime"
	"strings"
	"sync/atomic"
	"testing"
	"time"
	"unicode/utf8"

	"git.smadhur.dev/mercury/cli/internal/telemetry"
)

func dsnForServer(t *testing.T, srv *httptest.Server) string {
	t.Helper()
	u, err := url.Parse(srv.URL)
	if err != nil {
		t.Fatal(err)
	}
	return u.Scheme + "://publickey@" + u.Host + "/42"
}

func optInFeedback(t *testing.T, cfgDir string) {
	t.Helper()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")
	st := telemetry.ConsentState{
		Prompted:      true,
		PolicyVersion: telemetry.CurrentPrivacyPolicyVersion,
		AgentFeedback: true,
	}
	if err := telemetry.SaveConsent(cfgDir, st); err != nil {
		t.Fatal(err)
	}
}

func TestEnvelopeFormatScrubbingPrefixStripAndLocalLog(t *testing.T) {
	ResetRateLimitState()
	cfgDir := t.TempDir()
	optInFeedback(t, cfgDir)

	var gotPath, gotContentType, gotAuth string
	var gotBody []byte
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotPath = r.URL.Path
		gotContentType = r.Header.Get("Content-Type")
		gotAuth = r.Header.Get("X-Sentry-Auth")
		gotBody, _ = io.ReadAll(r.Body)
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()

	dsn := dsnForServer(t, srv)
	res, err := Send(context.Background(), Report{
		Category:   "missing_capability",
		Summary:    "No tool to bake navmesh in /Users/alice/secret_game --token=tok123",
		Details:    "Tried in /Users/alice/secret_game/Content and /Users/alice/notes with https://user:pass@example.com/?token=abc",
		Suggestion: "Add bake_navmesh under /Users/alice",
		Tool:       "mcp__mercury__apply_scene_operations",
		Outcome:    "blocked",
	}, Options{
		Source:        "mcp",
		Client:        "claude-code",
		ConfigDir:     cfgDir,
		DSN:           dsn,
		HomeDir:       "/Users/alice",
		ProjectRoot:   "/Users/alice/secret_game",
		Token:         "tok123",
		EditorVersion: "1.0.5",
	})
	if err != nil {
		t.Fatalf("Send failed: %v", err)
	}
	if !res.Sent || res.EventID == "" || res.HTTPStatus != 200 {
		t.Fatalf("unexpected result: %+v", res)
	}
	if gotPath != "/api/42/envelope/" {
		t.Fatalf("envelope path = %q, want /api/42/envelope/", gotPath)
	}
	if gotContentType != "application/x-sentry-envelope" {
		t.Fatalf("Content-Type = %q", gotContentType)
	}
	if !strings.Contains(gotAuth, "Sentry sentry_version=7") || !strings.Contains(gotAuth, "sentry_key=publickey") {
		t.Fatalf("unexpected X-Sentry-Auth header: %q", gotAuth)
	}

	// Verify 3-line Sentry envelope structure and exact item byte length.
	lines := strings.Split(strings.TrimSuffix(string(gotBody), "\n"), "\n")
	if len(lines) != 3 {
		t.Fatalf("expected 3 envelope lines, got %d:\n%s", len(lines), string(gotBody))
	}
	var envHdr map[string]any
	if err := json.Unmarshal([]byte(lines[0]), &envHdr); err != nil {
		t.Fatalf("invalid envelope header: %v", err)
	}
	if envHdr["event_id"] != res.EventID || envHdr["dsn"] != dsn || envHdr["sent_at"] == "" || envHdr["sdk"] == nil {
		t.Fatalf("unexpected envelope header: %+v", envHdr)
	}
	var itemHdr struct {
		Type        string `json:"type"`
		ContentType string `json:"content_type"`
		Length      int    `json:"length"`
	}
	if err := json.Unmarshal([]byte(lines[1]), &itemHdr); err != nil {
		t.Fatalf("invalid item header: %v", err)
	}
	if itemHdr.Type != "feedback" || itemHdr.ContentType != "application/json" || itemHdr.Length != len(lines[2]) {
		t.Fatalf("item header mismatch: %+v vs payload len %d", itemHdr, len(lines[2]))
	}

	var payload Payload
	if err := json.Unmarshal([]byte(lines[2]), &payload); err != nil {
		t.Fatalf("invalid item payload: %v", err)
	}
	if payload.EventID != res.EventID || payload.Tags["feedback.category"] != "missing_capability" ||
		payload.Tags["feedback.tool"] != "apply_scene_operations" ||
		payload.Tags["feedback.client"] != "claude-code" ||
		payload.Tags["feedback.source"] != "mcp" ||
		payload.Tags["feedback.outcome"] != "blocked" ||
		payload.Tags["editor_version"] != "1.0.5" {
		t.Fatalf("unexpected payload metadata/tags: %+v", payload)
	}

	msg, _ := payload.Contexts["feedback"]["message"].(string)
	if utf8.RuneCountInString(msg) > MaxMessageRunes {
		t.Fatalf("message exceeded %d runes", MaxMessageRunes)
	}
	for _, forbidden := range []string{"/Users/alice", "secret_game", "tok123", "user:pass", "=abc"} {
		if strings.Contains(msg, forbidden) {
			t.Fatalf("scrubbing missed %q in message:\n%s", forbidden, msg)
		}
	}
	if !strings.Contains(msg, "<project>") || !strings.Contains(msg, "~") || !strings.Contains(msg, "[REDACTED]") {
		t.Fatalf("expected scrubbed placeholders in message:\n%s", msg)
	}

	// Verify local feedback.jsonl exists with mode 0600 and holds the record.
	info, err := os.Stat(RecordPath(cfgDir))
	if err != nil {
		t.Fatalf("stat feedback.jsonl: %v", err)
	}
	if runtime.GOOS != "windows" && info.Mode().Perm() != 0o600 {
		t.Fatalf("feedback.jsonl perm = %o, want 0600", info.Mode().Perm())
	}
	recs, err := ListRecords(cfgDir)
	if err != nil || len(recs) != 1 || recs[0].EventID != res.EventID || recs[0].Tool != "apply_scene_operations" {
		t.Fatalf("unexpected records: %+v err=%v", recs, err)
	}
}

func TestValidationAndMessageCap(t *testing.T) {
	cfgDir := t.TempDir()
	optInFeedback(t, cfgDir)

	if _, err := Send(context.Background(), Report{Category: "bogus", Summary: "x"}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for invalid category")
	}
	if _, err := Send(context.Background(), Report{Category: "bug", Summary: ""}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for empty summary")
	}
	if _, err := Send(context.Background(), Report{Category: "bug", Summary: strings.Repeat("a", MaxSummaryRunes+1)}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for summary > 200 chars")
	}
	if _, err := Send(context.Background(), Report{Category: "bug", Summary: "ok", Details: strings.Repeat("d", MaxDetailsRunes+1)}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for details > 2500 chars")
	}
	if _, err := Send(context.Background(), Report{Category: "bug", Summary: "ok", Suggestion: strings.Repeat("s", MaxSuggestionRunes+1)}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for suggestion > 1000 chars")
	}
	if _, err := Send(context.Background(), Report{Category: "bug", Summary: "ok", Tool: strings.Repeat("t", MaxToolRunes+1)}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for tool > 100 chars")
	}
	if _, err := Send(context.Background(), Report{Category: "bug", Summary: "ok", Outcome: "unknown"}, Options{ConfigDir: cfgDir, DryRun: true}); err == nil {
		t.Fatal("expected error for invalid outcome")
	}

	// Max valid lengths still keep composed message <= 4096 runes.
	res, err := Send(context.Background(), Report{
		Category:   "bug",
		Summary:    strings.Repeat("a", MaxSummaryRunes),
		Details:    strings.Repeat("b", MaxDetailsRunes),
		Suggestion: strings.Repeat("c", MaxSuggestionRunes),
		Tool:       strings.Repeat("d", MaxToolRunes),
		Outcome:    "worked_around",
	}, Options{ConfigDir: cfgDir, DryRun: true})
	if err != nil {
		t.Fatalf("max-length dry run failed: %v", err)
	}
	msg := res.Payload.Contexts["feedback"]["message"].(string)
	if n := utf8.RuneCountInString(msg); n > MaxMessageRunes {
		t.Fatalf("composed message rune count = %d, want <= %d", n, MaxMessageRunes)
	}
}

func TestHTTPStatuses429_5xxAndTimeoutNeverReportSent(t *testing.T) {
	ResetRateLimitState()
	cfgDir := t.TempDir()
	optInFeedback(t, cfgDir)

	// 1. 429 with Retry-After header.
	var hits429 atomic.Int32
	srv429 := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		hits429.Add(1)
		w.Header().Set("Retry-After", "120")
		w.WriteHeader(http.StatusTooManyRequests)
	}))
	defer srv429.Close()

	now := time.Date(2026, 12, 14, 12, 0, 0, 0, time.UTC)
	res429, err := Send(context.Background(), Report{Category: "bug", Summary: "rate limit test"}, Options{
		ConfigDir: cfgDir,
		DSN:       dsnForServer(t, srv429),
		Now:       func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("429 should return nil error with Sent=false, got err=%v", err)
	}
	if res429.Sent || res429.Reason != "rate_limited" || res429.RetryAfterSecs != 120 {
		t.Fatalf("unexpected 429 result: %+v", res429)
	}
	// Immediate second call during Retry-After must not hit the server again.
	res429Again, err := Send(context.Background(), Report{Category: "bug", Summary: "second during retry-after"}, Options{
		ConfigDir: cfgDir,
		DSN:       dsnForServer(t, srv429),
		Now:       func() time.Time { return now.Add(10 * time.Second) },
	})
	if err != nil || res429Again.Sent || res429Again.Reason != "rate_limited" || hits429.Load() != 1 {
		t.Fatalf("expected cooldown to block second request: res=%+v hits=%d err=%v", res429Again, hits429.Load(), err)
	}

	// 2. 500 server error -> Sent=false and no record written.
	srv500 := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusInternalServerError)
	}))
	defer srv500.Close()
	res500, err := Send(context.Background(), Report{Category: "bug", Summary: "500 test"}, Options{
		ConfigDir: cfgDir,
		DSN:       dsnForServer(t, srv500),
	})
	if err == nil || res500.Sent || res500.HTTPStatus != 500 {
		t.Fatalf("expected 500 failure with Sent=false, got res=%+v err=%v", res500, err)
	}

	// 3. Timeout -> Sent=false and no record written.
	srvSlow := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		time.Sleep(300 * time.Millisecond)
		w.WriteHeader(http.StatusOK)
	}))
	defer srvSlow.Close()
	resSlow, err := Send(context.Background(), Report{Category: "bug", Summary: "timeout test"}, Options{
		ConfigDir:  cfgDir,
		DSN:        dsnForServer(t, srvSlow),
		HTTPClient: &http.Client{Timeout: 50 * time.Millisecond},
	})
	if err == nil || resSlow.Sent {
		t.Fatalf("expected timeout failure with Sent=false, got res=%+v err=%v", resSlow, err)
	}

	recs, _ := ListRecords(cfgDir)
	if len(recs) != 0 {
		t.Fatalf("failed uploads must not write to feedback.jsonl, got %d records", len(recs))
	}
}

func TestDeduplicationAndDailyCap(t *testing.T) {
	ResetRateLimitState()
	cfgDir := t.TempDir()
	optInFeedback(t, cfgDir)

	var hits atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		hits.Add(1)
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()
	dsn := dsnForServer(t, srv)

	curTime := time.Date(2026, 12, 14, 12, 0, 0, 0, time.UTC)
	nowFn := func() time.Time { return curTime }

	// First send succeeds.
	r1, err := Send(context.Background(), Report{
		Category: "docs",
		Tool:     "capture_viewport",
		Summary:  "Missing docs for preset=top.",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !r1.Sent {
		t.Fatalf("first send failed: res=%+v err=%v", r1, err)
	}

	// Normalized duplicate (different case, extra whitespace, punctuation) within 7 days is skipped.
	curTime = curTime.Add(3 * 24 * time.Hour)
	rDup, err := Send(context.Background(), Report{
		Category: "docs",
		Tool:     "mcp__mercury__capture_viewport",
		Summary:  "  missing   docs for preset=top! ",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || rDup.Sent || rDup.Reason != "duplicate" {
		t.Fatalf("expected duplicate skip, got res=%+v err=%v", rDup, err)
	}
	if hits.Load() != 1 {
		t.Fatalf("duplicate should not hit server, hits=%d", hits.Load())
	}

	// After 7 days, the same report is allowed again.
	curTime = curTime.Add(5 * 24 * time.Hour) // total +8 days
	rAfter, err := Send(context.Background(), Report{
		Category: "docs",
		Tool:     "capture_viewport",
		Summary:  "Missing docs for preset=top.",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !rAfter.Sent {
		t.Fatalf("expected send after 7 days to succeed: res=%+v err=%v", rAfter, err)
	}

	// Daily cap: 1 sent today already, send 9 more unique reports -> 10th total succeeds, 11th hits daily_limit.
	for i := 0; i < DailyLimit-1; i++ {
		r, err := Send(context.Background(), Report{
			Category: "idea",
			Summary:  "Unique idea #" + string(rune('A'+i)),
		}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
		if err != nil || !r.Sent {
			t.Fatalf("report %d failed: res=%+v err=%v", i, r, err)
		}
	}
	rCap, err := Send(context.Background(), Report{
		Category: "idea",
		Summary:  "One too many today",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || rCap.Sent || rCap.Reason != "daily_limit" {
		t.Fatalf("expected daily_limit on 11th report, got res=%+v err=%v", rCap, err)
	}
}

func TestFuzzyParaphrasedDeduplicationAndRecentSummaries(t *testing.T) {
	ResetRateLimitState()
	cfgDir := t.TempDir()
	optInFeedback(t, cfgDir)

	var hits atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		hits.Add(1)
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()
	dsn := dsnForServer(t, srv)

	curTime := time.Date(2026, 12, 14, 12, 0, 0, 0, time.UTC)
	nowFn := func() time.Time { return curTime }

	// 1. Original report is accepted.
	r1, err := Send(context.Background(), Report{
		Category: "missing_capability",
		Tool:     "inspect_asset",
		Summary:  "Missing tool to inspect shader uniforms on a material",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !r1.Sent {
		t.Fatalf("initial send failed: res=%+v err=%v", r1, err)
	}

	// 2. LLM-paraphrased duplicate in same category within 7 days is blocked,
	// even if tool name is omitted or differs, and surfaces duplicate_of + recent_reports.
	curTime = curTime.Add(24 * time.Hour)
	rParaphrase, err := Send(context.Background(), Report{
		Category: "missing_capability",
		Summary:  "No tool available to inspect material shader uniforms",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || rParaphrase.Sent || rParaphrase.Reason != "duplicate" {
		t.Fatalf("expected paraphrased duplicate to be skipped, got res=%+v err=%v", rParaphrase, err)
	}
	if hits.Load() != 1 {
		t.Fatalf("paraphrased duplicate must not hit server, hits=%d", hits.Load())
	}
	if rParaphrase.DuplicateOf == nil || rParaphrase.DuplicateOf.Summary != "Missing tool to inspect shader uniforms on a material" {
		t.Fatalf("expected DuplicateOf to point to original summary, got %+v", rParaphrase.DuplicateOf)
	}
	if len(rParaphrase.RecentReports) != 1 || rParaphrase.RecentReports[0].Summary != rParaphrase.DuplicateOf.Summary {
		t.Fatalf("expected RecentReports to surface compact recent summary, got %+v", rParaphrase.RecentReports)
	}

	// 3. Another paraphrased pair with snake_case vs spaces.
	rPlay1, err := Send(context.Background(), Report{
		Category: "bug",
		Tool:     "play_start",
		Summary:  "play_start times out before play mode is ready",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !rPlay1.Sent {
		t.Fatalf("play_start report failed: res=%+v err=%v", rPlay1, err)
	}
	rPlay2, err := Send(context.Background(), Report{
		Category: "bug",
		Summary:  "play start command times out while waiting for play mode ready",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || rPlay2.Sent || rPlay2.Reason != "duplicate" {
		t.Fatalf("expected snake_case/paraphrased duplicate to be skipped, got res=%+v err=%v", rPlay2, err)
	}

	// 4. Same summary in a DIFFERENT category is allowed.
	rDiffCat, err := Send(context.Background(), Report{
		Category: "docs",
		Summary:  "No tool available to inspect material shader uniforms",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !rDiffCat.Sent {
		t.Fatalf("same summary in different category should be allowed: res=%+v err=%v", rDiffCat, err)
	}

	// 5. Distinct issue in the SAME category is allowed (no false positive).
	rDistinct, err := Send(context.Background(), Report{
		Category: "missing_capability",
		Summary:  "Add batch audio import command for wav and ogg files",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !rDistinct.Sent {
		t.Fatalf("distinct summary in same category should be allowed: res=%+v err=%v", rDistinct, err)
	}

	// 6. After 7 days, the paraphrased report is allowed again.
	curTime = curTime.Add(7 * 24 * time.Hour)
	rExpired, err := Send(context.Background(), Report{
		Category: "missing_capability",
		Summary:  "No tool available to inspect material shader uniforms",
	}, Options{ConfigDir: cfgDir, DSN: dsn, Now: nowFn})
	if err != nil || !rExpired.Sent {
		t.Fatalf("expected paraphrased report after 7-day window to succeed, got res=%+v err=%v", rExpired, err)
	}
}
