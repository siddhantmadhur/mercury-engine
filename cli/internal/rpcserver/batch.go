// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package rpcserver

import (
	"context"
	"encoding/json"
	"fmt"
	"strconv"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/catalogue"
)

const (
	maxBatchSteps          = 100
	defaultBatchSyncBudget = 60 * time.Second
)

type batchRequest struct {
	Steps []batchStep `json:"steps"`
}

type batchStep struct {
	ID   string         `json:"id"`
	Tool string         `json:"tool"`
	Args map[string]any `json:"args"`
}

type batchStepOutcome struct {
	ID         string          `json:"id,omitempty"`
	Tool       string          `json:"tool"`
	OK         bool            `json:"ok"`
	Result     json.RawMessage `json:"result,omitempty"`
	Error      string          `json:"error,omitempty"`
	ImageCount int             `json:"image_count,omitempty"`
}

func (s *Server) handleBatch(ctx context.Context, clientName, argsJSON string, background bool) (*rpcv1.InvokeToolResponse, error) {
	var req batchRequest
	if err := json.Unmarshal([]byte(argsJSON), &req); err != nil {
		return toolErrResponse(fmt.Sprintf("invalid batch arguments: %v", err)), nil
	}
	if len(req.Steps) == 0 {
		return toolErrResponse("batch requires at least one step"), nil
	}
	if len(req.Steps) > maxBatchSteps {
		return toolErrResponse(fmt.Sprintf("batch exceeds maximum of %d steps", maxBatchSteps)), nil
	}

	specs := make([]catalogue.ToolSpec, len(req.Steps))
	seenIDs := make(map[string]bool, len(req.Steps))
	var totalTimeoutSecs uint64
	for i, step := range req.Steps {
		if step.ID != "" {
			if seenIDs[step.ID] {
				return toolErrResponse(fmt.Sprintf("duplicate step id %q", step.ID)), nil
			}
			seenIDs[step.ID] = true
		}
		if step.Tool == "" || strings.HasPrefix(step.Tool, "__") || step.Tool == "batch" {
			return toolErrResponse(fmt.Sprintf("step %d: invalid tool %q", i, step.Tool)), nil
		}
		sp, ok := catalogue.Find(step.Tool)
		if !ok {
			return toolErrResponse(fmt.Sprintf("step %d: unknown tool %q", i, step.Tool)), nil
		}
		if s.isReadOnly() && !sp.IsReadOnly() {
			return toolErrResponse(fmt.Sprintf("step %d (%s): read-only mode", i, step.Tool)), nil
		}
		specs[i] = sp
		totalTimeoutSecs += uint64(sp.TimeoutSecs)
	}

	execBatch := func(runCtx context.Context) (*rpcv1.InvokeToolResponse, error) {
		return s.executeBatchSteps(runCtx, clientName, req.Steps, specs), nil
	}

	if background {
		j := s.jobs.start(s.bgCtx, "batch", execBatch)
		raw, _ := json.Marshal(map[string]any{
			"job_id": j.id,
			"tool":   "batch",
			"status": string(jobStateRunning),
		})
		return &rpcv1.InvokeToolResponse{
			Ok:         true,
			ResultJson: string(raw),
			JobId:      j.id,
		}, nil
	}

	// If the aggregate timeout exceeds 60s, run as a background job (A2) and
	// wait up to the sync budget (60s) so fast multi-step batches (e.g. create +
	// highlight + capture) finish in one call while genuinely long pipelines
	// return a job_id instead of timing out the caller.
	if totalTimeoutSecs > 60 {
		j := s.jobs.start(s.bgCtx, "batch", execBatch)
		budget := defaultBatchSyncBudget
		if s.timeoutOver > 0 && s.timeoutOver < budget {
			budget = s.timeoutOver
		}
		timer := time.NewTimer(budget)
		defer timer.Stop()
		select {
		case <-j.done:
			j.mu.Lock()
			resp := j.resp
			errMsg := j.errMsg
			j.mu.Unlock()
			if resp != nil {
				return resp, nil
			}
			return toolErrResponse(errMsg), nil
		case <-timer.C:
			raw, _ := json.Marshal(map[string]any{
				"job_id": j.id,
				"tool":   "batch",
				"status": string(jobStateRunning),
			})
			return &rpcv1.InvokeToolResponse{
				Ok:         true,
				ResultJson: string(raw),
				JobId:      j.id,
			}, nil
		case <-ctx.Done():
			raw, _ := json.Marshal(map[string]any{
				"job_id": j.id,
				"tool":   "batch",
				"status": string(jobStateRunning),
			})
			return &rpcv1.InvokeToolResponse{
				Ok:         true,
				ResultJson: string(raw),
				JobId:      j.id,
			}, nil
		}
	}

	return s.executeBatchSteps(ctx, clientName, req.Steps, specs), nil
}

func (s *Server) executeBatchSteps(
	ctx context.Context,
	clientName string,
	steps []batchStep,
	specs []catalogue.ToolSpec,
) *rpcv1.InvokeToolResponse {
	outcomes := make([]batchStepOutcome, 0, len(steps))
	resultsByID := make(map[string]any, len(steps))
	var allImages []*rpcv1.ImagePng

	for i, step := range steps {
		sp := specs[i]
		if s.isReadOnly() && !sp.IsReadOnly() {
			errMsg := fmt.Sprintf("step %d (%s): read-only mode", i, step.Tool)
			outcomes = append(outcomes, batchStepOutcome{
				ID:    step.ID,
				Tool:  step.Tool,
				OK:    false,
				Error: errMsg,
			})
			return batchFailureResponse(errMsg, i, outcomes, allImages)
		}

		var resolvedArgs any = map[string]any{}
		if step.Args != nil {
			var err error
			resolvedArgs, err = substituteFromRefs(step.Args, resultsByID)
			if err != nil {
				errMsg := fmt.Sprintf("step %d (%s): %v", i, step.Tool, err)
				outcomes = append(outcomes, batchStepOutcome{
					ID:    step.ID,
					Tool:  step.Tool,
					OK:    false,
					Error: errMsg,
				})
				return batchFailureResponse(errMsg, i, outcomes, allImages)
			}
		}
		rawArgsBytes, err := json.Marshal(resolvedArgs)
		if err != nil {
			errMsg := fmt.Sprintf("step %d (%s): marshal args: %v", i, step.Tool, err)
			outcomes = append(outcomes, batchStepOutcome{
				ID:    step.ID,
				Tool:  step.Tool,
				OK:    false,
				Error: errMsg,
			})
			return batchFailureResponse(errMsg, i, outcomes, allImages)
		}

		resp, rpcErr := s.invokeBatchSingleTool(ctx, clientName, sp, string(rawArgsBytes))
		if rpcErr != nil {
			errMsg := fmt.Sprintf("step %d (%s): %v", i, step.Tool, rpcErr)
			outcomes = append(outcomes, batchStepOutcome{
				ID:    step.ID,
				Tool:  step.Tool,
				OK:    false,
				Error: errMsg,
			})
			return batchFailureResponse(errMsg, i, outcomes, allImages)
		}

		stepImages := resp.GetImages()
		for _, img := range stepImages {
			label := img.GetLabel()
			if step.ID != "" && label != "" {
				label = step.ID + "_" + label
			} else if step.ID != "" {
				label = step.ID
			}
			allImages = append(allImages, &rpcv1.ImagePng{
				Data:  img.GetData(),
				Label: label,
			})
		}

		out := batchStepOutcome{
			ID:         step.ID,
			Tool:       step.Tool,
			OK:         resp.GetOk(),
			ImageCount: len(stepImages),
		}
		trimmed := strings.TrimSpace(resp.GetResultJson())
		if trimmed != "" && json.Valid([]byte(trimmed)) {
			out.Result = json.RawMessage(trimmed)
		}
		outcomes = append(outcomes, out)

		if !resp.GetOk() {
			errMsg := fmt.Sprintf("step %d (%s) failed", i, step.Tool)
			var errObj struct {
				Error string `json:"error"`
			}
			if json.Unmarshal([]byte(trimmed), &errObj) == nil && errObj.Error != "" {
				errMsg = fmt.Sprintf("step %d (%s): %s", i, step.Tool, errObj.Error)
			}
			return batchFailureResponse(errMsg, i, outcomes, allImages)
		}

		if step.ID != "" {
			var parsed any
			if trimmed != "" {
				_ = json.Unmarshal([]byte(trimmed), &parsed)
			}
			resultsByID[step.ID] = map[string]any{
				"ok":     resp.GetOk(),
				"result": parsed,
			}
		}
	}

	raw, _ := json.Marshal(map[string]any{
		"ok":          true,
		"steps":       outcomes,
		"image_count": len(allImages),
	})
	return &rpcv1.InvokeToolResponse{
		Ok:         true,
		ResultJson: string(raw),
		Images:     allImages,
	}
}

func (s *Server) invokeBatchSingleTool(
	ctx context.Context,
	clientName string,
	spec catalogue.ToolSpec,
	argsJSON string,
) (*rpcv1.InvokeToolResponse, error) {
	switch spec.Name {
	case "get_server_info":
		info := s.serverInfoPayload()
		raw, _ := json.Marshal(map[string]any{
			"version":      info.Version,
			"endpoint":     info.Endpoint,
			"read_only":    info.ReadOnly,
			"tool_count":   info.ToolCount,
			"pid":          info.Pid,
			"project_name": info.ProjectName,
			"project_root": info.ProjectRoot,
		})
		return &rpcv1.InvokeToolResponse{Ok: true, ResultJson: string(raw)}, nil
	case "list_jobs":
		return s.handleListJobs(), nil
	case "get_job":
		return s.handleGetJob(argsJSON), nil
	case "wait_job":
		return s.handleWaitJob(ctx, argsJSON)
	default:
		return s.runTool(WithClient(ctx, clientName), spec, argsJSON)
	}
}

func batchFailureResponse(
	errMsg string,
	failedStep int,
	outcomes []batchStepOutcome,
	images []*rpcv1.ImagePng,
) *rpcv1.InvokeToolResponse {
	raw, _ := json.Marshal(map[string]any{
		"ok":          false,
		"error":       errMsg,
		"failed_step": failedStep,
		"steps":       outcomes,
		"image_count": len(images),
	})
	return &rpcv1.InvokeToolResponse{
		Ok:         false,
		ResultJson: string(raw),
		Images:     images,
	}
}

// substituteFromRefs recursively replaces {"$from": "<expr>"} objects with
// values resolved from previous step outputs.
func substituteFromRefs(val any, resultsByID map[string]any) (any, error) {
	switch v := val.(type) {
	case map[string]any:
		if len(v) == 1 {
			if rawExpr, ok := v["$from"]; ok {
				expr, isStr := rawExpr.(string)
				if !isStr || strings.TrimSpace(expr) == "" {
					return nil, fmt.Errorf("$from must be a non-empty string")
				}
				return resolveFromPath(expr, resultsByID)
			}
		}
		out := make(map[string]any, len(v))
		for k, child := range v {
			resolved, err := substituteFromRefs(child, resultsByID)
			if err != nil {
				return nil, err
			}
			out[k] = resolved
		}
		return out, nil
	case []any:
		out := make([]any, len(v))
		for i, child := range v {
			resolved, err := substituteFromRefs(child, resultsByID)
			if err != nil {
				return nil, err
			}
			out[i] = resolved
		}
		return out, nil
	default:
		return val, nil
	}
}

// resolveFromPath supports both dot-separated paths ("a.result.nodes.0.uid")
// and JSON-pointer paths ("/a/result/nodes/0/uid").
func resolveFromPath(expr string, resultsByID map[string]any) (any, error) {
	trimmed := strings.TrimSpace(expr)
	var parts []string
	if strings.HasPrefix(trimmed, "/") {
		for _, p := range strings.Split(strings.TrimPrefix(trimmed, "/"), "/") {
			p = strings.ReplaceAll(p, "~1", "/")
			p = strings.ReplaceAll(p, "~0", "~")
			parts = append(parts, p)
		}
	} else {
		parts = strings.Split(trimmed, ".")
	}
	if len(parts) == 0 || parts[0] == "" {
		return nil, fmt.Errorf("invalid $from path %q", expr)
	}

	stepID := parts[0]
	cur, ok := resultsByID[stepID]
	if !ok {
		return nil, fmt.Errorf("$from %q: unknown step id %q", expr, stepID)
	}
	for _, seg := range parts[1:] {
		switch node := cur.(type) {
		case map[string]any:
			next, exists := node[seg]
			if !exists {
				return nil, fmt.Errorf("$from %q: missing key %q", expr, seg)
			}
			cur = next
		case []any:
			idx, err := strconv.Atoi(seg)
			if err != nil || idx < 0 || idx >= len(node) {
				return nil, fmt.Errorf("$from %q: invalid array index %q (len=%d)", expr, seg, len(node))
			}
			cur = node[idx]
		default:
			return nil, fmt.Errorf("$from %q: cannot traverse %q on %T", expr, seg, cur)
		}
	}
	return cur, nil
}
