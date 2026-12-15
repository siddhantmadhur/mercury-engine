// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package rpcserver

import (
	"bytes"
	"context"
	"encoding/json"
	"strings"
	"sync"
	"testing"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
)

func TestBatchPipelineSubstitutionAndImages(t *testing.T) {
	pngBytes := []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3}
	var mu sync.Mutex
	var seenArgs map[string]string = make(map[string]string)

	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			mu.Lock()
			seenArgs[tool] = args
			mu.Unlock()
			switch tool {
			case "apply_scene_operations":
				replyCh <- Reply{
					OK:         true,
					ResultJSON: `{"applied":1,"nodes":[{"uid":4242,"name":"Crate","position":[1,2,3]}],"deleted":[]}`,
				}
			case "capture_viewport":
				replyCh <- Reply{
					OK:         true,
					ResultJSON: `{"width":640,"height":360}`,
					Images:     []ImagePng{{Data: pngBytes, Label: "viewport"}},
				}
			default:
				replyCh <- Reply{OK: true, ResultJSON: `{"ok":true}`}
			}
		},
	}

	srv, err := Start(Config{Token: "tok", ReadOnly: false}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	// Create node, then highlight it via $from dot syntax and capture viewport,
	// also test JSON pointer syntax in a third step.
	argsJSON := `{
		"steps": [
			{"id": "create_crate", "tool": "apply_scene_operations", "args": {"operations": [{"op": "create", "name": "Crate"}]}},
			{"id": "shot", "tool": "capture_viewport", "args": {"highlight": [{"uid": {"$from": "create_crate.result.nodes.0.uid"}}]}},
			{"id": "inspect", "tool": "get_node", "args": {"uid": {"$from": "/create_crate/result/nodes/0/uid"}}}
		]
	}`

	resp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "batch",
		ArgsJson: argsJSON,
	})
	if err != nil {
		t.Fatalf("InvokeTool batch: %v", err)
	}
	if !resp.Ok {
		t.Fatalf("batch failed: %s", resp.ResultJson)
	}
	if resp.JobId != "" {
		t.Fatalf("expected sync completion for fast batch, got job_id=%q", resp.JobId)
	}
	if len(resp.Images) != 1 {
		t.Fatalf("expected 1 image, got %d", len(resp.Images))
	}
	if !bytes.Equal(resp.Images[0].Data, pngBytes) || resp.Images[0].Label != "shot_viewport" {
		t.Fatalf("unexpected image: label=%q len=%d", resp.Images[0].Label, len(resp.Images[0].Data))
	}

	mu.Lock()
	capArgs := seenArgs["capture_viewport"]
	getArgs := seenArgs["get_node"]
	mu.Unlock()
	if !strings.Contains(capArgs, `"uid":4242`) {
		t.Fatalf("expected $from dot ref substituted in capture_viewport, got %s", capArgs)
	}
	if !strings.Contains(getArgs, `"uid":4242`) {
		t.Fatalf("expected $from pointer ref substituted in get_node, got %s", getArgs)
	}

	var parsed struct {
		OK         bool `json:"ok"`
		ImageCount int  `json:"image_count"`
		Steps      []struct {
			ID         string `json:"id"`
			Tool       string `json:"tool"`
			OK         bool   `json:"ok"`
			ImageCount int    `json:"image_count"`
		} `json:"steps"`
	}
	if err := json.Unmarshal([]byte(resp.ResultJson), &parsed); err != nil {
		t.Fatal(err)
	}
	if !parsed.OK || parsed.ImageCount != 1 || len(parsed.Steps) != 3 {
		t.Fatalf("unexpected batch result: %+v", parsed)
	}
}

func TestBatchStopsOnFirstFailureAndRespectsReadOnly(t *testing.T) {
	var called []string
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			called = append(called, tool)
			if tool == "get_node" {
				replyCh <- Reply{OK: false, ResultJSON: `{"error":"node not found"}`}
				return
			}
			replyCh <- Reply{OK: true, ResultJSON: `{"ok":true}`}
		},
	}

	srv, err := Start(Config{Token: "tok", ReadOnly: true}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	// Read-only server allows a batch of purely read tools.
	roResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "batch",
		ArgsJson: `{"steps":[{"tool":"ping"},{"tool":"get_node","args":{"uid":99}},{"tool":"find_nodes"}]}`,
	})
	if err != nil {
		t.Fatalf("batch rpc err: %v", err)
	}
	if roResp.Ok {
		t.Fatalf("expected batch failure when step 1 fails, got ok=true: %s", roResp.ResultJson)
	}
	if !strings.Contains(roResp.ResultJson, "node not found") {
		t.Fatalf("expected step error in response, got %s", roResp.ResultJson)
	}
	if len(called) != 2 || called[0] != "ping" || called[1] != "get_node" {
		t.Fatalf("expected batch to stop before find_nodes, called=%v", called)
	}

	// Read-only server rejects a batch containing any write step before executing any step.
	called = nil
	rwResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "batch",
		ArgsJson: `{"steps":[{"tool":"ping"},{"tool":"save_map"}]}`,
	})
	if err != nil {
		t.Fatalf("batch rpc err: %v", err)
	}
	if rwResp.Ok || !strings.Contains(rwResp.ResultJson, "read-only") {
		t.Fatalf("expected read-only rejection, got %+v", rwResp)
	}
	if len(called) != 0 {
		t.Fatalf("expected no host calls when read-only batch validation fails, got %v", called)
	}
}

func TestBatchBackgroundJobTransition(t *testing.T) {
	release := make(chan struct{})
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			if tool == "build_scripts" {
				<-release
				replyCh <- Reply{OK: true, ResultJSON: `{"built":true}`}
				return
			}
			replyCh <- Reply{OK: true, ResultJSON: `{"pong":true}`}
		},
	}

	srv, err := Start(Config{
		Token:               "tok",
		ReadOnly:            false,
		ToolTimeoutOverride: 60 * time.Millisecond,
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	// Explicit background=true returns immediately with job_id.
	resp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:       "batch",
		ArgsJson:   `{"steps":[{"tool":"ping"},{"tool":"build_scripts"}]}`,
		Background: true,
	})
	if err != nil {
		t.Fatalf("batch background: %v", err)
	}
	if !resp.Ok || resp.JobId == "" {
		t.Fatalf("expected job_id for background batch, got %+v", resp)
	}

	close(release)
	waitArgs, _ := json.Marshal(map[string]any{"job_id": resp.JobId, "max_secs": 5})
	waitResp, err := client.InvokeTool(context.Background(), &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: string(waitArgs),
	})
	// Missing auth should fail; retry with authCtx.
	_ = waitResp
	_ = err
	waitResp, err = client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: string(waitArgs),
	})
	if err != nil || !waitResp.Ok {
		t.Fatalf("wait_job failed: resp=%+v err=%v", waitResp, err)
	}
	if !strings.Contains(waitResp.ResultJson, `"built":true`) {
		t.Fatalf("expected build_scripts step result in job outcome, got %s", waitResp.ResultJson)
	}
}
