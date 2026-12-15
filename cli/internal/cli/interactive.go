// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"io"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"git.smadhur.dev/mercury/cli/internal/update"
	"github.com/spf13/cobra"
	"github.com/spf13/pflag"
)

var globalFlagNames = map[string]bool{
	"json":            true,
	"interactive":     true,
	"non-interactive": true,
	"project":         true,
	"pid":             true,
	"endpoint":        true,
	"token":           true,
	"timeout":         true,
	"help":            true,
}

func (a *App) canPrompt() bool {
	if a.NonInteractive || a.JSON {
		return false
	}
	if a.Interactive {
		return true
	}
	return prompt.IsTerminal(a.Stdin)
}

func anyCommandFlagChanged(cmd *cobra.Command) bool {
	changed := false
	cmd.Flags().Visit(func(f *pflag.Flag) {
		if !globalFlagNames[f.Name] {
			changed = true
		}
	})
	return changed
}

// shouldPromptAll reports whether a command with many options should walk the
// user through its options interactively (either because no command-specific
// flags were supplied in an interactive terminal, or because -i/--interactive
// was explicitly requested).
func (a *App) shouldPromptAll(cmd *cobra.Command) bool {
	if !a.canPrompt() {
		return false
	}
	return a.Interactive || !anyCommandFlagChanged(cmd)
}

func (a *App) prompter() *prompt.Prompter {
	return prompt.New(a.Stdin, a.Stderr)
}

func (a *App) pickReleaseVersion(
	p *prompt.Prompter,
	source string,
	channel string,
	allowLatest bool,
	installed map[string]bool,
	activeVer string,
) (string, error) {
	p.Note("Fetching available versions from %s RSS feed...", displaySourceName(source))
	releases, feedURL, err := update.ListVersions(source, channel)
	if err != nil {
		return "", fmt.Errorf("fetch release versions from %s: %w", feedURL, err)
	}
	if len(releases) == 0 {
		if channel == update.ChannelStable {
			return "", fmt.Errorf("no stable releases found at %s (try --channel all or --channel rc)", feedURL)
		}
		return "", fmt.Errorf("no releases found at %s", feedURL)
	}

	opts := make([]prompt.Option, 0, len(releases)+1)
	if allowLatest {
		latestDesc := fmt.Sprintf("latest available (%s)", releases[0].Tag)
		opts = append(opts, prompt.Option{
			Value:       releases[0].Tag,
			Label:       "latest",
			Description: latestDesc,
		})
	}
	for _, r := range releases {
		norm := update.NormalizeTag(r.Tag)
		var meta []string
		if update.IsNightlyTag(r.Tag) {
			meta = append(meta, "nightly")
		} else if r.Prerelease {
			meta = append(meta, "rc/prerelease")
		} else {
			meta = append(meta, "stable")
		}
		if date := shortDate(r.PublishedAt); date != "" {
			meta = append(meta, date)
		}
		if activeVer != "" && (activeVer == r.Tag || activeVer == norm) {
			meta = append(meta, "active")
		} else if installed != nil && (installed[r.Tag] || installed[norm]) {
			meta = append(meta, "installed")
		}
		desc := strings.Join(meta, ", ")
		if summary := update.FirstSummaryLine(r.ReleaseNotes, 56); summary != "" && summary != r.Tag && summary != r.Name {
			if desc != "" {
				desc += " - " + summary
			} else {
				desc = summary
			}
		}
		opts = append(opts, prompt.Option{
			Value:       r.Tag,
			Label:       r.Tag,
			Description: desc,
		})
	}

	choice, err := p.Select("Select a version", opts, 0)
	if err != nil {
		return "", err
	}
	return choice.Value, nil
}

func displaySourceName(source string) string {
	switch strings.ToLower(strings.TrimSpace(source)) {
	case "", "gitlab", "gitlab-rss", "rss":
		return "GitLab"
	case "github":
		return "GitHub"
	default:
		return source
	}
}

func shortDate(ts string) string {
	ts = strings.TrimSpace(ts)
	if len(ts) >= 10 && ts[4] == '-' && ts[7] == '-' {
		return ts[:10]
	}
	return ts
}

func writeReleasesTable(w io.Writer, releases []update.Release, installed map[string]bool, activeVer string) error {
	tw := newTabWriter(w)
	if installed != nil {
		fmt.Fprintln(tw, "TAG\tCHANNEL\tPUBLISHED\tSDK\tSUMMARY")
	} else {
		fmt.Fprintln(tw, "TAG\tCHANNEL\tPUBLISHED\tSUMMARY")
	}
	for _, r := range releases {
		ch := "stable"
		if update.IsNightlyTag(r.Tag) {
			ch = "nightly"
		} else if r.Prerelease {
			ch = "rc"
		}
		date := shortDate(r.PublishedAt)
		if date == "" {
			date = "-"
		}
		summary := update.FirstSummaryLine(r.ReleaseNotes, 64)
		if installed != nil {
			norm := update.NormalizeTag(r.Tag)
			state := "-"
			if activeVer != "" && (activeVer == r.Tag || activeVer == norm) {
				state = "* active"
			} else if installed[r.Tag] || installed[norm] {
				state = "installed"
			}
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\n", r.Tag, ch, date, state, summary)
		} else {
			fmt.Fprintf(tw, "%s\t%s\t%s\t%s\n", r.Tag, ch, date, summary)
		}
	}
	return tw.Flush()
}
