// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"encoding/json"
	"errors"
	"fmt"
	"strings"

	"mercury.smadhur.dev/mercury/cli/internal/prompt"
	"github.com/spf13/cobra"
)

type nodeSummary struct {
	Name       string  `json:"name"`
	UID        uint64  `json:"uid"`
	Path       string  `json:"path"`
	NodePath   string  `json:"node_path"`
	ParentUID  *uint64 `json:"parent_uid"`
	ChildCount int     `json:"child_count"`
	Transform  struct {
		Position     []float64 `json:"position"`
		EulerDegrees []float64 `json:"euler_degrees"`
		Scale        []float64 `json:"scale"`
	} `json:"transform"`
}

func newSceneCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "scene",
		Short: "Inspect and edit the open map scene graph",
	}
	cmd.AddCommand(
		newSceneFindCmd(app),
		newSceneGetCmd(app),
		newSceneApplyCmd(app),
		newSceneCreateCmd(app),
		newSceneInstantiateCmd(app),
		newSceneDeleteCmd(app),
		newSceneReparentCmd(app),
		newSceneTransformCmd(app),
		newSceneSetPropCmd(app),
		newSceneAddComponentCmd(app),
		newSceneRemoveComponentCmd(app),
		newSceneSelectCmd(app),
		newSceneSaveCmd(app),
		newSceneUndoCmd(app),
		newSceneRedoCmd(app),
		newWireEventCmd(app),
	)
	return cmd
}

func newSceneFindCmd(app *App) *cobra.Command {
	var nameGlob, component, tag, pathPrefix string
	var limit uint32
	cmd := &cobra.Command{
		Use:   "find",
		Short: "Find nodes in the open map",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			req := map[string]any{"limit": limit}
			if nameGlob != "" {
				req["name_glob"] = nameGlob
			}
			if component != "" {
				req["component"] = component
			}
			if tag != "" {
				req["tag"] = tag
			}
			if pathPrefix != "" {
				req["path_prefix"] = pathPrefix
			}
			var res struct {
				Nodes     []nodeSummary `json:"nodes"`
				Truncated bool          `json:"truncated"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "find_nodes", req, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			if len(res.Nodes) == 0 {
				fmt.Fprintln(app.Stdout, "No matching nodes.")
				return nil
			}
			tw := newTabWriter(app.Stdout)
			fmt.Fprintln(tw, "UID\tPATH\tCHILDREN\tPOS")
			for _, n := range res.Nodes {
				fmt.Fprintf(tw, "%d\t%s\t%d\t%s\n", n.UID, n.Path, n.ChildCount, formatVec(n.Transform.Position))
			}
			_ = tw.Flush()
			if res.Truncated {
				fmt.Fprintln(app.Stdout, "(truncated; raise --limit or narrow filters)")
			}
			return nil
		},
	}
	cmd.Flags().StringVar(&nameGlob, "name", "", "Case-insensitive glob matched against node name")
	cmd.Flags().StringVar(&component, "component", "", "Filter by exact component type name")
	cmd.Flags().StringVar(&tag, "tag", "", "Filter by exact node tag")
	cmd.Flags().StringVar(&pathPrefix, "path-prefix", "", "Filter by full path prefix")
	cmd.Flags().Uint32Var(&limit, "limit", 100, "Maximum nodes to return (1..1000)")
	return cmd
}

func newSceneGetCmd(app *App) *cobra.Command {
	var uid uint64
	var noComponents, children bool
	cmd := &cobra.Command{
		Use:   "get [path]",
		Short: "Inspect a single node, its components, and optionally direct children",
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
			req := map[string]any{
				"node":               sel,
				"include_components": !noComponents,
				"include_children":   children,
			}
			var node struct {
				nodeSummary
				Components []struct {
					Type  string         `json:"type"`
					Props map[string]any `json:"props"`
				} `json:"components"`
				Children []struct {
					Name string `json:"name"`
					UID  uint64 `json:"uid"`
				} `json:"children"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "get_node", req, &node)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Node:      %s (uid=%d)\n", node.Path, node.UID)
			fmt.Fprintf(app.Stdout, "Position:  %s\n", formatVec(node.Transform.Position))
			fmt.Fprintf(app.Stdout, "Rotation:  %s deg\n", formatVec(node.Transform.EulerDegrees))
			fmt.Fprintf(app.Stdout, "Scale:     %s\n", formatVec(node.Transform.Scale))
			if len(node.Components) > 0 {
				fmt.Fprintln(app.Stdout, "Components:")
				for _, c := range node.Components {
					propsBytes, _ := json.Marshal(c.Props)
					fmt.Fprintf(app.Stdout, "  - %s %s\n", c.Type, string(propsBytes))
				}
			}
			if len(node.Children) > 0 {
				fmt.Fprintln(app.Stdout, "Children:")
				for _, ch := range node.Children {
					fmt.Fprintf(app.Stdout, "  - %s (uid=%d)\n", ch.Name, ch.UID)
				}
			}
			return nil
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().BoolVar(&noComponents, "no-components", false, "Omit components from output")
	cmd.Flags().BoolVar(&children, "children", false, "Include direct children")
	return cmd
}

func newSceneApplyCmd(app *App) *cobra.Command {
	var opsInline, filePath, selectPath, selectAlias string
	var selectUID uint64
	var dryRun bool

	cmd := &cobra.Command{
		Use:   "apply",
		Short: "Apply an atomic batch of scene operations",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			rawOps, err := readJSONInput(opsInline, filePath, app.Stdin)
			if err != nil {
				return err
			}
			if strings.TrimSpace(rawOps) == "" {
				return errors.New("provide --ops <json>, --file <path>, or - (stdin)")
			}
			var ops any
			if err := json.Unmarshal([]byte(rawOps), &ops); err != nil {
				return fmt.Errorf("invalid operations JSON: %w", err)
			}
			// Allow either a bare JSON array of operations or {"operations": [...]}.
			req := map[string]any{}
			if m, ok := ops.(map[string]any); ok && m["operations"] != nil {
				req = m
			} else {
				req["operations"] = ops
			}
			if dryRun {
				req["dry_run"] = true
			}
			if selectPath != "" || selectAlias != "" || cmd.Flags().Changed("select-uid") {
				sel, err := parseOpNodeSelector(selectPath, selectUID, cmd.Flags().Changed("select-uid"), selectAlias)
				if err != nil {
					return err
				}
				req["select"] = sel
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().StringVar(&opsInline, "ops", "", "JSON array (or object) of operations, @file, or -")
	cmd.Flags().StringVar(&filePath, "file", "", "Path to JSON operations file (or - for stdin)")
	cmd.Flags().StringVar(&selectPath, "select", "", "Select node path after batch succeeds")
	cmd.Flags().Uint64Var(&selectUID, "select-uid", 0, "Select node UID after batch succeeds")
	cmd.Flags().StringVar(&selectAlias, "select-alias", "", "Select node alias created in batch")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate operations without modifying the map")
	return cmd
}

func runApplySceneOps(app *App, cmd *cobra.Command, req map[string]any) error {
	raw, err := app.invokeAndDecode(cmd.Context(), "apply_scene_operations", req, nil)
	if err != nil {
		return err
	}
	if app.JSON {
		return app.writeRawJSON(raw)
	}
	var res struct {
		DryRun     bool `json:"dry_run"`
		Valid      bool `json:"valid"`
		Applied    int  `json:"applied"`
		WouldApply int  `json:"would_apply"`
		Created    []struct {
			Op    int    `json:"op"`
			Alias string `json:"alias"`
			UID   any    `json:"uid"`
			Path  string `json:"path"`
		} `json:"created"`
		Warnings []string `json:"warnings"`
		Errors   []struct {
			Op    int    `json:"op"`
			Error string `json:"error"`
		} `json:"errors"`
	}
	if err := json.Unmarshal([]byte(raw), &res); err != nil {
		return app.writeRawJSON(raw)
	}
	if res.DryRun {
		fmt.Fprintf(app.Stdout, "Dry-run: valid=%v (would apply %d operation(s))\n", res.Valid, res.WouldApply)
	} else {
		fmt.Fprintf(app.Stdout, "Applied %d operation(s).\n", res.Applied)
	}
	for _, c := range res.Created {
		fmt.Fprintf(app.Stdout, "  created: %s (uid=%v)\n", c.Path, c.UID)
	}
	for _, w := range res.Warnings {
		fmt.Fprintf(app.Stdout, "  warning: %s\n", w)
	}
	for _, e := range res.Errors {
		fmt.Fprintf(app.Stdout, "  error [op %d]: %s\n", e.Op, e.Error)
	}
	return nil
}

func parseTransformFlags(posStr, rotStr, quatStr, scaleStr string) (map[string]any, error) {
	t := map[string]any{}
	if posStr != "" {
		v, err := parseFloatList(posStr, 3)
		if err != nil {
			return nil, fmt.Errorf("--pos: %w", err)
		}
		t["position"] = v
	}
	if rotStr != "" && quatStr != "" {
		return nil, errors.New("specify either --rot or --quat, not both")
	}
	if rotStr != "" {
		v, err := parseFloatList(rotStr, 3)
		if err != nil {
			return nil, fmt.Errorf("--rot: %w", err)
		}
		t["rotation_euler_degrees"] = v
	}
	if quatStr != "" {
		v, err := parseFloatList(quatStr, 4)
		if err != nil {
			return nil, fmt.Errorf("--quat: %w", err)
		}
		t["rotation_quat"] = v
	}
	if scaleStr != "" {
		v, err := parseFloatList(scaleStr, 3)
		if err != nil {
			return nil, fmt.Errorf("--scale: %w", err)
		}
		t["scale"] = v
	}
	return t, nil
}

func newSceneCreateCmd(app *App) *cobra.Command {
	var parentPath string
	var parentUID uint64
	var posStr, rotStr, quatStr, scaleStr string
	var components []string
	var dryRun bool

	cmd := &cobra.Command{
		Use:   "create [name]",
		Short: "Create a new node in the open map",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			nodeName := ""
			if len(args) == 1 {
				nodeName = args[0]
			}
			if (nodeName == "" && app.canPrompt()) || (app.Interactive && app.canPrompt()) {
				p := app.prompter()
				p.Header("Create Scene Node")
				var err error
				if nodeName == "" {
					nodeName, err = p.Input("Node name", "", prompt.NonEmpty("node name"))
					if err != nil {
						return err
					}
				}
				if parentPath == "" && !cmd.Flags().Changed("parent-uid") {
					parentPath, err = p.Input("Parent node path (leave blank for root)", parentPath, nil)
					if err != nil {
						return err
					}
				}
				optVec3 := func(s string) error {
					if strings.TrimSpace(s) == "" {
						return nil
					}
					_, e := parseFloatList(s, 3)
					return e
				}
				if !cmd.Flags().Changed("pos") {
					posStr, err = p.Input("Local position x,y,z (leave blank for 0,0,0)", posStr, optVec3)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("rot") && !cmd.Flags().Changed("quat") {
					rotStr, err = p.Input("Local Euler rotation x,y,z degrees (optional)", rotStr, optVec3)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("scale") {
					scaleStr, err = p.Input("Local scale x,y,z (leave blank for 1,1,1)", scaleStr, optVec3)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("dry-run") {
					dryRun, err = p.Confirm("Dry-run only (validate without modifying the map)?", dryRun)
					if err != nil {
						return err
					}
				}
			}
			if nodeName == "" {
				return errors.New("node name argument is required")
			}
			op := map[string]any{
				"op":   "create",
				"name": nodeName,
			}
			if parentPath != "" || cmd.Flags().Changed("parent-uid") {
				p, err := parseNodeSelector(parentPath, parentUID, cmd.Flags().Changed("parent-uid"))
				if err != nil {
					return err
				}
				op["parent"] = p
			}
			t, err := parseTransformFlags(posStr, rotStr, quatStr, scaleStr)
			if err != nil {
				return err
			}
			if len(t) > 0 {
				op["transform"] = t
			}
			if len(components) > 0 {
				var compArgs []map[string]any
				for _, spec := range components {
					typ, propsRaw, hasProps := strings.Cut(spec, ":")
					item := map[string]any{"type": typ}
					if hasProps && strings.TrimSpace(propsRaw) != "" {
						var props map[string]any
						if err := json.Unmarshal([]byte(propsRaw), &props); err != nil {
							return fmt.Errorf("invalid component props for %s: %w", typ, err)
						}
						item["props"] = props
					}
					compArgs = append(compArgs, item)
				}
				op["components"] = compArgs
			}
			req := map[string]any{"operations": []any{op}}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().StringVar(&parentPath, "parent", "", "Parent node path")
	cmd.Flags().Uint64Var(&parentUID, "parent-uid", 0, "Parent node UID")
	cmd.Flags().StringVar(&posStr, "pos", "", "Local position x,y,z")
	cmd.Flags().StringVar(&rotStr, "rot", "", "Local Euler rotation x,y,z (degrees)")
	cmd.Flags().StringVar(&quatStr, "quat", "", "Local quaternion rotation x,y,z,w")
	cmd.Flags().StringVar(&scaleStr, "scale", "", "Local scale x,y,z")
	cmd.Flags().StringArrayVar(&components, "component", nil, "Component to attach: TYPE or TYPE:{\"field\":val}")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneInstantiateCmd(app *App) *cobra.Command {
	var parentPath, name string
	var parentUID uint64
	var posStr, rotStr, quatStr, scaleStr string
	var dryRun bool

	cmd := &cobra.Command{
		Use:   "instantiate <prefab_res_path>",
		Short: "Instantiate a .mprefab into the open map",
		Args:  cobra.ExactArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			op := map[string]any{
				"op":     "instantiate_prefab",
				"prefab": args[0],
			}
			if name != "" {
				op["name"] = name
			}
			if parentPath != "" || cmd.Flags().Changed("parent-uid") {
				p, err := parseNodeSelector(parentPath, parentUID, cmd.Flags().Changed("parent-uid"))
				if err != nil {
					return err
				}
				op["parent"] = p
			}
			t, err := parseTransformFlags(posStr, rotStr, quatStr, scaleStr)
			if err != nil {
				return err
			}
			if len(t) > 0 {
				op["transform"] = t
			}
			req := map[string]any{"operations": []any{op}}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().StringVar(&parentPath, "parent", "", "Parent node path")
	cmd.Flags().Uint64Var(&parentUID, "parent-uid", 0, "Parent node UID")
	cmd.Flags().StringVar(&name, "name", "", "Instance root node name")
	cmd.Flags().StringVar(&posStr, "pos", "", "Local position x,y,z")
	cmd.Flags().StringVar(&rotStr, "rot", "", "Local Euler rotation x,y,z (degrees)")
	cmd.Flags().StringVar(&quatStr, "quat", "", "Local quaternion rotation x,y,z,w")
	cmd.Flags().StringVar(&scaleStr, "scale", "", "Local scale x,y,z")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneDeleteCmd(app *App) *cobra.Command {
	var uid uint64
	var dryRun bool
	cmd := &cobra.Command{
		Use:   "delete [path]",
		Short: "Delete a node and its children from the open map",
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
			req := map[string]any{
				"operations": []any{map[string]any{"op": "delete", "node": sel}},
			}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneReparentCmd(app *App) *cobra.Command {
	var uid, newParentUID uint64
	var newParentPath string
	var noKeepWorld, dryRun bool

	cmd := &cobra.Command{
		Use:   "reparent [path]",
		Short: "Move a node under a new parent",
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
			parentSel, err := parseNodeSelector(newParentPath, newParentUID, cmd.Flags().Changed("parent-uid"))
			if err != nil {
				return fmt.Errorf("new parent: %w", err)
			}
			op := map[string]any{
				"op":         "reparent",
				"node":       sel,
				"new_parent": parentSel,
			}
			if noKeepWorld {
				op["keep_world_transform"] = false
			}
			req := map[string]any{"operations": []any{op}}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().StringVar(&newParentPath, "parent", "", "New parent node path")
	cmd.Flags().Uint64Var(&newParentUID, "parent-uid", 0, "New parent node UID")
	cmd.Flags().BoolVar(&noKeepWorld, "no-keep-world", false, "Keep local transform instead of preserving world transform")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneTransformCmd(app *App) *cobra.Command {
	var uid uint64
	var posStr, rotStr, quatStr, scaleStr string
	var dryRun bool

	cmd := &cobra.Command{
		Use:   "transform [path]",
		Short: "Update a node's local position, rotation, or scale",
		Args:  cobra.MaximumNArgs(1),
		RunE: func(cmd *cobra.Command, args []string) error {
			pathArg := ""
			if len(args) == 1 {
				pathArg = args[0]
			}
			noTransformFlags := posStr == "" && rotStr == "" && quatStr == "" && scaleStr == ""
			if ((pathArg == "" && !cmd.Flags().Changed("uid")) || noTransformFlags || app.Interactive) && app.canPrompt() {
				p := app.prompter()
				var err error
				if pathArg == "" && !cmd.Flags().Changed("uid") {
					pathArg, err = p.Input("Node path", "", prompt.NonEmpty("node path"))
					if err != nil {
						return err
					}
				}
				optVec3 := func(s string) error {
					if strings.TrimSpace(s) == "" {
						return nil
					}
					_, e := parseFloatList(s, 3)
					return e
				}
				if !cmd.Flags().Changed("pos") {
					posStr, err = p.Input("Local position x,y,z (blank to keep)", posStr, optVec3)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("rot") && !cmd.Flags().Changed("quat") {
					rotStr, err = p.Input("Local Euler rotation x,y,z degrees (blank to keep)", rotStr, optVec3)
					if err != nil {
						return err
					}
				}
				if !cmd.Flags().Changed("scale") {
					scaleStr, err = p.Input("Local scale x,y,z (blank to keep)", scaleStr, optVec3)
					if err != nil {
						return err
					}
				}
			}
			sel, err := parseNodeSelector(pathArg, uid, cmd.Flags().Changed("uid"))
			if err != nil {
				return err
			}
			t, err := parseTransformFlags(posStr, rotStr, quatStr, scaleStr)
			if err != nil {
				return err
			}
			if len(t) == 0 {
				return errors.New("specify at least one of --pos, --rot, --quat, or --scale")
			}
			op := map[string]any{
				"op":   "set_transform",
				"node": sel,
			}
			for k, v := range t {
				op[k] = v
			}
			req := map[string]any{"operations": []any{op}}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().StringVar(&posStr, "pos", "", "Local position x,y,z")
	cmd.Flags().StringVar(&rotStr, "rot", "", "Local Euler rotation x,y,z (degrees)")
	cmd.Flags().StringVar(&quatStr, "quat", "", "Local quaternion rotation x,y,z,w")
	cmd.Flags().StringVar(&scaleStr, "scale", "", "Local scale x,y,z")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneSetPropCmd(app *App) *cobra.Command {
	var uid uint64
	var dryRun bool
	cmd := &cobra.Command{
		Use:   "set-prop [path] <component> <field> <value-json>",
		Short: "Set one property on a node's component",
		Args:  cobra.RangeArgs(3, 4),
		RunE: func(cmd *cobra.Command, args []string) error {
			var pathArg, comp, field, rawVal string
			if len(args) == 4 {
				pathArg, comp, field, rawVal = args[0], args[1], args[2], args[3]
			} else {
				comp, field, rawVal = args[0], args[1], args[2]
			}
			sel, err := parseNodeSelector(pathArg, uid, cmd.Flags().Changed("uid"))
			if err != nil {
				return err
			}
			var val any
			if err := json.Unmarshal([]byte(rawVal), &val); err != nil {
				val = rawVal
			}
			req := map[string]any{
				"operations": []any{map[string]any{
					"op":        "set_property",
					"node":      sel,
					"component": comp,
					"field":     field,
					"value":     val,
				}},
			}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneAddComponentCmd(app *App) *cobra.Command {
	var uid uint64
	var propsRaw string
	var dryRun bool
	cmd := &cobra.Command{
		Use:   "add-component [path] <type>",
		Short: "Add a component to a node",
		Args:  cobra.RangeArgs(1, 2),
		RunE: func(cmd *cobra.Command, args []string) error {
			var pathArg, typ string
			if len(args) == 2 {
				pathArg, typ = args[0], args[1]
			} else {
				typ = args[0]
			}
			sel, err := parseNodeSelector(pathArg, uid, cmd.Flags().Changed("uid"))
			if err != nil {
				return err
			}
			op := map[string]any{
				"op":   "add_component",
				"node": sel,
				"type": typ,
			}
			if propsRaw != "" {
				var props map[string]any
				if err := json.Unmarshal([]byte(propsRaw), &props); err != nil {
					return fmt.Errorf("invalid --props JSON: %w", err)
				}
				op["props"] = props
			}
			req := map[string]any{"operations": []any{op}}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().StringVar(&propsRaw, "props", "", "Initial properties as JSON object")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneRemoveComponentCmd(app *App) *cobra.Command {
	var uid uint64
	var dryRun bool
	cmd := &cobra.Command{
		Use:   "remove-component [path] <type>",
		Short: "Remove a component from a node",
		Args:  cobra.RangeArgs(1, 2),
		RunE: func(cmd *cobra.Command, args []string) error {
			var pathArg, typ string
			if len(args) == 2 {
				pathArg, typ = args[0], args[1]
			} else {
				typ = args[0]
			}
			sel, err := parseNodeSelector(pathArg, uid, cmd.Flags().Changed("uid"))
			if err != nil {
				return err
			}
			req := map[string]any{
				"operations": []any{map[string]any{
					"op":   "remove_component",
					"node": sel,
					"type": typ,
				}},
			}
			if dryRun {
				req["dry_run"] = true
			}
			return runApplySceneOps(app, cmd, req)
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	cmd.Flags().BoolVar(&dryRun, "dry-run", false, "Validate without modifying the map")
	return cmd
}

func newSceneSelectCmd(app *App) *cobra.Command {
	var uid uint64
	cmd := &cobra.Command{
		Use:   "select [path]",
		Short: "Select a node in the editor hierarchy and inspector",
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
			var res struct {
				Selected nodeSummary `json:"selected"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "select_node", map[string]any{"node": sel}, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Selected %s (uid=%d)\n", res.Selected.Path, res.Selected.UID)
			return nil
		},
	}
	cmd.Flags().Uint64Var(&uid, "uid", 0, "Node UID")
	return cmd
}

func newSceneSaveCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "save",
		Short: "Save the open map to disk",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				Path string `json:"path"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "save_map", nil, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "Saved %s\n", res.Path)
			return nil
		},
	}
}

func newSceneUndoCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "undo",
		Short: "Undo the last map edit in the editor",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				Undone  bool `json:"undone"`
				CanUndo bool `json:"can_undo"`
				CanRedo bool `json:"can_redo"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "undo", nil, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "undone=%v (can_undo=%v, can_redo=%v)\n", res.Undone, res.CanUndo, res.CanRedo)
			return nil
		},
	}
}

func newSceneRedoCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "redo",
		Short: "Redo the last undone map edit in the editor",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			var res struct {
				Redone  bool `json:"redone"`
				CanUndo bool `json:"can_undo"`
				CanRedo bool `json:"can_redo"`
			}
			raw, err := app.invokeAndDecode(cmd.Context(), "redo", nil, &res)
			if err != nil {
				return err
			}
			if app.JSON {
				return app.writeRawJSON(raw)
			}
			fmt.Fprintf(app.Stdout, "redone=%v (can_undo=%v, can_redo=%v)\n", res.Redone, res.CanUndo, res.CanRedo)
			return nil
		},
	}
}
