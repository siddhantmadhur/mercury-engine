// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/mcpserver"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"git.smadhur.dev/mercury/cli/internal/version"
	"github.com/spf13/cobra"
)

func newMCPCmd(app *App) *cobra.Command {
	var (
		toolsMode     string
		toolGroups    []string
		excludeGroups []string
		maxCallSecs   int
	)

	cmd := &cobra.Command{
		Use:   "mcp",
		Short: "Run a stdio MCP server bridged to the running Mercury Editor",
		Long: `Expose Mercury Editor's tools, resources, and live project guides over the
Model Context Protocol (MCP) on stdin/stdout.

Each call connects lazily to the running Mercury Editor via instance discovery,
so the editor can be started or restarted independently.

Use 'mercury mcp configure <client>' to register Mercury in Claude Code, Codex,
Cursor, Claude Desktop, or VS Code.`,
		RunE: func(cmd *cobra.Command, _ []string) error {
			adapter, err := mcpserver.New(mcpserver.Config{
				ToolsMode:          toolsMode,
				ToolGroups:         toolGroups,
				ExcludeToolGroups:  excludeGroups,
				MaxCallSecs:        maxCallSecs,
				Target:             app.targetOpts(),
				InstancesDir:       app.InstancesDir,
				FallbackClientName: app.Client,
				Version:            version.Version,
			})
			if err != nil {
				return &UsageError{Err: err}
			}
			return adapter.RunStdio(cmd.Context())
		},
	}

	f := cmd.Flags()
	f.StringVar(&toolsMode, "tools", mcpserver.ToolsModeFull, "Tool discovery mode: full (all tools) or search (3 meta-tools)")
	f.StringSliceVar(&toolGroups, "tool-groups", nil, "Only expose these tool groups (scene,assets,scripts,play,test,debug,docs,package)")
	f.StringSliceVar(&excludeGroups, "exclude-tool-groups", nil, "Exclude these tool groups")
	f.IntVar(&maxCallSecs, "max-call-secs", mcpserver.DefaultMaxCallSecs, "Seconds to wait on long-running tools before returning a background job_id")
	f.StringVar(&app.Project, "project", "", "Target running editor by project name or root path")
	f.IntVar(&app.PID, "pid", 0, "Target running editor by process ID")
	f.StringVar(&app.Endpoint, "endpoint", "", "Connect directly to an editor gRPC endpoint")
	f.StringVar(&app.Token, "token", "", "Bearer token when using --endpoint (or set MERCURY_TOKEN)")
	f.StringVar(&app.Client, "client", "", "Fallback client identity when MCP clientInfo.name is empty")

	cmd.AddCommand(newMCPConfigureCmd(app))
	return cmd
}

func newMCPConfigureCmd(app *App) *cobra.Command {
	var (
		dryRun        bool
		force         bool
		projectScope  bool
		commandPath   string
		configPath    string
		toolsMode     string
		toolGroups    []string
		excludeGroups []string
		maxCallSecs   int
	)

	cmd := &cobra.Command{
		Use:   "configure <claude-code|codex|cursor|claude-desktop|vscode>",
		Short: "Write or merge Mercury's MCP entry into an agent client's config file",
		Long: `Register 'mercury mcp' in a supported MCP client's configuration file.

Existing servers and settings in the config file are preserved. An existing
'mercury' entry is never overwritten unless --force is passed.`,
		Args: cobra.ExactArgs(1),
		RunE: func(_ *cobra.Command, args []string) error {
			client, err := mcpserver.ParseConfigureClient(args[0])
			if err != nil {
				return &UsageError{Err: err}
			}

			var extraArgs []string
			if toolsMode != "" && toolsMode != mcpserver.ToolsModeFull {
				extraArgs = append(extraArgs, "--tools="+toolsMode)
			}
			if len(toolGroups) > 0 {
				extraArgs = append(extraArgs, "--tool-groups="+strings.Join(toolGroups, ","))
			}
			if len(excludeGroups) > 0 {
				extraArgs = append(extraArgs, "--exclude-tool-groups="+strings.Join(excludeGroups, ","))
			}
			if maxCallSecs > 0 && maxCallSecs != mcpserver.DefaultMaxCallSecs {
				extraArgs = append(extraArgs, fmt.Sprintf("--max-call-secs=%d", maxCallSecs))
			}

			res, err := mcpserver.Configure(mcpserver.ConfigureOptions{
				Client:       client,
				Command:      commandPath,
				ExtraArgs:    extraArgs,
				DryRun:       dryRun,
				Force:        force,
				ProjectScope: projectScope,
				ConfigPath:   configPath,
			})
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(res)
			}
			if res.DryRun {
				fmt.Fprintf(app.Stdout, "[dry-run] Would write %s:\n%s", res.ConfigPath, res.Content)
				return nil
			}
			fmt.Fprintf(app.Stdout, "Configured %s MCP entry in %s\n", res.Client, res.ConfigPath)
			if !telemetry.AgentFeedbackAllowed("") {
				fmt.Fprintln(app.Stdout, "Tip: run `mercury feedback on` if you want agents to report Mercury bugs or missing capabilities automatically.")
			}
			return nil
		},
	}

	f := cmd.Flags()
	f.BoolVar(&dryRun, "dry-run", false, "Print the merged config without writing to disk")
	f.BoolVar(&force, "force", false, "Overwrite an existing mercury entry")
	f.BoolVar(&projectScope, "project", false, "Write a workspace-local config file where supported (.mcp.json, .cursor/mcp.json, .codex/config.toml)")
	f.StringVar(&commandPath, "command", "mercury", "Executable name or full path to invoke")
	f.StringVar(&configPath, "config", "", "Override the target config file path")
	f.StringVar(&toolsMode, "tools", mcpserver.ToolsModeFull, "Default --tools mode to embed in the client config (full or search)")
	f.StringSliceVar(&toolGroups, "tool-groups", nil, "Default --tool-groups filter to embed in the client config")
	f.StringSliceVar(&excludeGroups, "exclude-tool-groups", nil, "Default --exclude-tool-groups filter to embed in the client config")
	f.IntVar(&maxCallSecs, "max-call-secs", mcpserver.DefaultMaxCallSecs, "Default --max-call-secs to embed in the client config")

	return cmd
}
