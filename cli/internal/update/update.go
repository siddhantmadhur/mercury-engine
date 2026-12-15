// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package update checks for and applies verified updates to the mercury CLI,
// Mercury SDK, and Mercury Editor from GitHub Releases (default) or a custom
// release manifest URL.
//
// Updates are driven on demand by the CLI (and triggered by Mercury Editor on
// startup or from Help > Check for Updates) without requiring any constantly
// running background daemon.
package update

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"time"

	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/sdk"
	"git.smadhur.dev/mercury/cli/internal/version"
)

const (
	DefaultGitLabAPI = "https://git.smadhur.dev/api/v4/projects/mercury%2Fmercury/releases"
	DefaultGitHubAPI = "https://api.github.com/repos/siddhantmadhur/mercury-engine/releases"

	ChannelStable  = "stable"
	ChannelRC      = "rc"
	ChannelNightly = "nightly"
)

var (
	errNoStableRelease = errors.New("no stable releases found")
	errNoRCRelease     = errors.New("no rc or stable releases found")
)

// Asset describes a downloadable release file.
type Asset struct {
	Name   string `json:"name"`
	URL    string `json:"url"`
	SHA256 string `json:"sha256,omitempty"`
}

// Release describes one published Mercury release.
type Release struct {
	Tag          string  `json:"tag"`
	Name         string  `json:"name"`
	PublishedAt  string  `json:"published_at,omitempty"`
	ReleaseURL   string  `json:"release_url,omitempty"`
	ReleaseNotes string  `json:"release_notes,omitempty"`
	Prerelease   bool    `json:"prerelease,omitempty"`
	Assets       []Asset `json:"assets"`
}

// Options controls update checking and installation.
type Options struct {
	Source          string // "github" (default; "gitlab" accepted as alias), or a manifest URL
	Version         string // specific tag; empty picks latest matching Channel
	Channel         string // "stable" (default), "rc", or "nightly"
	Component       string // "all", "cli", "editor", "sdk"
	CheckOnly       bool
	AllowUnverified bool
	Force           bool          // bypass running-editor guard
	AppDir          string        // target dir for Mercury Editor.app / editor install
	SDKStore        string        // override SDK store dir
	StatePath       string        // override updater state.json path (empty = default)
	InstancesDir    string        // override editor instances dir (for tests)
	XDGDataHome     string        // override XDG_DATA_HOME for Linux .desktop/icon install (for tests)
	WaitPID         int           // wait for this PID to exit before replacing editor
	WaitTimeout     time.Duration // timeout for WaitPID (default 30s)
	RelaunchPath    string        // app bundle or executable to launch after updating
	RelaunchArgs    []string      // optional args passed when relaunching
	ExePath         string        // override current CLI path (primarily for tests)
	OS              string        // override runtime.GOOS (for tests)
	Arch            string        // override runtime.GOARCH (for tests)
}

// ComponentReport describes the check/update status of one component.
type ComponentReport struct {
	Component      string `json:"component"`
	CurrentVersion string `json:"current_version,omitempty"`
	LatestVersion  string `json:"latest_version"`
	AssetName      string `json:"asset_name,omitempty"`
	AssetURL       string `json:"asset_url,omitempty"`
	UpdateNeeded   bool   `json:"update_needed"`
	Updated        bool   `json:"updated"`
	TargetPath     string `json:"target_path,omitempty"`
	SkippedReason  string `json:"skipped_reason,omitempty"`
}

// Result summarizes a check or update run.
type Result struct {
	Source       string            `json:"source"`
	Channel      string            `json:"channel"`
	Tag          string            `json:"tag"`
	ReleaseURL   string            `json:"release_url,omitempty"`
	ReleaseNotes string            `json:"release_notes,omitempty"`
	NotModified  bool              `json:"not_modified,omitempty"`
	CheckOnly    bool              `json:"check_only"`
	Components   []ComponentReport `json:"components"`
}

// State is persisted atomically to <ConfigDir>/updater/state.json so the
// editor and `mercury update status` can inspect update availability without
// blocking on network I/O.
type State struct {
	LastCheckedAt        string            `json:"last_checked_at"`
	Source               string            `json:"source"`
	Channel              string            `json:"channel"`
	ETag                 string            `json:"etag,omitempty"`
	LatestTag            string            `json:"latest_tag,omitempty"`
	LatestVersion        string            `json:"latest_version,omitempty"`
	ReleaseURL           string            `json:"release_url,omitempty"`
	ReleaseNotes         string            `json:"release_notes,omitempty"`
	CurrentEditorVersion string            `json:"current_editor_version,omitempty"`
	EditorUpdateAvail    bool              `json:"editor_update_available"`
	SDKUpdateAvail       bool              `json:"sdk_update_available"`
	CLIUpdateAvail       bool              `json:"cli_update_available"`
	Components           []ComponentReport `json:"components,omitempty"`
	LastError            string            `json:"last_error,omitempty"`
}

// DefaultStatePath returns <ConfigDir>/updater/state.json.
func DefaultStatePath() (string, error) {
	cfg, err := discovery.ConfigDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(cfg, "updater", "state.json"), nil
}

// LoadState loads updater state from statePath (or DefaultStatePath when empty).
func LoadState(statePath string) (State, error) {
	if statePath == "" {
		var err error
		statePath, err = DefaultStatePath()
		if err != nil {
			return State{}, err
		}
	}
	raw, err := os.ReadFile(statePath)
	if err != nil {
		return State{}, err
	}
	var st State
	if err := json.Unmarshal(raw, &st); err != nil {
		return State{}, err
	}
	return st, nil
}

// SaveState writes updater state atomically to statePath (or DefaultStatePath).
func SaveState(statePath string, st State) error {
	if statePath == "" {
		var err error
		statePath, err = DefaultStatePath()
		if err != nil {
			return err
		}
	}
	if err := os.MkdirAll(filepath.Dir(statePath), 0o755); err != nil {
		return err
	}
	data, err := json.MarshalIndent(st, "", "  ")
	if err != nil {
		return err
	}
	data = append(data, '\n')
	tmp, err := os.CreateTemp(filepath.Dir(statePath), "state-*.tmp")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
		return err
	}
	if err := tmp.Close(); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	return os.Rename(tmpName, statePath)
}

// NormalizeChannel returns "stable", "rc", or "nightly". Empty defaults to
// "nightly" when running a nightly CLI build, "rc" when running another
// prerelease CLI build, otherwise "stable".
func NormalizeChannel(ch string) string {
	switch strings.ToLower(strings.TrimSpace(ch)) {
	case ChannelNightly:
		return ChannelNightly
	case ChannelRC, "prerelease", "beta", "alpha":
		return ChannelRC
	case ChannelStable:
		return ChannelStable
	default:
		if isNightlyTag(version.Version) {
			return ChannelNightly
		}
		if isPrereleaseTag(version.Version) {
			return ChannelRC
		}
		return ChannelStable
	}
}

// IsNightlyTag reports whether tag represents a nightly build.
func IsNightlyTag(tag string) bool {
	return isNightlyTag(tag)
}

func isNightlyTag(tag string) bool {
	norm := strings.ToLower(normalizeTag(tag))
	return strings.Contains(norm, "-nightly")
}

func isPrereleaseTag(tag string) bool {
	norm := strings.ToLower(normalizeTag(tag))
	if norm == "" || norm == "dev" {
		return false
	}
	return strings.Contains(norm, "-rc") ||
		strings.Contains(norm, "-alpha") ||
		strings.Contains(norm, "-beta") ||
		strings.Contains(norm, "-nightly") ||
		strings.Contains(norm, "-dev")
}

// Run checks for and optionally applies updates according to opts.
func Run(opts Options) (Result, error) {
	if opts.Source == "" {
		opts.Source = "github"
	}
	if opts.Component == "" {
		opts.Component = "all"
	}
	if opts.OS == "" {
		opts.OS = runtime.GOOS
	}
	if opts.Arch == "" {
		opts.Arch = runtime.GOARCH
	}
	explicitChannel := strings.TrimSpace(opts.Channel) != ""
	channel := NormalizeChannel(opts.Channel)
	opts.Channel = channel

	components := expandComponents(opts.Component)
	if len(components) == 0 {
		return Result{}, fmt.Errorf("unknown component %q (expected all, cli, editor, or sdk)", opts.Component)
	}

	prevState, _ := LoadState(opts.StatePath)
	sourceURL, _, err := resolveSource(opts.Source)
	if err != nil {
		return Result{}, err
	}

	// Only send If-None-Match on check-only runs against the same source and
	// channel with no explicit version override.
	ifNoneMatch := ""
	if opts.CheckOnly && opts.Version == "" && prevState.ETag != "" &&
		prevState.Source == sourceURL && prevState.Channel == channel &&
		prevState.LatestTag != "" {
		ifNoneMatch = prevState.ETag
	}

	rel, sourceDesc, etag, notModified, err := fetchReleaseConditional(
		opts.Source, opts.Version, channel, ifNoneMatch)
	if err != nil {
		if opts.CheckOnly && errors.Is(err, errNoStableRelease) {
			res := Result{
				Source:    sourceDesc,
				Channel:   channel,
				CheckOnly: true,
			}
			for _, comp := range components {
				cur := ""
				switch comp {
				case "cli":
					cur = version.Version
				case "sdk":
					cur = detectInstalledSDKVersion(opts.SDKStore)
				case "editor":
					cur, _ = DetectInstalledEditorVersion(opts.OS, opts.AppDir)
				}
				res.Components = append(res.Components, ComponentReport{
					Component:      comp,
					CurrentVersion: cur,
					SkippedReason:  "no stable release published yet (try --channel rc)",
				})
			}
			nextState := prevState
			nextState.LastCheckedAt = time.Now().UTC().Format(time.RFC3339)
			nextState.Source = sourceDesc
			nextState.Channel = channel
			if etag != "" {
				nextState.ETag = etag
			}
			nextState.LastError = ""
			nextState.EditorUpdateAvail = false
			nextState.SDKUpdateAvail = false
			nextState.CLIUpdateAvail = false
			nextState.Components = res.Components
			_ = SaveState(opts.StatePath, nextState)
			return res, nil
		}
		recordErrorState(opts.StatePath, prevState, sourceURL, channel, err)
		return Result{}, err
	}

	if notModified {
		res := buildCachedCheckResult(prevState, opts, components)
		prevState.LastCheckedAt = time.Now().UTC().Format(time.RFC3339)
		prevState.LastError = ""
		prevState.Components = res.Components
		updateStateFlags(&prevState, res.Components)
		_ = SaveState(opts.StatePath, prevState)
		return res, nil
	}

	if !explicitChannel && strings.TrimSpace(opts.Version) != "" {
		if isNightlyTag(rel.Tag) {
			channel = ChannelNightly
		} else if rel.Prerelease || isPrereleaseTag(rel.Tag) {
			channel = ChannelRC
		} else {
			channel = ChannelStable
		}
		opts.Channel = channel
	}

	checksums := loadChecksums(rel, opts.AllowUnverified)
	targetVer := normalizeTag(rel.Tag)

	res := Result{
		Source:       sourceDesc,
		Channel:      channel,
		Tag:          rel.Tag,
		ReleaseURL:   rel.ReleaseURL,
		ReleaseNotes: rel.ReleaseNotes,
		CheckOnly:    opts.CheckOnly,
	}

	anyUpdated := false
	for _, comp := range components {
		var rep ComponentReport
		switch comp {
		case "cli":
			rep, err = handleCLI(rel, targetVer, checksums, opts)
		case "sdk":
			rep, err = handleSDK(rel, targetVer, checksums, opts)
		case "editor":
			rep, err = handleEditor(rel, targetVer, checksums, opts)
		}
		if err != nil {
			recordErrorState(opts.StatePath, prevState, sourceDesc, channel, fmt.Errorf("updating %s: %w", comp, err))
			return Result{}, fmt.Errorf("updating %s: %w", comp, err)
		}
		if rep.Updated {
			anyUpdated = true
		}
		res.Components = append(res.Components, rep)
	}

	nextState := prevState
	nextState.LastCheckedAt = time.Now().UTC().Format(time.RFC3339)
	nextState.Source = sourceDesc
	nextState.Channel = channel
	if etag != "" {
		nextState.ETag = etag
	}
	nextState.LatestTag = rel.Tag
	nextState.LatestVersion = targetVer
	nextState.ReleaseURL = rel.ReleaseURL
	nextState.ReleaseNotes = rel.ReleaseNotes
	nextState.LastError = ""
	nextState.Components = res.Components
	updateStateFlags(&nextState, res.Components)
	_ = SaveState(opts.StatePath, nextState)

	if anyUpdated && !opts.CheckOnly && opts.RelaunchPath != "" {
		if err := relaunchTarget(opts.OS, opts.RelaunchPath, opts.RelaunchArgs); err != nil {
			return res, fmt.Errorf("update applied, but relaunching %s failed: %w", opts.RelaunchPath, err)
		}
	}

	return res, nil
}

func recordErrorState(statePath string, prev State, source, channel string, err error) {
	prev.LastCheckedAt = time.Now().UTC().Format(time.RFC3339)
	if source != "" {
		prev.Source = source
	}
	if channel != "" {
		prev.Channel = channel
	}
	prev.LastError = err.Error()
	_ = SaveState(statePath, prev)
}

func updateStateFlags(st *State, reports []ComponentReport) {
	for _, r := range reports {
		avail := r.UpdateNeeded && !r.Updated && r.SkippedReason == ""
		switch r.Component {
		case "editor":
			if r.Updated {
				st.CurrentEditorVersion = r.LatestVersion
			} else if r.CurrentVersion != "" {
				st.CurrentEditorVersion = r.CurrentVersion
			}
			st.EditorUpdateAvail = avail
		case "sdk":
			st.SDKUpdateAvail = avail
		case "cli":
			st.CLIUpdateAvail = avail
		}
	}
}

func buildCachedCheckResult(prev State, opts Options, components []string) Result {
	targetVer := prev.LatestVersion
	if targetVer == "" {
		targetVer = normalizeTag(prev.LatestTag)
	}
	res := Result{
		Source:       prev.Source,
		Channel:      opts.Channel,
		Tag:          prev.LatestTag,
		ReleaseURL:   prev.ReleaseURL,
		ReleaseNotes: prev.ReleaseNotes,
		NotModified:  true,
		CheckOnly:    true,
	}
	prevByComp := make(map[string]ComponentReport, len(prev.Components))
	for _, c := range prev.Components {
		prevByComp[c.Component] = c
	}
	for _, comp := range components {
		rep := prevByComp[comp]
		rep.Component = comp
		rep.LatestVersion = targetVer
		switch comp {
		case "cli":
			rep.CurrentVersion = version.Version
			rep.UpdateNeeded = needsUpdate(rep.CurrentVersion, targetVer)
		case "sdk":
			rep.CurrentVersion = detectInstalledSDKVersion(opts.SDKStore)
			rep.UpdateNeeded = rep.CurrentVersion == "" || needsUpdate(rep.CurrentVersion, targetVer)
		case "editor":
			curVer, _ := DetectInstalledEditorVersion(opts.OS, opts.AppDir)
			rep.CurrentVersion = curVer
			rep.UpdateNeeded = curVer == "" || needsUpdate(curVer, targetVer)
		}
		res.Components = append(res.Components, rep)
	}
	return res
}

func resolveSource(source string) (url, kind string, err error) {
	switch strings.ToLower(strings.TrimSpace(source)) {
	case "", "github", "gitlab", "gitlab-rss", "rss":
		return DefaultGitHubAPI, "github", nil
	default:
		if !strings.HasPrefix(source, "http://") && !strings.HasPrefix(source, "https://") {
			return "", "", fmt.Errorf("unsupported update source %q (use github, gitlab, or an http(s) URL)", source)
		}
		if err := sdk.ValidateDownloadURL(source); err != nil {
			return "", "", err
		}
		return source, "manifest", nil
	}
}

// FetchRelease queries GitHub Releases or a custom manifest URL for the
// latest release or wantedTag (using the stable channel unless wantedTag is set).
func FetchRelease(source, wantedTag string) (Release, string, error) {
	rel, url, _, _, err := fetchReleaseConditional(source, wantedTag, ChannelStable, "")
	return rel, url, err
}

// FetchReleaseForChannel queries a release source filtered by channel ("stable", "rc", or "nightly").
func FetchReleaseForChannel(source, wantedTag, channel string) (Release, string, error) {
	rel, url, _, _, err := fetchReleaseConditional(source, wantedTag, NormalizeChannel(channel), "")
	return rel, url, err
}

func fetchReleaseConditional(source, wantedTag, channel, ifNoneMatch string) (Release, string, string, bool, error) {
	apiURL, kind, err := resolveSource(source)
	if err != nil {
		return Release{}, "", "", false, err
	}

	// When a specific tag is requested from GitHub, try the direct
	// /releases/tags/<tag> endpoint first so releases past page 1 are always found.
	if kind == "github" && wantedTag != "" {
		directURL := strings.TrimRight(apiURL, "/") + "/tags/" + url.PathEscape(wantedTag)
		if body, etag, status, err := httpGetBytesConditional(directURL, ""); err == nil && status >= 200 && status < 300 {
			if rel, perr := parseSingleGitHubRelease(body); perr == nil && rel.Tag != "" {
				return rel, apiURL, etag, false, nil
			}
		}
	}

	reqURL := apiURL
	if kind == "github" && !strings.Contains(reqURL, "per_page=") {
		sep := "?"
		if strings.Contains(reqURL, "?") {
			sep = "&"
		}
		reqURL += sep + "per_page=100"
	}

	body, etag, status, err := httpGetBytesConditional(reqURL, ifNoneMatch)
	if err != nil {
		return Release{}, apiURL, "", false, err
	}
	if status == http.StatusNotModified {
		return Release{}, apiURL, etag, true, nil
	}

	var releases []Release
	switch kind {
	case "gitlab":
		releases, err = parseGitLabReleases(body)
	case "github":
		releases, err = parseGitHubReleases(body)
	case "manifest":
		releases, err = parseManifest(body)
	}
	if err != nil {
		return Release{}, apiURL, etag, false, err
	}
	if len(releases) == 0 {
		return Release{}, apiURL, etag, false, fmt.Errorf("no releases found at %s", apiURL)
	}

	if wantedTag != "" {
		want := normalizeTag(wantedTag)
		for _, r := range releases {
			if r.Tag == wantedTag || normalizeTag(r.Tag) == want {
				return r, apiURL, etag, false, nil
			}
		}
		return Release{}, apiURL, etag, false, fmt.Errorf("release %q not found at %s", wantedTag, apiURL)
	}

	switch channel {
	case ChannelStable:
		if best, ok := pickHighestRelease(releases, func(r Release) bool {
			return !r.Prerelease && !isPrereleaseTag(r.Tag)
		}); ok {
			return best, apiURL, etag, false, nil
		}
		return Release{}, apiURL, etag, false, fmt.Errorf("%w at %s (try --channel rc)", errNoStableRelease, apiURL)
	case ChannelRC:
		if best, ok := pickHighestRelease(releases, func(r Release) bool {
			return !isNightlyTag(r.Tag)
		}); ok {
			return best, apiURL, etag, false, nil
		}
		return Release{}, apiURL, etag, false, fmt.Errorf("%w at %s (try --channel nightly)", errNoRCRelease, apiURL)
	case ChannelNightly:
		if best, ok := pickHighestRelease(releases, nil); ok {
			return best, apiURL, etag, false, nil
		}
	}

	return releases[0], apiURL, etag, false, nil
}

func pickHighestRelease(releases []Release, accept func(Release) bool) (Release, bool) {
	var best Release
	found := false
	for _, r := range releases {
		if accept != nil && !accept(r) {
			continue
		}
		if !found || compareSemver(normalizeTag(best.Tag), normalizeTag(r.Tag)) < 0 {
			best = r
			found = true
		}
	}
	return best, found
}

type rawGitLabRelease struct {
	TagName     string `json:"tag_name"`
	Name        string `json:"name"`
	Description string `json:"description"`
	ReleasedAt  string `json:"released_at"`
	Links       struct {
		Self string `json:"self"`
	} `json:"_links"`
	Assets struct {
		Links []struct {
			Name string `json:"name"`
			URL  string `json:"url"`
		} `json:"links"`
	} `json:"assets"`
}

func (r rawGitLabRelease) toRelease() Release {
	rel := Release{
		Tag:          r.TagName,
		Name:         r.Name,
		PublishedAt:  r.ReleasedAt,
		ReleaseURL:   r.Links.Self,
		ReleaseNotes: r.Description,
		Prerelease:   isPrereleaseTag(r.TagName),
	}
	for _, l := range r.Assets.Links {
		rel.Assets = append(rel.Assets, Asset{Name: l.Name, URL: l.URL})
	}
	return rel
}

func parseSingleGitLabRelease(body []byte) (Release, error) {
	var raw rawGitLabRelease
	if err := json.Unmarshal(body, &raw); err != nil {
		return Release{}, fmt.Errorf("parse GitLab release JSON: %w", err)
	}
	return raw.toRelease(), nil
}

func parseGitLabReleases(body []byte) ([]Release, error) {
	var raw []rawGitLabRelease
	if err := json.Unmarshal(body, &raw); err != nil {
		return nil, fmt.Errorf("parse GitLab releases JSON: %w", err)
	}
	out := make([]Release, 0, len(raw))
	for _, r := range raw {
		out = append(out, r.toRelease())
	}
	return out, nil
}

type rawGitHubRelease struct {
	TagName     string `json:"tag_name"`
	Name        string `json:"name"`
	Body        string `json:"body"`
	HTMLURL     string `json:"html_url"`
	PublishedAt string `json:"published_at"`
	Draft       bool   `json:"draft"`
	Prerelease  bool   `json:"prerelease"`
	Assets      []struct {
		Name               string `json:"name"`
		BrowserDownloadURL string `json:"browser_download_url"`
	} `json:"assets"`
}

func (r rawGitHubRelease) toRelease() Release {
	rel := Release{
		Tag:          r.TagName,
		Name:         r.Name,
		PublishedAt:  r.PublishedAt,
		ReleaseURL:   r.HTMLURL,
		ReleaseNotes: r.Body,
		Prerelease:   r.Prerelease || isPrereleaseTag(r.TagName),
	}
	for _, a := range r.Assets {
		rel.Assets = append(rel.Assets, Asset{Name: a.Name, URL: a.BrowserDownloadURL})
	}
	return rel
}

func parseSingleGitHubRelease(body []byte) (Release, error) {
	var raw rawGitHubRelease
	if err := json.Unmarshal(body, &raw); err != nil {
		return Release{}, fmt.Errorf("parse GitHub release JSON: %w", err)
	}
	if raw.Draft {
		return Release{}, nil
	}
	return raw.toRelease(), nil
}

func parseGitHubReleases(body []byte) ([]Release, error) {
	var raw []rawGitHubRelease
	if err := json.Unmarshal(body, &raw); err != nil {
		return nil, fmt.Errorf("parse GitHub releases JSON: %w", err)
	}
	var out []Release
	for _, r := range raw {
		if r.Draft {
			continue
		}
		out = append(out, r.toRelease())
	}
	return out, nil
}

func parseManifest(body []byte) ([]Release, error) {
	trimmed := strings.TrimSpace(string(body))
	if strings.HasPrefix(trimmed, "[") {
		var list []Release
		if err := json.Unmarshal(body, &list); err != nil {
			return nil, fmt.Errorf("parse release manifest array: %w", err)
		}
		return list, nil
	}
	// Accept either a single Release object or {"releases": [...]}.
	var wrapper struct {
		Releases []Release `json:"releases"`
	}
	if err := json.Unmarshal(body, &wrapper); err == nil && len(wrapper.Releases) > 0 {
		return wrapper.Releases, nil
	}
	var single Release
	if err := json.Unmarshal(body, &single); err != nil {
		return nil, fmt.Errorf("parse release manifest: %w", err)
	}
	if single.Tag == "" && len(single.Assets) == 0 {
		return nil, nil
	}
	return []Release{single}, nil
}

func loadChecksums(rel Release, allowUnverified bool) map[string]string {
	sums := make(map[string]string)
	for _, a := range rel.Assets {
		if a.SHA256 != "" {
			sums[a.Name] = strings.ToLower(a.SHA256)
		}
	}
	for _, a := range rel.Assets {
		lower := strings.ToLower(a.Name)
		if lower == "checksums.txt" || lower == "sha256sums" || lower == "sha256sums.txt" {
			data, err := httpGetBytes(a.URL)
			if err != nil {
				continue
			}
			sc := bufio.NewScanner(strings.NewReader(string(data)))
			for sc.Scan() {
				fields := strings.Fields(sc.Text())
				if len(fields) >= 2 && len(fields[0]) == 64 {
					name := strings.TrimPrefix(fields[1], "*")
					sums[filepath.Base(name)] = strings.ToLower(fields[0])
				}
			}
		}
	}
	_ = allowUnverified
	return sums
}

func detectInstalledSDKVersion(sdkStore string) string {
	curPath, err := sdk.CurrentPath(sdkStore)
	if err != nil {
		return ""
	}
	if raw, err := os.ReadFile(filepath.Join(curPath, "sdk-manifest.json")); err == nil {
		var meta sdk.Manifest
		if json.Unmarshal(raw, &meta) == nil && meta.Version != "" {
			return meta.Version
		}
	}
	return ""
}

// DetectInstalledEditorVersion inspects the installed Mercury Editor directory
// (Contents/Info.plist on macOS, version.json on Linux/Windows) and returns its
// version string and installation path.
func DetectInstalledEditorVersion(goos, appDir string) (string, string) {
	if goos == "darwin" {
		var candidates []string
		if appDir != "" {
			if strings.HasSuffix(appDir, ".app") {
				candidates = append(candidates, appDir)
			} else {
				candidates = append(candidates,
					filepath.Join(appDir, "Mercury.app"),
					filepath.Join(appDir, "Mercury Editor.app"),
				)
			}
		} else {
			candidates = append(candidates,
				"/Applications/Mercury.app",
				"/Applications/Mercury Editor.app",
			)
			if home, err := os.UserHomeDir(); err == nil && home != "" {
				candidates = append(candidates,
					filepath.Join(home, "Applications", "Mercury.app"),
					filepath.Join(home, "Applications", "Mercury Editor.app"),
				)
			}
		}
		for _, bundle := range candidates {
			plist := filepath.Join(bundle, "Contents", "Info.plist")
			if v := readPlistVersion(plist); v != "" {
				return v, bundle
			}
		}
		return "", ""
	}

	targetDir := appDir
	if targetDir == "" {
		if goos == "windows" {
			if local := os.Getenv("LOCALAPPDATA"); local != "" {
				targetDir = filepath.Join(local, "Mercury", "Editor")
			}
		} else {
			if home, err := os.UserHomeDir(); err == nil && home != "" {
				targetDir = filepath.Join(home, ".local", "share", "mercury", "editor")
			}
		}
	}
	if targetDir == "" {
		return "", ""
	}
	if v := readVersionJSON(filepath.Join(targetDir, "version.json")); v != "" {
		return v, targetDir
	}
	return "", ""
}

func readPlistVersion(plistPath string) string {
	data, err := os.ReadFile(plistPath)
	if err != nil {
		return ""
	}
	content := string(data)
	for _, key := range []string{"CFBundleShortVersionString", "CFBundleVersion"} {
		marker := "<key>" + key + "</key>"
		idx := strings.Index(content, marker)
		if idx < 0 {
			continue
		}
		rest := content[idx+len(marker):]
		start := strings.Index(rest, "<string>")
		if start < 0 {
			continue
		}
		rest = rest[start+len("<string>"):]
		end := strings.Index(rest, "</string>")
		if end < 0 {
			continue
		}
		v := strings.TrimSpace(rest[:end])
		if v != "" {
			return v
		}
	}
	return ""
}

func readVersionJSON(path string) string {
	raw, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	var payload struct {
		Version string `json:"version"`
		Tag     string `json:"tag"`
	}
	if err := json.Unmarshal(raw, &payload); err != nil {
		return ""
	}
	if payload.Version != "" {
		return strings.TrimSpace(payload.Version)
	}
	return strings.TrimSpace(payload.Tag)
}

func writeVersionJSON(dir, ver, tag string) error {
	payload := map[string]string{
		"version": ver,
		"tag":     tag,
	}
	raw, err := json.MarshalIndent(payload, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(dir, "version.json"), append(raw, '\n'), 0o644)
}

func waitForPIDExit(pid int, timeout time.Duration) error {
	if pid <= 0 {
		return nil
	}
	if timeout <= 0 {
		timeout = 30 * time.Second
	}
	deadline := time.Now().Add(timeout)
	for {
		if !discovery.IsProcessAlive(pid) {
			return nil
		}
		if time.Now().After(deadline) {
			return fmt.Errorf("timed out after %s waiting for Mercury Editor (PID %d) to exit", timeout.Round(time.Second), pid)
		}
		time.Sleep(100 * time.Millisecond)
	}
}

func ensureNoRunningEditor(opts Options) error {
	if opts.WaitPID > 0 {
		return waitForPIDExit(opts.WaitPID, opts.WaitTimeout)
	}
	if opts.Force {
		return nil
	}
	var live []discovery.Instance
	var err error
	if opts.InstancesDir != "" {
		live, err = discovery.ListLiveInDir(opts.InstancesDir)
	} else {
		live, err = discovery.ListLive()
	}
	if err != nil || len(live) == 0 {
		return nil
	}
	pids := make([]string, 0, len(live))
	for _, inst := range live {
		pids = append(pids, strconv.Itoa(inst.PID))
	}
	return fmt.Errorf("Mercury Editor is currently running (PID %s); close it before updating, or pass --wait-pid %s (or --force)",
		strings.Join(pids, ", "), pids[0])
}

func relaunchTarget(goos, target string, args []string) error {
	var cmd *exec.Cmd
	if goos == "darwin" && strings.HasSuffix(target, ".app") {
		openArgs := []string{"-a", target}
		if len(args) > 0 {
			openArgs = append(openArgs, "--args")
			openArgs = append(openArgs, args...)
		}
		cmd = exec.Command("open", openArgs...)
	} else {
		cmd = exec.Command(target, args...)
	}
	return cmd.Start()
}

func handleCLI(rel Release, targetVer string, checksums map[string]string, opts Options) (ComponentReport, error) {
	curVer := version.Version
	needed := needsUpdate(curVer, targetVer)
	if opts.Version != "" {
		needed = normalizeTag(curVer) != targetVer
	}
	rep := ComponentReport{
		Component:      "cli",
		CurrentVersion: curVer,
		LatestVersion:  targetVer,
		UpdateNeeded:   needed,
	}

	asset, ok := matchCLIAsset(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		rep.SkippedReason = fmt.Sprintf("no CLI release asset for %s/%s", opts.OS, opts.Arch)
		return rep, nil
	}
	rep.AssetName = asset.Name
	rep.AssetURL = asset.URL

	if opts.CheckOnly || !rep.UpdateNeeded {
		return rep, nil
	}

	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return rep, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	tmpDir, err := os.MkdirTemp("", "mercury-cli-update-*")
	if err != nil {
		return rep, err
	}
	defer os.RemoveAll(tmpDir)

	archivePath := filepath.Join(tmpDir, asset.Name)
	if err := sdk.DownloadFile(asset.URL, archivePath); err != nil {
		return rep, err
	}
	if expectedSHA != "" {
		if err := sdk.VerifySHA256(archivePath, expectedSHA); err != nil {
			return rep, err
		}
	}

	extractDir := filepath.Join(tmpDir, "extract")
	if err := os.MkdirAll(extractDir, 0o755); err != nil {
		return rep, err
	}
	if err := sdk.ExtractArchive(asset.Name, archivePath, extractDir); err != nil {
		return rep, err
	}

	binName := "mercury"
	if opts.OS == "windows" {
		binName = "mercury.exe"
	}
	newBin, err := findFileByName(extractDir, binName)
	if err != nil {
		return rep, fmt.Errorf("archive %s does not contain %s", asset.Name, binName)
	}

	// Smoke-check the downloaded binary before swapping.
	if err := os.Chmod(newBin, 0o755); err != nil {
		return rep, err
	}
	if out, err := exec.Command(newBin, "version").CombinedOutput(); err != nil {
		return rep, fmt.Errorf("new binary failed smoke check: %w\n%s", err, string(out))
	}

	exePath := opts.ExePath
	if exePath == "" {
		exePath, err = os.Executable()
		if err != nil {
			return rep, err
		}
		if resolved, err := filepath.EvalSymlinks(exePath); err == nil {
			exePath = resolved
		}
	}

	if err := replaceBinaryAtomically(exePath, newBin); err != nil {
		return rep, err
	}

	rep.Updated = true
	rep.TargetPath = exePath
	return rep, nil
}

// SDKInstallOptions configures installing a Mercury SDK directly from a
// published GitLab, GitHub, or custom manifest release.
type SDKInstallOptions struct {
	Source          string // "gitlab" (default), "github", or a manifest URL
	Version         string // specific release tag; empty or "latest" picks latest for Channel
	Channel         string // "stable", "rc", or "" (auto)
	SDKStore        string // override SDK store dir
	Prefix          string // custom destination directory instead of SDK store
	AllowUnverified bool
	OS              string       // override runtime.GOOS (for tests)
	Arch            string       // override runtime.GOARCH (for tests)
	StatusFn        func(string) // optional progress callback
}

// SDKInstallResult describes an SDK installed from a published release.
type SDKInstallResult struct {
	sdk.InstalledSDK
	Tag                 string `json:"tag"`
	ReleaseURL          string `json:"release_url,omitempty"`
	AssetName           string `json:"asset_name"`
	AssetURL            string `json:"asset_url"`
	ExtractedFromEditor bool   `json:"extracted_from_editor,omitempty"`
}

// InstallSDK downloads, verifies, and installs a Mercury SDK from a GitLab,
// GitHub, or manifest release. If the release does not publish a standalone
// mercury-sdk archive, it automatically extracts the bundled SDK from the
// matching mercury-editor release archive.
func InstallSDK(opts SDKInstallOptions) (SDKInstallResult, error) {
	if opts.Source == "" {
		opts.Source = "gitlab"
	}
	if opts.OS == "" {
		opts.OS = runtime.GOOS
	}
	if opts.Arch == "" {
		opts.Arch = runtime.GOARCH
	}
	wantedTag := strings.TrimSpace(opts.Version)
	if strings.EqualFold(wantedTag, "latest") {
		wantedTag = ""
	}
	channel := opts.Channel
	if strings.TrimSpace(channel) == "" {
		channel = NormalizeChannel("")
	} else {
		channel = NormalizeChannel(channel)
	}

	_, kind, err := resolveSource(opts.Source)
	if err != nil {
		return SDKInstallResult{}, err
	}

	statusf := func(format string, args ...any) {
		if opts.StatusFn != nil {
			opts.StatusFn(fmt.Sprintf(format, args...))
		}
	}

	if wantedTag != "" {
		statusf("Resolving release %s...", wantedTag)
	} else {
		statusf("Resolving latest release (channel: %s)...", channel)
	}

	rel, _, _, _, err := fetchReleaseConditional(opts.Source, wantedTag, channel, "")
	if err != nil {
		// If the caller asked for latest without explicitly specifying a channel
		// and no stable release has been published yet, fall back to the RC channel
		// so `mercury sdk install --version latest` works during prerelease cycles.
		if wantedTag == "" && strings.TrimSpace(opts.Channel) == "" && errors.Is(err, errNoStableRelease) {
			rel, _, _, _, err = fetchReleaseConditional(opts.Source, "", ChannelRC, "")
		}
		if err != nil {
			return SDKInstallResult{}, err
		}
	}

	asset, fromEditor, ok := matchSDKAssetWithFallback(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		return SDKInstallResult{}, fmt.Errorf("release %s has no SDK or Editor archive for %s/%s", rel.Tag, opts.OS, opts.Arch)
	}

	checksums := loadChecksums(rel, opts.AllowUnverified)
	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return SDKInstallResult{}, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	targetVer := normalizeTag(rel.Tag)
	if targetVer == "" {
		targetVer = rel.Tag
	}
	sourceLabel := kind
	if sourceLabel == "" {
		sourceLabel = "release"
	}

	if fromEditor {
		statusf("Downloading %s (extracting bundled SDK)...", asset.Name)
	} else {
		statusf("Downloading %s...", asset.Name)
	}

	installed, err := sdk.InstallFromArchiveWithSource(opts.SDKStore, asset.URL, targetVer, expectedSHA, opts.Prefix, sourceLabel)
	if err != nil {
		return SDKInstallResult{}, err
	}

	return SDKInstallResult{
		InstalledSDK:        installed,
		Tag:                 rel.Tag,
		ReleaseURL:          rel.ReleaseURL,
		AssetName:           asset.Name,
		AssetURL:            asset.URL,
		ExtractedFromEditor: fromEditor,
	}, nil
}

func handleSDK(rel Release, targetVer string, checksums map[string]string, opts Options) (ComponentReport, error) {
	curVer := detectInstalledSDKVersion(opts.SDKStore)
	needed := curVer == "" || needsUpdate(curVer, targetVer)
	if opts.Version != "" {
		needed = normalizeTag(curVer) != targetVer
	}

	rep := ComponentReport{
		Component:      "sdk",
		CurrentVersion: curVer,
		LatestVersion:  targetVer,
		UpdateNeeded:   needed,
	}

	asset, _, ok := matchSDKAssetWithFallback(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		rep.SkippedReason = fmt.Sprintf("no SDK release asset for %s/%s", opts.OS, opts.Arch)
		return rep, nil
	}
	rep.AssetName = asset.Name
	rep.AssetURL = asset.URL

	if opts.CheckOnly || !rep.UpdateNeeded {
		return rep, nil
	}

	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return rep, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	_, sourceKind, _ := resolveSource(opts.Source)
	if sourceKind == "" {
		sourceKind = "release"
	}
	installed, err := sdk.InstallFromArchiveWithSource(opts.SDKStore, asset.URL, targetVer, expectedSHA, "", sourceKind)
	if err != nil {
		return rep, err
	}
	rep.Updated = true
	rep.TargetPath = installed.Path
	return rep, nil
}

func handleEditor(rel Release, targetVer string, checksums map[string]string, opts Options) (ComponentReport, error) {
	curVer, detectedPath := DetectInstalledEditorVersion(opts.OS, opts.AppDir)
	needed := curVer == "" || needsUpdate(curVer, targetVer)
	if opts.Version != "" {
		needed = normalizeTag(curVer) != targetVer
	}
	rep := ComponentReport{
		Component:      "editor",
		CurrentVersion: curVer,
		LatestVersion:  targetVer,
		UpdateNeeded:   needed,
		TargetPath:     detectedPath,
	}

	asset, ok := matchEditorAsset(rel.Assets, opts.OS, opts.Arch)
	if !ok {
		rep.SkippedReason = fmt.Sprintf("no Editor release asset for %s/%s", opts.OS, opts.Arch)
		return rep, nil
	}
	rep.AssetName = asset.Name
	rep.AssetURL = asset.URL

	if opts.CheckOnly || !rep.UpdateNeeded {
		return rep, nil
	}

	expectedSHA := checksums[asset.Name]
	if expectedSHA == "" && !opts.AllowUnverified {
		return rep, fmt.Errorf("no SHA-256 checksum found for %s (pass --allow-unverified to bypass)", asset.Name)
	}

	// Download & verify before waiting on editor exit so downtime is minimal.
	tmpDir, err := os.MkdirTemp("", "mercury-editor-update-*")
	if err != nil {
		return rep, err
	}
	defer os.RemoveAll(tmpDir)

	archivePath := filepath.Join(tmpDir, asset.Name)
	if err := sdk.DownloadFile(asset.URL, archivePath); err != nil {
		return rep, err
	}
	if expectedSHA != "" {
		if err := sdk.VerifySHA256(archivePath, expectedSHA); err != nil {
			return rep, err
		}
	}

	extractDir := filepath.Join(tmpDir, "extract")
	if err := os.MkdirAll(extractDir, 0o755); err != nil {
		return rep, err
	}
	if err := sdk.ExtractArchive(asset.Name, archivePath, extractDir); err != nil {
		return rep, err
	}

	// Ensure no running Mercury Editor holds files open before atomic swap.
	if err := ensureNoRunningEditor(opts); err != nil {
		return rep, err
	}

	appDir := opts.AppDir
	if opts.OS == "darwin" {
		if appDir == "" {
			if detectedPath != "" {
				appDir = filepath.Dir(detectedPath)
			} else {
				appDir = "/Applications"
			}
		}
		srcApp, err := findDirByName(extractDir, "Mercury.app")
		if err != nil {
			srcApp, err = findDirByName(extractDir, "Mercury Editor.app")
			if err != nil {
				return rep, err
			}
		}
		destApp := appDir
		if !strings.HasSuffix(destApp, ".app") {
			destApp = filepath.Join(appDir, filepath.Base(srcApp))
		}
		if err := replaceDirAtomically(destApp, srcApp); err != nil {
			return rep, err
		}
		rep.TargetPath = destApp
	} else {
		if appDir == "" {
			if opts.OS == "windows" {
				appDir = filepath.Join(os.Getenv("LOCALAPPDATA"), "Mercury", "Editor")
			} else {
				home, _ := os.UserHomeDir()
				appDir = filepath.Join(home, ".local", "share", "mercury", "editor")
			}
		}
		srcRoot := extractDir
		entries, _ := os.ReadDir(extractDir)
		if len(entries) == 1 && entries[0].IsDir() {
			srcRoot = filepath.Join(extractDir, entries[0].Name())
		}
		if readVersionJSON(filepath.Join(srcRoot, "version.json")) == "" {
			_ = writeVersionJSON(srcRoot, targetVer, rel.Tag)
		}
		if err := replaceDirAtomically(appDir, srcRoot); err != nil {
			return rep, err
		}
		if opts.OS == "linux" {
			if _, err := installLinuxDesktopEntry(appDir, "", "", opts.XDGDataHome); err != nil {
				return rep, err
			}
		}
		rep.TargetPath = appDir
	}

	rep.Updated = true
	return rep, nil
}

func matchCLIAsset(assets []Asset, goos, goarch string) (Asset, bool) {
	return matchAsset(assets, "mercury-", goos, goarch, func(name string) bool {
		return !strings.Contains(name, "sdk") && !strings.Contains(name, "editor")
	})
}

func matchSDKAsset(assets []Asset, goos, goarch string) (Asset, bool) {
	return matchAsset(assets, "mercury-sdk-", goos, goarch, nil)
}

func matchSDKAssetWithFallback(assets []Asset, goos, goarch string) (Asset, bool, bool) {
	if a, ok := matchSDKAsset(assets, goos, goarch); ok {
		return a, false, true
	}
	if a, ok := matchEditorAsset(assets, goos, goarch); ok {
		return a, true, true
	}
	return Asset{}, false, false
}

func matchEditorAsset(assets []Asset, goos, goarch string) (Asset, bool) {
	if a, ok := matchAsset(assets, "mercury-editor-", goos, goarch, nil); ok {
		return a, true
	}
	for _, a := range assets {
		low := strings.ToLower(a.Name)
		if goos == "darwin" && strings.Contains(low, "mercury editor") && strings.HasSuffix(low, ".zip") {
			return a, true
		}
	}
	return Asset{}, false
}

func matchAsset(assets []Asset, prefix, goos, goarch string, extra func(string) bool) (Asset, bool) {
	osAliases := []string{goos}
	if goos == "darwin" {
		osAliases = append(osAliases, "macos")
	}
	archAliases := []string{goarch}
	if goarch == "amd64" {
		archAliases = append(archAliases, "x86_64")
	}
	otherArchTokens := []string{"amd64", "x86_64", "arm64", "aarch64"}

	var darwinFallback *Asset
	for _, a := range assets {
		low := strings.ToLower(a.Name)
		if !strings.HasPrefix(low, prefix) {
			continue
		}
		if extra != nil && !extra(low) {
			continue
		}
		osMatch := false
		for _, oa := range osAliases {
			if strings.Contains(low, oa) {
				osMatch = true
				break
			}
		}
		if !osMatch {
			continue
		}
		archMatch := false
		for _, aa := range archAliases {
			if strings.Contains(low, aa) {
				archMatch = true
				break
			}
		}
		if archMatch {
			return a, true
		}
		if goos == "darwin" && darwinFallback == nil {
			// Only accept an arch-less macOS archive as fallback (do not pick an
			// explicit wrong-arch binary like amd64 on arm64).
			hasOtherArch := false
			for _, tok := range otherArchTokens {
				if strings.Contains(low, tok) {
					hasOtherArch = true
					break
				}
			}
			if !hasOtherArch {
				candidate := a
				darwinFallback = &candidate
			}
		}
	}
	if darwinFallback != nil {
		return *darwinFallback, true
	}
	return Asset{}, false
}

func replaceBinaryAtomically(dest, src string) error {
	dir := filepath.Dir(dest)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	staged := dest + ".new"
	backup := dest + ".bak"
	_ = os.Remove(staged)
	_ = os.Remove(backup)

	in, err := os.Open(src)
	if err != nil {
		return err
	}
	out, err := os.OpenFile(staged, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o755)
	if err != nil {
		_ = in.Close()
		return err
	}
	_, copyErr := io.Copy(out, in)
	closeErr := out.Close()
	_ = in.Close()
	if copyErr != nil {
		_ = os.Remove(staged)
		return copyErr
	}
	if closeErr != nil {
		_ = os.Remove(staged)
		return closeErr
	}

	hadOld := false
	if _, err := os.Lstat(dest); err == nil {
		if err := os.Rename(dest, backup); err != nil {
			_ = os.Remove(staged)
			return err
		}
		hadOld = true
	}
	if err := os.Rename(staged, dest); err != nil {
		if hadOld {
			_ = os.Rename(backup, dest)
		}
		_ = os.Remove(staged)
		return err
	}
	_ = os.Remove(backup)
	return nil
}

func replaceDirAtomically(dest, src string) error {
	parent := filepath.Dir(dest)
	if err := os.MkdirAll(parent, 0o755); err != nil {
		return err
	}
	staged := dest + ".new"
	backup := dest + ".bak"
	_ = os.RemoveAll(staged)
	_ = os.RemoveAll(backup)

	// Prefer an instant same-filesystem rename when src is already staged on
	// the target volume; fall back to copyTree across filesystems (EXDEV).
	if err := os.Rename(src, staged); err != nil {
		_ = os.RemoveAll(staged)
		if copyErr := copyTree(src, staged); copyErr != nil {
			_ = os.RemoveAll(staged)
			return copyErr
		}
	}

	hadOld := false
	if _, err := os.Lstat(dest); err == nil {
		if err := os.Rename(dest, backup); err != nil {
			_ = os.RemoveAll(staged)
			return err
		}
		hadOld = true
	}
	if err := os.Rename(staged, dest); err != nil {
		if hadOld {
			_ = os.Rename(backup, dest)
		}
		_ = os.RemoveAll(staged)
		return err
	}
	_ = os.RemoveAll(backup)
	return nil
}

func copyTree(src, dst string) error {
	return filepath.Walk(src, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(src, path)
		if err != nil {
			return err
		}
		target := filepath.Join(dst, rel)
		if info.Mode()&os.ModeSymlink != 0 {
			link, err := os.Readlink(path)
			if err != nil {
				return err
			}
			return os.Symlink(link, target)
		}
		if info.IsDir() {
			return os.MkdirAll(target, info.Mode()|0o755)
		}
		in, err := os.Open(path)
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, info.Mode()&0o777)
		if err != nil {
			return err
		}
		if _, err := io.Copy(out, in); err != nil {
			_ = out.Close()
			return err
		}
		return out.Close()
	})
}

func findFileByName(root, target string) (string, error) {
	var found string
	err := filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if !info.IsDir() && info.Name() == target {
			found = path
			return filepath.SkipAll
		}
		return nil
	})
	if err != nil && !errors.Is(err, filepath.SkipAll) {
		return "", err
	}
	if found == "" {
		return "", fmt.Errorf("%s not found under %s", target, root)
	}
	return found, nil
}

func findDirByName(root, target string) (string, error) {
	var found string
	err := filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if info.IsDir() && info.Name() == target {
			found = path
			return filepath.SkipAll
		}
		return nil
	})
	if err != nil && !errors.Is(err, filepath.SkipAll) {
		return "", err
	}
	if found == "" {
		return "", fmt.Errorf("%s not found under %s", target, root)
	}
	return found, nil
}

func expandComponents(spec string) []string {
	switch strings.ToLower(spec) {
	case "all":
		return []string{"cli", "sdk", "editor"}
	case "cli", "sdk", "editor":
		return []string{strings.ToLower(spec)}
	default:
		return nil
	}
}

// NormalizeTag strips leading "release/" and "v" prefixes from a release tag.
func NormalizeTag(tag string) string {
	return normalizeTag(tag)
}

func normalizeTag(tag string) string {
	t := strings.TrimSpace(tag)
	t = strings.TrimPrefix(t, "release/")
	t = strings.TrimPrefix(t, "v")
	return t
}

func needsUpdate(current, latest string) bool {
	if current == "" || current == "dev" || strings.HasSuffix(current, "-dev") {
		return true
	}
	return compareSemver(normalizeTag(current), normalizeTag(latest)) < 0
}

func compareSemver(a, b string) int {
	pa := parseSemverParts(a)
	pb := parseSemverParts(b)
	for i := 0; i < 3; i++ {
		if pa[i] < pb[i] {
			return -1
		}
		if pa[i] > pb[i] {
			return 1
		}
	}
	if a == b {
		return 0
	}
	if strings.Contains(a, "-") && !strings.Contains(b, "-") {
		return -1
	}
	if !strings.Contains(a, "-") && strings.Contains(b, "-") {
		return 1
	}
	return strings.Compare(a, b)
}

func parseSemverParts(v string) [3]int {
	core := strings.SplitN(v, "-", 2)[0]
	parts := strings.Split(core, ".")
	var out [3]int
	for i := 0; i < 3 && i < len(parts); i++ {
		n, _ := strconv.Atoi(parts[i])
		out[i] = n
	}
	return out
}

func httpGetBytes(rawURL string) ([]byte, error) {
	body, _, _, err := httpGetBytesConditional(rawURL, "")
	return body, err
}

func httpGetBytesConditional(rawURL, ifNoneMatch string) ([]byte, string, int, error) {
	if err := sdk.ValidateDownloadURL(rawURL); err != nil {
		return nil, "", 0, err
	}
	client := &http.Client{Timeout: 30 * time.Second}
	req, err := http.NewRequest(http.MethodGet, rawURL, nil)
	if err != nil {
		return nil, "", 0, err
	}
	req.Header.Set("User-Agent", sdk.UserAgent())
	req.Header.Set("Accept", "application/json, application/atom+xml, application/rss+xml, application/xml, text/plain, */*")
	if ifNoneMatch != "" {
		req.Header.Set("If-None-Match", ifNoneMatch)
	}
	resp, err := client.Do(req)
	if err != nil {
		return nil, "", 0, err
	}
	defer resp.Body.Close()
	etag := resp.Header.Get("ETag")
	if resp.StatusCode == http.StatusNotModified {
		return nil, etag, resp.StatusCode, nil
	}
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return nil, etag, resp.StatusCode, fmt.Errorf("GET %s returned HTTP %d", rawURL, resp.StatusCode)
	}
	body, err := io.ReadAll(resp.Body)
	return body, etag, resp.StatusCode, err
}
