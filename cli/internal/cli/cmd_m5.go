// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"

	"mercury.smadhur.dev/mercury/cli/internal/prompt"
	"github.com/spf13/cobra"
)

func saveReturnedPNG(data []byte, outputPath, prefix string) (string, error) {
	if len(data) == 0 {
		return "", nil
	}
	if outputPath != "" {
		if err := os.MkdirAll(filepath.Dir(outputPath), 0o755); err != nil {
			return "", err
		}
		if err := os.WriteFile(outputPath, data, 0o644); err != nil {
			return "", err
		}
		return outputPath, nil
	}
	f, err := os.CreateTemp("", prefix+"-*.png")
	if err != nil {
		return "", err
	}
	_, werr := f.Write(data)
	cerr := f.Close()
	if werr != nil {
		return "", werr
	}
	if cerr != nil {
		return "", cerr
	}
	return f.Name(), nil
}

func newWireEventCmd(app *App) *cobra.Command {
	var srcPath, tgtPath string
	var srcUID, tgtUID uint64
	var srcComp, eventField, tgtComp, method, action, argJSON string

	cmd := &cobra.Command{
		Use:   "wire-event",
		Short: "Wire, remove, replace, or clear a reflected Event callback on a node component",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if (srcComp == "" || eventField == "" || (srcPath == "" && !cmd.Flags().Changed("source-uid"))) && app.canPrompt() {
				p := app.prompter()
				p.Header("Wire Event Callback")
				var err error
				if srcPath == "" && !cmd.Flags().Changed("source-uid") {
					srcPath, err = p.Input("Source node path", "", prompt.NonEmpty("source node"))
					if err != nil {
						return err
					}
				}
				if srcComp == "" {
					srcComp, err = p.Input("Source component owning the Event", "", prompt.NonEmpty("source component"))
					if err != nil {
						return err
					}
				}
				if eventField == "" {
					eventField, err = p.Input("Event field name", "", prompt.NonEmpty("event field"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("action") {
					opt, err := p.Select("Action", []prompt.Option{
						{Value: "add", Label: "add", Description: "Add a callback"},
						{Value: "replace", Label: "replace", Description: "Replace existing callbacks"},
						{Value: "remove", Label: "remove", Description: "Remove a matching callback"},
						{Value: "clear", Label: "clear", Description: "Clear all callbacks"},
					}, 0)
					if err != nil {
						return err
					}
					action = opt.Value
				}
				if action != "clear" {
					if tgtPath == "" && !cmd.Flags().Changed("target-uid") {
						tgtPath, err = p.Input("Target node path", "", prompt.NonEmpty("target node"))
						if err != nil {
							return err
						}
					}
					if tgtComp == "" {
						tgtComp, err = p.Input("Target component (or GameObject)", "", prompt.NonEmpty("target component"))
						if err != nil {
							return err
						}
					}
					if method == "" {
						method, err = p.Input("Target callable method name", "", prompt.NonEmpty("method"))
						if err != nil {
							return err
						}
					}
					if !cmd.Flags().Changed("arg") {
						argJSON, err = p.Input("Optional JSON argument value", argJSON, nil)
						if err != nil {
							return err
						}
					}
				}
			}
			if srcComp == "" || eventField == "" {
				return errors.New("--source-component and --event are required")
			}
			srcSel, err := parseNodeSelector(srcPath, srcUID, cmd.Flags().Changed("source-uid"))
			if err != nil {
				return fmt.Errorf("source node: %w", err)
			}
			req := map[string]any{
				"source_node":      srcSel,
				"source_component": srcComp,
				"event_field":      eventField,
				"action":           action,
			}
			if action != "clear" {
				tgtSel, err := parseNodeSelector(tgtPath, tgtUID, cmd.Flags().Changed("target-uid"))
				if err != nil {
					return fmt.Errorf("target node: %w", err)
				}
				req["target_node"] = tgtSel
				req["target_component"] = tgtComp
				req["method"] = method
				if argJSON != "" {
					var v any
					if err := json.Unmarshal([]byte(argJSON), &v); err != nil {
						return fmt.Errorf("invalid --arg JSON: %w", err)
					}
					req["argument"] = v
				}
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "wire_event_callback", req, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Event %s.%s updated (%s)\n", srcComp, eventField, action)
			return nil
		},
	}

	cmd.Flags().StringVar(&srcPath, "source", "", "Source node path")
	cmd.Flags().Uint64Var(&srcUID, "source-uid", 0, "Source node UID")
	cmd.Flags().StringVar(&srcComp, "source-component", "", "Component owning the Event field")
	cmd.Flags().StringVar(&eventField, "event", "", "Event field name")
	cmd.Flags().StringVar(&action, "action", "add", "Action: add, remove, replace, clear")
	cmd.Flags().StringVar(&tgtPath, "target", "", "Target node path")
	cmd.Flags().Uint64Var(&tgtUID, "target-uid", 0, "Target node UID")
	cmd.Flags().StringVar(&tgtComp, "target-component", "", "Target component name (or GameObject)")
	cmd.Flags().StringVar(&method, "method", "", "Callable method name")
	cmd.Flags().StringVar(&argJSON, "arg", "", "Optional JSON argument value")
	return cmd
}

func newPrefabCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "prefab",
		Short: "Create reusable .mprefab files from scene nodes or declarative specs",
	}

	var nodePath, specInline, specFile string
	var nodeUID uint64
	var replace, overwrite bool

	createCmd := &cobra.Command{
		Use:   "create [res_path]",
		Short: "Create a .mprefab from a scene node subtree or a JSON node spec",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			resPath := ""
			if len(args) == 1 {
				resPath = args[0]
			}
			missingSource := specInline == "" && specFile == "" && nodePath == "" && !cmd.Flags().Changed("uid")
			if (resPath == "" || missingSource) && app.canPrompt() {
				p := app.prompter()
				p.Header("Create Prefab")
				var err error
				if resPath == "" {
					resPath, err = p.Input("Destination .mprefab res:// path", "", prompt.NonEmpty("res_path"))
					if err != nil {
						return err
					}
				}
				if missingSource {
					nodePath, err = p.Input("Scene node path to extract", "", prompt.NonEmpty("node path"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("replace") {
					replace, err = p.Confirm("Replace source node with a prefab instance?", replace)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("overwrite") {
					overwrite, err = p.Confirm("Overwrite existing .mprefab if it already exists?", overwrite)
					if err != nil {
						return err
					}
				}
			}
			if resPath == "" {
				return errors.New("destination .mprefab res:// path argument is required")
			}
			req := map[string]any{
				"path":                  resPath,
				"replace_with_instance": replace,
				"overwrite":             overwrite,
			}
			if specInline != "" || specFile != "" {
				rawSpec, err := readJSONInput(specInline, specFile, app.Stdin)
				if err != nil {
					return err
				}
				var specObj map[string]any
				if err := json.Unmarshal([]byte(rawSpec), &specObj); err != nil {
					return fmt.Errorf("invalid spec JSON: %w", err)
				}
				req["spec"] = specObj
			} else {
				sel, err := parseNodeSelector(nodePath, nodeUID, cmd.Flags().Changed("uid"))
				if err != nil {
					return err
				}
				req["node"] = sel
			}
			var res struct {
				Path            string `json:"path"`
				NodeCount       int    `json:"node_count"`
				ReplacedInScene bool   `json:"replaced_in_scene"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "create_prefab_from_node", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Created prefab %s (%d nodes, replaced=%v)\n",
				res.Path, res.NodeCount, res.ReplacedInScene)
			return nil
		},
	}
	createCmd.Flags().StringVar(&nodePath, "node", "", "Scene node path to extract")
	createCmd.Flags().Uint64Var(&nodeUID, "uid", 0, "Scene node UID to extract")
	createCmd.Flags().StringVar(&specInline, "spec", "", "Inline JSON node spec")
	createCmd.Flags().StringVar(&specFile, "spec-file", "", "JSON file (or '-') with declarative node spec")
	createCmd.Flags().BoolVar(&replace, "replace", true, "Replace source node with a prefab instance")
	createCmd.Flags().BoolVar(&overwrite, "overwrite", false, "Overwrite existing .mprefab file")

	cmd.AddCommand(createCmd)
	return cmd
}

func newUICmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "ui",
		Short: "Preview .uxml UI documents and inspect Yoga layout bounds",
	}

	var outputPath, backgroundStr string
	var stylesheets []string
	var width, height int
	var scale float64
	var namedOnly, includeBase64 bool

	previewCmd := &cobra.Command{
		Use:   "preview [res_path]",
		Short: "Render a .uxml document offscreen and report element Yoga bounds",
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
					resPath, err = p.Input("UXML res:// path (e.g. res://ui/hud.uxml)", "", prompt.NonEmpty("res_path"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("width") {
					width, err = p.Int("Canvas width (px)", width, 64, 4096)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("height") {
					height, err = p.Int("Canvas height (px)", height, 64, 4096)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("scale") {
					scale, err = p.Float("UI panel scale factor", scale, 0.25, 4.0)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("output") {
					outputPath, err = p.Input("Output PNG file path (leave blank for temp file)", outputPath, nil)
					if err != nil {
						return err
					}
				}
			}
			if resPath == "" {
				return errors.New("UXML res:// path argument is required")
			}
			req := map[string]any{
				"path":       resPath,
				"width":      width,
				"height":     height,
				"scale":      scale,
				"named_only": namedOnly,
			}
			if len(stylesheets) > 0 {
				req["stylesheets"] = stylesheets
			}
			if backgroundStr != "" {
				bg, err := parseFloatList(backgroundStr, 4)
				if err != nil {
					return fmt.Errorf("--background: %w", err)
				}
				req["background"] = bg
			}
			resp, err := app.invokeTool(cmd.Context(), "preview_ui_document", req)
			if err != nil {
				return err
			}
			var savedPath string
			if len(resp.GetImages()) > 0 {
				savedPath, err = saveReturnedPNG(resp.GetImages()[0].GetData(), outputPath, "mercury-ui-preview")
				if err != nil {
					return err
				}
			}
			if app.JSON {
				var meta map[string]any
				_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
				if meta == nil {
					meta = map[string]any{}
				}
				if savedPath != "" {
					meta["output_path"] = savedPath
				}
				if includeBase64 && len(resp.GetImages()) > 0 {
					meta["png_base64"] = base64.StdEncoding.EncodeToString(resp.GetImages()[0].GetData())
				}
				return app.writeJSON(meta)
			}
			var meta struct {
				Path          string         `json:"path"`
				Width         int            `json:"width"`
				Height        int            `json:"height"`
				Rendered      bool           `json:"rendered"`
				NamedElements map[string]any `json:"named_elements"`
				Errors        []string       `json:"errors"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
			fmt.Fprintf(app.Stdout, "UI Preview %s (%dx%d, rendered=%v, named=%d, errors=%d)\n",
				meta.Path, meta.Width, meta.Height, meta.Rendered, len(meta.NamedElements), len(meta.Errors))
			if savedPath != "" {
				fmt.Fprintf(app.Stdout, "Saved PNG: %s\n", savedPath)
			}
			return nil
		},
	}
	previewCmd.Flags().StringVarP(&outputPath, "output", "o", "", "Output PNG file path")
	previewCmd.Flags().StringArrayVar(&stylesheets, "stylesheet", nil, "Additional res:// .uss stylesheet(s)")
	previewCmd.Flags().IntVar(&width, "width", 1280, "Canvas width in pixels")
	previewCmd.Flags().IntVar(&height, "height", 720, "Canvas height in pixels")
	previewCmd.Flags().Float64Var(&scale, "scale", 1.0, "UI panel scale factor")
	previewCmd.Flags().StringVar(&backgroundStr, "background", "", "Optional RGBA background color as r,g,b,a (0..1)")
	previewCmd.Flags().BoolVar(&namedOnly, "named-only", false, "Only include named elements in tree output")
	previewCmd.Flags().BoolVar(&includeBase64, "base64", false, "Include base64 PNG in --json output")

	cmd.AddCommand(previewCmd)
	return cmd
}

func newAnimatorCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "animator",
		Short: "Inspect and edit .manim animator controllers",
	}

	inspectCmd := &cobra.Command{
		Use:   "inspect <res_path>",
		Short: "Inspect a .manim animator controller",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			raw, err := app.invokeAndDecode(cmd.Context(), "inspect_or_edit_animator", map[string]any{
				"path": args[0],
			}, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			var res struct {
				Path       string `json:"path"`
				Model      string `json:"model"`
				Parameters []any  `json:"parameters"`
				Layers     []any  `json:"layers"`
				Warnings   []any  `json:"warnings"`
			}
			_ = json.Unmarshal([]byte(raw), &res)
			fmt.Fprintf(app.Stdout, "Animator %s (model=%s, params=%d, layers=%d, warnings=%d)\n",
				res.Path, res.Model, len(res.Parameters), len(res.Layers), len(res.Warnings))
			return nil
		},
	}

	var opsInline, opsFile string
	var create bool
	editCmd := &cobra.Command{
		Use:   "edit <res_path>",
		Short: "Create or apply JSON operations to a .manim animator controller",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			req := map[string]any{
				"path":   args[0],
				"create": create,
			}
			if opsInline != "" || opsFile != "" {
				rawOps, err := readJSONInput(opsInline, opsFile, app.Stdin)
				if err != nil {
					return err
				}
				var ops []any
				if err := json.Unmarshal([]byte(rawOps), &ops); err != nil {
					return fmt.Errorf("invalid ops JSON array: %w", err)
				}
				req["ops"] = ops
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "inspect_or_edit_animator", req, nil)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Saved animator %s\n", args[0])
			return nil
		},
	}
	editCmd.Flags().StringVar(&opsInline, "ops", "", "Inline JSON array of animator operations")
	editCmd.Flags().StringVar(&opsFile, "file", "", "File path (or '-') containing JSON array of operations")
	editCmd.Flags().BoolVar(&create, "create", false, "Create .manim file if missing")

	cmd.AddCommand(inspectCmd, editCmd)
	return cmd
}

func newAssetsPreviewCmd(app *App) *cobra.Command {
	var outputPath, shape string
	var width, height int
	var yaw, pitch float64
	var includeBase64 bool

	cmd := &cobra.Command{
		Use:   "preview [res_path]",
		Short: "Render a standalone model, .mprefab, or .masset Material preview to PNG",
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
					resPath, err = p.Input("Asset res:// path (model, .mprefab, or .masset Material)", "", prompt.NonEmpty("res_path"))
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("shape") {
					opt, err := p.Select("Preview shape (for Material assets)", []prompt.Option{
						{Value: "sphere", Label: "sphere"},
						{Value: "cube", Label: "cube"},
						{Value: "capsule", Label: "capsule"},
						{Value: "cylinder", Label: "cylinder"},
						{Value: "plane", Label: "plane"},
					}, 0)
					if err != nil {
						return err
					}
					shape = opt.Value
				}
				if !cmd.Flags().Changed("width") {
					width, err = p.Int("Image width (px)", width, 64, 2048)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("height") {
					height, err = p.Int("Image height (px)", height, 64, 2048)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("output") {
					outputPath, err = p.Input("Output PNG file path (leave blank for temp file)", outputPath, nil)
					if err != nil {
						return err
					}
				}
			}
			if resPath == "" {
				return errors.New("asset res:// path argument is required")
			}
			req := map[string]any{
				"res_path": resPath,
				"width":    width,
				"height":   height,
				"yaw":      yaw,
				"pitch":    pitch,
				"shape":    shape,
			}
			resp, err := app.invokeTool(cmd.Context(), "render_asset_preview", req)
			if err != nil {
				return err
			}
			var savedPath string
			if len(resp.GetImages()) > 0 {
				savedPath, err = saveReturnedPNG(resp.GetImages()[0].GetData(), outputPath, "mercury-asset-preview")
				if err != nil {
					return err
				}
			}
			if app.JSON {
				var meta map[string]any
				_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
				if meta == nil {
					meta = map[string]any{}
				}
				if savedPath != "" {
					meta["output_path"] = savedPath
				}
				if includeBase64 && len(resp.GetImages()) > 0 {
					meta["png_base64"] = base64.StdEncoding.EncodeToString(resp.GetImages()[0].GetData())
				}
				return app.writeJSON(meta)
			}
			var meta struct {
				ResPath  string `json:"res_path"`
				Kind     string `json:"kind"`
				Width    int    `json:"width"`
				Height   int    `json:"height"`
				Rendered bool   `json:"rendered"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
			fmt.Fprintf(app.Stdout, "Asset Preview %s (%s, %dx%d, rendered=%v)\n",
				meta.ResPath, meta.Kind, meta.Width, meta.Height, meta.Rendered)
			if savedPath != "" {
				fmt.Fprintf(app.Stdout, "Saved PNG: %s\n", savedPath)
			}
			return nil
		},
	}
	cmd.Flags().StringVarP(&outputPath, "output", "o", "", "Output PNG file path")
	cmd.Flags().IntVar(&width, "width", 512, "Image width in pixels")
	cmd.Flags().IntVar(&height, "height", 512, "Image height in pixels")
	cmd.Flags().Float64Var(&yaw, "yaw", 35.0, "Camera orbit yaw in degrees")
	cmd.Flags().Float64Var(&pitch, "pitch", 22.0, "Camera orbit pitch in degrees")
	cmd.Flags().StringVar(&shape, "shape", "sphere", "Preview mesh shape for .masset Materials (sphere, cube, capsule, cylinder, plane)")
	cmd.Flags().BoolVar(&includeBase64, "base64", false, "Include base64 PNG in --json output")
	return cmd
}
