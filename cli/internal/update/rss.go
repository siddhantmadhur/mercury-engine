// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package update

import (
	"bytes"
	"encoding/xml"
	"fmt"
	"html"
	"net/url"
	"regexp"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/sdk"
)

// DefaultGitLabRSS is the Atom/RSS feed of Mercury releases published on GitLab.
const DefaultGitLabRSS = "https://git.smadhur.dev/mercury/mercury/-/releases.atom"

// ChannelAll returns every published release regardless of prerelease status.
const ChannelAll = "all"

type atomFeed struct {
	XMLName xml.Name    `xml:"feed"`
	Title   string      `xml:"title"`
	Entries []atomEntry `xml:"entry"`
}

type atomEntry struct {
	ID        string     `xml:"id"`
	Title     string     `xml:"title"`
	Links     []atomLink `xml:"link"`
	Summary   string     `xml:"summary"`
	Content   string     `xml:"content"`
	Published string     `xml:"published"`
	Updated   string     `xml:"updated"`
}

type atomLink struct {
	Href string `xml:"href,attr"`
	Rel  string `xml:"rel,attr"`
}

type rssDocument struct {
	XMLName xml.Name `xml:"rss"`
	Channel struct {
		Title string    `xml:"title"`
		Items []rssItem `xml:"item"`
	} `xml:"channel"`
}

type rssItem struct {
	Title       string `xml:"title"`
	Link        string `xml:"link"`
	GUID        string `xml:"guid"`
	Description string `xml:"description"`
	PubDate     string `xml:"pubDate"`
}

var (
	htmlTagRe       = regexp.MustCompile(`<[^>]+>`)
	multiNewlineRe  = regexp.MustCompile(`\n{3,}`)
	blockBreakTagRe = regexp.MustCompile(`(?i)</?(?:p|li|br|div|ul|ol|h[1-6])[^>]*>`)
)

// ParseRSSFeed parses a GitLab Atom release feed (<feed><entry>) or an RSS 2.0
// feed (<rss><channel><item>) into a slice of Release metadata entries.
func ParseRSSFeed(body []byte) ([]Release, error) {
	trimmed := bytes.TrimSpace(body)
	if len(trimmed) == 0 {
		return nil, fmt.Errorf("empty RSS/Atom feed")
	}

	var atom atomFeed
	if err := xml.Unmarshal(trimmed, &atom); err == nil && atom.XMLName.Local == "feed" {
		out := make([]Release, 0, len(atom.Entries))
		for _, e := range atom.Entries {
			linkURL := pickAtomLink(e.Links)
			if linkURL == "" && (strings.HasPrefix(e.ID, "http://") || strings.HasPrefix(e.ID, "https://")) {
				linkURL = strings.TrimSpace(e.ID)
			}
			tag := extractTagFromReleaseURL(linkURL)
			if tag == "" {
				tag = extractTagFromReleaseURL(e.ID)
			}
			if tag == "" {
				tag = strings.TrimSpace(e.Title)
			}
			if tag == "" {
				continue
			}
			pub := strings.TrimSpace(e.Published)
			if pub == "" {
				pub = strings.TrimSpace(e.Updated)
			}
			notes := cleanFeedText(e.Content)
			if notes == "" {
				notes = cleanFeedText(e.Summary)
			}
			name := strings.TrimSpace(e.Title)
			if name == "" {
				name = tag
			}
			out = append(out, Release{
				Tag:          tag,
				Name:         name,
				PublishedAt:  pub,
				ReleaseURL:   linkURL,
				ReleaseNotes: notes,
				Prerelease:   isPrereleaseTag(tag),
			})
		}
		return out, nil
	}

	var rss rssDocument
	if err := xml.Unmarshal(trimmed, &rss); err == nil && rss.XMLName.Local == "rss" {
		out := make([]Release, 0, len(rss.Channel.Items))
		for _, item := range rss.Channel.Items {
			linkURL := strings.TrimSpace(item.Link)
			tag := extractTagFromReleaseURL(linkURL)
			if tag == "" {
				tag = extractTagFromReleaseURL(item.GUID)
			}
			if tag == "" {
				tag = strings.TrimSpace(item.Title)
			}
			if tag == "" {
				continue
			}
			name := strings.TrimSpace(item.Title)
			if name == "" {
				name = tag
			}
			out = append(out, Release{
				Tag:          tag,
				Name:         name,
				PublishedAt:  strings.TrimSpace(item.PubDate),
				ReleaseURL:   linkURL,
				ReleaseNotes: cleanFeedText(item.Description),
				Prerelease:   isPrereleaseTag(tag),
			})
		}
		return out, nil
	}

	return nil, fmt.Errorf("failed to parse XML as Atom or RSS feed")
}

func pickAtomLink(links []atomLink) string {
	for _, l := range links {
		if (l.Rel == "" || l.Rel == "alternate") && strings.TrimSpace(l.Href) != "" {
			return strings.TrimSpace(l.Href)
		}
	}
	for _, l := range links {
		if strings.TrimSpace(l.Href) != "" {
			return strings.TrimSpace(l.Href)
		}
	}
	return ""
}

func extractTagFromReleaseURL(raw string) string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return ""
	}
	for _, marker := range []string{"/-/releases/", "/releases/tag/"} {
		if idx := strings.Index(raw, marker); idx >= 0 {
			rest := raw[idx+len(marker):]
			if q := strings.IndexAny(rest, "?#"); q >= 0 {
				rest = rest[:q]
			}
			rest = strings.Trim(rest, "/")
			if rest == "" || rest == "permalink" {
				return ""
			}
			if unescaped, err := url.PathUnescape(rest); err == nil && unescaped != "" {
				return unescaped
			}
			return rest
		}
	}
	return ""
}

func cleanFeedText(raw string) string {
	if strings.TrimSpace(raw) == "" {
		return ""
	}
	// Atom HTML content is often entity-encoded inside XML; unescape once before
	// stripping tags, then unescape any remaining entities.
	s := html.UnescapeString(raw)
	s = blockBreakTagRe.ReplaceAllString(s, "\n")
	s = htmlTagRe.ReplaceAllString(s, "")
	s = html.UnescapeString(s)
	lines := strings.Split(s, "\n")
	cleaned := make([]string, 0, len(lines))
	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line != "" {
			cleaned = append(cleaned, line)
		}
	}
	joined := strings.Join(cleaned, "\n")
	return strings.TrimSpace(multiNewlineRe.ReplaceAllString(joined, "\n\n"))
}

// ListVersions fetches all available Mercury versions from the GitHub Releases
// API (default) or a custom RSS/Atom/JSON URL.
//
// Channel may be "" or "all" (every version), "stable" (non-prereleases only),
// "rc" (stable + release candidates, excluding nightlies), or "nightly" (all).
func ListVersions(source, channel string) ([]Release, string, error) {
	feedURL, kind, err := resolveVersionFeedSource(source)
	if err != nil {
		return nil, "", err
	}

	reqURL := feedURL
	if kind == "github" && !strings.Contains(reqURL, "per_page=") {
		sep := "?"
		if strings.Contains(reqURL, "?") {
			sep = "&"
		}
		reqURL += sep + "per_page=100"
	}

	body, err := httpGetBytes(reqURL)
	if err != nil {
		return nil, feedURL, err
	}

	var releases []Release
	switch kind {
	case "rss":
		releases, err = ParseRSSFeed(body)
	case "github":
		releases, err = parseGitHubReleases(body)
	case "auto":
		trimmed := bytes.TrimSpace(body)
		if bytes.HasPrefix(trimmed, []byte("<")) {
			releases, err = ParseRSSFeed(body)
		} else {
			releases, err = parseManifest(body)
			if err != nil {
				releases, err = parseGitHubReleases(body)
			}
			if err != nil {
				releases, err = parseGitLabReleases(body)
			}
		}
	}
	if err != nil {
		return nil, feedURL, err
	}

	ch := strings.ToLower(strings.TrimSpace(channel))
	switch ch {
	case ChannelStable:
		filtered := make([]Release, 0, len(releases))
		for _, r := range releases {
			if !r.Prerelease && !isPrereleaseTag(r.Tag) {
				filtered = append(filtered, r)
			}
		}
		releases = filtered
	case ChannelRC:
		filtered := make([]Release, 0, len(releases))
		for _, r := range releases {
			if !isNightlyTag(r.Tag) {
				filtered = append(filtered, r)
			}
		}
		releases = filtered
	}

	return releases, feedURL, nil
}

func resolveVersionFeedSource(source string) (feedURL, kind string, err error) {
	switch strings.ToLower(strings.TrimSpace(source)) {
	case "", "github", "gitlab", "gitlab-rss", "rss":
		return DefaultGitHubAPI, "github", nil
	default:
		if !strings.HasPrefix(source, "http://") && !strings.HasPrefix(source, "https://") {
			return "", "", fmt.Errorf("unsupported release source %q (use github, gitlab, or an http(s) RSS/manifest URL)", source)
		}
		if err := sdk.ValidateDownloadURL(source); err != nil {
			return "", "", err
		}
		return source, "auto", nil
	}
}

// FirstSummaryLine returns the first non-empty line of release notes, truncated
// to maxLen runes for compact table / menu display.
func FirstSummaryLine(notes string, maxLen int) string {
	for _, line := range strings.Split(notes, "\n") {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		runes := []rune(line)
		if maxLen > 3 && len(runes) > maxLen {
			return string(runes[:maxLen-3]) + "..."
		}
		return line
	}
	return ""
}
