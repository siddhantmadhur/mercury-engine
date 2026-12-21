// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package mcpserver implements the `mercury mcp` stdio adapter, bridging the
// Model Context Protocol (MCP) to a running Mercury Editor gRPC instance.
package mcpserver

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"os"
	"sort"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/catalogue"
	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/feedback"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"github.com/modelcontextprotocol/go-sdk/mcp"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
)

const (
	ToolsModeFull   = "full"
	ToolsModeSearch = "search"

	DefaultMaxCallSecs      = 50
	defaultProgressInterval = 2 * time.Second
)

// Config configures a Mercury MCP server instance.
type Config struct {
	ToolsMode          string
	ToolGroups         []string
	ExcludeToolGroups  []string
	MaxCallSecs        int
	ProgressInterval   time.Duration
	Target             discovery.TargetOptions
	InstancesDir       string
	FallbackClientName string
	Version            string

	// Optional hooks for feedback consent and upload (defaults to standard CLI
	// config directory, Sentry DSN, and HTTP client).
	ConfigDir          string
	FeedbackDSN        string
	FeedbackHTTPClient *http.Client
}

// Adapter wraps an MCP server backed by lazy gRPC calls to Mercury Editor.
type Adapter struct {
	cfg               Config
	server            *mcp.Server
	specs             []catalogue.ToolSpec
	specByNm          map[string]catalogue.ToolSpec
	feedbackAtStartup bool
}

// New constructs a Mercury MCP server generated directly from the tool catalogue.
func New(cfg Config) (*Adapter, error) {
	if cfg.ToolsMode == "" {
		cfg.ToolsMode = ToolsModeFull
	}
	if cfg.ToolsMode != ToolsModeFull && cfg.ToolsMode != ToolsModeSearch {
		return nil, fmt.Errorf("invalid --tools mode %q (expected %q or %q)", cfg.ToolsMode, ToolsModeFull, ToolsModeSearch)
	}
	if cfg.MaxCallSecs <= 0 {
		cfg.MaxCallSecs = DefaultMaxCallSecs
	}
	if cfg.ProgressInterval <= 0 {
		cfg.ProgressInterval = defaultProgressInterval
	}
	if cfg.Version == "" {
		cfg.Version = "0.1.0"
	}

	filtered, err := filterTools(catalogue.All(), cfg.ToolGroups, cfg.ExcludeToolGroups)
	if err != nil {
		return nil, err
	}
	byName := make(map[string]catalogue.ToolSpec, len(filtered))
	for _, sp := range filtered {
		byName[sp.Name] = sp
	}

	impl := &mcp.Implementation{
		Name:    "mercury-editor",
		Title:   "Mercury Engine Editor",
		Version: cfg.Version,
	}
	opts := &mcp.ServerOptions{
		Instructions: "Controls a running Mercury Engine Editor instance over local gRPC. " +
			"If a write tool is rejected or waiting for approval, ask the user to approve the connection or review the edit in Mercury Editor. " +
			"If a long-running tool returns a job_id with status=running, poll wait_job with that job_id.",
		Capabilities: &mcp.ServerCapabilities{
			Tools:     &mcp.ToolCapabilities{},
			Resources: &mcp.ResourceCapabilities{},
			Prompts:   &mcp.PromptCapabilities{},
		},
	}

	a := &Adapter{
		cfg:               cfg,
		server:            mcp.NewServer(impl, opts),
		specs:             filtered,
		specByNm:          byName,
		feedbackAtStartup: telemetry.AgentFeedbackAllowed(cfg.ConfigDir),
	}

	if cfg.ToolsMode == ToolsModeSearch {
		a.registerSearchMetaTools()
	} else {
		a.registerFullTools()
	}
	if a.feedbackAtStartup {
		a.registerFeedbackTool()
	}
	a.registerPrompts()
	a.registerResourceMiddleware()

	return a, nil
}

// MCPServer returns the underlying go-sdk MCP server (for tests or custom transports).
func (a *Adapter) MCPServer() *mcp.Server {
	return a.server
}

// FilteredTools returns the catalogue tools active under the adapter's group filters.
func (a *Adapter) FilteredTools() []catalogue.ToolSpec {
	out := make([]catalogue.ToolSpec, len(a.specs))
	copy(out, a.specs)
	return out
}

// RunStdio serves the MCP protocol on stdin/stdout until EOF or context cancellation.
func (a *Adapter) RunStdio(ctx context.Context) error {
	return a.server.Run(ctx, &mcp.StdioTransport{})
}

func filterTools(all []catalogue.ToolSpec, includeGroups, excludeGroups []string) ([]catalogue.ToolSpec, error) {
	valid := make(map[catalogue.Group]bool, len(catalogue.AllGroups))
	for _, g := range catalogue.AllGroups {
		valid[g] = true
	}

	inc := make(map[catalogue.Group]bool)
	for _, raw := range includeGroups {
		for _, part := range strings.Split(raw, ",") {
			g := catalogue.Group(strings.TrimSpace(part))
			if g == "" {
				continue
			}
			if !valid[g] {
				return nil, fmt.Errorf("unknown tool group %q (valid: %s)", g, joinGroups())
			}
			inc[g] = true
		}
	}

	exc := make(map[catalogue.Group]bool)
	for _, raw := range excludeGroups {
		for _, part := range strings.Split(raw, ",") {
			g := catalogue.Group(strings.TrimSpace(part))
			if g == "" {
				continue
			}
			if !valid[g] {
				return nil, fmt.Errorf("unknown tool group %q (valid: %s)", g, joinGroups())
			}
			exc[g] = true
		}
	}

	out := make([]catalogue.ToolSpec, 0, len(all))
	for _, sp := range all {
		if len(inc) > 0 && !inc[sp.Group] {
			continue
		}
		if exc[sp.Group] {
			continue
		}
		out = append(out, sp)
	}
	return out, nil
}

func joinGroups() string {
	parts := make([]string, len(catalogue.AllGroups))
	for i, g := range catalogue.AllGroups {
		parts[i] = string(g)
	}
	return strings.Join(parts, ", ")
}

func boolPtr(v bool) *bool { return &v }

func annotationsForSpec(sp catalogue.ToolSpec) *mcp.ToolAnnotations {
	readOnly := sp.IsReadOnly()
	destructive := !readOnly
	return &mcp.ToolAnnotations{
		ReadOnlyHint:    readOnly,
		DestructiveHint: boolPtr(destructive),
		OpenWorldHint:   boolPtr(false),
	}
}

func (a *Adapter) registerFullTools() {
	for _, sp := range a.specs {
		spec := sp
		a.server.AddTool(&mcp.Tool{
			Name:        spec.Name,
			Description: spec.Description,
			InputSchema: json.RawMessage(spec.InputSchemaJSON),
			Annotations: annotationsForSpec(spec),
		}, func(ctx context.Context, req *mcp.CallToolRequest) (*mcp.CallToolResult, error) {
			rawArgs := "{}"
			if len(req.Params.Arguments) > 0 {
				rawArgs = string(req.Params.Arguments)
			}
			return a.traceToolCall(ctx, req, spec.Name, func(txCtx context.Context) (*mcp.CallToolResult, error) {
				return a.invokeCatalogueTool(txCtx, req, spec, rawArgs)
			})
		})
	}
}

func (a *Adapter) registerSearchMetaTools() {
	a.server.AddTool(&mcp.Tool{
		Name:        "list_tool_groups",
		Description: "List available Mercury Editor tool groups and the tools inside them. Optionally filter by group name or keyword query.",
		InputSchema: json.RawMessage(`{
			"type": "object",
			"properties": {
				"group": {"type": "string", "description": "Optional group filter (scene, assets, scripts, play, test, debug, docs, package)."},
				"query": {"type": "string", "description": "Optional case-insensitive substring filter over tool names and descriptions."}
			}
		}`),
		Annotations: &mcp.ToolAnnotations{
			ReadOnlyHint:    true,
			DestructiveHint: boolPtr(false),
			OpenWorldHint:   boolPtr(false),
		},
	}, a.handleListToolGroups)

	a.server.AddTool(&mcp.Tool{
		Name:        "describe_tool",
		Description: "Return the full description, mode, scope, timeout, and JSON input schema for a Mercury Editor tool by name.",
		InputSchema: json.RawMessage(`{
			"type": "object",
			"properties": {
				"name": {"type": "string", "description": "Tool name from list_tool_groups."}
			},
			"required": ["name"]
		}`),
		Annotations: &mcp.ToolAnnotations{
			ReadOnlyHint:    true,
			DestructiveHint: boolPtr(false),
			OpenWorldHint:   boolPtr(false),
		},
	}, a.handleDescribeTool)

	a.server.AddTool(&mcp.Tool{
		Name:        "call_tool",
		Description: "Invoke any Mercury Editor tool by name with its JSON arguments object.",
		InputSchema: json.RawMessage(`{
			"type": "object",
			"properties": {
				"name": {"type": "string", "description": "Tool name to invoke."},
				"arguments": {"type": "object", "description": "Tool arguments matching describe_tool's input_schema."}
			},
			"required": ["name"]
		}`),
		Annotations: &mcp.ToolAnnotations{
			ReadOnlyHint:    false,
			DestructiveHint: boolPtr(true),
			OpenWorldHint:   boolPtr(false),
		},
	}, a.handleCallMetaTool)
}

func (a *Adapter) handleListToolGroups(ctx context.Context, req *mcp.CallToolRequest) (*mcp.CallToolResult, error) {
	return a.traceToolCall(ctx, req, "list_tool_groups", func(_ context.Context) (*mcp.CallToolResult, error) {
		var in struct {
			Group string `json:"group"`
			Query string `json:"query"`
		}
		if len(req.Params.Arguments) > 0 {
			if err := json.Unmarshal(req.Params.Arguments, &in); err != nil {
				return errTextResult(fmt.Sprintf("invalid arguments: %v", err)), nil
			}
		}
		groupFilter := strings.ToLower(strings.TrimSpace(in.Group))
		query := strings.ToLower(strings.TrimSpace(in.Query))

		type toolSummary struct {
			Name        string `json:"name"`
			Mode        string `json:"mode"`
			Scope       string `json:"scope"`
			LongRunning bool   `json:"long_running,omitempty"`
			Description string `json:"description"`
		}
		grouped := make(map[catalogue.Group][]toolSummary)
		for _, sp := range a.specs {
			if groupFilter != "" && string(sp.Group) != groupFilter {
				continue
			}
			if query != "" &&
				!strings.Contains(strings.ToLower(sp.Name), query) &&
				!strings.Contains(strings.ToLower(sp.Description), query) {
				continue
			}
			grouped[sp.Group] = append(grouped[sp.Group], toolSummary{
				Name:        sp.Name,
				Mode:        string(sp.Mode),
				Scope:       string(sp.Scope),
				LongRunning: sp.LongRunning,
				Description: sp.Description,
			})
		}

		type groupEntry struct {
			Group string        `json:"group"`
			Tools []toolSummary `json:"tools"`
		}
		var out []groupEntry
		for _, g := range catalogue.AllGroups {
			list := grouped[g]
			if len(list) == 0 {
				continue
			}
			sort.Slice(list, func(i, j int) bool { return list[i].Name < list[j].Name })
			out = append(out, groupEntry{Group: string(g), Tools: list})
		}
		raw, _ := json.Marshal(map[string]any{"groups": out})
		return &mcp.CallToolResult{
			Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
		}, nil
	})
}

func (a *Adapter) handleDescribeTool(ctx context.Context, req *mcp.CallToolRequest) (*mcp.CallToolResult, error) {
	return a.traceToolCall(ctx, req, "describe_tool", func(_ context.Context) (*mcp.CallToolResult, error) {
		var in struct {
			Name string `json:"name"`
		}
		if len(req.Params.Arguments) > 0 {
			if err := json.Unmarshal(req.Params.Arguments, &in); err != nil {
				return errTextResult(fmt.Sprintf("invalid arguments: %v", err)), nil
			}
		}
		name := strings.TrimSpace(in.Name)
		if name == submitFeedbackToolName && a.feedbackAtStartup {
			raw, _ := json.Marshal(map[string]any{
				"name":         submitFeedbackToolName,
				"description":  submitFeedbackDescription,
				"group":        "docs",
				"mode":         "write",
				"scope":        "read",
				"timeout_secs": 10,
				"long_running": false,
				"input_schema": json.RawMessage(submitFeedbackSchemaJSON),
			})
			return &mcp.CallToolResult{
				Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
			}, nil
		}
		spec, ok := a.specByNm[name]
		if !ok {
			return errTextResult(fmt.Sprintf("unknown or filtered tool %q", name)), nil
		}
		raw, _ := json.Marshal(map[string]any{
			"name":         spec.Name,
			"description":  spec.Description,
			"group":        string(spec.Group),
			"mode":         string(spec.Mode),
			"scope":        string(spec.Scope),
			"timeout_secs": spec.TimeoutSecs,
			"long_running": spec.LongRunning,
			"input_schema": json.RawMessage(spec.InputSchemaJSON),
		})
		return &mcp.CallToolResult{
			Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
		}, nil
	})
}

func (a *Adapter) handleCallMetaTool(ctx context.Context, req *mcp.CallToolRequest) (*mcp.CallToolResult, error) {
	var in struct {
		Name      string          `json:"name"`
		Arguments json.RawMessage `json:"arguments"`
	}
	if len(req.Params.Arguments) > 0 {
		if err := json.Unmarshal(req.Params.Arguments, &in); err != nil {
			return a.traceToolCall(ctx, req, "call_tool", func(_ context.Context) (*mcp.CallToolResult, error) {
				return errTextResult(fmt.Sprintf("invalid arguments: %v", err)), nil
			})
		}
	}
	name := strings.TrimSpace(in.Name)
	if name == submitFeedbackToolName && a.feedbackAtStartup {
		rawArgs := json.RawMessage(`{}`)
		if len(in.Arguments) > 0 && strings.TrimSpace(string(in.Arguments)) != "" && string(in.Arguments) != "null" {
			rawArgs = in.Arguments
		}
		return a.traceToolCall(ctx, req, submitFeedbackToolName, func(txCtx context.Context) (*mcp.CallToolResult, error) {
			return a.handleSubmitFeedback(txCtx, req, rawArgs)
		})
	}
	spec, ok := a.specByNm[name]
	if !ok {
		return a.traceToolCall(ctx, req, "call_tool", func(_ context.Context) (*mcp.CallToolResult, error) {
			return errTextResult(fmt.Sprintf("unknown or filtered tool %q", name)), nil
		})
	}
	rawArgs := "{}"
	if len(in.Arguments) > 0 && strings.TrimSpace(string(in.Arguments)) != "" && string(in.Arguments) != "null" {
		rawArgs = string(in.Arguments)
	}
	return a.traceToolCall(ctx, req, spec.Name, func(txCtx context.Context) (*mcp.CallToolResult, error) {
		return a.invokeCatalogueTool(txCtx, req, spec, rawArgs)
	})
}

const (
	submitFeedbackToolName    = "submit_feedback"
	submitFeedbackDescription = "Send feedback about Mercury Engine, CLI, SDK, or MCP tools to the Mercury maintainers' Sentry User Feedback inbox (works even when the editor is not running). " +
		"Use this only for clear Mercury defects, missing capabilities, confusing behavior, or wrong docs -- never for mistakes in the user's own project. " +
		"Check --help or the tool schema before reporting. Report each problem once, and do not interrupt or derail the user's task to do it. " +
		"Missing capabilities (tools or features Mercury lacks that blocked you or forced a clunky workaround) are the most valuable reports. " +
		"Never include user source code, project/game names, file paths, secrets, tokens, or details about the user's game beyond the minimum needed to explain the Mercury issue."

	submitFeedbackSchemaJSON = `{
		"type": "object",
		"properties": {
			"category": {
				"type": "string",
				"enum": ["missing_capability", "bug", "confusing", "docs", "idea", "praise"],
				"description": "Category of Mercury feedback. Missing capabilities are especially valuable."
			},
			"summary": {
				"type": "string",
				"maxLength": 200,
				"description": "One-sentence summary of the Mercury issue or gap (<= 200 characters)."
			},
			"details": {
				"type": "string",
				"maxLength": 2500,
				"description": "Concrete reproduction or context about Mercury's behavior (<= 2500 characters; no user code, secrets, or project names)."
			},
			"suggestion": {
				"type": "string",
				"maxLength": 1000,
				"description": "Optional suggested fix, tool, or API improvement (<= 1000 characters)."
			},
			"tool": {
				"type": "string",
				"maxLength": 100,
				"description": "Mercury tool or CLI command involved (<= 100 characters)."
			},
			"outcome": {
				"type": "string",
				"enum": ["blocked", "worked_around", "completed"],
				"description": "Whether this blocked your task, required a workaround, or you still completed the task."
			}
		},
		"required": ["category", "summary"],
		"additionalProperties": false
	}`
)

func (a *Adapter) registerFeedbackTool() {
	a.server.AddTool(&mcp.Tool{
		Name:        submitFeedbackToolName,
		Description: submitFeedbackDescription,
		InputSchema: json.RawMessage(submitFeedbackSchemaJSON),
		Annotations: &mcp.ToolAnnotations{
			ReadOnlyHint:    false,
			DestructiveHint: boolPtr(false),
			OpenWorldHint:   boolPtr(true),
		},
	}, func(ctx context.Context, req *mcp.CallToolRequest) (*mcp.CallToolResult, error) {
		return a.traceToolCall(ctx, req, submitFeedbackToolName, func(txCtx context.Context) (*mcp.CallToolResult, error) {
			return a.handleSubmitFeedback(txCtx, req, req.Params.Arguments)
		})
	})
}

func (a *Adapter) handleSubmitFeedback(
	ctx context.Context,
	req *mcp.CallToolRequest,
	rawArgs json.RawMessage,
) (*mcp.CallToolResult, error) {
	// Re-check consent fresh on every call so mid-session `mercury feedback off`
	// takes effect immediately.
	if !telemetry.AgentFeedbackAllowed(a.cfg.ConfigDir) {
		raw, _ := json.Marshal(map[string]any{
			"sent":   false,
			"reason": "agent_feedback_off",
			"error":  "agent feedback is disabled; nothing was sent (the user can opt in with `mercury feedback on` in a terminal)",
		})
		return &mcp.CallToolResult{
			Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
			IsError: true,
		}, nil
	}

	var report feedback.Report
	if len(rawArgs) > 0 {
		if err := json.Unmarshal(rawArgs, &report); err != nil {
			return errTextResult(fmt.Sprintf("invalid submit_feedback arguments: %v", err)), nil
		}
	}

	res, err := feedback.Send(ctx, report, feedback.Options{
		Source:       "mcp",
		Client:       a.clientName(req.Session),
		ConfigDir:    a.cfg.ConfigDir,
		DSN:          a.cfg.FeedbackDSN,
		InstancesDir: a.cfg.InstancesDir,
		HTTPClient:   a.cfg.FeedbackHTTPClient,
	})
	if err != nil {
		raw, _ := json.Marshal(map[string]any{
			"sent":        false,
			"reason":      res.Reason,
			"http_status": res.HTTPStatus,
			"error":       err.Error(),
		})
		return &mcp.CallToolResult{
			Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
			IsError: true,
		}, nil
	}
	if !res.Sent {
		note := "Feedback was not sent; continue with the user's task."
		if res.Reason == "duplicate" {
			note = "Similar feedback was already sent within the last 7 days; check recent_reports before filing duplicates and continue with the user's task."
		}
		reply := map[string]any{
			"sent":             false,
			"reason":           res.Reason,
			"http_status":      res.HTTPStatus,
			"retry_after_secs": res.RetryAfterSecs,
			"note":             note,
		}
		if res.DuplicateOf != nil {
			reply["duplicate_of"] = res.DuplicateOf
		}
		if len(res.RecentReports) > 0 {
			reply["recent_reports"] = res.RecentReports
		}
		raw, _ := json.Marshal(reply)
		return &mcp.CallToolResult{
			Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
			IsError: res.Reason == "agent_feedback_off",
		}, nil
	}

	raw, _ := json.Marshal(map[string]any{
		"sent":     true,
		"event_id": res.EventID,
		"category": res.Report.Category,
		"tool":     res.Report.Tool,
		"summary":  res.Report.Summary,
		"note":     "Feedback recorded for the Mercury maintainers. Sending feedback adds no new capability right now; tell the user in one short line what you sent and continue their task.",
	})
	return &mcp.CallToolResult{
		Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
	}, nil
}

func (a *Adapter) registerPrompts() {
	a.server.AddPrompt(&mcp.Prompt{
		Name:        "mercury_agent_guide",
		Title:       "Mercury Project Agent Guide",
		Description: "Fetch the live Mercury Editor project guide (map, components, layers, tags, input actions, workflow, and tool table).",
		Arguments: []*mcp.PromptArgument{
			{
				Name:        "file",
				Description: "Guide variant: AGENTS.md (default), CLAUDE.md, or GEMINI.md.",
				Required:    false,
			},
		},
	}, func(ctx context.Context, req *mcp.GetPromptRequest) (*mcp.GetPromptResult, error) {
		file := "AGENTS.md"
		if req.Params != nil && req.Params.Arguments != nil {
			if v := strings.TrimSpace(req.Params.Arguments["file"]); v != "" {
				file = v
			}
		}
		return a.fetchGuidePrompt(ctx, req.Session, file)
	})

	for _, file := range []string{"AGENTS.md", "CLAUDE.md", "GEMINI.md"} {
		guideFile := file
		a.server.AddPrompt(&mcp.Prompt{
			Name:        guideFile,
			Title:       "Mercury Guide: " + guideFile,
			Description: "Fetch the live " + guideFile + " guide for the open Mercury project.",
		}, func(ctx context.Context, req *mcp.GetPromptRequest) (*mcp.GetPromptResult, error) {
			return a.fetchGuidePrompt(ctx, req.Session, guideFile)
		})
	}
}

func (a *Adapter) fetchGuidePrompt(ctx context.Context, session *mcp.ServerSession, file string) (*mcp.GetPromptResult, error) {
	client, inst, cleanup, err := a.connect()
	if err != nil {
		return nil, err
	}
	defer cleanup()

	argsRaw, _ := json.Marshal(map[string]any{"files": []string{file}})
	callCtx, cancel := a.rpcContext(ctx, session, inst, 15*time.Second)
	defer cancel()

	resp, err := client.InvokeTool(callCtx, &rpcv1.InvokeToolRequest{
		Tool:     "get_agent_guides",
		ArgsJson: string(argsRaw),
	})
	if err != nil {
		return nil, fmt.Errorf("get_agent_guides: %w", err)
	}
	if !resp.GetOk() {
		return nil, fmt.Errorf("get_agent_guides failed: %s", resp.GetResultJson())
	}
	var payload struct {
		Files []struct {
			Name    string `json:"name"`
			Content string `json:"content"`
		} `json:"files"`
	}
	if err := json.Unmarshal([]byte(resp.GetResultJson()), &payload); err != nil || len(payload.Files) == 0 {
		return nil, fmt.Errorf("unexpected get_agent_guides payload")
	}
	return &mcp.GetPromptResult{
		Description: "Mercury Editor live project guide (" + payload.Files[0].Name + ")",
		Messages: []*mcp.PromptMessage{
			{
				Role:    "user",
				Content: &mcp.TextContent{Text: payload.Files[0].Content},
			},
		},
	}, nil
}

func (a *Adapter) registerResourceMiddleware() {
	a.server.AddReceivingMiddleware(func(next mcp.MethodHandler) mcp.MethodHandler {
		return func(ctx context.Context, method string, req mcp.Request) (mcp.Result, error) {
			switch method {
			case "resources/list":
				return a.handleListResources(ctx, req)
			case "resources/templates/list":
				return a.handleListResourceTemplates(ctx, req)
			case "resources/read":
				readReq, ok := req.(*mcp.ReadResourceRequest)
				if !ok {
					return next(ctx, method, req)
				}
				return a.handleReadResource(ctx, readReq)
			default:
				return next(ctx, method, req)
			}
		}
	})
}

func (a *Adapter) handleListResources(ctx context.Context, req mcp.Request) (*mcp.ListResourcesResult, error) {
	client, inst, cleanup, err := a.connect()
	if err != nil {
		return nil, err
	}
	defer cleanup()

	callCtx, cancel := a.rpcContext(ctx, sessionFromReq(req), inst, 15*time.Second)
	defer cancel()

	resp, err := client.ListResources(callCtx, &rpcv1.ListResourcesRequest{})
	if err != nil {
		return nil, err
	}
	out := make([]*mcp.Resource, 0, len(resp.GetResources()))
	for _, r := range resp.GetResources() {
		out = append(out, &mcp.Resource{
			URI:         r.GetUri(),
			Name:        r.GetName(),
			Description: r.GetDescription(),
			MIMEType:    r.GetMimeType(),
		})
	}
	return &mcp.ListResourcesResult{Resources: out}, nil
}

func (a *Adapter) handleListResourceTemplates(ctx context.Context, req mcp.Request) (*mcp.ListResourceTemplatesResult, error) {
	client, inst, cleanup, err := a.connect()
	if err != nil {
		return nil, err
	}
	defer cleanup()

	callCtx, cancel := a.rpcContext(ctx, sessionFromReq(req), inst, 15*time.Second)
	defer cancel()

	resp, err := client.ListResources(callCtx, &rpcv1.ListResourcesRequest{})
	if err != nil {
		return nil, err
	}
	out := make([]*mcp.ResourceTemplate, 0, len(resp.GetTemplates()))
	for _, t := range resp.GetTemplates() {
		out = append(out, &mcp.ResourceTemplate{
			URITemplate: t.GetUriTemplate(),
			Name:        t.GetName(),
			MIMEType:    t.GetMimeType(),
		})
	}
	return &mcp.ListResourceTemplatesResult{ResourceTemplates: out}, nil
}

func (a *Adapter) handleReadResource(ctx context.Context, req *mcp.ReadResourceRequest) (*mcp.ReadResourceResult, error) {
	uri := ""
	if req.Params != nil {
		uri = req.Params.URI
	}
	client, inst, cleanup, err := a.connect()
	if err != nil {
		return nil, err
	}
	defer cleanup()

	callCtx, cancel := a.rpcContext(ctx, req.Session, inst, 30*time.Second)
	defer cancel()

	resp, err := client.ReadResource(callCtx, &rpcv1.ReadResourceRequest{Uri: uri})
	if err != nil {
		if status.Code(err) == codes.NotFound {
			return nil, mcp.ResourceNotFoundError(uri)
		}
		return nil, err
	}
	contents := make([]*mcp.ResourceContents, 0, len(resp.GetContents()))
	for _, c := range resp.GetContents() {
		contents = append(contents, &mcp.ResourceContents{
			URI:      c.GetUri(),
			MIMEType: c.GetMimeType(),
			Text:     c.GetText(),
		})
	}
	return &mcp.ReadResourceResult{Contents: contents}, nil
}

func (a *Adapter) invokeCatalogueTool(
	ctx context.Context,
	req *mcp.CallToolRequest,
	spec catalogue.ToolSpec,
	argsJSON string,
) (*mcp.CallToolResult, error) {
	client, inst, cleanup, err := a.connect()
	if err != nil {
		if !telemetry.ShouldIgnoreError(err) {
			telemetry.LogWarn(ctx, "rpc", fmt.Sprintf("MCP connect to editor for %s failed: %v", spec.Name, err), map[string]string{
				"tool": spec.Name,
			})
		}
		return errTextResult(err.Error()), nil
	}
	defer cleanup()

	// Long-running tools start as A2 background jobs and poll wait_job up to
	// MaxCallSecs while emitting MCP progress notifications.
	if spec.LongRunning && a.cfg.MaxCallSecs > 0 {
		return a.invokeLongTool(ctx, req, client, inst, spec, argsJSON)
	}

	timeout := time.Duration(spec.TimeoutSecs+5) * time.Second
	callCtx, cancel := a.rpcContext(ctx, req.Session, inst, timeout)
	defer cancel()

	resp, err := client.InvokeTool(callCtx, &rpcv1.InvokeToolRequest{
		Tool:     spec.Name,
		ArgsJson: argsJSON,
	})
	if err != nil {
		if !telemetry.ShouldIgnoreError(err) {
			telemetry.LogError(ctx, "rpc", fmt.Sprintf("MCP InvokeTool(%s) failed: %v", spec.Name, err), map[string]string{
				"tool": spec.Name,
			})
		}
		return errTextResult(fmt.Sprintf("%s: %v", spec.Name, err)), nil
	}
	return toolResponseToMCP(resp), nil
}

func (a *Adapter) invokeLongTool(
	ctx context.Context,
	req *mcp.CallToolRequest,
	client rpcv1.EditorServiceClient,
	inst discovery.Instance,
	spec catalogue.ToolSpec,
	argsJSON string,
) (*mcp.CallToolResult, error) {
	startCtx, cancelStart := a.rpcContext(ctx, req.Session, inst, 30*time.Second)
	startResp, err := client.InvokeTool(startCtx, &rpcv1.InvokeToolRequest{
		Tool:       spec.Name,
		ArgsJson:   argsJSON,
		Background: true,
	})
	cancelStart()
	if err != nil {
		if !telemetry.ShouldIgnoreError(err) {
			telemetry.LogError(ctx, "rpc", fmt.Sprintf("MCP InvokeTool(%s, background) failed: %v", spec.Name, err), map[string]string{
				"tool": spec.Name,
			})
		}
		return errTextResult(fmt.Sprintf("%s: %v", spec.Name, err)), nil
	}
	if !startResp.GetOk() || startResp.GetJobId() == "" {
		return toolResponseToMCP(startResp), nil
	}

	jobID := startResp.GetJobId()
	progressToken := req.Params.GetProgressToken()
	maxWait := time.Duration(a.cfg.MaxCallSecs) * time.Second
	deadline := time.Now().Add(maxWait)
	started := time.Now()
	var step float64

	notify := func(msg string) {
		if progressToken == nil || req.Session == nil {
			return
		}
		step++
		_ = req.Session.NotifyProgress(ctx, &mcp.ProgressNotificationParams{
			ProgressToken: progressToken,
			Progress:      step,
			Message:       msg,
		})
	}

	notify(fmt.Sprintf("Started %s (%s)", spec.Name, jobID))

	for {
		remaining := time.Until(deadline)
		if remaining <= 0 {
			raw, _ := json.Marshal(map[string]any{
				"job_id":       jobID,
				"tool":         spec.Name,
				"status":       "running",
				"elapsed_secs": int(time.Since(started).Seconds()),
				"message":      "Still running in the background. Call wait_job with this job_id to wait for completion or get_job to check status.",
			})
			return &mcp.CallToolResult{
				Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
			}, nil
		}

		chunk := a.cfg.ProgressInterval
		if remaining < chunk {
			chunk = remaining
		}
		waitArgs, _ := json.Marshal(map[string]any{
			"job_id":   jobID,
			"max_secs": chunk.Seconds(),
		})
		waitCtx, cancelWait := a.rpcContext(ctx, req.Session, inst, chunk+10*time.Second)
		waitResp, waitErr := client.InvokeTool(waitCtx, &rpcv1.InvokeToolRequest{
			Tool:     "wait_job",
			ArgsJson: string(waitArgs),
		})
		cancelWait()
		if waitErr != nil {
			if !telemetry.ShouldIgnoreError(waitErr) {
				telemetry.LogError(ctx, "rpc", fmt.Sprintf("MCP wait_job(%s) for %s failed: %v", jobID, spec.Name, waitErr), map[string]string{
					"tool": spec.Name,
				})
			}
			return errTextResult(fmt.Sprintf("wait_job(%s): %v", jobID, waitErr)), nil
		}
		if !waitResp.GetOk() {
			return toolResponseToMCP(waitResp), nil
		}

		var detail struct {
			Status string          `json:"status"`
			OK     bool            `json:"ok"`
			Result json.RawMessage `json:"result"`
			Error  string          `json:"error"`
		}
		if err := json.Unmarshal([]byte(waitResp.GetResultJson()), &detail); err != nil {
			return toolResponseToMCP(waitResp), nil
		}
		if detail.Status != "running" {
			notify(fmt.Sprintf("Completed %s (%s)", spec.Name, detail.Status))
			text := string(detail.Result)
			if strings.TrimSpace(text) == "" {
				if detail.Error != "" {
					rawErr, _ := json.Marshal(map[string]any{"error": detail.Error})
					text = string(rawErr)
				} else {
					text = waitResp.GetResultJson()
				}
			}
			content := make([]mcp.Content, 0, 1+len(waitResp.GetImages()))
			content = append(content, &mcp.TextContent{Text: text})
			for _, img := range waitResp.GetImages() {
				content = append(content, &mcp.ImageContent{
					Data:     img.GetData(),
					MIMEType: "image/png",
				})
			}
			return &mcp.CallToolResult{
				Content: content,
				IsError: !detail.OK,
			}, nil
		}

		notify(fmt.Sprintf("Running %s (%s, %.0fs elapsed)", spec.Name, jobID, time.Since(started).Seconds()))
	}
}

func toolResponseToMCP(resp *rpcv1.InvokeToolResponse) *mcp.CallToolResult {
	content := make([]mcp.Content, 0, 1+len(resp.GetImages()))
	text := resp.GetResultJson()
	if text == "" {
		if resp.GetOk() {
			text = `{"ok":true}`
		} else {
			text = `{"error":"tool failed"}`
		}
	}
	content = append(content, &mcp.TextContent{Text: text})
	for _, img := range resp.GetImages() {
		content = append(content, &mcp.ImageContent{
			Data:     img.GetData(),
			MIMEType: "image/png",
		})
	}
	return &mcp.CallToolResult{
		Content: content,
		IsError: !resp.GetOk(),
	}
}

func errTextResult(msg string) *mcp.CallToolResult {
	raw, _ := json.Marshal(map[string]any{"error": msg})
	return &mcp.CallToolResult{
		Content: []mcp.Content{&mcp.TextContent{Text: string(raw)}},
		IsError: true,
	}
}

func (a *Adapter) connect() (rpcv1.EditorServiceClient, discovery.Instance, func(), error) {
	cwd, _ := os.Getwd()
	var (
		inst discovery.Instance
		err  error
	)
	if a.cfg.InstancesDir != "" {
		inst, err = discovery.ResolveInDir(a.cfg.InstancesDir, a.cfg.Target, cwd)
	} else {
		inst, err = discovery.Resolve(a.cfg.Target, cwd)
	}
	if err != nil {
		return nil, discovery.Instance{}, nil, err
	}

	target := strings.TrimPrefix(inst.Endpoint, "http://")
	target = strings.TrimPrefix(target, "https://")
	conn, err := grpc.NewClient(
		target,
		grpc.WithTransportCredentials(insecure.NewCredentials()),
		grpc.WithDefaultCallOptions(
			grpc.MaxCallRecvMsgSize(rpcserver.MaxMessageBytes),
			grpc.MaxCallSendMsgSize(rpcserver.MaxMessageBytes),
		),
	)
	if err != nil {
		return nil, discovery.Instance{}, nil, fmt.Errorf("connect to %s: %w", inst.Endpoint, err)
	}
	return rpcv1.NewEditorServiceClient(conn), inst, func() { _ = conn.Close() }, nil
}

func (a *Adapter) clientName(session *mcp.ServerSession) string {
	if session != nil {
		if initParams := session.InitializeParams(); initParams != nil && initParams.ClientInfo != nil {
			if name := strings.TrimSpace(initParams.ClientInfo.Name); name != "" {
				return name
			}
		}
	}
	if name := strings.TrimSpace(a.cfg.FallbackClientName); name != "" {
		return name
	}
	if name := strings.TrimSpace(os.Getenv("MERCURY_CLIENT")); name != "" {
		return name
	}
	return "mcp"
}

func (a *Adapter) traceToolCall(
	ctx context.Context,
	req *mcp.CallToolRequest,
	toolName string,
	fn func(context.Context) (*mcp.CallToolResult, error),
) (*mcp.CallToolResult, error) {
	var session *mcp.ServerSession
	if req != nil {
		session = req.Session
	}
	client := a.clientName(session)
	mode := a.cfg.ToolsMode
	if mode != ToolsModeSearch {
		mode = ToolsModeFull
	}

	txCtx, finishTx := telemetry.StartMCPToolTransaction(ctx, toolName, client, mode)
	res, err := fn(txCtx)

	ok := err == nil && (res == nil || !res.IsError)
	errorCategory := "none"
	if !ok {
		if err != nil {
			errorCategory, _ = telemetry.ClassifyError(err)
		} else {
			errorCategory = classifyMCPResultError(res)
		}
	}

	telemetry.RecordMCPToolCall(txCtx, toolName, ok, errorCategory, client, mode)
	finishTx(ok, errorCategory)
	return res, err
}

func classifyMCPResultError(res *mcp.CallToolResult) string {
	if res == nil {
		return "internal"
	}
	for _, c := range res.Content {
		tc, ok := c.(*mcp.TextContent)
		if !ok || strings.TrimSpace(tc.Text) == "" {
			continue
		}
		var body struct {
			Error  string `json:"error"`
			Reason string `json:"reason"`
		}
		if json.Unmarshal([]byte(tc.Text), &body) == nil {
			if body.Error != "" {
				cat, _ := telemetry.ClassifyErrorMessage(body.Error)
				return cat
			}
			if body.Reason != "" {
				cat, _ := telemetry.ClassifyErrorMessage(body.Reason)
				if cat != "internal" {
					return cat
				}
				return body.Reason
			}
		}
		cat, _ := telemetry.ClassifyErrorMessage(tc.Text)
		return cat
	}
	return "internal"
}

func (a *Adapter) rpcContext(
	parent context.Context,
	session *mcp.ServerSession,
	inst discovery.Instance,
	timeout time.Duration,
) (context.Context, context.CancelFunc) {
	pairs := make([]string, 0, 8)
	if inst.Token != "" {
		pairs = append(pairs, "authorization", "Bearer "+inst.Token)
	}
	if cn := a.clientName(session); cn != "" {
		pairs = append(pairs, "x-mercury-client", cn)
	}
	for k, v := range telemetry.TraceHeaders(parent) {
		pairs = append(pairs, k, v)
	}
	ctx := parent
	if len(pairs) > 0 {
		ctx = metadata.NewOutgoingContext(ctx, metadata.Pairs(pairs...))
	}
	if timeout > 0 {
		return context.WithTimeout(ctx, timeout)
	}
	return context.WithCancel(ctx)
}

func sessionFromReq(req mcp.Request) *mcp.ServerSession {
	if req == nil {
		return nil
	}
	if s, ok := req.GetSession().(*mcp.ServerSession); ok {
		return s
	}
	return nil
}
