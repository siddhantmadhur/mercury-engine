// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"errors"
	"fmt"
	"strings"

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"github.com/spf13/cobra"
)

func newAssetsCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "assets",
		Short: "List, inspect, create, and update project assets",
	}
	cmd.AddCommand(
		newAssetsListCmd(app),
		newAssetsInspectCmd(app),
		newAssetsWriteCmd(app),
		newAssetsPreviewCmd(app),
	)
	return cmd
}

func newAssetsListCmd(app *App) *cobra.Command {
	var assetType, glob string
	var details bool
	var limit uint32

	cmd := &cobra.Command{
		Use:   "list",
		Short: "List assets in the open project",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{
				"include_details": details,
				"limit":           limit,
			}
			if assetType != "" {
				req["type"] = assetType
			}
			if glob != "" {
				req["path_glob"] = glob
			}
			var res struct {
				Assets []struct {
					ResPath string `json:"res_path"`
					Type    string `json:"type"`
					Bytes   uint64 `json:"bytes"`
				} `json:"assets"`
				Truncated bool `json:"truncated"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "list_project_assets", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(res.Assets) == 0 {
				fmt.Fprintln(app.Stdout, "No matching assets.")
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "RES_PATH\tTYPE\tBYTES")
			for _, a := range res.Assets {
				fmt.Fprintf(tw, "%s\t%s\t%d\n", a.ResPath, a.Type, a.Bytes)
			}
			_ = tw.Flush()
			if res.Truncated {
				fmt.Fprintln(app.Stdout, "(truncated; raise --limit or narrow filters)")
			}
			return nil
		},
	}
	cmd.Flags().StringVar(&assetType, "type", "", "Filter by asset type (e.g. Material, Model, Texture, Script)")
	cmd.Flags().StringVar(&glob, "glob", "", "Filter by res:// path glob")
	cmd.Flags().BoolVar(&details, "details", false, "Include inspect_asset details for each asset")
	cmd.Flags().Uint32Var(&limit, "limit", 100, "Maximum assets to return (1..1000)")
	return cmd
}

func newAssetsInspectCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "inspect <res_path>",
		Short: "Inspect a project asset file",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "inspect_asset", map[string]any{
				"res_path": args[0],
			}, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
}

func newAssetsWriteCmd(app *App) *cobra.Command {
	var assetType, fieldsInline, filePath string
	var setPairs []string
	var createOnly bool

	cmd := &cobra.Command{
		Use:   "write [res_path]",
		Short: "Create or update a .masset data asset",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			resPath := ""
			if len(args) == 1 {
				resPath = args[0]
			}
			if (resPath == "" || (fieldsInline == "" && filePath == "" && len(setPairs) == 0)) && app.canPrompt() {
				p := app.prompter()
				var err error
				if resPath == "" {
					resPath, err = p.Input("Asset res:// path (e.g. res://materials/hero.masset)", "", prompt.NonEmpty("res_path"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("type") {
					assetType, err = p.Input("Registered asset type (e.g. Material; optional when updating)", assetType, nil)
					if err != nil {
						return err
					}
				}
				if fieldsInline == "" && filePath == "" && len(setPairs) == 0 {
					p.Note("Enter field assignments as key=value (blank line when done):")
					for {
						entry, err := p.Input("  field (key=value)", "", nil)
						if err != nil {
							return err
						}
						if strings.TrimSpace(entry) == "" {
							break
						}
						setPairs = append(setPairs, entry)
					}
				}
				if !cmd.Flags().Changed("create-only") {
					createOnly, err = p.Confirm("Refuse to overwrite if asset already exists?", createOnly)
					if err != nil {
						return err
					}
				}
			}
			if resPath == "" {
				return errors.New("asset res:// path argument is required")
			}

			fields := map[string]any{}
			if fieldsInline != "" || filePath != "" {
				rawFields, err := readJSONInput(fieldsInline, filePath, app.Stdin)
				if err != nil {
					return err
				}
				if err := json.Unmarshal([]byte(rawFields), &fields); err != nil {
					return fmt.Errorf("invalid fields JSON: %w", err)
				}
			}
			if len(setPairs) > 0 {
				parsed, err := parseSetAssignments(setPairs)
				if err != nil {
					return err
				}
				for k, v := range parsed {
					fields[k] = v
				}
			}
			req := map[string]any{
				"path":        resPath,
				"fields":      fields,
				"create_only": createOnly,
			}
			if assetType != "" {
				req["type"] = assetType
			}
			var res struct {
				Path          string   `json:"path"`
				Type          string   `json:"type"`
				Created       bool     `json:"created"`
				FieldsWritten []string `json:"fields_written"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "create_or_update_asset", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			verb := "Updated"
			if res.Created {
				verb = "Created"
			}
			fmt.Fprintf(app.Stdout, "%s %s (%s): fields=%s\n",
				verb, res.Path, res.Type, strings.Join(res.FieldsWritten, ", "))
			return nil
		},
	}
	cmd.Flags().StringVar(&assetType, "type", "", "Registered asset type (required when creating)")
	cmd.Flags().StringVar(&fieldsInline, "fields", "", "JSON object of field values, @file, or -")
	cmd.Flags().StringVar(&filePath, "file", "", "Path to JSON fields file")
	cmd.Flags().StringArrayVar(&setPairs, "set", nil, "Set field as key=value (JSON or string)")
	cmd.Flags().BoolVar(&createOnly, "create-only", false, "Refuse to overwrite an existing asset")
	return cmd
}

func newValidateCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "validate",
		Short: "Validate every project file with the engine's loaders",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				HasErrors   bool `json:"has_errors"`
				Diagnostics []struct {
					File       string `json:"file"`
					Line       int    `json:"line"`
					Severity   string `json:"severity"`
					Message    string `json:"message"`
					Suggestion string `json:"suggestion"`
				} `json:"diagnostics"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "validate_project", nil, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(res.Diagnostics) == 0 {
				fmt.Fprintln(app.Stdout, "Project is valid (0 diagnostics).")
				return nil
			}
			for _, d := range res.Diagnostics {
				loc := d.File
				if d.Line > 0 {
					loc = fmt.Sprintf("%s:%d", d.File, d.Line)
				}
				if loc == "" {
					loc = "(project)"
				}
				fmt.Fprintf(app.Stdout, "%s: %s: %s\n", loc, d.Severity, d.Message)
				if d.Suggestion != "" {
					fmt.Fprintf(app.Stdout, "  suggestion: %s\n", d.Suggestion)
				}
			}
			if res.HasErrors {
				return errors.New("project validation reported errors")
			}
			return nil
		},
	}
}

func newBuildCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "build",
		Short: "Build the open project's C++ scripts and refresh script schemas",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				OK          bool   `json:"ok"`
				Message     string `json:"message"`
				Diagnostics []struct {
					File     string `json:"file"`
					Line     int    `json:"line"`
					Col      int    `json:"col"`
					Severity string `json:"severity"`
					Message  string `json:"message"`
				} `json:"diagnostics"`
				LogTail []string `json:"log_tail"`
			}
			resp, err := app.invokeTool(cmd.Context(), "build_scripts", nil)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			raw := resp.GetResultJson()
			if err := json.Unmarshal([]byte(raw), &res); err != nil {
				return fmt.Errorf("parse build_scripts response: %w", err)
			}
			if app.JSON {
				if err := app.writeRawJSON(raw); err != nil {
					return err
				}
				if !res.OK {
					return &ToolError{
						Message:     "build_scripts failed",
						AlreadyJSON: true,
					}
				}
				return nil
			}
			fmt.Fprintln(app.Stdout, res.Message)
			for _, d := range res.Diagnostics {
				fmt.Fprintf(app.Stdout, "%s:%d:%d: %s: %s\n", d.File, d.Line, d.Col, d.Severity, d.Message)
			}
			if !res.OK {
				for _, line := range res.LogTail {
					fmt.Fprintln(app.Stderr, line)
				}
				return errors.New("build_scripts failed")
			}
			return nil
		},
	}
}

func newScriptCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "script",
		Short: "Scaffold C++ gameplay and editor scripts",
	}
	var kind string
	var build bool
	newCmd := &cobra.Command{
		Use:   "new [ClassName]",
		Short: "Create a new C++ script from the editor's template",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			className := ""
			if len(args) == 1 {
				className = args[0]
			}
			if (className == "" && app.canPrompt()) || (app.Interactive && app.canPrompt()) {
				p := app.prompter()
				var err error
				if className == "" {
					className, err = p.Input("C++ class name (e.g. PlayerController)", "", prompt.NonEmpty("class name"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("kind") {
					opt, err := p.Select("Script template kind", []prompt.Option{
						{Value: "cpp_behaviour", Label: "cpp_behaviour", Description: "Per-entity Behaviour component"},
						{Value: "cpp_system", Label: "cpp_system", Description: "Scene-wide gameplay System"},
						{Value: "cpp_editor_system", Label: "cpp_editor_system", Description: "Editor-only tool/panel System"},
					}, 0)
					if err != nil {
						return err
					}
					kind = opt.Value
				}
				if !cmd.Flags().Changed("build") {
					build, err = p.Confirm("Build the project after scaffolding?", build)
					if err != nil {
						return err
					}
				}
			}
			if className == "" {
				return errors.New("ClassName argument is required")
			}
			req := map[string]any{
				"name":  className,
				"kind":  kind,
				"build": build,
			}
			var res struct {
				Created   []string `json:"created"`
				ClassName string   `json:"class_name"`
				Kind      string   `json:"kind"`
			}
			resp, err := app.invokeTool(cmd.Context(), "scaffold_script", req)
			if err != nil {
				return err
			}
			if resp.GetJobId() != "" {
				return app.printBackgroundJob(resp)
			}
			raw := resp.GetResultJson()
			if err := json.Unmarshal([]byte(raw), &res); err != nil {
				return fmt.Errorf("parse scaffold_script response: %w", err)
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Created %s (%s): %s\n",
				res.ClassName, res.Kind, strings.Join(res.Created, ", "))
			return nil
		},
	}
	newCmd.Flags().StringVar(&kind, "kind", "cpp_behaviour", "Script kind: cpp_behaviour, cpp_system, or cpp_editor_system")
	newCmd.Flags().BoolVar(&build, "build", false, "Build the project after scaffolding")
	cmd.AddCommand(newCmd)
	return cmd
}

func newInputCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "input",
		Short: "Read or edit the project's .minput input actions",
	}

	runInputOps := func(cmd *cobra.Command, ops []any) error {
		req := map[string]any{}
		if ops != nil {
			req["ops"] = ops
		}
		raw, err := app.invokeAndDecode(cmd.Context(), "manage_input_actions", req, nil)
		if err != nil {
			return err
		}
		return app.writeRawJSON(raw)
	}

	cmd.AddCommand(&cobra.Command{
		Use:   "show",
		Short: "Show the project's current input actions",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			return runInputOps(cmd, nil)
		},
	})

	var opsInline, filePath string
	applyCmd := &cobra.Command{
		Use:   "apply",
		Short: "Apply a JSON batch of input action operations",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			rawOps, err := readJSONInput(opsInline, filePath, app.Stdin)
			if err != nil {
				return err
			}
			var ops []any
			if err := json.Unmarshal([]byte(rawOps), &ops); err != nil {
				return fmt.Errorf("invalid input ops JSON: %w", err)
			}
			return runInputOps(cmd, ops)
		},
	}
	applyCmd.Flags().StringVar(&opsInline, "ops", "", "JSON array of input ops, @file, or -")
	applyCmd.Flags().StringVar(&filePath, "file", "", "Path to JSON ops file")
	cmd.AddCommand(applyCmd)

	var createPath string
	createFileCmd := &cobra.Command{
		Use:   "create-file",
		Short: "Create the project's first .minput from template",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			op := map[string]any{"op": "create_file"}
			if createPath != "" {
				op["path"] = createPath
			}
			return runInputOps(cmd, []any{op})
		},
	}
	createFileCmd.Flags().StringVar(&createPath, "path", "", "res:// path (defaults to res://input/actions.minput)")
	cmd.AddCommand(createFileCmd)

	cmd.AddCommand(&cobra.Command{
		Use:   "add-map <map>",
		Short: "Add a named action map",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{"op": "add_map", "map": args[0]}})
		},
	})
	cmd.AddCommand(&cobra.Command{
		Use:   "remove-map <map>",
		Short: "Remove a named action map",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{"op": "remove_map", "map": args[0]}})
		},
	})

	var actionType string
	var vector2 bool
	addActionCmd := &cobra.Command{
		Use:   "add-action <map> <name>",
		Short: "Add an action to an action map",
		Args:  cobra.ExactArgs(2),
		RunE: func(cmd *cobra.Command, args []string) error {
			op := map[string]any{
				"op":   "add_action",
				"map":  args[0],
				"name": args[1],
				"type": actionType,
			}
			if cmd.Flags().Changed("vector2") {
				op["vector2"] = vector2
			}
			return runInputOps(cmd, []any{op})
		},
	}
	addActionCmd.Flags().StringVar(&actionType, "type", "button", "Action type: button, value, or pass_through")
	addActionCmd.Flags().BoolVar(&vector2, "vector2", false, "Mark as 2D vector axis")
	cmd.AddCommand(addActionCmd)

	cmd.AddCommand(&cobra.Command{
		Use:   "remove-action <map> <name>",
		Short: "Remove an action from a map",
		Args:  cobra.ExactArgs(2),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{"op": "remove_action", "map": args[0], "name": args[1]}})
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "add-binding <map> <name> <control_path>",
		Short: "Add a control binding path to an action",
		Args:  cobra.ExactArgs(3),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{"op": "add_binding", "map": args[0], "name": args[1], "path": args[2]}})
		},
	})

	cmd.AddCommand(&cobra.Command{
		Use:   "remove-binding <map> <name> <control_path>",
		Short: "Remove a control binding from an action",
		Args:  cobra.ExactArgs(3),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{"op": "remove_binding", "map": args[0], "name": args[1], "path": args[2]}})
		},
	})

	var up, down, left, right []string
	addCompositeCmd := &cobra.Command{
		Use:   "add-composite <map> <name>",
		Short: "Add a 2D vector composite binding",
		Args:  cobra.ExactArgs(2),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{
				"op":    "add_composite",
				"map":   args[0],
				"name":  args[1],
				"up":    nonNilStrings(up),
				"down":  nonNilStrings(down),
				"left":  nonNilStrings(left),
				"right": nonNilStrings(right),
			}})
		},
	}
	addCompositeCmd.Flags().StringArrayVar(&up, "up", nil, "Control path(s) for up")
	addCompositeCmd.Flags().StringArrayVar(&down, "down", nil, "Control path(s) for down")
	addCompositeCmd.Flags().StringArrayVar(&left, "left", nil, "Control path(s) for left")
	addCompositeCmd.Flags().StringArrayVar(&right, "right", nil, "Control path(s) for right")
	cmd.AddCommand(addCompositeCmd)

	cmd.AddCommand(&cobra.Command{
		Use:   "set-header <res_header_path> <class_name>",
		Short: "Set generated C++ header path and class name",
		Args:  cobra.ExactArgs(2),
		RunE: func(cmd *cobra.Command, args []string) error {
			return runInputOps(cmd, []any{map[string]any{
				"op":         "set_header",
				"header":     args[0],
				"class_name": args[1],
			}})
		},
	})

	return cmd
}

func nonNilStrings(s []string) []string {
	if s == nil {
		return []string{}
	}
	return s
}

func newMapCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "map",
		Short: "Create, open, and set the project's main .mmap",
	}

	var template string
	var openAfter, discard bool
	createCmd := &cobra.Command{
		Use:   "create [res_path]",
		Short: "Create a new .mmap from the editor's 2D or 3D template",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			resPath := ""
			if len(args) == 1 {
				resPath = args[0]
			}
			if (resPath == "" && app.canPrompt()) || (app.Interactive && app.canPrompt()) {
				p := app.prompter()
				var err error
				if resPath == "" {
					resPath, err = p.Input("Map res:// path (e.g. res://maps/level1.mmap)", "", prompt.NonEmpty("res_path"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("template") {
					opt, err := p.Select("Map template", []prompt.Option{
						{Value: "3d", Label: "3d", Description: "3D scene with lighting & perspective camera"},
						{Value: "2d", Label: "2d", Description: "2D scene with orthographic camera"},
					}, 0)
					if err != nil {
						return err
					}
					template = opt.Value
				}
				if !cmd.Flags().Changed("open") {
					openAfter, err = p.Confirm("Open the new map in the editor after creating?", true)
					if err != nil {
						return err
					}
				}
				if openAfter && !cmd.Flags().Changed("discard") {
					discard, err = p.Confirm("Discard unsaved changes on the current map if dirty?", discard)
					if err != nil {
						return err
					}
				}
			}
			if resPath == "" {
				return errors.New("map res:// path argument is required")
			}
			req := map[string]any{
				"action":   "create_map",
				"path":     resPath,
				"template": template,
				"open":     openAfter,
				"discard":  discard,
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_maps_and_settings", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	createCmd.Flags().StringVar(&template, "template", "3d", "Map template: 2d or 3d")
	createCmd.Flags().BoolVar(&openAfter, "open", false, "Open the map after creating it")
	createCmd.Flags().BoolVar(&discard, "discard", false, "Discard unsaved changes on the current map")
	cmd.AddCommand(createCmd)

	var openDiscard bool
	openCmd := &cobra.Command{
		Use:   "open [res_path]",
		Short: "Open an existing .mmap in the editor",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			resPath := ""
			if len(args) == 1 {
				resPath = args[0]
			}
			if resPath == "" && app.canPrompt() {
				p := app.prompter()
				var err error
				resPath, err = p.Input("Map res:// path to open", "", prompt.NonEmpty("res_path"))
				if err != nil {
					return err
				}
				if !cmd.Flags().Changed("discard") {
					openDiscard, err = p.Confirm("Discard unsaved changes on the current map?", openDiscard)
					if err != nil {
						return err
					}
				}
			}
			if resPath == "" {
				return errors.New("map res:// path argument is required")
			}
			req := map[string]any{
				"action":  "open_map",
				"path":    resPath,
				"discard": openDiscard,
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_maps_and_settings", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	openCmd.Flags().BoolVar(&openDiscard, "discard", false, "Discard unsaved changes on the current map")
	cmd.AddCommand(openCmd)

	cmd.AddCommand(&cobra.Command{
		Use:   "set-main [res_path]",
		Short: "Set the project's start/main map",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			resPath := ""
			if len(args) == 1 {
				resPath = args[0]
			}
			if resPath == "" && app.canPrompt() {
				var err error
				resPath, err = app.prompter().Input("Main map res:// path", "", prompt.NonEmpty("res_path"))
				if err != nil {
					return err
				}
			}
			if resPath == "" {
				return errors.New("map res:// path argument is required")
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_maps_and_settings", map[string]any{
				"action": "set_main_map",
				"path":   resPath,
			}, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	})

	return cmd
}

func newSettingsCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "settings",
		Short: "Manage open project settings",
	}
	var inlineJSON, filePath string
	var setPairs []string
	updateCmd := &cobra.Command{
		Use:   "update",
		Short: "Update supported project settings",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if inlineJSON == "" && filePath == "" && len(setPairs) == 0 && app.canPrompt() {
				p := app.prompter()
				p.Note("Enter setting updates as key=value (blank line when done):")
				for {
					entry, err := p.Input("  setting (key=value)", "", nil)
					if err != nil {
						return err
					}
					if strings.TrimSpace(entry) == "" {
						break
					}
					setPairs = append(setPairs, entry)
				}
			}
			settings := map[string]any{}
			if inlineJSON != "" || filePath != "" {
				rawIn, err := readJSONInput(inlineJSON, filePath, app.Stdin)
				if err != nil {
					return err
				}
				if err := json.Unmarshal([]byte(rawIn), &settings); err != nil {
					return fmt.Errorf("invalid settings JSON: %w", err)
				}
			}
			if len(setPairs) > 0 {
				parsed, err := parseSetAssignments(setPairs)
				if err != nil {
					return err
				}
				for k, v := range parsed {
					settings[k] = v
				}
			}
			if len(settings) == 0 {
				return errors.New("provide --data <json>, --file <path>, or --set key=value")
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "manage_maps_and_settings", map[string]any{
				"action":   "update_settings",
				"settings": settings,
			}, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	updateCmd.Flags().StringVar(&inlineJSON, "data", "", "JSON object of settings, @file, or -")
	updateCmd.Flags().StringVar(&filePath, "file", "", "Path to JSON settings file")
	updateCmd.Flags().StringArrayVar(&setPairs, "set", nil, "Setting assignment key=value")
	cmd.AddCommand(updateCmd)
	return cmd
}
