// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"fmt"

	"github.com/spf13/cobra"
)

func newPlayReloadCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "reload",
		Short: "Hot-reload assets and C++ script modules in a running Play session",
	}
	cmd.AddCommand(
		newPlayReloadStatusCmd(app),
		newPlayReloadAssetCmd(app),
		newPlayReloadScriptCmd(app),
	)
	return cmd
}

func newPlayReloadStatusCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "status",
		Short: "Show hot-reload watcher status and reload counters",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "hot_reload_status", nil, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
}

func newPlayReloadAssetCmd(app *App) *cobra.Command {
	var all bool
	cmd := &cobra.Command{
		Use:   "asset [res://path]",
		Short: "Reload a single asset (or all cached assets with --all) while playing",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			path := "*"
			if !all && len(args) == 1 {
				path = args[0]
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "hot_reload_asset", map[string]any{"path": path}, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().BoolVar(&all, "all", false, "Reload all cached assets and flush pending watcher events")
	return cmd
}

func newPlayReloadScriptCmd(app *App) *cobra.Command {
	var dylib string
	var buildCmd []string
	var workDir string
	cmd := &cobra.Command{
		Use:   "script",
		Short: "Hot-reload a C++ gameplay module (.dylib/.so) preserving live Behaviour state",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{}
			if dylib != "" {
				req["dylib"] = dylib
			}
			if len(buildCmd) > 0 {
				req["build_command"] = buildCmd
			}
			if workDir != "" {
				req["working_dir"] = workDir
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "hot_reload_script", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringVar(&dylib, "dylib", "", "Path to reloadable script module (.dylib/.so/.dll)")
	cmd.Flags().StringArrayVar(&buildCmd, "build-arg", nil, "Build command argv element to run before reloading (repeatable)")
	cmd.Flags().StringVar(&workDir, "work-dir", "", "Working directory for --build-arg")
	return cmd
}

func newPlayTuneCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "tune",
		Short: "Live-edit entity components, scripts, and materials while Play is running",
	}
	cmd.AddCommand(
		newPlayTuneGetCmd(app),
		newPlayTuneSetCmd(app),
		newPlayTuneMaterialCmd(app),
		newPlayTuneOverridesCmd(app),
	)
	return cmd
}

func parseJSONValueArg(raw string) (any, error) {
	var v any
	if err := json.Unmarshal([]byte(raw), &v); err != nil {
		// Fall back to treating unquoted bare tokens as plain strings.
		return raw, nil
	}
	return v, nil
}

func newPlayTuneGetCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "get <node> <component> <field>",
		Short: "Read a live property value from a running entity",
		Args:  cobra.ExactArgs(3),
		RunE: func(cmd *cobra.Command, args []string) error {
			req := map[string]any{
				"node":      args[0],
				"component": args[1],
				"field":     args[2],
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "live_get_property", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
}

func newPlayTuneSetCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "set <node> <component> <field> <json-value>",
		Short: "Live-edit a component or behaviour field on a running entity",
		Args:  cobra.ExactArgs(4),
		RunE: func(cmd *cobra.Command, args []string) error {
			val, err := parseJSONValueArg(args[3])
			if err != nil {
				return fmt.Errorf("invalid value: %w", err)
			}
			req := map[string]any{
				"node":      args[0],
				"component": args[1],
				"field":     args[2],
				"value":     val,
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "live_set_property", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
}

func newPlayTuneMaterialCmd(app *App) *cobra.Command {
	var persist bool
	cmd := &cobra.Command{
		Use:   "material <res://mat.masset> <field> <json-value>",
		Short: "Live-edit a .masset material property across all running entities",
		Args:  cobra.ExactArgs(3),
		RunE: func(cmd *cobra.Command, args []string) error {
			val, err := parseJSONValueArg(args[2])
			if err != nil {
				return fmt.Errorf("invalid value: %w", err)
			}
			req := map[string]any{
				"path":    args[0],
				"field":   args[1],
				"value":   val,
				"persist": persist,
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "live_set_material", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().BoolVar(&persist, "persist", false, "Also write the updated property back to the .masset file on disk")
	return cmd
}

func newPlayTuneOverridesCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "overrides",
		Short: "Manage Play-mode live property overrides (list, revert, revert-all, commit)",
	}
	cmd.AddCommand(
		&cobra.Command{
			Use:   "list",
			Short: "List all active live property overrides",
			Args:  cobra.NoArgs,
			RunE: func(cmd *cobra.Command, _ []string) error {
				raw, err := app.invokeAndDecode(cmd.Context(), "live_overrides", map[string]any{"action": "list"}, nil)
				if err != nil {
					return err
				}
				return app.writeRawJSON(raw)
			},
		},
		&cobra.Command{
			Use:   "revert <node> <component> <field>",
			Short: "Revert one live entity property override to its original value",
			Args:  cobra.ExactArgs(3),
			RunE: func(cmd *cobra.Command, args []string) error {
				raw, err := app.invokeAndDecode(cmd.Context(), "live_overrides", map[string]any{
					"action":    "revert",
					"node":      args[0],
					"component": args[1],
					"field":     args[2],
				}, nil)
				if err != nil {
					return err
				}
				return app.writeRawJSON(raw)
			},
		},
		&cobra.Command{
			Use:   "revert-all",
			Short: "Revert all active live property overrides",
			Args:  cobra.NoArgs,
			RunE: func(cmd *cobra.Command, _ []string) error {
				raw, err := app.invokeAndDecode(cmd.Context(), "live_overrides", map[string]any{"action": "revert_all"}, nil)
				if err != nil {
					return err
				}
				return app.writeRawJSON(raw)
			},
		},
		&cobra.Command{
			Use:   "commit",
			Short: "Keep all live property overrides by saving them to the current map and materials",
			Args:  cobra.NoArgs,
			RunE: func(cmd *cobra.Command, _ []string) error {
				raw, err := app.invokeAndDecode(cmd.Context(), "live_overrides", map[string]any{"action": "commit"}, nil)
				if err != nil {
					return err
				}
				return app.writeRawJSON(raw)
			},
		},
	)
	return cmd
}
