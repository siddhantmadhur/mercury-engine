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

	"git.smadhur.dev/mercury/cli/internal/prompt"
	"github.com/spf13/cobra"
)

func newSpatialCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "spatial",
		Short: "Query edit-mode bounds, overlapping boxes, and OBB raycasts",
	}
	cmd.AddCommand(
		newSpatialBoundsCmd(app),
		newSpatialBoxCmd(app),
		newSpatialRaycastCmd(app, false),
		newSpatialRaycastCmd(app, true),
	)
	return cmd
}

func newSpatialBoundsCmd(app *App) *cobra.Command {
	var uid uint64
	cmd := &cobra.Command{
		Use:   "bounds [path]",
		Short: "Query world AABB and oriented bounding box of a node",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			pathArg := ""
			if len(args) == 1 {
				pathArg = args[0]
			}
			sel, err := parseNodeSelector(pathArg, uid, cmd.Flags().Changed("uid"))
			if err != nil {
				return err
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "query_scene_spatial", map[string]any{
				"mode": "bounds",
				"node": sel,
			}, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	return cmd
}

func newSpatialBoxCmd(app *App) *cobra.Command {
	var minStr, maxStr string
	var layerMask uint32
	cmd := &cobra.Command{
		Use:   "box",
		Short: "Find nodes whose world AABB overlaps a box",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if (minStr == "" || maxStr == "") && app.canPrompt() {
				p := app.prompter()
				var err error
				vec3Validator := func(s string) error {
					_, e := parseFloatList(s, 3)
					return e
				}
				if minStr == "" {
					minStr, err = p.Input("Box minimum corner (x,y,z)", "-1,-1,-1", vec3Validator)
					if err != nil {
						return err
					}
				}
				if maxStr == "" {
					maxStr, err = p.Input("Box maximum corner (x,y,z)", "1,1,1", vec3Validator)
					if err != nil {
						return err
					}
				}
			}
			if minStr == "" || maxStr == "" {
				return errors.New("--min and --max are required (e.g. --min -1,-1,-1 --max 1,1,1)")
			}
			minV, err := parseFloatList(minStr, 3)
			if err != nil {
				return fmt.Errorf("--min: %w", err)
			}
			maxV, err := parseFloatList(maxStr, 3)
			if err != nil {
				return fmt.Errorf("--max: %w", err)
			}
			req := map[string]any{
				"mode": "nodes_in_box",
				"box": map[string]any{
					"min": minV,
					"max": maxV,
				},
			}
			if cmd.Flags().Changed("layer-mask") {
				req["layer_mask"] = layerMask
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "query_scene_spatial", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringVar(&minStr, "min", "", "Box minimum corner x,y,z")
	cmd.Flags().StringVar(&maxStr, "max", "", "Box maximum corner x,y,z")
	cmd.Flags().Uint32Var(&layerMask, "layer-mask", 0, "Layer bitmask")
	return cmd
}

func newSpatialRaycastCmd(app *App, ground bool) *cobra.Command {
	use := "raycast"
	short := "Cast a ray against node oriented bounding boxes"
	mode := "raycast"
	if ground {
		use = "raycast-ground"
		short = "Cast a ray straight down from origin against node OBBs"
		mode = "raycast_ground"
	}

	var originStr, dirStr string
	var maxDist float64
	var layerMask uint32

	cmd := &cobra.Command{
		Use:   use,
		Short: short,
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			setMaxDist := cmd.Flags().Changed("max-distance")
			if originStr == "" && app.canPrompt() {
				p := app.prompter()
				var err error
				vec3Validator := func(s string) error {
					_, e := parseFloatList(s, 3)
					return e
				}
				originStr, err = p.Input("Ray origin (x,y,z)", "0,10,0", vec3Validator)
				if err != nil {
					return err
				}
				if !ground && dirStr == "" {
					dirStr, err = p.Input("Ray direction (x,y,z)", "0,-1,0", vec3Validator)
					if err != nil {
						return err
					}
				}
				if !setMaxDist {
					maxDist, err = p.Float("Maximum ray distance", maxDist, 0.01, -1)
					if err != nil {
						return err
					}
					setMaxDist = true
				}
			}
			if originStr == "" {
				return errors.New("--origin is required (e.g. --origin 0,10,0)")
			}
			origin, err := parseFloatList(originStr, 3)
			if err != nil {
				return fmt.Errorf("--origin: %w", err)
			}
			req := map[string]any{
				"mode":   mode,
				"origin": origin,
			}
			if dirStr != "" {
				dir, err := parseFloatList(dirStr, 3)
				if err != nil {
					return fmt.Errorf("--dir: %w", err)
				}
				req["direction"] = dir
			}
			if setMaxDist {
				req["max_distance"] = maxDist
			}
			if cmd.Flags().Changed("layer-mask") {
				req["layer_mask"] = layerMask
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "query_scene_spatial", req, nil)
			if err != nil {
				return err
			}
			return app.writeRawJSON(raw)
		},
	}
	cmd.Flags().StringVar(&originStr, "origin", "", "Ray origin x,y,z")
	cmd.Flags().StringVar(&dirStr, "dir", "", "Ray direction x,y,z (default 0,-1,0)")
	cmd.Flags().Float64Var(&maxDist, "max-distance", 10000, "Maximum ray distance")
	cmd.Flags().Uint32Var(&layerMask, "layer-mask", 0, "Layer bitmask")
	return cmd
}

func newCaptureCmd(app *App) *cobra.Command {
	var outputPath, preset, framePath, detail string
	var frameUID, width, height uint64
	var colliders, offscreen, includeBase64 bool
	var annLabels, annBounds, annGrid, annAxes bool
	var highlights []string

	cmd := &cobra.Command{
		Use:   "capture",
		Short: "Capture the 3D scene viewport to a PNG file",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			if app.shouldPromptAll(cmd) {
				p := app.prompter()
				p.Header("Capture Viewport")
				var err error
				if !cmd.Flags().Changed("preset") {
					opt, err := p.Select("Camera preset", []prompt.Option{
						{Value: "current", Label: "current", Description: "Current editor camera"},
						{Value: "top", Label: "top", Description: "Orthographic top-down plan view"},
						{Value: "top_down", Label: "top_down", Description: "Perspective overhead view"},
						{Value: "isometric", Label: "isometric", Description: "Isometric 3/4 view"},
						{Value: "front", Label: "front", Description: "Front view"},
						{Value: "player_pov", Label: "player_pov", Description: "Main camera / player POV"},
					}, 0)
					if err != nil {
						return err
					}
					preset = opt.Value
				}
				if !cmd.Flags().Changed("detail") {
					opt, err := p.Select("Resolution detail", []prompt.Option{
						{Value: "low", Label: "low", Description: "672px wide"},
						{Value: "medium", Label: "medium", Description: "1008px wide"},
						{Value: "high", Label: "high", Description: "1568px wide"},
						{Value: "max", Label: "max", Description: "2576px wide"},
					}, 0)
					if err != nil {
						return err
					}
					detail = opt.Value
				}
				if !cmd.Flags().Changed("frame") && !cmd.Flags().Changed("frame-uid") {
					framePath, err = p.Input("Frame a specific node path (leave blank for full scene)", framePath, nil)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("colliders") {
					colliders, err = p.Confirm("Overlay collider boxes?", colliders)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("offscreen") {
					offscreen, err = p.Confirm("Render offscreen immediately?", offscreen)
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

			req := map[string]any{
				"preset":    preset,
				"detail":    detail,
				"colliders": colliders,
				"offscreen": offscreen,
			}
			if framePath != "" || cmd.Flags().Changed("frame-uid") {
				sel, err := parseNodeSelector(framePath, frameUID, cmd.Flags().Changed("frame-uid"))
				if err != nil {
					return fmt.Errorf("--frame: %w", err)
				}
				req["frame"] = sel
			}
			if cmd.Flags().Changed("width") {
				req["width"] = width
			}
			if cmd.Flags().Changed("height") {
				req["height"] = height
			}
			if len(highlights) > 0 {
				hl := make([]map[string]any, 0, len(highlights))
				for _, h := range highlights {
					hl = append(hl, map[string]any{"path": h})
				}
				req["highlight"] = hl
			}
			if annLabels || annBounds || annGrid || annAxes {
				req["annotations"] = map[string]any{
					"labels": annLabels,
					"bounds": annBounds,
					"grid":   annGrid,
					"axes":   annAxes,
				}
			}

			resp, err := app.invokeTool(cmd.Context(), "capture_viewport", req)
			if err != nil {
				return err
			}

			var savedPath string
			if len(resp.GetImages()) > 0 {
				if outputPath != "" {
					if err := os.MkdirAll(filepath.Dir(outputPath), 0o755); err != nil {
						return err
					}
					if err := os.WriteFile(outputPath, resp.GetImages()[0].GetData(), 0o644); err != nil {
						return err
					}
					savedPath = outputPath
				} else {
					f, err := os.CreateTemp("", "mercury-capture-*.png")
					if err != nil {
						return err
					}
					_, werr := f.Write(resp.GetImages()[0].GetData())
					cerr := f.Close()
					if werr != nil {
						return werr
					}
					if cerr != nil {
						return cerr
					}
					savedPath = f.Name()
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
				Width        int    `json:"width"`
				Height       int    `json:"height"`
				Detail       string `json:"detail"`
				Source       string `json:"source"`
				VisualTokens int    `json:"visual_tokens"`
			}
			_ = json.Unmarshal([]byte(resp.GetResultJson()), &meta)
			fmt.Fprintf(app.Stdout, "Captured %dx%d (%s, source=%s, tokens=%d)\n",
				meta.Width, meta.Height, meta.Detail, meta.Source, meta.VisualTokens)
			if savedPath != "" {
				fmt.Fprintf(app.Stdout, "Saved PNG: %s\n", savedPath)
			}
			return nil
		},
	}

	cmd.Flags().StringVarP(&outputPath, "output", "o", "", "Output PNG file path (defaults to a temp file)")
	cmd.Flags().StringVar(&preset, "preset", "current", "Camera preset: current, top, top_down, isometric, front, player_pov")
	cmd.Flags().StringVar(&framePath, "frame", "", "Frame this node path")
	cmd.Flags().Uint64Var(&frameUID, "frame-uid", 0, "Frame this node UID")
	cmd.Flags().StringVar(&detail, "detail", "low", "Resolution detail: low, medium, high, max")
	cmd.Flags().Uint64Var(&width, "width", 0, "Explicit PNG width (64..2576)")
	cmd.Flags().Uint64Var(&height, "height", 0, "Explicit PNG height (64..2576)")
	cmd.Flags().BoolVar(&colliders, "colliders", false, "Overlay collider boxes")
	cmd.Flags().StringArrayVar(&highlights, "highlight", nil, "Highlight node path(s)")
	cmd.Flags().BoolVar(&annLabels, "labels", false, "Draw projected node name badges")
	cmd.Flags().BoolVar(&annBounds, "bounds", false, "Draw wireframe bounding boxes around nodes")
	cmd.Flags().BoolVar(&annGrid, "grid", false, "Draw an XZ reference grid on y=0")
	cmd.Flags().BoolVar(&annAxes, "axes", false, "Draw world X/Y/Z origin axes")
	cmd.Flags().BoolVar(&offscreen, "offscreen", false, "Render offscreen immediately")
	cmd.Flags().BoolVar(&includeBase64, "base64", false, "Include png_base64 in --json output")
	return cmd
}
