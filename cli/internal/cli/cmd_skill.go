// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/skill"
	"github.com/spf13/cobra"
)

func newSkillCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "skill",
		Short: "Install, inspect, or read the Mercury Agent Skill for coding agents",
		Long: `Manage the Mercury Agent Skill (SKILL.md + references/) globally for coding
agents such as Claude Code, OpenAI Codex, Gemini CLI, Antigravity, and Cursor.`,
	}

	cmd.AddCommand(
		newSkillInstallCmd(app),
		newSkillUninstallCmd(app),
		newSkillListCmd(app),
		newSkillShowCmd(app),
	)
	return cmd
}

func newSkillInstallCmd(app *App) *cobra.Command {
	var (
		agents []string
		dir    string
		dryRun bool
	)
	cmd := &cobra.Command{
		Use:   "install",
		Short: "Install the Mercury Agent Skill globally for coding agents",
		Long: `Install the embedded Mercury Agent Skill (SKILL.md and references/) into
global agent skill directories under $HOME.

By default (--agent auto), installs into ~/.agents/skills/mercury plus any
detected agent home (~/.claude, ~/.codex, ~/.gemini, ~/.cursor). Pass
--agent all to install for every supported agent, or --dir to target a custom
path.`,
		Args: cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			rep, err := skill.Install(skill.Options{
				Agents: agents,
				Dir:    dir,
				DryRun: dryRun,
			})
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(rep)
			}
			for _, t := range rep.Targets {
				verb := "Installed"
				if dryRun {
					verb = "Would install"
				}
				fmt.Fprintf(app.Stdout, "%s mercury skill (%s) -> %s\n", verb, t.Agent, t.Path)
			}
			if !dryRun && len(rep.Targets) > 0 {
				fmt.Fprintf(app.Stdout, "\nInstalled %d file(s) to %d target(s). Run `mercury skill list` to check status.\n",
					len(rep.Targets[0].Files), len(rep.Targets))
			}
			return nil
		},
	}
	cmd.Flags().StringSliceVar(&agents, "agent", nil, "Target agent(s): auto (default), all, or comma-separated agents,claude,codex,gemini,cursor")
	cmd.Flags().StringVar(&dir, "dir", "", "Install directly into a custom skill directory instead of global agent paths")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Preview target directories without writing files")
	return cmd
}

func newSkillUninstallCmd(app *App) *cobra.Command {
	var (
		agents []string
		dir    string
		dryRun bool
	)
	cmd := &cobra.Command{
		Use:   "uninstall",
		Short: "Remove installed Mercury Agent Skill directories",
		Args:  cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			rep, err := skill.Uninstall(skill.Options{
				Agents: agents,
				Dir:    dir,
				DryRun: dryRun,
			})
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(rep)
			}
			if len(rep.Targets) == 0 {
				fmt.Fprintln(app.Stdout, "No installed mercury skills found.")
				return nil
			}
			for _, t := range rep.Targets {
				switch t.Status {
				case "removed":
					fmt.Fprintf(app.Stdout, "Removed mercury skill (%s): %s\n", t.Agent, t.Path)
				case "planned":
					fmt.Fprintf(app.Stdout, "Would remove mercury skill (%s): %s\n", t.Agent, t.Path)
				default:
					fmt.Fprintf(app.Stdout, "Not installed (%s): %s\n", t.Agent, t.Path)
				}
			}
			return nil
		},
	}
	cmd.Flags().StringSliceVar(&agents, "agent", nil, "Target agent(s): auto (installed only), all, or comma-separated agents,claude,codex,gemini,cursor")
	cmd.Flags().StringVar(&dir, "dir", "", "Remove a custom skill directory instead of global agent paths")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Preview removals without deleting files")
	return cmd
}

func newSkillListCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:     "list",
		Aliases: []string{"status"},
		Short:   "Show global Mercury Agent Skill install status across coding agents",
		Args:    cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			statuses, err := skill.Status("")
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]any{
					"skill":   skill.SkillName,
					"targets": statuses,
				})
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "AGENT\tDETECTED\tSTATUS\tPATH")
			for _, s := range statuses {
				detected := "no"
				if s.Detected {
					detected = "yes"
				}
				state := "not installed"
				if s.Installed {
					if s.UpToDate {
						state = "installed"
					} else {
						state = "outdated"
					}
				}
				fmt.Fprintf(tw, "%s\t%s\t%s\t%s\n", s.Agent, detected, state, s.Path)
			}
			return tw.Flush()
		},
	}
}

func newSkillShowCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "show [SKILL.md|cpp|cli|formats]",
		Short: "Print an embedded Mercury skill or reference document (works offline)",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(_ *cobra.Command, args []string) error {
			target := "SKILL.md"
			if len(args) == 1 {
				target = args[0]
			}
			canonical, data, err := skill.ReadFile(target)
			if err != nil {
				return err
			}
			if app.JSON {
				files, _ := skill.ListFiles()
				return app.writeJSON(map[string]any{
					"file":      canonical,
					"content":   string(data),
					"available": files,
				})
			}
			text := string(data)
			if !strings.HasSuffix(text, "\n") {
				text += "\n"
			}
			_, err = fmt.Fprint(app.Stdout, text)
			return err
		},
	}
}
