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
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
)

func TestBackgroundJobLifecycleAndImages(t *testing.T) {
	pngBytes := []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a}
	release := make(chan struct{})
	started := make(chan struct{}, 1)

	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			if tool == "test_gameplay" {
				started <- struct{}{}
				go func() {
					<-release
					replyCh <- Reply{
						OK:         true,
						ResultJSON: `{"passed":true,"frames":60}`,
						Images:     []ImagePng{{Data: pngBytes, Label: "frame_60"}},
					}
				}()
				return
			}
			replyCh <- Reply{OK: true, ResultJSON: `{"ok":true}`}
		},
	}

	srv, err := Start(Config{Token: "tok"}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	// Start in background; returns immediately with a job_id.
	startResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:       "test_gameplay",
		ArgsJson:   `{"frames":60}`,
		Background: true,
	})
	if err != nil {
		t.Fatalf("InvokeTool background: %v", err)
	}
	if !startResp.GetOk() || startResp.GetJobId() == "" {
		t.Fatalf("expected ok + job_id, got %+v", startResp)
	}
	jobID := startResp.GetJobId()

	<-started

	// list_jobs shows the running job.
	listResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "list_jobs"})
	if err != nil || !listResp.GetOk() {
		t.Fatalf("list_jobs: resp=%+v err=%v", listResp, err)
	}
	var listBody struct {
		Jobs []struct {
			JobID  string `json:"job_id"`
			Tool   string `json:"tool"`
			Status string `json:"status"`
		} `json:"jobs"`
	}
	if err := json.Unmarshal([]byte(listResp.GetResultJson()), &listBody); err != nil {
		t.Fatal(err)
	}
	if len(listBody.Jobs) != 1 || listBody.Jobs[0].JobID != jobID || listBody.Jobs[0].Status != "running" {
		t.Fatalf("unexpected list_jobs payload: %+v", listBody)
	}

	// wait_job with a short max_secs returns running without blocking long.
	waitShort, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: `{"job_id":"` + jobID + `","max_secs":0.03}`,
	})
	if err != nil || !waitShort.GetOk() || !strings.Contains(waitShort.GetResultJson(), `"status":"running"`) {
		t.Fatalf("expected running after short wait, got resp=%+v err=%v", waitShort, err)
	}

	// Release the job while wait_job is waiting.
	go func() {
		time.Sleep(25 * time.Millisecond)
		close(release)
	}()

	waitDone, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: `{"job_id":"` + jobID + `","max_secs":5}`,
	})
	if err != nil || !waitDone.GetOk() {
		t.Fatalf("wait_job done: resp=%+v err=%v", waitDone, err)
	}
	var detail struct {
		JobID  string `json:"job_id"`
		Tool   string `json:"tool"`
		Status string `json:"status"`
		OK     bool   `json:"ok"`
		Result struct {
			Passed bool `json:"passed"`
			Frames int  `json:"frames"`
		} `json:"result"`
		ImageCount int `json:"image_count"`
	}
	if err := json.Unmarshal([]byte(waitDone.GetResultJson()), &detail); err != nil {
		t.Fatal(err)
	}
	if detail.Status != "done" || !detail.OK || !detail.Result.Passed || detail.Result.Frames != 60 || detail.ImageCount != 1 {
		t.Fatalf("unexpected wait_job detail: %+v (raw=%s)", detail, waitDone.GetResultJson())
	}
	if len(waitDone.GetImages()) != 1 || !bytes.Equal(waitDone.GetImages()[0].GetData(), pngBytes) {
		t.Fatalf("expected PNG image attached to wait_job response, got %+v", waitDone.GetImages())
	}

	// get_job returns the same finished result and images.
	getResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "get_job",
		ArgsJson: `{"job_id":"` + jobID + `"}`,
	})
	if err != nil || !getResp.GetOk() || len(getResp.GetImages()) != 1 {
		t.Fatalf("get_job after completion: resp=%+v err=%v", getResp, err)
	}
}

func TestBackgroundJobSurvivesCallerDisconnectAndReadOnlyGate(t *testing.T) {
	release := make(chan struct{})
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			go func() {
				<-release
				replyCh <- Reply{OK: true, ResultJSON: `{"ok":true,"message":"built"}`}
			}()
		},
	}

	srv, err := Start(Config{Token: "tok", ReadOnly: true}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())

	// Read-only mode must still block background exec/write tools before creating a job.
	roResp, err := client.InvokeTool(authCtx("tok"), &rpcv1.InvokeToolRequest{
		Tool:       "build_scripts",
		Background: true,
	})
	if err != nil || roResp.GetOk() || roResp.GetJobId() != "" {
		t.Fatalf("expected read-only rejection without job_id, got resp=%+v err=%v", roResp, err)
	}

	srv.UpdateMetadata("Demo", "/tmp/demo", false)

	// Start with a short-lived caller context and cancel it immediately after start.
	startCtx, cancel := context.WithCancel(authCtx("tok"))
	startResp, err := client.InvokeTool(startCtx, &rpcv1.InvokeToolRequest{
		Tool:       "build_scripts",
		Background: true,
	})
	cancel()
	if err != nil || !startResp.GetOk() {
		t.Fatalf("start background build_scripts: resp=%+v err=%v", startResp, err)
	}
	jobID := startResp.GetJobId()

	// Complete the host call after the starter's context is already canceled.
	close(release)

	waitResp, err := client.InvokeTool(authCtx("tok"), &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: `{"job_id":"` + jobID + `","max_secs":5}`,
	})
	if err != nil || !waitResp.GetOk() {
		t.Fatalf("wait_job after caller cancel: resp=%+v err=%v", waitResp, err)
	}
	if !strings.Contains(waitResp.GetResultJson(), `"status":"done"`) || !strings.Contains(waitResp.GetResultJson(), `"built"`) {
		t.Fatalf("unexpected wait_job result: %s", waitResp.GetResultJson())
	}
}

func TestBackgroundJobExpiryAndErrorHandling(t *testing.T) {
	var mu sync.Mutex
	curTime := time.Date(2026, 12, 14, 12, 0, 0, 0, time.UTC)

	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			if tool == "build_scripts" {
				replyCh <- Reply{OK: false, ResultJSON: `{"error":"compile failed"}`}
				return
			}
			replyCh <- Reply{OK: true, ResultJSON: `{"ok":true}`}
		},
	}

	srv, err := Start(Config{
		Token:  "tok",
		JobTTL: 10 * time.Minute,
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	srv.jobs.now = func() time.Time {
		mu.Lock()
		defer mu.Unlock()
		return curTime
	}

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	startResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:       "build_scripts",
		Background: true,
	})
	if err != nil || !startResp.GetOk() {
		t.Fatalf("start build_scripts: resp=%+v err=%v", startResp, err)
	}
	jobID := startResp.GetJobId()

	waitResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: `{"job_id":"` + jobID + `","max_secs":5}`,
	})
	if err != nil || !waitResp.GetOk() {
		t.Fatalf("wait_job failed job: resp=%+v err=%v", waitResp, err)
	}
	if !strings.Contains(waitResp.GetResultJson(), `"status":"error"`) || !strings.Contains(waitResp.GetResultJson(), `"compile failed"`) {
		t.Fatalf("expected error status and tool result, got %s", waitResp.GetResultJson())
	}

	// Advance clock past 10-minute TTL -> lazy sweep expires the job.
	mu.Lock()
	curTime = curTime.Add(11 * time.Minute)
	mu.Unlock()

	getResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "get_job",
		ArgsJson: `{"job_id":"` + jobID + `"}`,
	})
	if err != nil {
		t.Fatalf("get_job expired rpc err: %v", err)
	}
	if getResp.GetOk() || !strings.Contains(getResp.GetResultJson(), "unknown or expired") {
		t.Fatalf("expected expired job error, got %+v", getResp)
	}

	// Invalid max_secs rejected cleanly.
	badWait, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: `{"job_id":"nope","max_secs":601}`,
	})
	if err != nil || badWait.GetOk() {
		t.Fatalf("expected bad max_secs error, got resp=%+v err=%v", badWait, err)
	}

	// Caller cancellation during wait_job propagates Canceled.
	hangHost := &mockHost{handler: func(tool, args string, replyCh chan<- Reply) {}}
	srv2, err := Start(Config{Token: "tok", ToolTimeoutOverride: 5 * time.Second}, hangHost)
	if err != nil {
		t.Fatal(err)
	}
	defer srv2.Stop()
	c2 := dialTestServer(t, srv2.Endpoint())
	s2, err := c2.InvokeTool(authCtx("tok"), &rpcv1.InvokeToolRequest{Tool: "build_scripts", Background: true})
	if err != nil {
		t.Fatal(err)
	}
	wctx, cancel := context.WithCancel(authCtx("tok"))
	go func() {
		time.Sleep(25 * time.Millisecond)
		cancel()
	}()
	_, err = c2.InvokeTool(wctx, &rpcv1.InvokeToolRequest{
		Tool:     "wait_job",
		ArgsJson: `{"job_id":"` + s2.GetJobId() + `","max_secs":10}`,
	})
	if status.Code(err) != codes.Canceled {
		t.Fatalf("expected Canceled on wait_job cancel, got %v", err)
	}
}
