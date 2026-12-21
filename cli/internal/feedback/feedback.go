// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package feedback validates, scrubs, rate-limits, logs, and uploads opt-in AI
// agent feedback reports to Sentry's User Feedback inbox via Sentry Envelopes.
package feedback

import (
	"bufio"
	"bytes"
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode"
	"unicode/utf8"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"git.smadhur.dev/mercury/cli/internal/version"
	"github.com/getsentry/sentry-go"
)

const (
	MaxSummaryRunes    = 200
	MaxDetailsRunes    = 2500
	MaxSuggestionRunes = 1000
	MaxToolRunes       = 100
	MaxMessageRunes    = 4096

	DedupWindow          = 7 * 24 * time.Hour
	DailyLimit           = 10
	DefaultUploadTimeout = 5 * time.Second

	// FuzzyDedupThreshold is the minimum Jaccard similarity on normalized
	// stopword-filtered summary tokens to treat two same-category reports
	// within DedupWindow as paraphrased duplicates.
	FuzzyDedupThreshold = 0.55
	minFuzzyDedupTokens = 3

	RecordFilename = "feedback.jsonl"
)

// ValidCategories lists the allowed feedback report categories.
var ValidCategories = []string{
	"missing_capability",
	"bug",
	"confusing",
	"docs",
	"idea",
	"praise",
}

// ValidOutcomes lists the allowed feedback outcome values (optional).
var ValidOutcomes = []string{
	"blocked",
	"worked_around",
	"completed",
}

// Report contains the caller-supplied fields for one feedback report.
type Report struct {
	Category   string `json:"category"`
	Summary    string `json:"summary"`
	Details    string `json:"details,omitempty"`
	Suggestion string `json:"suggestion,omitempty"`
	Tool       string `json:"tool,omitempty"`
	Outcome    string `json:"outcome,omitempty"`
}

// Options configures feedback validation, scrubbing, rate limiting, and upload.
type Options struct {
	Source        string // "mcp" or "cli"
	Client        string // client identity label (e.g. "claude-code", "mercury-cli")
	ConfigDir     string // defaults to telemetry.DefaultConfigDir()
	DSN           string // defaults to telemetry.ResolveDSN("")
	Environment   string // optional override
	Release       string // optional override
	ProjectRoot   string // optional override; auto-detected from CWD if empty
	HomeDir       string // optional override for tests
	Token         string // optional override for tests
	EditorVersion string // optional override; best-effort read from live instance if empty
	InstancesDir  string // optional override for tests
	DryRun        bool
	HTTPClient    *http.Client
	Now           func() time.Time
}

// Payload is the JSON body placed inside the Sentry feedback envelope item.
type Payload struct {
	Type        string                    `json:"type"`
	EventID     string                    `json:"event_id"`
	Timestamp   float64                   `json:"timestamp"`
	Platform    string                    `json:"platform"`
	Level       string                    `json:"level"`
	Release     string                    `json:"release"`
	Environment string                    `json:"environment"`
	Tags        map[string]string         `json:"tags"`
	Contexts    map[string]map[string]any `json:"contexts"`
}

// Record is one line persisted to ~/.config/mercury/feedback.jsonl after a
// feedback report has been accepted (2xx) by Sentry.
type Record struct {
	EventID       string    `json:"event_id"`
	SentAt        time.Time `json:"sent_at"`
	Category      string    `json:"category"`
	Summary       string    `json:"summary"`
	Details       string    `json:"details,omitempty"`
	Suggestion    string    `json:"suggestion,omitempty"`
	Tool          string    `json:"tool,omitempty"`
	Outcome       string    `json:"outcome,omitempty"`
	Source        string    `json:"source"`
	Client        string    `json:"client,omitempty"`
	CLIVersion    string    `json:"cli_version"`
	EditorVersion string    `json:"editor_version,omitempty"`
	Platform      string    `json:"platform"`
	DedupKey      string    `json:"dedup_key"`
}

// RecentSummary is a compact summary of a recently submitted feedback report,
// surfaced in `mercury feedback status` and duplicate/hint responses.
type RecentSummary struct {
	SentAt   time.Time `json:"sent_at"`
	Category string    `json:"category"`
	Tool     string    `json:"tool,omitempty"`
	Summary  string    `json:"summary"`
}

// Result describes the outcome of Send.
type Result struct {
	Sent           bool            `json:"sent"`
	DryRun         bool            `json:"dry_run,omitempty"`
	EventID        string          `json:"event_id,omitempty"`
	Reason         string          `json:"reason,omitempty"`
	HTTPStatus     int             `json:"http_status,omitempty"`
	RetryAfterSecs int             `json:"retry_after_secs,omitempty"`
	EnvelopeURL    string          `json:"envelope_url,omitempty"`
	Payload        *Payload        `json:"payload,omitempty"`
	Report         *Report         `json:"report,omitempty"`
	DuplicateOf    *RecentSummary  `json:"duplicate_of,omitempty"`
	RecentReports  []RecentSummary `json:"recent_reports,omitempty"`
}

var (
	mcpToolPrefixRe = regexp.MustCompile(`^(?:mcp__[^_]+__|mcp_[a-zA-Z0-9-]+_)`)

	retryMu         sync.Mutex
	retryAfterByURL = map[string]time.Time{}
)

// ResetRateLimitState clears any in-process 429 Retry-After cooldowns (for tests).
func ResetRateLimitState() {
	retryMu.Lock()
	clear(retryAfterByURL)
	retryMu.Unlock()
}

// RecordPath returns the path to the local feedback JSONL record file.
func RecordPath(configDir string) string {
	if strings.TrimSpace(configDir) == "" {
		configDir = telemetry.DefaultConfigDir()
	}
	return filepath.Join(configDir, RecordFilename)
}

// ListRecords reads all locally recorded sent feedback reports from
// <configDir>/feedback.jsonl. A missing file returns an empty slice and nil error.
func ListRecords(configDir string) ([]Record, error) {
	path := RecordPath(configDir)
	f, err := os.Open(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, nil
		}
		return nil, err
	}
	defer f.Close()

	var records []Record
	scanner := bufio.NewScanner(f)
	scanner.Buffer(make([]byte, 0, 16*1024), 1024*1024)
	for scanner.Scan() {
		line := strings.TrimSpace(scanner.Text())
		if line == "" {
			continue
		}
		var rec Record
		if err := json.Unmarshal([]byte(line), &rec); err != nil {
			continue
		}
		records = append(records, rec)
	}
	if err := scanner.Err(); err != nil {
		return nil, err
	}
	return records, nil
}

// Send validates, scrubs, rate-limits, and submits a feedback report to Sentry.
// When opts.DryRun is false, consent is checked fresh via telemetry.AgentFeedbackAllowed.
func Send(ctx context.Context, report Report, opts Options) (Result, error) {
	nowFn := opts.Now
	if nowFn == nil {
		nowFn = time.Now
	}
	now := nowFn().UTC()

	if !opts.DryRun && !telemetry.AgentFeedbackAllowed(opts.ConfigDir) {
		return Result{
			Sent:   false,
			Reason: "agent_feedback_off",
		}, nil
	}

	cleaned, err := validateAndNormalize(report)
	if err != nil {
		return Result{Sent: false, Reason: "invalid_report"}, err
	}

	home := opts.HomeDir
	if home == "" {
		home, _ = os.UserHomeDir()
	}
	token := opts.Token
	if token == "" {
		token = os.Getenv("MERCURY_TOKEN")
	}
	projectRoot := strings.TrimSpace(opts.ProjectRoot)
	if projectRoot == "" {
		projectRoot = detectProjectRoot()
	}

	cleaned.Summary = scrubText(cleaned.Summary, projectRoot, token, home)
	cleaned.Details = scrubText(cleaned.Details, projectRoot, token, home)
	cleaned.Suggestion = scrubText(cleaned.Suggestion, projectRoot, token, home)
	cleaned.Tool = scrubText(cleaned.Tool, projectRoot, token, home)

	// Re-check rune limits after scrubbing (in case replacement expanded a path).
	cleaned.Summary = truncateRunes(cleaned.Summary, MaxSummaryRunes)
	cleaned.Details = truncateRunes(cleaned.Details, MaxDetailsRunes)
	cleaned.Suggestion = truncateRunes(cleaned.Suggestion, MaxSuggestionRunes)
	cleaned.Tool = truncateRunes(cleaned.Tool, MaxToolRunes)

	source := strings.ToLower(strings.TrimSpace(opts.Source))
	if source != "mcp" && source != "cli" {
		source = "cli"
	}
	client := strings.TrimSpace(opts.Client)
	if client != "" {
		client = truncateRunes(scrubText(client, projectRoot, token, home), 100)
	}

	info := version.Current()
	editorVer := strings.TrimSpace(opts.EditorVersion)
	if editorVer == "" {
		editorVer = detectRunningEditorVersion(opts.InstancesDir)
	}

	eventID := newEventID()
	release := opts.Release
	if strings.TrimSpace(release) == "" {
		release = telemetry.DefaultRelease(info)
	}
	env := telemetry.ResolveEnvironment(opts.Environment, info)

	payload := buildPayload(eventID, now, cleaned, source, client, info, editorVer, release, env)

	dsnStr := telemetry.ResolveDSN(opts.DSN)
	parsedDSN, envelopeURL, err := parseEnvelopeDSN(dsnStr)
	if err != nil {
		return Result{Sent: false, Reason: "invalid_dsn"}, err
	}

	if opts.DryRun {
		return Result{
			Sent:        false,
			DryRun:      true,
			EventID:     eventID,
			Reason:      "dry_run",
			EnvelopeURL: envelopeURL,
			Payload:     &payload,
			Report:      &cleaned,
		}, nil
	}

	dedupKey := buildDedupKey(cleaned.Category, cleaned.Tool, cleaned.Summary)
	candidateTokens := summaryTokenSet(cleaned.Summary)

	// Enforce 7-day deduplication (exact + fuzzy Jaccard token overlap for
	// matching category) and 10/day cap using local feedback.jsonl.
	records, err := ListRecords(opts.ConfigDir)
	if err != nil {
		return Result{Sent: false, Reason: "record_read_error"}, err
	}
	dailyCount := 0
	var matchedDup *Record
	for i := range records {
		rec := records[i]
		age := now.Sub(rec.SentAt)
		if age >= 0 && age < 24*time.Hour {
			dailyCount++
		}
		if age < 0 || age >= DedupWindow {
			continue
		}
		recKey := rec.DedupKey
		if recKey == "" {
			recKey = buildDedupKey(rec.Category, rec.Tool, rec.Summary)
		}
		if recKey == dedupKey {
			cp := rec
			matchedDup = &cp
			break
		}
		if strings.EqualFold(strings.TrimSpace(rec.Category), cleaned.Category) &&
			isFuzzySummaryDuplicate(candidateTokens, summaryTokenSet(rec.Summary)) {
			cp := rec
			matchedDup = &cp
			break
		}
	}
	if matchedDup != nil {
		return Result{
			Sent:   false,
			Reason: "duplicate",
			Report: &cleaned,
			DuplicateOf: &RecentSummary{
				SentAt:   matchedDup.SentAt,
				Category: matchedDup.Category,
				Tool:     matchedDup.Tool,
				Summary:  matchedDup.Summary,
			},
			RecentReports: RecentSummaries(records, now, DedupWindow, 5),
		}, nil
	}
	if dailyCount >= DailyLimit {
		return Result{
			Sent:          false,
			Reason:        "daily_limit",
			Report:        &cleaned,
			RecentReports: RecentSummaries(records, now, 24*time.Hour, 5),
		}, nil
	}

	// Honor any active 429 Retry-After cooldown for this endpoint.
	if rem := activeRetryAfter(envelopeURL, now); rem > 0 {
		return Result{
			Sent:           false,
			Reason:         "rate_limited",
			HTTPStatus:     http.StatusTooManyRequests,
			RetryAfterSecs: rem,
			Report:         &cleaned,
		}, nil
	}

	envelopeBytes, err := encodeEnvelope(eventID, now, dsnStr, info.Version, payload)
	if err != nil {
		return Result{Sent: false, Reason: "encode_failed"}, err
	}

	httpClient := opts.HTTPClient
	if httpClient == nil {
		httpClient = &http.Client{Timeout: DefaultUploadTimeout}
	}
	if ctx == nil {
		ctx = context.Background()
	}
	reqCtx, cancel := context.WithTimeout(ctx, DefaultUploadTimeout)
	defer cancel()

	req, err := http.NewRequestWithContext(reqCtx, http.MethodPost, envelopeURL, bytes.NewReader(envelopeBytes))
	if err != nil {
		return Result{Sent: false, Reason: "request_failed"}, err
	}
	req.Header.Set("Content-Type", "application/x-sentry-envelope")
	req.Header.Set("User-Agent", "mercury-cli/"+info.Version)
	req.Header.Set("X-Sentry-Auth", buildSentryAuthHeader(parsedDSN, info.Version))

	resp, err := httpClient.Do(req)
	if err != nil {
		return Result{
			Sent:    false,
			EventID: eventID,
			Reason:  "upload_failed",
			Report:  &cleaned,
		}, fmt.Errorf("upload feedback: %w", err)
	}
	defer resp.Body.Close()
	_, _ = io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))

	if resp.StatusCode == http.StatusTooManyRequests {
		retrySecs := parseRetryAfter(resp.Header.Get("Retry-After"), now)
		if retrySecs <= 0 {
			retrySecs = 60
		}
		recordRetryAfter(envelopeURL, now.Add(time.Duration(retrySecs)*time.Second))
		return Result{
			Sent:           false,
			EventID:        eventID,
			Reason:         "rate_limited",
			HTTPStatus:     resp.StatusCode,
			RetryAfterSecs: retrySecs,
			Report:         &cleaned,
		}, nil
	}

	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return Result{
			Sent:       false,
			EventID:    eventID,
			Reason:     "upload_failed",
			HTTPStatus: resp.StatusCode,
			Report:     &cleaned,
		}, fmt.Errorf("sentry feedback upload returned HTTP %d", resp.StatusCode)
	}

	rec := Record{
		EventID:       eventID,
		SentAt:        now,
		Category:      cleaned.Category,
		Summary:       cleaned.Summary,
		Details:       cleaned.Details,
		Suggestion:    cleaned.Suggestion,
		Tool:          cleaned.Tool,
		Outcome:       cleaned.Outcome,
		Source:        source,
		Client:        client,
		CLIVersion:    info.Version,
		EditorVersion: editorVer,
		Platform:      info.Platform,
		DedupKey:      dedupKey,
	}
	if err := appendRecord(opts.ConfigDir, rec); err != nil {
		// Upload already succeeded; return sent=true while surfacing local log error if needed.
		return Result{
			Sent:        true,
			EventID:     eventID,
			HTTPStatus:  resp.StatusCode,
			EnvelopeURL: envelopeURL,
			Payload:     &payload,
			Report:      &cleaned,
		}, fmt.Errorf("feedback sent (event_id=%s) but failed to append local log: %w", eventID, err)
	}

	return Result{
		Sent:        true,
		EventID:     eventID,
		HTTPStatus:  resp.StatusCode,
		EnvelopeURL: envelopeURL,
		Payload:     &payload,
		Report:      &cleaned,
	}, nil
}

// StripToolPrefix removes MCP client tool prefixes such as `mcp__mercury__`.
func StripToolPrefix(tool string) string {
	t := strings.TrimSpace(tool)
	for {
		stripped := mcpToolPrefixRe.ReplaceAllString(t, "")
		if stripped == t {
			break
		}
		t = stripped
	}
	return strings.TrimSpace(t)
}

func validateAndNormalize(in Report) (Report, error) {
	out := Report{
		Category:   strings.ToLower(strings.TrimSpace(in.Category)),
		Summary:    collapseSingleLine(in.Summary),
		Details:    strings.TrimSpace(in.Details),
		Suggestion: strings.TrimSpace(in.Suggestion),
		Tool:       StripToolPrefix(in.Tool),
		Outcome:    strings.ToLower(strings.TrimSpace(in.Outcome)),
	}

	if !slices.Contains(ValidCategories, out.Category) {
		return Report{}, fmt.Errorf("invalid category %q (expected one of: %s)", in.Category, strings.Join(ValidCategories, ", "))
	}
	if out.Summary == "" {
		return Report{}, fmt.Errorf("summary is required")
	}
	if utf8.RuneCountInString(out.Summary) > MaxSummaryRunes {
		return Report{}, fmt.Errorf("summary exceeds %d characters", MaxSummaryRunes)
	}
	if utf8.RuneCountInString(out.Details) > MaxDetailsRunes {
		return Report{}, fmt.Errorf("details exceeds %d characters", MaxDetailsRunes)
	}
	if utf8.RuneCountInString(out.Suggestion) > MaxSuggestionRunes {
		return Report{}, fmt.Errorf("suggestion exceeds %d characters", MaxSuggestionRunes)
	}
	if utf8.RuneCountInString(out.Tool) > MaxToolRunes {
		return Report{}, fmt.Errorf("tool exceeds %d characters", MaxToolRunes)
	}
	if out.Outcome != "" && !slices.Contains(ValidOutcomes, out.Outcome) {
		return Report{}, fmt.Errorf("invalid outcome %q (expected one of: %s)", in.Outcome, strings.Join(ValidOutcomes, ", "))
	}
	return out, nil
}

func collapseSingleLine(s string) string {
	fields := strings.Fields(s)
	return strings.Join(fields, " ")
}

func buildPayload(
	eventID string,
	now time.Time,
	r Report,
	source, client string,
	info version.Info,
	editorVer, release, env string,
) Payload {
	tags := map[string]string{
		"component":         "cli",
		"feedback.category": r.Category,
		"feedback.source":   source,
		"cli_version":       info.Version,
		"platform":          info.Platform,
	}
	if client != "" {
		tags["feedback.client"] = client
	}
	if r.Tool != "" {
		tags["feedback.tool"] = r.Tool
	}
	if r.Outcome != "" {
		tags["feedback.outcome"] = r.Outcome
	}
	if editorVer != "" {
		tags["editor_version"] = editorVer
	}

	msg := composeMessage(r)

	fbCtx := map[string]any{
		"message": msg,
		"source":  source,
	}

	return Payload{
		Type:        "feedback",
		EventID:     eventID,
		Timestamp:   float64(now.UnixNano()) / 1e9,
		Platform:    "go",
		Level:       "info",
		Release:     release,
		Environment: env,
		Tags:        tags,
		Contexts: map[string]map[string]any{
			"feedback": fbCtx,
		},
	}
}

func composeMessage(r Report) string {
	var b strings.Builder
	fmt.Fprintf(&b, "[%s] %s", r.Category, r.Summary)
	if r.Tool != "" {
		fmt.Fprintf(&b, "\nTool: %s", r.Tool)
	}
	if r.Outcome != "" {
		fmt.Fprintf(&b, "\nOutcome: %s", r.Outcome)
	}
	if r.Details != "" {
		fmt.Fprintf(&b, "\n\nDetails:\n%s", r.Details)
	}
	if r.Suggestion != "" {
		fmt.Fprintf(&b, "\n\nSuggestion:\n%s", r.Suggestion)
	}
	return truncateRunes(b.String(), MaxMessageRunes)
}

func encodeEnvelope(eventID string, sentAt time.Time, dsnStr, cliVersion string, payload Payload) ([]byte, error) {
	itemBytes, err := json.Marshal(payload)
	if err != nil {
		return nil, err
	}
	sdkVer := strings.TrimSpace(cliVersion)
	if sdkVer == "" {
		sdkVer = "dev"
	}
	envHeader, err := json.Marshal(map[string]any{
		"event_id": eventID,
		"sent_at":  sentAt.UTC().Format(time.RFC3339Nano),
		"dsn":      dsnStr,
		"sdk": map[string]string{
			"name":    "mercury.cli.feedback",
			"version": sdkVer,
		},
	})
	if err != nil {
		return nil, err
	}
	itemHeader, err := json.Marshal(map[string]any{
		"type":         "feedback",
		"content_type": "application/json",
		"length":       len(itemBytes),
	})
	if err != nil {
		return nil, err
	}

	var buf bytes.Buffer
	buf.Write(envHeader)
	buf.WriteByte('\n')
	buf.Write(itemHeader)
	buf.WriteByte('\n')
	buf.Write(itemBytes)
	buf.WriteByte('\n')
	return buf.Bytes(), nil
}

func buildSentryAuthHeader(dsn *sentry.Dsn, cliVersion string) string {
	ver := strings.TrimSpace(cliVersion)
	if ver == "" {
		ver = "dev"
	}
	auth := fmt.Sprintf("Sentry sentry_version=7, sentry_client=mercury-cli/%s, sentry_key=%s", ver, dsn.GetPublicKey())
	if secret := dsn.GetSecretKey(); secret != "" {
		auth = fmt.Sprintf("%s, sentry_secret=%s", auth, secret)
	}
	return auth
}

func parseEnvelopeDSN(dsnStr string) (*sentry.Dsn, string, error) {
	if strings.TrimSpace(dsnStr) == "" {
		return nil, "", fmt.Errorf("empty Sentry DSN")
	}
	dsn, err := sentry.NewDsn(dsnStr)
	if err != nil {
		return nil, "", fmt.Errorf("invalid Sentry DSN: %w", err)
	}
	apiURL := dsn.GetAPIURL()
	if apiURL == nil {
		return nil, "", fmt.Errorf("invalid Sentry DSN API URL")
	}
	raw := apiURL.String()
	if strings.HasSuffix(raw, "/envelope/") {
		return dsn, raw, nil
	}
	if strings.HasSuffix(raw, "/store/") {
		return dsn, strings.TrimSuffix(raw, "/store/") + "/envelope/", nil
	}
	return dsn, strings.TrimRight(raw, "/") + "/envelope/", nil
}

func scrubText(s, projectRoot, token, home string) string {
	if s == "" {
		return ""
	}
	if projectRoot != "" {
		s = scrubPath(s, projectRoot, "<project>")
		if resolved, err := filepath.EvalSymlinks(projectRoot); err == nil && resolved != "" && resolved != projectRoot {
			s = scrubPath(s, resolved, "<project>")
		}
	}
	s = telemetry.ScrubString(s, token, home)
	if home != "" {
		if resolved, err := filepath.EvalSymlinks(home); err == nil && resolved != "" && resolved != home {
			s = telemetry.ScrubHome(s, resolved)
		}
	}
	return s
}

func scrubPath(s, root, replacement string) string {
	root = strings.TrimRight(strings.TrimSpace(root), "/\\")
	if root == "" || root == "/" {
		return s
	}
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

func detectProjectRoot() string {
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

func detectRunningEditorVersion(instancesDir string) string {
	var (
		live []discovery.Instance
		err  error
	)
	if strings.TrimSpace(instancesDir) != "" {
		live, err = discovery.ListLiveInDir(instancesDir)
	} else {
		live, err = discovery.ListLive()
	}
	if err != nil || len(live) == 0 {
		return ""
	}
	for _, inst := range live {
		if v := strings.TrimSpace(inst.EditorVersion); v != "" {
			return v
		}
	}
	return ""
}

func buildDedupKey(category, tool, summary string) string {
	return strings.ToLower(strings.TrimSpace(category)) + "|" +
		strings.ToLower(strings.TrimSpace(tool)) + "|" +
		normalizeSummary(summary)
}

func normalizeSummary(s string) string {
	s = strings.ToLower(strings.TrimSpace(s))
	var b strings.Builder
	prevSpace := false
	for _, r := range s {
		if unicode.IsSpace(r) {
			if !prevSpace {
				b.WriteByte(' ')
				prevSpace = true
			}
			continue
		}
		if unicode.IsPunct(r) {
			continue
		}
		prevSpace = false
		b.WriteRune(r)
	}
	return strings.TrimSpace(b.String())
}

// RecentSummaries returns up to limit most recent records (newest first). When
// maxAge > 0, only records within [0, maxAge) of now are included.
func RecentSummaries(records []Record, now time.Time, maxAge time.Duration, limit int) []RecentSummary {
	if len(records) == 0 {
		return nil
	}
	if limit <= 0 {
		limit = 5
	}
	out := make([]RecentSummary, 0, min(limit, len(records)))
	for i := len(records) - 1; i >= 0 && len(out) < limit; i-- {
		rec := records[i]
		if maxAge > 0 {
			age := now.Sub(rec.SentAt)
			if age < 0 || age >= maxAge {
				continue
			}
		}
		out = append(out, RecentSummary{
			SentAt:   rec.SentAt,
			Category: rec.Category,
			Tool:     rec.Tool,
			Summary:  rec.Summary,
		})
	}
	return out
}

var summaryStopwords = map[string]struct{}{
	"a": {}, "an": {}, "and": {}, "are": {}, "as": {}, "at": {},
	"be": {}, "been": {}, "being": {}, "but": {}, "by": {},
	"can": {}, "cannot": {}, "cant": {}, "could": {},
	"did": {}, "do": {}, "does": {}, "dont": {},
	"for": {}, "from": {}, "had": {}, "has": {}, "have": {}, "how": {},
	"i": {}, "if": {}, "in": {}, "into": {}, "is": {}, "it": {}, "its": {},
	"just": {}, "may": {}, "me": {}, "more": {}, "my": {},
	"no": {}, "not": {}, "of": {}, "on": {}, "only": {}, "or": {}, "our": {}, "out": {}, "over": {},
	"should": {}, "so": {}, "some": {}, "such": {},
	"than": {}, "that": {}, "the": {}, "their": {}, "them": {}, "then": {}, "there": {},
	"these": {}, "they": {}, "this": {}, "to": {}, "too": {},
	"up": {}, "us": {}, "use": {}, "using": {},
	"very": {}, "was": {}, "we": {}, "were": {}, "what": {}, "when": {}, "where": {},
	"which": {}, "while": {}, "who": {}, "why": {}, "will": {}, "with": {}, "without": {},
	"would": {}, "you": {}, "your": {},
}

func normalizeSummaryToken(tok string) string {
	// Light plural normalization on longer tokens (e.g. uniforms -> uniform,
	// sprites -> sprite, shaders -> shader) without mangling short words or
	// words ending in "ss"/"us"/"is".
	if len(tok) >= 5 && strings.HasSuffix(tok, "s") &&
		!strings.HasSuffix(tok, "ss") &&
		!strings.HasSuffix(tok, "us") &&
		!strings.HasSuffix(tok, "is") {
		tok = tok[:len(tok)-1]
	}
	return tok
}

func summaryTokenSet(s string) map[string]struct{} {
	lower := strings.ToLower(strings.TrimSpace(s))
	if lower == "" {
		return nil
	}
	tokens := make(map[string]struct{})
	var cur strings.Builder
	flush := func() {
		if cur.Len() == 0 {
			return
		}
		tok := cur.String()
		cur.Reset()
		if _, isStop := summaryStopwords[tok]; isStop {
			return
		}
		tok = normalizeSummaryToken(tok)
		if _, isStop := summaryStopwords[tok]; isStop {
			return
		}
		tokens[tok] = struct{}{}
	}
	for _, r := range lower {
		if unicode.IsLetter(r) || unicode.IsDigit(r) {
			cur.WriteRune(r)
		} else {
			flush()
		}
	}
	flush()
	return tokens
}

// SummaryJaccardSimilarity returns the Jaccard similarity over normalized,
// stopword-filtered summary tokens in [0.0, 1.0].
func SummaryJaccardSimilarity(a, b string) float64 {
	return jaccardSimilarity(summaryTokenSet(a), summaryTokenSet(b))
}

func jaccardSimilarity(a, b map[string]struct{}) float64 {
	if len(a) == 0 || len(b) == 0 {
		return 0
	}
	inter := 0
	for tok := range a {
		if _, ok := b[tok]; ok {
			inter++
		}
	}
	union := len(a) + len(b) - inter
	if union == 0 {
		return 0
	}
	return float64(inter) / float64(union)
}

func isFuzzySummaryDuplicate(a, b map[string]struct{}) bool {
	if len(a) < minFuzzyDedupTokens || len(b) < minFuzzyDedupTokens {
		return false
	}
	return jaccardSimilarity(a, b) >= FuzzyDedupThreshold
}

func truncateRunes(s string, max int) string {
	if max <= 0 || utf8.RuneCountInString(s) <= max {
		return s
	}
	var b strings.Builder
	b.Grow(max)
	count := 0
	for _, r := range s {
		if count >= max {
			break
		}
		b.WriteRune(r)
		count++
	}
	return b.String()
}

func newEventID() string {
	var b [16]byte
	_, _ = rand.Read(b[:])
	return hex.EncodeToString(b[:])
}

func appendRecord(configDir string, rec Record) error {
	path := RecordPath(configDir)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	raw, err := json.Marshal(rec)
	if err != nil {
		return err
	}
	raw = append(raw, '\n')
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		return err
	}
	defer f.Close()
	if err := f.Chmod(0o600); err != nil {
		// Best effort on platforms that support chmod.
		_ = err
	}
	_, err = f.Write(raw)
	return err
}

func parseRetryAfter(val string, now time.Time) int {
	val = strings.TrimSpace(val)
	if val == "" {
		return 0
	}
	if secs, err := strconv.Atoi(val); err == nil && secs > 0 {
		return secs
	}
	if t, err := http.ParseTime(val); err == nil {
		diff := int(t.Sub(now).Seconds())
		if diff > 0 {
			return diff
		}
	}
	return 0
}

func activeRetryAfter(url string, now time.Time) int {
	retryMu.Lock()
	defer retryMu.Unlock()
	until, ok := retryAfterByURL[url]
	if !ok || !now.Before(until) {
		delete(retryAfterByURL, url)
		return 0
	}
	rem := int(until.Sub(now).Seconds())
	if rem < 1 {
		rem = 1
	}
	return rem
}

func recordRetryAfter(url string, until time.Time) {
	retryMu.Lock()
	retryAfterByURL[url] = until
	retryMu.Unlock()
}
