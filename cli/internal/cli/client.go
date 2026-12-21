// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/catalogue"
	"git.smadhur.dev/mercury/cli/internal/discovery"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/grpc/metadata"
)

func (a *App) resolveInstance() (discovery.Instance, error) {
	cwd, _ := os.Getwd()
	if a.InstancesDir != "" {
		return discovery.ResolveInDir(a.InstancesDir, a.targetOpts(), cwd)
	}
	return discovery.Resolve(a.targetOpts(), cwd)
}

func (a *App) listInstances() ([]discovery.Instance, error) {
	if a.InstancesDir != "" {
		return discovery.ListLiveInDir(a.InstancesDir)
	}
	return discovery.ListLive()
}

func (a *App) connect() (rpcv1.EditorServiceClient, discovery.Instance, func(), error) {
	inst, err := a.resolveInstance()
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
	cleanup := func() { _ = conn.Close() }
	return rpcv1.NewEditorServiceClient(conn), inst, cleanup, nil
}

func (a *App) resolveClientName() string {
	if c := strings.TrimSpace(a.Client); c != "" {
		return c
	}
	if c := strings.TrimSpace(os.Getenv("MERCURY_CLIENT")); c != "" {
		return c
	}
	switch {
	case os.Getenv("CLAUDECODE") != "" || os.Getenv("CLAUDE_CODE") != "" || os.Getenv("CLAUDE_CODE_ENTRYPOINT") != "":
		return "claude-code"
	case os.Getenv("CODEX_CI") != "" || os.Getenv("CODEX_SANDBOX") != "" || os.Getenv("CODEX_THREAD_ID") != "":
		return "codex"
	case os.Getenv("CURSOR_AGENT") != "" || os.Getenv("CURSOR_TRACE_ID") != "":
		return "cursor"
	case os.Getenv("GEMINI_CLI") != "" || os.Getenv("ANTIGRAVITY_AGENT") != "":
		return "gemini"
	default:
		return "mercury-cli"
	}
}

func (a *App) authContext(parent context.Context, inst discovery.Instance, d time.Duration) (context.Context, context.CancelFunc) {
	ctx := parent
	pairs := make([]string, 0, 8)
	if inst.Token != "" {
		pairs = append(pairs, "authorization", "Bearer "+inst.Token)
	}
	if clientName := a.resolveClientName(); clientName != "" {
		pairs = append(pairs, "x-mercury-client", clientName)
	}
	for k, v := range telemetry.TraceHeaders(parent) {
		pairs = append(pairs, k, v)
	}
	if len(pairs) > 0 {
		ctx = metadata.NewOutgoingContext(ctx, metadata.Pairs(pairs...))
	}
	if a.Timeout > 0 {
		d = a.Timeout
	}
	if d > 0 {
		return context.WithTimeout(ctx, d)
	}
	return context.WithCancel(ctx)
}

func toolTimeout(tool string) time.Duration {
	if spec, ok := catalogue.Find(tool); ok {
		return time.Duration(spec.TimeoutSecs+5) * time.Second
	}
	return time.Duration(catalogue.DefaultTimeoutSecs+5) * time.Second
}

func isLongRunningTool(tool string) bool {
	if spec, ok := catalogue.Find(tool); ok {
		return spec.LongRunning
	}
	return false
}

func isServerPseudoTool(tool string) bool {
	switch tool {
	case "get_server_info", "list_jobs", "get_job", "wait_job":
		return true
	default:
		return false
	}
}

func (a *App) invokeTool(parent context.Context, tool string, args any) (*rpcv1.InvokeToolResponse, error) {
	return a.invokeToolWithBackground(parent, tool, args, a.Background && isLongRunningTool(tool))
}

func (a *App) invokeToolWithBackground(parent context.Context, tool string, args any, background bool) (*rpcv1.InvokeToolResponse, error) {
	client, inst, cleanup, err := a.connect()
	if err != nil {
		if !telemetry.ShouldIgnoreError(err) {
			telemetry.LogWarn(parent, "rpc", fmt.Sprintf("connect to editor for %s failed: %v", tool, err), map[string]string{
				"tool": tool,
			})
		}
		return nil, err
	}
	defer cleanup()

	if isServerPseudoTool(tool) {
		background = false
	}

	var argsJSON string
	switch v := args.(type) {
	case nil:
		argsJSON = "{}"
	case string:
		if strings.TrimSpace(v) == "" {
			argsJSON = "{}"
		} else {
			argsJSON = v
		}
	default:
		raw, err := json.Marshal(v)
		if err != nil {
			return nil, fmt.Errorf("marshal %s args: %w", tool, err)
		}
		argsJSON = string(raw)
	}

	timeout := toolTimeout(tool)
	if background {
		timeout = time.Duration(catalogue.DefaultTimeoutSecs+5) * time.Second
	}
	ctx, cancel := a.authContext(parent, inst, timeout)
	defer cancel()

	resp, err := client.InvokeTool(ctx, &rpcv1.InvokeToolRequest{
		Tool:       tool,
		ArgsJson:   argsJSON,
		Background: background,
	})
	if err != nil {
		if !telemetry.ShouldIgnoreError(err) {
			telemetry.LogError(parent, "rpc", fmt.Sprintf("RPC InvokeTool(%s) failed: %v", tool, err), map[string]string{
				"tool": tool,
			})
		}
		return nil, err
	}
	if !resp.GetOk() {
		var errBody struct {
			Error      string `json:"error"`
			Suggestion string `json:"suggestion"`
		}
		if json.Unmarshal([]byte(resp.GetResultJson()), &errBody) == nil && errBody.Error != "" {
			if a.JSON {
				_, _ = fmt.Fprintln(a.Stdout, prettyJSONString(resp.GetResultJson()))
				return nil, &ToolError{Message: errBody.Error, Suggestion: errBody.Suggestion, AlreadyJSON: true}
			}
			return nil, &ToolError{Message: errBody.Error, Suggestion: errBody.Suggestion}
		}
		if a.JSON {
			_, _ = fmt.Fprintln(a.Stdout, prettyJSONString(resp.GetResultJson()))
			return nil, &ToolError{Message: resp.GetResultJson(), AlreadyJSON: true}
		}
		return nil, errors.New(resp.GetResultJson())
	}
	return resp, nil
}

func (a *App) printBackgroundJob(resp *rpcv1.InvokeToolResponse) error {
	if a.JSON {
		return a.writeRawJSON(resp.GetResultJson())
	}
	fmt.Fprintf(a.Stdout, "Started background job %s (collect with: mercury editor jobs wait %s)\n", resp.GetJobId(), resp.GetJobId())
	return nil
}

func (a *App) invokeAndDecode(parent context.Context, tool string, args any, dst any) (string, error) {
	resp, err := a.invokeTool(parent, tool, args)
	if err != nil {
		return "", err
	}
	if dst != nil {
		if err := json.Unmarshal([]byte(resp.GetResultJson()), dst); err != nil {
			return resp.GetResultJson(), fmt.Errorf("parse %s response: %w", tool, err)
		}
	}
	return resp.GetResultJson(), nil
}

func readJSONInput(inline string, filePath string, stdin io.Reader) (string, error) {
	switch {
	case inline == "-":
		raw, err := io.ReadAll(stdin)
		if err != nil {
			return "", err
		}
		return string(raw), nil
	case strings.HasPrefix(inline, "@"):
		raw, err := os.ReadFile(strings.TrimPrefix(inline, "@"))
		if err != nil {
			return "", err
		}
		return string(raw), nil
	case inline != "":
		return inline, nil
	case filePath == "-":
		raw, err := io.ReadAll(stdin)
		if err != nil {
			return "", err
		}
		return string(raw), nil
	case filePath != "":
		raw, err := os.ReadFile(filePath)
		if err != nil {
			return "", err
		}
		return string(raw), nil
	default:
		return "", nil
	}
}

func parseNodeSelector(pathArg string, uid uint64, uidSet bool) (map[string]any, error) {
	if uidSet && pathArg != "" {
		return nil, errors.New("specify either a node path or --uid, not both")
	}
	if uidSet {
		return map[string]any{"uid": uid}, nil
	}
	if pathArg != "" {
		return map[string]any{"path": pathArg}, nil
	}
	return nil, errors.New("a node path or --uid is required")
}

func parseOpNodeSelector(pathArg string, uid uint64, uidSet bool, alias string) (map[string]any, error) {
	count := 0
	if pathArg != "" {
		count++
	}
	if uidSet {
		count++
	}
	if alias != "" {
		count++
	}
	if count == 0 {
		return nil, errors.New("specify a node path, --uid, or alias")
	}
	if count > 1 {
		return nil, errors.New("specify only one of node path, --uid, or alias")
	}
	if alias != "" {
		return map[string]any{"alias": alias}, nil
	}
	return parseNodeSelector(pathArg, uid, uidSet)
}

func parseFloatList(s string, expected int) ([]float64, error) {
	parts := strings.Split(s, ",")
	if len(parts) != expected {
		return nil, fmt.Errorf("expected %d comma-separated numbers, got %q", expected, s)
	}
	out := make([]float64, expected)
	for i, p := range parts {
		v, err := strconv.ParseFloat(strings.TrimSpace(p), 64)
		if err != nil {
			return nil, fmt.Errorf("invalid number %q: %w", p, err)
		}
		out[i] = v
	}
	return out, nil
}

func parseSetAssignments(pairs []string) (map[string]any, error) {
	out := make(map[string]any, len(pairs))
	for _, pair := range pairs {
		k, rawVal, ok := strings.Cut(pair, "=")
		if !ok || strings.TrimSpace(k) == "" {
			return nil, fmt.Errorf("invalid assignment %q (expected key=value)", pair)
		}
		var val any
		if err := json.Unmarshal([]byte(rawVal), &val); err != nil {
			// Fall back to treating unquoted scalar as string.
			val = rawVal
		}
		out[strings.TrimSpace(k)] = val
	}
	return out, nil
}
