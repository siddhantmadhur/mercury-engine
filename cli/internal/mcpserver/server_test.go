// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package mcpserver

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"git.smadhur.dev/mercury/cli/internal/catalogue"
	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/feedback"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"github.com/getsentry/sentry-go"
	"github.com/modelcontextprotocol/go-sdk/mcp"
	"google.golang.org/grpc/metadata"
)

type fakeRPCHost struct {
	mu         sync.Mutex
	lastClient string
	lastTool   string
	lastArgs   string
	handler    func(ctx context.Context, tool, args string, replyCh chan<- rpcserver.Reply)
}

func (f *fakeRPCHost) Invoke(tool, args string, replyCh chan<- rpcserver.Reply) {
	f.InvokeContext(context.Background(), tool, args, replyCh)
}

func (f *fakeRPCHost) InvokeContext(ctx context.Context, tool, args string, replyCh chan<- rpcserver.Reply) {
	f.mu.Lock()
	f.lastClient = rpcserver.ClientFromContext(ctx)
	f.lastTool = tool
	f.lastArgs = args
	h := f.handler
	f.mu.Unlock()
	if h != nil {
		h(ctx, tool, args, replyCh)
	}
}

func writeInstance(t *testing.T, dir string, srv *rpcserver.Server, token string) {
	t.Helper()
	instBytes, _ := json.Marshal(discovery.Instance{
		PID:      os.Getpid(),
		Endpoint: srv.Endpoint(),
		Token:    token,
	})
	if err := os.WriteFile(filepath.Join(dir, "editor.json"), instBytes, 0o600); err != nil {
		t.Fatal(err)
	}
}

func connectInMemory(t *testing.T, adapter *Adapter, clientName string, opts *mcp.ClientOptions) *mcp.ClientSession {
	t.Helper()
	ctx := context.Background()
	ct, st := mcp.NewInMemoryTransports()
	if _, err := adapter.MCPServer().Connect(ctx, st, nil); err != nil {
		t.Fatalf("server connect: %v", err)
	}
	client := mcp.NewClient(&mcp.Implementation{Name: clientName, Version: "1.0.0"}, opts)
	cs, err := client.Connect(ctx, ct, nil)
	if err != nil {
		t.Fatalf("client connect: %v", err)
	}
	t.Cleanup(func() { _ = cs.Close() })
	return cs
}

func TestFullModeCatalogueAnnotationsImagesResourcesPromptsAndReconnect(t *testing.T) {
	pngBytes := []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 4, 5, 6}
	host1 := &fakeRPCHost{
		handler: func(_ context.Context, tool, args string, replyCh chan<- rpcserver.Reply) {
			switch tool {
			case "capture_viewport":
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"width":640,"height":360,"source":"offscreen"}`,
					Images:     []rpcserver.ImagePng{{Data: pngBytes, Label: "viewport"}},
				}
			case "get_agent_guides":
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"files":[{"name":"AGENTS.md","content":"# Live Guide"}]}`,
				}
			case "__resources/list":
				replyCh <- rpcserver.Reply{
					OK: true,
					ResultJSON: `{
						"resources":[{"uri":"mercury://project/structure","name":"structure","mimeType":"application/json","description":"files"}],
						"templates":[{"uriTemplate":"mercury://asset/{+path}","name":"asset","mimeType":"application/json","description":"asset"}]
					}`,
				}
			case "__resources/read":
				replyCh <- rpcserver.Reply{
					OK:         true,
					ResultJSON: `{"contents":[{"uri":"mercury://project/structure","mimeType":"application/json","text":"{\"ok\":1}"}]}`,
				}
			case "ping":
				replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"pong":true,"instance":1}`}
			default:
				replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"ok":true}`}
			}
		},
	}

	srv1, err := rpcserver.Start(rpcserver.Config{Token: "tok1", PID: uint32(os.Getpid())}, host1)
	if err != nil {
		t.Fatal(err)
	}
	defer srv1.Stop()

	instDir := t.TempDir()
	writeInstance(t, instDir, srv1, "tok1")

	adapter, err := New(Config{
		ToolsMode:    ToolsModeFull,
		InstancesDir: instDir,
		ConfigDir:    t.TempDir(),
		Version:      "1.2.3",
	})
	if err != nil {
		t.Fatal(err)
	}

	cs := connectInMemory(t, adapter, "claude-desktop-test", nil)
	ctx := context.Background()

	// 1. Verify full catalogue tool list & annotations.
	listRes, err := cs.ListTools(ctx, nil)
	if err != nil {
		t.Fatalf("ListTools: %v", err)
	}
	wantAll := catalogue.All()
	if len(listRes.Tools) != len(wantAll) {
		t.Fatalf("ListTools returned %d tools, want %d", len(listRes.Tools), len(wantAll))
	}
	byName := make(map[string]*mcp.Tool, len(listRes.Tools))
	for _, tl := range listRes.Tools {
		byName[tl.Name] = tl
	}
	for _, spec := range wantAll {
		tl, ok := byName[spec.Name]
		if !ok {
			t.Fatalf("missing MCP tool %q", spec.Name)
		}
		if tl.Annotations == nil {
			t.Fatalf("tool %q missing annotations", spec.Name)
		}
		if tl.Annotations.ReadOnlyHint != spec.IsReadOnly() {
			t.Fatalf("tool %q ReadOnlyHint=%v, want %v", spec.Name, tl.Annotations.ReadOnlyHint, spec.IsReadOnly())
		}
		wantDestructive := !spec.IsReadOnly()
		if tl.Annotations.DestructiveHint == nil || *tl.Annotations.DestructiveHint != wantDestructive {
			t.Fatalf("tool %q DestructiveHint=%v, want %v", spec.Name, tl.Annotations.DestructiveHint, wantDestructive)
		}
	}

	// 2. Call capture_viewport: check clientInfo.name propagation and inline PNG.
	capRes, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "capture_viewport",
		Arguments: map[string]any{},
	})
	if err != nil || capRes.IsError {
		t.Fatalf("capture_viewport failed: res=%+v err=%v", capRes, err)
	}
	if len(capRes.Content) != 2 {
		t.Fatalf("expected text + image content, got %d items", len(capRes.Content))
	}
	imgContent, ok := capRes.Content[1].(*mcp.ImageContent)
	if !ok || imgContent.MIMEType != "image/png" || !bytes.Equal(imgContent.Data, pngBytes) {
		t.Fatalf("unexpected image content: %#v", capRes.Content[1])
	}
	host1.mu.Lock()
	gotClient := host1.lastClient
	host1.mu.Unlock()
	if gotClient != "claude-desktop-test" {
		t.Fatalf("expected x-mercury-client=claude-desktop-test, got %q", gotClient)
	}

	// 3. Resources list, templates, and read.
	resList, err := cs.ListResources(ctx, nil)
	if err != nil || len(resList.Resources) != 1 || resList.Resources[0].URI != "mercury://project/structure" {
		t.Fatalf("ListResources: %+v err=%v", resList, err)
	}
	tplList, err := cs.ListResourceTemplates(ctx, nil)
	if err != nil || len(tplList.ResourceTemplates) != 1 || tplList.ResourceTemplates[0].URITemplate != "mercury://asset/{+path}" {
		t.Fatalf("ListResourceTemplates: %+v err=%v", tplList, err)
	}
	readRes, err := cs.ReadResource(ctx, &mcp.ReadResourceParams{URI: "mercury://project/structure"})
	if err != nil || len(readRes.Contents) != 1 || readRes.Contents[0].Text != `{"ok":1}` {
		t.Fatalf("ReadResource: %+v err=%v", readRes, err)
	}

	// 4. Prompts from get_agent_guides.
	promptRes, err := cs.GetPrompt(ctx, &mcp.GetPromptParams{Name: "mercury_agent_guide"})
	if err != nil || len(promptRes.Messages) != 1 {
		t.Fatalf("GetPrompt: %+v err=%v", promptRes, err)
	}
	if txt, ok := promptRes.Messages[0].Content.(*mcp.TextContent); !ok || txt.Text != "# Live Guide" {
		t.Fatalf("unexpected prompt content: %#v", promptRes.Messages[0].Content)
	}

	// 5. Simulate editor restart on a new port & token -> lazy reconnect picks it up.
	srv1.Stop()
	host2 := &fakeRPCHost{
		handler: func(_ context.Context, tool, _ string, replyCh chan<- rpcserver.Reply) {
			replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"pong":true,"instance":2}`}
		},
	}
	srv2, err := rpcserver.Start(rpcserver.Config{Token: "tok2", PID: uint32(os.Getpid())}, host2)
	if err != nil {
		t.Fatal(err)
	}
	defer srv2.Stop()
	writeInstance(t, instDir, srv2, "tok2")

	pingRes, err := cs.CallTool(ctx, &mcp.CallToolParams{Name: "ping", Arguments: map[string]any{}})
	if err != nil || pingRes.IsError {
		t.Fatalf("ping after restart failed: res=%+v err=%v", pingRes, err)
	}
	txt := pingRes.Content[0].(*mcp.TextContent).Text
	if !strings.Contains(txt, `"instance":2`) {
		t.Fatalf("expected ping routed to restarted server 2, got %s", txt)
	}
}

func TestSearchModeAndGroupFilters(t *testing.T) {
	host := &fakeRPCHost{
		handler: func(_ context.Context, tool, args string, replyCh chan<- rpcserver.Reply) {
			replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"called":"` + tool + `"}`}
		},
	}
	srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()
	instDir := t.TempDir()
	writeInstance(t, instDir, srv, "tok")

	adapter, err := New(Config{
		ToolsMode:    ToolsModeSearch,
		ToolGroups:   []string{"scene", "docs"},
		InstancesDir: instDir,
		ConfigDir:    t.TempDir(),
	})
	if err != nil {
		t.Fatal(err)
	}
	cs := connectInMemory(t, adapter, "search-client", nil)
	ctx := context.Background()

	listRes, err := cs.ListTools(ctx, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(listRes.Tools) != 3 {
		t.Fatalf("expected 3 meta-tools in search mode, got %d", len(listRes.Tools))
	}

	// list_tool_groups only shows scene and docs.
	grpRes, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "list_tool_groups",
		Arguments: map[string]any{},
	})
	if err != nil || grpRes.IsError {
		t.Fatalf("list_tool_groups failed: %+v err=%v", grpRes, err)
	}
	grpText := grpRes.Content[0].(*mcp.TextContent).Text
	if !strings.Contains(grpText, `"scene"`) || !strings.Contains(grpText, `"docs"`) || strings.Contains(grpText, `"package"`) {
		t.Fatalf("unexpected group list: %s", grpText)
	}

	// describe_tool returns schema for an allowed tool and rejects filtered-out tools.
	descRes, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "describe_tool",
		Arguments: map[string]any{"name": "find_nodes"},
	})
	if err != nil || descRes.IsError || !strings.Contains(descRes.Content[0].(*mcp.TextContent).Text, `"input_schema"`) {
		t.Fatalf("describe_tool(find_nodes) failed: %+v err=%v", descRes, err)
	}
	deniedDesc, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "describe_tool",
		Arguments: map[string]any{"name": "package_project"},
	})
	if err != nil || !deniedDesc.IsError {
		t.Fatalf("expected filtered-out tool describe_tool to return error, got %+v", deniedDesc)
	}

	// call_tool invokes an allowed tool.
	callRes, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "call_tool",
		Arguments: map[string]any{"name": "find_nodes", "arguments": map[string]any{"name": "Hero"}},
	})
	if err != nil || callRes.IsError || !strings.Contains(callRes.Content[0].(*mcp.TextContent).Text, `"called":"find_nodes"`) {
		t.Fatalf("call_tool failed: %+v err=%v", callRes, err)
	}
}

func TestLongToolProgressAndJobHandoff(t *testing.T) {
	release := make(chan struct{})
	host := &fakeRPCHost{
		handler: func(_ context.Context, tool, _ string, replyCh chan<- rpcserver.Reply) {
			if tool == "build_scripts" {
				<-release
				replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"built":true}`}
				return
			}
			replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"ok":true}`}
		},
	}
	srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()
	instDir := t.TempDir()
	writeInstance(t, instDir, srv, "tok")

	adapter, err := New(Config{
		ToolsMode:        ToolsModeFull,
		MaxCallSecs:      1,
		ProgressInterval: 150 * time.Millisecond,
		InstancesDir:     instDir,
	})
	if err != nil {
		t.Fatal(err)
	}

	var progMu sync.Mutex
	var progressMsgs []string
	cs := connectInMemory(t, adapter, "progress-client", &mcp.ClientOptions{
		ProgressNotificationHandler: func(_ context.Context, req *mcp.ProgressNotificationClientRequest) {
			progMu.Lock()
			progressMsgs = append(progressMsgs, req.Params.Message)
			progMu.Unlock()
		},
	})
	ctx := context.Background()

	params := &mcp.CallToolParams{
		Name:      "build_scripts",
		Arguments: map[string]any{},
	}
	params.SetProgressToken("tok-prog-1")

	res, err := cs.CallTool(ctx, params)
	if err != nil || res.IsError {
		t.Fatalf("build_scripts handoff failed: res=%+v err=%v", res, err)
	}
	txt := res.Content[0].(*mcp.TextContent).Text
	var handoff struct {
		JobID  string `json:"job_id"`
		Status string `json:"status"`
	}
	if err := json.Unmarshal([]byte(txt), &handoff); err != nil || handoff.JobID == "" || handoff.Status != "running" {
		t.Fatalf("expected running job_id handoff, got %s", txt)
	}

	progMu.Lock()
	progCount := len(progressMsgs)
	progMu.Unlock()
	if progCount == 0 {
		t.Fatal("expected at least one MCP progress notification while waiting")
	}

	// Unblock build_scripts and collect via wait_job.
	close(release)
	waitRes, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "wait_job",
		Arguments: map[string]any{"job_id": handoff.JobID, "max_secs": 5},
	})
	if err != nil || waitRes.IsError {
		t.Fatalf("wait_job failed: res=%+v err=%v", waitRes, err)
	}
	waitTxt := waitRes.Content[0].(*mcp.TextContent).Text
	if !strings.Contains(waitTxt, `"built":true`) {
		t.Fatalf("expected build_scripts result in wait_job, got %s", waitTxt)
	}
}

func TestConfigureAllClientsMergeDryRunAndForce(t *testing.T) {
	home := t.TempDir()
	work := t.TempDir()

	// 1. Pre-populate claude-code config with an unrelated server and verify merge + refusal without --force.
	claudePath := filepath.Join(home, ".claude.json")
	if err := os.WriteFile(claudePath, []byte(`{"mcpServers":{"other":{"command":"other-bin"}},"theme":"dark"}`), 0o644); err != nil {
		t.Fatal(err)
	}

	dry, err := Configure(ConfigureOptions{
		Client:    ClientClaudeCode,
		HomeDir:   home,
		WorkDir:   work,
		ExtraArgs: []string{"--tools=search"},
		DryRun:    true,
	})
	if err != nil {
		t.Fatalf("claude-code dry-run: %v", err)
	}
	if !strings.Contains(dry.Content, `"other"`) || !strings.Contains(dry.Content, `"--tools=search"`) {
		t.Fatalf("unexpected dry-run content: %s", dry.Content)
	}
	// Disk file must be untouched by dry-run.
	before, _ := os.ReadFile(claudePath)
	if strings.Contains(string(before), "mercury") {
		t.Fatal("dry-run modified config file")
	}

	if _, err := Configure(ConfigureOptions{Client: ClientClaudeCode, HomeDir: home, WorkDir: work}); err != nil {
		t.Fatalf("claude-code write: %v", err)
	}
	// Second run without --force must fail.
	if _, err := Configure(ConfigureOptions{Client: ClientClaudeCode, HomeDir: home, WorkDir: work}); err == nil {
		t.Fatal("expected error overwriting existing mercury entry without --force")
	}
	// With --force it updates cleanly.
	if _, err := Configure(ConfigureOptions{Client: ClientClaudeCode, HomeDir: home, WorkDir: work, ExtraArgs: []string{"--tools=search"}, Force: true}); err != nil {
		t.Fatalf("claude-code force write: %v", err)
	}
	after, _ := os.ReadFile(claudePath)
	if !strings.Contains(string(after), `"other"`) || !strings.Contains(string(after), `"theme": "dark"`) || !strings.Contains(string(after), `"--tools=search"`) {
		t.Fatalf("unexpected merged claude.json: %s", string(after))
	}

	// 2. Codex TOML merge preserves existing comments/sections and respects --force.
	codexDir := filepath.Join(home, ".codex")
	_ = os.MkdirAll(codexDir, 0o755)
	codexPath := filepath.Join(codexDir, "config.toml")
	if err := os.WriteFile(codexPath, []byte("# user comment\nmodel = \"o3\"\n\n[mcp_servers.other]\ncommand = \"other\"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := Configure(ConfigureOptions{Client: ClientCodex, HomeDir: home, WorkDir: work}); err != nil {
		t.Fatalf("codex write: %v", err)
	}
	if _, err := Configure(ConfigureOptions{Client: ClientCodex, HomeDir: home, WorkDir: work}); err == nil {
		t.Fatal("expected codex overwrite refusal without --force")
	}
	if _, err := Configure(ConfigureOptions{Client: ClientCodex, HomeDir: home, WorkDir: work, ExtraArgs: []string{"--tools=search"}, Force: true}); err != nil {
		t.Fatalf("codex force write: %v", err)
	}
	codexBytes, _ := os.ReadFile(codexPath)
	codexStr := string(codexBytes)
	if !strings.Contains(codexStr, "# user comment") || !strings.Contains(codexStr, "[mcp_servers.other]") || !strings.Contains(codexStr, `args = ["mcp", "--tools=search"]`) {
		t.Fatalf("unexpected codex config.toml:\n%s", codexStr)
	}

	// 3. Cursor, Claude Desktop, and VS Code all succeed.
	for _, client := range []ConfigureClient{ClientCursor, ClientClaudeDesktop, ClientVSCode} {
		res, err := Configure(ConfigureOptions{
			Client:  client,
			HomeDir: home,
			WorkDir: work,
			GOOS:    "darwin",
		})
		if err != nil {
			t.Fatalf("configure %s: %v", client, err)
		}
		if _, err := os.Stat(res.ConfigPath); err != nil {
			t.Fatalf("expected config file at %s: %v", res.ConfigPath, err)
		}
	}
	vscodeBytes, _ := os.ReadFile(filepath.Join(work, ".vscode", "mcp.json"))
	if !strings.Contains(string(vscodeBytes), `"servers"`) || !strings.Contains(string(vscodeBytes), `"type": "stdio"`) {
		t.Fatalf("unexpected vscode mcp.json: %s", string(vscodeBytes))
	}
}

func TestSubmitFeedbackMCPVisibilityNoEditorAndMidSessionRevoke(t *testing.T) {
	feedback.ResetRateLimitState()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_ENABLE_SENTRY", "0")
	t.Setenv("MERCURY_TELEMETRY", "0")

	ctx := context.Background()
	emptyInstances := t.TempDir()

	// 1. When feedback is OFF, submit_feedback is hidden in both full and search modes.
	offCfgDir := t.TempDir()
	for _, mode := range []string{ToolsModeFull, ToolsModeSearch} {
		ad, err := New(Config{
			ToolsMode:    mode,
			InstancesDir: emptyInstances,
			ConfigDir:    offCfgDir,
		})
		if err != nil {
			t.Fatal(err)
		}
		cs := connectInMemory(t, ad, "claude-code", nil)
		tools, err := cs.ListTools(ctx, nil)
		if err != nil {
			t.Fatal(err)
		}
		for _, tl := range tools.Tools {
			if tl.Name == "submit_feedback" {
				t.Fatalf("submit_feedback must be hidden when off (mode=%s)", mode)
			}
		}
	}

	// 2. Opt in -> listed in both full and search modes, works with NO running editor.
	onCfgDir := t.TempDir()
	if err := telemetry.SaveConsent(onCfgDir, telemetry.ConsentState{
		Prompted:      true,
		PolicyVersion: telemetry.CurrentPrivacyPolicyVersion,
		AgentFeedback: true,
	}); err != nil {
		t.Fatal(err)
	}

	var hits atomic.Int32
	var lastBody string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hits.Add(1)
		b, _ := io.ReadAll(r.Body)
		lastBody = string(b)
		w.WriteHeader(http.StatusOK)
	}))
	defer srv.Close()
	u, _ := url.Parse(srv.URL)
	dsn := u.Scheme + "://pub@" + u.Host + "/99"

	// Check search mode lists 4 tools including submit_feedback.
	searchAd, err := New(Config{
		ToolsMode:    ToolsModeSearch,
		InstancesDir: emptyInstances,
		ConfigDir:    onCfgDir,
		FeedbackDSN:  dsn,
	})
	if err != nil {
		t.Fatal(err)
	}
	searchCS := connectInMemory(t, searchAd, "cursor-agent", nil)
	searchTools, err := searchCS.ListTools(ctx, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(searchTools.Tools) != 4 {
		t.Fatalf("expected 4 tools in search mode with feedback on, got %d", len(searchTools.Tools))
	}

	// Check full mode lists catalogue + submit_feedback, succeeds with NO editor running.
	fullAd, err := New(Config{
		ToolsMode:    ToolsModeFull,
		InstancesDir: emptyInstances,
		ConfigDir:    onCfgDir,
		FeedbackDSN:  dsn,
	})
	if err != nil {
		t.Fatal(err)
	}
	fullCS := connectInMemory(t, fullAd, "claude-code", nil)
	fullTools, err := fullCS.ListTools(ctx, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(fullTools.Tools) != len(catalogue.All())+1 {
		t.Fatalf("expected %d tools in full mode with feedback on, got %d", len(catalogue.All())+1, len(fullTools.Tools))
	}

	callRes, err := fullCS.CallTool(ctx, &mcp.CallToolParams{
		Name: "submit_feedback",
		Arguments: map[string]any{
			"category": "missing_capability",
			"summary":  "No tool to list shader uniforms",
			"tool":     "mcp__mercury__inspect_asset",
			"outcome":  "blocked",
		},
	})
	if err != nil || callRes.IsError {
		t.Fatalf("submit_feedback with no editor failed: res=%+v err=%v", callRes, err)
	}
	txt := callRes.Content[0].(*mcp.TextContent).Text
	if !strings.Contains(txt, `"sent":true`) || !strings.Contains(txt, "adds no new capability") || !strings.Contains(txt, "tell the user") {
		t.Fatalf("unexpected submit_feedback reply: %s", txt)
	}
	if hits.Load() != 1 || !strings.Contains(lastBody, `"feedback.client":"claude-code"`) || !strings.Contains(lastBody, `"feedback.source":"mcp"`) {
		t.Fatalf("expected uploaded envelope with claude-code & mcp tags, hits=%d body=%s", hits.Load(), lastBody)
	}

	// 3. Withdraw consent mid-session on disk -> next call on same session is refused without hitting server.
	if err := os.WriteFile(telemetry.ConsentPath(onCfgDir), []byte(fmt.Sprintf(`{"prompted":true,"enabled":false,"policy_version":%d,"agent_feedback":false}`, telemetry.CurrentPrivacyPolicyVersion)), 0o600); err != nil {
		t.Fatal(err)
	}
	revokedRes, err := fullCS.CallTool(ctx, &mcp.CallToolParams{
		Name: "submit_feedback",
		Arguments: map[string]any{
			"category": "bug",
			"summary":  "Should be refused after opt-out",
		},
	})
	if err != nil {
		t.Fatalf("revoked CallTool returned protocol error: %v", err)
	}
	revokedTxt := revokedRes.Content[0].(*mcp.TextContent).Text
	if !revokedRes.IsError || !strings.Contains(revokedTxt, `"agent_feedback_off"`) || hits.Load() != 1 {
		t.Fatalf("expected mid-session opt-out refusal without server hit: res=%+v hits=%d", revokedRes, hits.Load())
	}
}

type testSentryTransport struct {
	mu     sync.Mutex
	events []*sentry.Event
}

func (t *testSentryTransport) Configure(sentry.ClientOptions)        {}
func (t *testSentryTransport) Flush(time.Duration) bool              { return true }
func (t *testSentryTransport) FlushWithContext(context.Context) bool { return true }
func (t *testSentryTransport) Close()                                {}
func (t *testSentryTransport) SendEvent(event *sentry.Event) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.events = append(t.events, event)
}
func (t *testSentryTransport) Events() []*sentry.Event {
	t.mu.Lock()
	defer t.mu.Unlock()
	out := make([]*sentry.Event, len(t.events))
	copy(out, t.events)
	return out
}

func TestMCPPerToolTelemetryTracePropagationAndFeedbackDedupHints(t *testing.T) {
	defer telemetry.Shutdown()
	feedback.ResetRateLimitState()
	t.Setenv("MERCURY_DISABLE_SENTRY", "0")
	t.Setenv("DO_NOT_TRACK", "0")
	t.Setenv("MERCURY_SENTRY_DSN", telemetry.DefaultSentryDSN)

	tr := &testSentryTransport{}
	ok, err := telemetry.Init(telemetry.Options{
		DSN:               telemetry.DefaultSentryDSN,
		Preferences:       telemetry.AllEnabled(),
		PreferencesLoaded: true,
		ConsentLoaded:     true,
		TracesSampleRate:  1.0,
		Transport:         tr,
	})
	if err != nil || !ok {
		t.Fatalf("telemetry.Init failed: ok=%v err=%v", ok, err)
	}

	var mdMu sync.Mutex
	var gotSentryTrace, gotBaggage string
	host := &fakeRPCHost{
		handler: func(ctx context.Context, tool, _ string, replyCh chan<- rpcserver.Reply) {
			if md, ok := metadata.FromIncomingContext(ctx); ok {
				mdMu.Lock()
				if vals := md.Get("sentry-trace"); len(vals) > 0 {
					gotSentryTrace = vals[0]
				}
				if vals := md.Get("baggage"); len(vals) > 0 {
					gotBaggage = vals[0]
				}
				mdMu.Unlock()
			}
			if tool == "find_nodes" {
				replyCh <- rpcserver.Reply{OK: false, ResultJSON: `{"error":"play session is not running"}`}
				return
			}
			replyCh <- rpcserver.Reply{OK: true, ResultJSON: `{"pong":true}`}
		},
	}
	srv, err := rpcserver.Start(rpcserver.Config{Token: "tok", PID: uint32(os.Getpid())}, host)
	if err != nil {
		t.Fatal(err)
	}
	defer srv.Stop()

	instDir := t.TempDir()
	writeInstance(t, instDir, srv, "tok")

	// Opt in agent feedback so we can verify duplicate hint output too.
	cfgDir := t.TempDir()
	if err := telemetry.SaveConsent(cfgDir, telemetry.ConsentState{
		Prompted:      true,
		PolicyVersion: telemetry.CurrentPrivacyPolicyVersion,
		AgentFeedback: true,
	}); err != nil {
		t.Fatal(err)
	}
	fbSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusOK)
	}))
	defer fbSrv.Close()
	u, _ := url.Parse(fbSrv.URL)
	fbDSN := u.Scheme + "://pub@" + u.Host + "/55"

	adapter, err := New(Config{
		ToolsMode:    ToolsModeSearch,
		InstancesDir: instDir,
		ConfigDir:    cfgDir,
		FeedbackDSN:  fbDSN,
	})
	if err != nil {
		t.Fatal(err)
	}
	cs := connectInMemory(t, adapter, "claude-code", nil)
	ctx := context.Background()

	// 1. Successful tool call propagates sentry-trace & baggage over gRPC.
	res, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "call_tool",
		Arguments: map[string]any{"name": "ping", "arguments": map[string]any{}},
	})
	if err != nil || res.IsError {
		t.Fatalf("call_tool(ping) failed: res=%+v err=%v", res, err)
	}
	mdMu.Lock()
	stHeader, bgHeader := gotSentryTrace, gotBaggage
	mdMu.Unlock()
	if stHeader == "" || bgHeader == "" {
		t.Fatalf("expected sentry-trace and baggage in incoming gRPC metadata, got sentry-trace=%q baggage=%q", stHeader, bgHeader)
	}

	// 2. Failing tool call records error_category=play_not_ready, ok=false.
	errRes, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name:      "call_tool",
		Arguments: map[string]any{"name": "find_nodes", "arguments": map[string]any{}},
	})
	if err != nil || !errRes.IsError {
		t.Fatalf("expected find_nodes error result, got res=%+v err=%v", errRes, err)
	}

	// 3. submit_feedback paraphrased duplicate returns duplicate_of + recent_reports.
	fb1, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name: "submit_feedback",
		Arguments: map[string]any{
			"category": "missing_capability",
			"summary":  "Missing tool to inspect shader uniforms on a material",
		},
	})
	if err != nil || fb1.IsError {
		t.Fatalf("first submit_feedback failed: %+v err=%v", fb1, err)
	}
	fb2, err := cs.CallTool(ctx, &mcp.CallToolParams{
		Name: "submit_feedback",
		Arguments: map[string]any{
			"category": "missing_capability",
			"summary":  "No tool available to inspect material shader uniforms",
		},
	})
	if err != nil || fb2.IsError {
		t.Fatalf("duplicate submit_feedback returned protocol/hard error: %+v err=%v", fb2, err)
	}
	fb2Txt := fb2.Content[0].(*mcp.TextContent).Text
	if !strings.Contains(fb2Txt, `"reason":"duplicate"`) ||
		!strings.Contains(fb2Txt, `"duplicate_of"`) ||
		!strings.Contains(fb2Txt, `"recent_reports"`) {
		t.Fatalf("expected duplicate_of and recent_reports in submit_feedback output, got: %s", fb2Txt)
	}

	telemetry.Flush(time.Second)
	events := tr.Events()

	var sawPingTx, sawFindNodesTx bool
	var sawPingMetric, sawFindNodesMetric bool
	for _, ev := range events {
		if ev.Type == "transaction" {
			if ev.Transaction == "mcp.ping" && ev.Tags["client"] == "claude-code" && ev.Tags["mode"] == "search" && ev.Tags["ok"] == "true" {
				sawPingTx = true
			}
			if ev.Transaction == "mcp.find_nodes" && ev.Tags["ok"] == "false" && ev.Tags["error_category"] == "play_not_ready" {
				sawFindNodesTx = true
			}
		}
		for _, m := range ev.Metrics {
			if m.Name != "mercury.mcp.tool" {
				continue
			}
			if m.Attributes["tool"].AsString() == "ping" && m.Attributes["ok"].AsBool() && m.Attributes["client"].AsString() == "claude-code" && m.Attributes["mode"].AsString() == "search" {
				sawPingMetric = true
			}
			if m.Attributes["tool"].AsString() == "find_nodes" && !m.Attributes["ok"].AsBool() && m.Attributes["error_category"].AsString() == "play_not_ready" {
				sawFindNodesMetric = true
			}
		}
	}
	if !sawPingTx || !sawFindNodesTx {
		t.Fatalf("missing expected mcp.tool transactions: ping=%v find_nodes=%v", sawPingTx, sawFindNodesTx)
	}
	if !sawPingMetric || !sawFindNodesMetric {
		t.Fatalf("missing expected mercury.mcp.tool metrics: ping=%v find_nodes=%v", sawPingMetric, sawFindNodesMetric)
	}
}
