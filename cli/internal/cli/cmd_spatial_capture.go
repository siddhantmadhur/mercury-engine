// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/base64"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"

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
	_ = cmd.MarkFlagRequired("min")
	_ = cmd.MarkFlagRequired("max")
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
			if cmd.Flags().Changed("max-distance") {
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
	_ = cmd.MarkFlagRequired("origin")
	return cmd
}

func newCaptureCmd(app *App) *cobra.Command {
	var outputPath, preset, framePath, detail string
	var frameUID, width, height uint64
	var colliders, offscreen, includeBase64 bool
	var highlights []string

	cmd := &cobra.Command{
		Use:   "capture",
		Short: "Capture the 3D scene viewport to a PNG file",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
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
	cmd.Flags().StringVar(&preset, "preset", "current", "Camera preset: current, top_down, isometric, front, player_pov")
	cmd.Flags().StringVar(&framePath, "frame", "", "Frame this node path")
	cmd.Flags().Uint64Var(&frameUID, "frame-uid", 0, "Frame this node UID")
	cmd.Flags().StringVar(&detail, "detail", "low", "Resolution detail: low, medium, high, max")
	cmd.Flags().Uint64Var(&width, "width", 0, "Explicit PNG width (64..2576)")
	cmd.Flags().Uint64Var(&height, "height", 0, "Explicit PNG height (64..2576)")
	cmd.Flags().BoolVar(&colliders, "colliders", false, "Overlay collider boxes")
	cmd.Flags().StringArrayVar(&highlights, "highlight", nil, "Highlight node path(s)")
	cmd.Flags().BoolVar(&offscreen, "offscreen", false, "Render offscreen immediately")
	cmd.Flags().BoolVar(&includeBase64, "base64", false, "Include png_base64 in --json output")
	return cmd
}
