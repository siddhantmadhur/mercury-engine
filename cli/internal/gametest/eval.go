// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package gametest

import (
	"fmt"
	"math"
	"reflect"
	"strconv"
	"strings"
)

// AssertionResult mirrors the JSON object returned by EvaluateAssertion in
// editor/rpc/tools/simulation_m6.cc.
type AssertionResult struct {
	AtFrame   uint32 `json:"at_frame"`
	Node      string `json:"node"`
	Component string `json:"component"`
	Field     string `json:"field"`
	Op        string `json:"op"`
	Expected  any    `json:"expected"`
	Actual    any    `json:"actual,omitempty"`
	Passed    bool   `json:"passed"`
	Reason    string `json:"reason,omitempty"`
}

// ResolveJSONPath resolves dotted/indexed paths such as "position.x",
// "position[1]", or "score", matching ResolveJsonPath in simulation_m6.cc.
func ResolveJSONPath(root any, path string) (any, bool) {
	cur := root
	parts := strings.Split(path, ".")
	for _, seg := range parts {
		if seg == "" {
			continue
		}
		key := seg
		hasIndex := false
		var index int
		if lb := strings.IndexByte(seg, '['); lb >= 0 && strings.HasSuffix(seg, "]") {
			key = seg[:lb]
			idxStr := seg[lb+1 : len(seg)-1]
			n, err := strconv.Atoi(idxStr)
			if err != nil || n < 0 {
				return nil, false
			}
			index = n
			hasIndex = true
		}

		if key != "" {
			switch typed := cur.(type) {
			case []any:
				axis := -1
				switch key {
				case "x", "r":
					axis = 0
				case "y", "g":
					axis = 1
				case "z", "b":
					axis = 2
				case "w", "a":
					axis = 3
				}
				if axis < 0 || axis >= len(typed) {
					return nil, false
				}
				cur = typed[axis]
			case map[string]any:
				val, ok := typed[key]
				if !ok {
					return nil, false
				}
				cur = val
			default:
				return nil, false
			}
		}

		if hasIndex {
			arr, ok := cur.([]any)
			if !ok || index >= len(arr) {
				return nil, false
			}
			cur = arr[index]
		}
	}
	return cur, true
}

// FindDumpedNode locates a node in a runtime dump JSON map by exact path, name,
// or "/<query>" path suffix, matching FindDumpedNode in simulation_m6.cc.
func FindDumpedNode(dump map[string]any, nodeQuery string) (map[string]any, bool) {
	if dump == nil {
		return nil, false
	}
	rawNodes, ok := dump["nodes"].([]any)
	if !ok {
		return nil, false
	}
	suffix := "/" + nodeQuery
	for _, item := range rawNodes {
		n, ok := item.(map[string]any)
		if !ok {
			continue
		}
		p, _ := n["path"].(string)
		name, _ := n["name"].(string)
		if p == nodeQuery || name == nodeQuery || (len(p) > len(nodeQuery) && strings.HasSuffix(p, suffix)) {
			return n, true
		}
	}
	return nil, false
}

// EvaluateAssertion evaluates one AssertionSpec against parsed frame dumps,
// matching EvaluateAssertion in editor/rpc/tools/simulation_m6.cc.
func EvaluateAssertion(spec AssertionSpec, dumps map[uint32]map[string]any) AssertionResult {
	tol := spec.Tolerance
	if tol == 0 {
		tol = 1e-3
	}
	res := AssertionResult{
		AtFrame:   spec.AtFrame,
		Node:      spec.Node,
		Component: spec.Component,
		Field:     spec.Field,
		Op:        spec.Op,
		Expected:  spec.Value,
		Passed:    false,
	}

	dump, ok := dumps[spec.AtFrame]
	if !ok {
		res.Reason = fmt.Sprintf("no runtime dump recorded at frame %d", spec.AtFrame)
		return res
	}

	nodeMap, foundNode := FindDumpedNode(dump, spec.Node)
	if spec.Op == "exists" && spec.Component == "" && spec.Field == "" {
		res.Passed = foundNode
		res.Actual = foundNode
		return res
	}
	if spec.Op == "not_exists" && spec.Component == "" && spec.Field == "" {
		res.Passed = !foundNode
		res.Actual = foundNode
		return res
	}
	if !foundNode {
		res.Reason = fmt.Sprintf("node '%s' not found in dump at frame %d", spec.Node, spec.AtFrame)
		return res
	}

	var targetVal any = nodeMap
	if spec.Component != "" {
		var compVal any
		foundComp := false
		if (spec.Component == "Transform" || spec.Component == "transform") && nodeMap["transform"] != nil {
			compVal = nodeMap["transform"]
			foundComp = true
		} else if compsRaw, exists := nodeMap["components"]; exists {
			switch comps := compsRaw.(type) {
			case map[string]any:
				if c, ok := comps[spec.Component]; ok {
					compVal = c
					foundComp = true
				}
			case []any:
				for _, item := range comps {
					c, ok := item.(map[string]any)
					if !ok {
						continue
					}
					if t, _ := c["type"].(string); t == spec.Component {
						if fields, ok := c["fields"]; ok {
							compVal = fields
						} else if props, ok := c["props"]; ok {
							compVal = props
						} else {
							compVal = c
						}
						foundComp = true
						break
					}
				}
			}
		}

		if spec.Op == "exists" && spec.Field == "" {
			res.Passed = foundComp
			res.Actual = foundComp
			return res
		}
		if spec.Op == "not_exists" && spec.Field == "" {
			res.Passed = !foundComp
			res.Actual = foundComp
			return res
		}
		if !foundComp {
			res.Reason = fmt.Sprintf("component '%s' not found on node '%s'", spec.Component, spec.Node)
			return res
		}
		targetVal = compVal
	}

	if spec.Field != "" {
		resolved, ok := ResolveJSONPath(targetVal, spec.Field)
		if spec.Op == "exists" {
			res.Passed = ok
			res.Actual = ok
			return res
		}
		if spec.Op == "not_exists" {
			res.Passed = !ok
			res.Actual = ok
			return res
		}
		if !ok {
			res.Reason = fmt.Sprintf("field '%s' not found", spec.Field)
			return res
		}
		targetVal = resolved
	}

	res.Actual = targetVal
	switch spec.Op {
	case "eq":
		res.Passed = jsonEqual(targetVal, spec.Value)
	case "ne":
		res.Passed = !jsonEqual(targetVal, spec.Value)
	case "gt", "gte", "lt", "lte", "approx":
		a, okA := toFloat64(targetVal)
		e, okE := toFloat64(spec.Value)
		if !okA || !okE {
			res.Reason = "numeric comparison requires numeric actual and expected"
			return res
		}
		switch spec.Op {
		case "gt":
			res.Passed = a > e
		case "gte":
			res.Passed = a >= e
		case "lt":
			res.Passed = a < e
		case "lte":
			res.Passed = a <= e
		case "approx":
			res.Passed = math.Abs(a-e) <= tol
		}
	case "contains":
		if sAct, okAct := targetVal.(string); okAct {
			if sExp, okExp := spec.Value.(string); okExp {
				res.Passed = strings.Contains(sAct, sExp)
				return res
			}
		}
		if arr, okArr := targetVal.([]any); okArr {
			found := false
			for _, item := range arr {
				if jsonEqual(item, spec.Value) {
					found = true
					break
				}
			}
			res.Passed = found
			return res
		}
		res.Reason = "contains requires string or array actual value"
	}
	return res
}

func toFloat64(v any) (float64, bool) {
	switch n := v.(type) {
	case float64:
		return n, true
	case float32:
		return float64(n), true
	case int:
		return float64(n), true
	case int64:
		return float64(n), true
	case int32:
		return float64(n), true
	case uint:
		return float64(n), true
	case uint64:
		return float64(n), true
	case uint32:
		return float64(n), true
	default:
		return 0, false
	}
}

func jsonEqual(a, b any) bool {
	if fa, okA := toFloat64(a); okA {
		if fb, okB := toFloat64(b); okB {
			return fa == fb
		}
		return false
	}
	switch va := a.(type) {
	case []any:
		vb, ok := b.([]any)
		if !ok || len(va) != len(vb) {
			return false
		}
		for i := range va {
			if !jsonEqual(va[i], vb[i]) {
				return false
			}
		}
		return true
	case map[string]any:
		vb, ok := b.(map[string]any)
		if !ok || len(va) != len(vb) {
			return false
		}
		for k, v := range va {
			other, exists := vb[k]
			if !exists || !jsonEqual(v, other) {
				return false
			}
		}
		return true
	default:
		return reflect.DeepEqual(a, b)
	}
}
