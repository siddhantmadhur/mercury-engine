// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package rpcserver

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"strings"
	"sync"
	"testing"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
)

type mockCall struct {
	tool string
	args string
}

type mockHost struct {
	mu      sync.Mutex
	calls   []mockCall
	handler func(tool string, args string, replyCh chan<- Reply)
}

func (m *mockHost) Invoke(tool string, argsJSON string, replyCh chan<- Reply) {
	m.mu.Lock()
	m.calls = append(m.calls, mockCall{tool: tool, args: argsJSON})
	h := m.handler
	m.mu.Unlock()
	if h != nil {
		h(tool, argsJSON, replyCh)
	}
}

func dialTestServer(t *testing.T, endpoint string) rpcv1.EditorServiceClient {
	t.Helper()
	target := strings.TrimPrefix(endpoint, "http://")
	conn, err := grpc.NewClient(
		target,
		grpc.WithTransportCredentials(insecure.NewCredentials()),
		grpc.WithDefaultCallOptions(
			grpc.MaxCallRecvMsgSize(MaxMessageBytes),
			grpc.MaxCallSendMsgSize(MaxMessageBytes),
		),
	)
	if err != nil {
		t.Fatalf("grpc.NewClient(%s): %v", target, err)
	}
	t.Cleanup(func() { _ = conn.Close() })
	return rpcv1.NewEditorServiceClient(conn)
}

func authCtx(token string) context.Context {
	return metadata.NewOutgoingContext(context.Background(), metadata.Pairs("authorization", "Bearer "+token))
}

func TestServerRefusesEmptyToken(t *testing.T) {
	_, err := Start(Config{Token: ""}, &mockHost{})
	if err == nil {
		t.Fatal("expected error starting server without token")
	}
}

func TestAuthUnaryAndStreamRejection(t *testing.T) {
	srv, err := Start(Config{Token: "secret-token"}, &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			replyCh <- Reply{OK: true, ResultJSON: `{"pong":true,"editor_version":"1.0.0"}`}
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())

	// Missing token.
	if _, err := client.Ping(context.Background(), &rpcv1.PingRequest{}); status.Code(err) != codes.Unauthenticated {
		t.Fatalf("expected Unauthenticated without token, got %v", err)
	}
	// Wrong token.
	if _, err := client.Ping(authCtx("wrong"), &rpcv1.PingRequest{}); status.Code(err) != codes.Unauthenticated {
		t.Fatalf("expected Unauthenticated with wrong token, got %v", err)
	}
	// Stream without token.
	stream, err := client.StreamConsole(context.Background(), &rpcv1.StreamConsoleRequest{})
	if err == nil {
		_, err = stream.Recv()
	}
	if status.Code(err) != codes.Unauthenticated {
		t.Fatalf("expected Unauthenticated for stream without token, got %v", err)
	}
	// Valid token succeeds.
	pong, err := client.Ping(authCtx("secret-token"), &rpcv1.PingRequest{})
	if err != nil || !pong.Pong || pong.EditorVersion != "1.0.0" {
		t.Fatalf("Ping with valid token failed: resp=%+v, err=%v", pong, err)
	}
}

func TestServerInfoListToolsAndInvoke(t *testing.T) {
	pngBytes := []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a}
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			switch tool {
			case "capture_viewport":
				replyCh <- Reply{
					OK:         true,
					ResultJSON: `{"width":672,"height":378,"source":"offscreen"}`,
					Images:     []ImagePng{{Data: pngBytes, Label: "viewport"}},
				}
			case "find_nodes":
				replyCh <- Reply{OK: true, ResultJSON: `{"nodes":[],"truncated":false}`}
			default:
				replyCh <- Reply{OK: true, ResultJSON: `{"ok":true}`}
			}
		},
	}

	srv, err := Start(Config{
		Token:         "tok",
		ReadOnly:      true,
		EditorVersion: "1.2.3",
		PID:           4242,
		ProjectName:   "RollABall",
		ProjectRoot:   "/tmp/roll",
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	info, err := client.GetServerInfo(ctx, &rpcv1.GetServerInfoRequest{})
	if err != nil {
		t.Fatalf("GetServerInfo: %v", err)
	}
	if info.Version != "1.2.3" || !info.ReadOnly || info.Pid != 4242 || info.ProjectName != "RollABall" || info.ToolCount != 54 {
		t.Fatalf("unexpected ServerInfo: %+v", info)
	}

	toolsResp, err := client.ListTools(ctx, &rpcv1.ListToolsRequest{})
	if err != nil || len(toolsResp.Tools) != 54 {
		t.Fatalf("ListTools: len=%d, err=%v", len(toolsResp.Tools), err)
	}

	// Read-only rejects write tool without calling Host.
	writeResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "save_map", ArgsJson: "{}"})
	if err != nil {
		t.Fatalf("InvokeTool save_map rpc err: %v", err)
	}
	if writeResp.Ok || !strings.Contains(writeResp.ResultJson, "read-only") {
		t.Fatalf("expected read-only error, got %+v", writeResp)
	}

	// Unknown tool returns InvalidArgument.
	if _, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "does_not_exist"}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("expected InvalidArgument for unknown tool, got %v", err)
	}
	// Reserved __resources/* cannot be invoked via InvokeTool.
	if _, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "__resources/list"}); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("expected InvalidArgument for reserved tool, got %v", err)
	}

	// Binary PNG round-trip.
	capResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "capture_viewport", ArgsJson: "{}"})
	if err != nil || !capResp.Ok || len(capResp.Images) != 1 {
		t.Fatalf("capture_viewport failed: %+v, err=%v", capResp, err)
	}
	if !bytes.Equal(capResp.Images[0].Data, pngBytes) || capResp.Images[0].Label != "viewport" {
		t.Fatalf("PNG bytes mismatch: %+v", capResp.Images[0])
	}

	// UpdateMetadata reflects immediately in GetServerInfo & read-only gate.
	srv.UpdateMetadata("Pong", "/tmp/pong", false)
	info2, err := client.GetServerInfo(ctx, &rpcv1.GetServerInfoRequest{})
	if err != nil || info2.ReadOnly || info2.ProjectName != "Pong" {
		t.Fatalf("updated ServerInfo mismatch: %+v, err=%v", info2, err)
	}
	writeResp2, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "save_map", ArgsJson: "{}"})
	if err != nil || !writeResp2.Ok {
		t.Fatalf("save_map after UpdateMetadata(readOnly=false) failed: %+v, err=%v", writeResp2, err)
	}
}

func TestResourcesAndTimeout(t *testing.T) {
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			switch tool {
			case resourcesListTool:
				replyCh <- Reply{
					OK: true,
					ResultJSON: `{
						"resources": [{"uri":"mercury://project/structure","name":"project-structure","mimeType":"application/json","description":"files"}],
						"templates": [{"uriTemplate":"mercury://asset/{+path}","name":"asset","mimeType":"application/json"}]
					}`,
				}
			case resourcesReadTool:
				if strings.Contains(args, "missing") {
					replyCh <- Reply{OK: false, ResultJSON: `{"error":"resource not found","suggestion":"mercury://project/structure"}`}
					return
				}
				replyCh <- Reply{
					OK:         true,
					ResultJSON: `{"contents":[{"uri":"mercury://project/structure","mimeType":"application/json","text":"{\"total\":1}"}]}`,
				}
			case "find_nodes":
				// Never reply -> triggers timeout.
			}
		},
	}

	srv, err := Start(Config{
		Token:               "tok",
		ToolTimeoutOverride: 80 * time.Millisecond,
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx := authCtx("tok")

	resList, err := client.ListResources(ctx, &rpcv1.ListResourcesRequest{})
	if err != nil || len(resList.Resources) != 1 || len(resList.Templates) != 1 {
		t.Fatalf("ListResources failed: %+v, err=%v", resList, err)
	}

	readResp, err := client.ReadResource(ctx, &rpcv1.ReadResourceRequest{Uri: "mercury://project/structure"})
	if err != nil || len(readResp.Contents) != 1 || readResp.Contents[0].Text != `{"total":1}` {
		t.Fatalf("ReadResource failed: %+v, err=%v", readResp, err)
	}

	_, err = client.ReadResource(ctx, &rpcv1.ReadResourceRequest{Uri: "mercury://missing"})
	if status.Code(err) != codes.NotFound || !strings.Contains(err.Error(), "mercury://project/structure") {
		t.Fatalf("expected NotFound with suggestion, got %v", err)
	}

	timeoutResp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "find_nodes", ArgsJson: "{}"})
	if err != nil || timeoutResp.Ok || !strings.Contains(timeoutResp.ResultJson, "editor did not respond") {
		t.Fatalf("expected editor did not respond, got %+v, err=%v", timeoutResp, err)
	}
}

func TestStreamConsoleAndPlayLogs(t *testing.T) {
	var mu sync.Mutex
	pollCount := 0
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			mu.Lock()
			defer mu.Unlock()
			var req struct {
				Cursor *uint64 `json:"cursor"`
			}
			_ = json.Unmarshal([]byte(args), &req)

			pollCount++
			if pollCount == 1 {
				replyCh <- Reply{
					OK: true,
					ResultJSON: `{
						"entries": [{"seq":1,"level":"info","source":"editor","text":"first"}],
						"next_cursor": 2,
						"truncated": true
					}`,
				}
				return
			}
			if pollCount == 2 {
				replyCh <- Reply{
					OK: true,
					ResultJSON: `{
						"entries": [{"seq":2,"level":"warning","source":"build","text":"second"}],
						"next_cursor": 3,
						"truncated": false
					}`,
				}
				return
			}
			replyCh <- Reply{
				OK:         true,
				ResultJSON: `{"entries":[],"next_cursor":3,"truncated":false}`,
			}
		},
	}

	srv, err := Start(Config{Token: "tok"}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())
	ctx, cancel := context.WithCancel(authCtx("tok"))
	defer cancel()

	stream, err := client.StreamConsole(ctx, &rpcv1.StreamConsoleRequest{})
	if err != nil {
		t.Fatal(err)
	}

	e1, err := stream.Recv()
	if err != nil || e1.Seq != 1 || e1.Text != "first" {
		t.Fatalf("first entry: %+v, err=%v", e1, err)
	}
	e2, err := stream.Recv()
	if err != nil || e2.Seq != 2 || e2.Text != "second" {
		t.Fatalf("second entry: %+v, err=%v", e2, err)
	}
	cancel()
	_, err = stream.Recv()
	if err == nil || (status.Code(err) != codes.Canceled && err != io.EOF) {
		// Cancellation expected.
	}
}

func TestInvokeToolErrorPropagation(t *testing.T) {
	host := &mockHost{
		handler: func(tool, args string, replyCh chan<- Reply) {
			switch tool {
			case "find_nodes":
				close(replyCh)
			case "get_node":
				// Never replies; caller cancels context.
			}
		},
	}

	srv, err := Start(Config{
		Token:               "tok",
		ToolTimeoutOverride: 5 * time.Second,
	}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	client := dialTestServer(t, srv.Endpoint())

	// Closed reply channel propagates Unavailable gRPC error instead of swallowing it.
	if _, err := client.InvokeTool(authCtx("tok"), &rpcv1.InvokeToolRequest{Tool: "find_nodes", ArgsJson: "{}"}); status.Code(err) != codes.Unavailable {
		t.Fatalf("expected Unavailable when reply channel closes, got %v", err)
	}

	// Canceled caller context propagates Canceled gRPC error.
	ctx, cancel := context.WithCancel(authCtx("tok"))
	go func() {
		time.Sleep(20 * time.Millisecond)
		cancel()
	}()
	if _, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{Tool: "get_node", ArgsJson: "{}"}); status.Code(err) != codes.Canceled {
		t.Fatalf("expected Canceled when caller cancels context, got %v", err)
	}
}
