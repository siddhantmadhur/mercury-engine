// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package rpcserver hosts the Mercury Editor gRPC server (EditorService),
// enforcing bearer-token authentication and forwarding tool and resource calls
// to the C++ ToolHost via the Host interface.
package rpcserver

import (
	"context"
	"crypto/subtle"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"strings"
	"sync"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"git.smadhur.dev/mercury/cli/internal/catalogue"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/metadata"
	"google.golang.org/grpc/status"
)

// MaxMessageBytes raises the gRPC message limit from 4 MiB to 64 MiB so
// high/max-resolution PNG viewport captures transfer cleanly without chunking.
const MaxMessageBytes = 64 * 1024 * 1024

const (
	resourcesListTool = "__resources/list"
	resourcesReadTool = "__resources/read"
)

// ImagePng is one captured PNG image returned by a tool.
type ImagePng struct {
	Data  []byte
	Label string
}

// Reply is the result of one Host invocation.
type Reply struct {
	OK         bool
	ResultJSON string
	Images     []ImagePng
}

// Host abstracts the C++ editor tool host. Invoke must be safe to call from
// any goroutine and must complete replyCh exactly once (or leave it open until
// timeout/shutdown).
type Host interface {
	Invoke(tool string, argsJSON string, replyCh chan<- Reply)
}

// ContextHost is an optional Host extension that receives a call-scoped context
// canceled when the RPC completes, times out, or is canceled by the caller.
type ContextHost interface {
	InvokeContext(ctx context.Context, tool string, argsJSON string, replyCh chan<- Reply)
}

type clientContextKey struct{}

// WithClient returns a context carrying the calling RPC client identity.
func WithClient(ctx context.Context, client string) context.Context {
	return context.WithValue(ctx, clientContextKey{}, client)
}

// ClientFromContext returns the calling RPC client identity stored on ctx, or
// empty string if none was attached.
func ClientFromContext(ctx context.Context) string {
	if ctx == nil {
		return ""
	}
	if v, ok := ctx.Value(clientContextKey{}).(string); ok {
		return v
	}
	return ""
}

func incomingClient(ctx context.Context) string {
	if md, ok := metadata.FromIncomingContext(ctx); ok {
		if vals := md.Get("x-mercury-client"); len(vals) > 0 {
			if c := strings.TrimSpace(vals[0]); c != "" {
				return c
			}
		}
	}
	return "unknown"
}

// Config configures a Server instance.
type Config struct {
	Port                uint16
	ReadOnly            bool
	Token               string
	EditorVersion       string
	PID                 uint32
	ProjectName         string
	ProjectRoot         string
	ToolTimeoutOverride time.Duration // Test-only override; 0 uses per-tool defaults.
	JobTTL              time.Duration // Test-only override; 0 defaults to 10 minutes.
}

// Server owns a running gRPC EditorService listener on 127.0.0.1.
type Server struct {
	rpcv1.UnimplementedEditorServiceServer

	host          Host
	token         string
	editorVersion string
	pid           uint32
	endpoint      string
	timeoutOver   time.Duration
	jobs          *jobStore
	bgCtx         context.Context
	bgCancel      context.CancelFunc

	mu          sync.RWMutex
	readOnly    bool
	projectName string
	projectRoot string

	listener   net.Listener
	grpcServer *grpc.Server
	serveDone  chan struct{}
	stopOnce   sync.Once
}

// Start binds 127.0.0.1:<cfg.Port> and starts serving EditorService requests.
// Refuses to start if cfg.Token is empty.
func Start(cfg Config, host Host) (*Server, error) {
	if cfg.Token == "" {
		return nil, errors.New("the RPC server refuses to start without a bearer token")
	}
	if host == nil {
		return nil, errors.New("host must not be nil")
	}

	lis, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", cfg.Port))
	if err != nil {
		return nil, err
	}

	addr := lis.Addr().(*net.TCPAddr)
	endpoint := fmt.Sprintf("http://127.0.0.1:%d", addr.Port)

	bgCtx, bgCancel := context.WithCancel(context.Background())
	s := &Server{
		host:          host,
		token:         cfg.Token,
		editorVersion: cfg.EditorVersion,
		pid:           cfg.PID,
		endpoint:      endpoint,
		timeoutOver:   cfg.ToolTimeoutOverride,
		jobs:          newJobStore(cfg.JobTTL),
		bgCtx:         bgCtx,
		bgCancel:      bgCancel,
		readOnly:      cfg.ReadOnly,
		projectName:   cfg.ProjectName,
		projectRoot:   cfg.ProjectRoot,
		listener:      lis,
		serveDone:     make(chan struct{}),
	}

	s.grpcServer = grpc.NewServer(
		grpc.MaxRecvMsgSize(MaxMessageBytes),
		grpc.MaxSendMsgSize(MaxMessageBytes),
		grpc.UnaryInterceptor(s.unaryAuthInterceptor),
		grpc.StreamInterceptor(s.streamAuthInterceptor),
	)
	rpcv1.RegisterEditorServiceServer(s.grpcServer, s)

	go func() {
		defer close(s.serveDone)
		_ = s.grpcServer.Serve(lis)
	}()

	return s, nil
}

// Endpoint returns the bound http://127.0.0.1:<port> URL.
func (s *Server) Endpoint() string {
	return s.endpoint
}

// UpdateMetadata updates live server metadata reported by GetServerInfo.
func (s *Server) UpdateMetadata(projectName, projectRoot string, readOnly bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.projectName = projectName
	s.projectRoot = projectRoot
	s.readOnly = readOnly
}

// Stop shuts down the gRPC server, giving in-flight RPCs up to 500ms before
// forcing termination so editor shutdown never blocks indefinitely.
func (s *Server) Stop() {
	s.stopOnce.Do(func() {
		s.bgCancel()
		done := make(chan struct{})
		go func() {
			s.grpcServer.GracefulStop()
			close(done)
		}()
		select {
		case <-done:
		case <-time.After(500 * time.Millisecond):
			s.grpcServer.Stop()
		}
		_ = s.listener.Close()
		<-s.serveDone
	})
}

func (s *Server) checkAuth(ctx context.Context) error {
	md, ok := metadata.FromIncomingContext(ctx)
	if !ok {
		return status.Error(codes.Unauthenticated, "missing authorization metadata")
	}
	vals := md.Get("authorization")
	if len(vals) == 0 {
		return status.Error(codes.Unauthenticated, "missing authorization header")
	}
	expected := "Bearer " + s.token
	if subtle.ConstantTimeCompare([]byte(vals[0]), []byte(expected)) != 1 {
		return status.Error(codes.Unauthenticated, "invalid bearer token")
	}
	return nil
}

func (s *Server) unaryAuthInterceptor(
	ctx context.Context,
	req any,
	_ *grpc.UnaryServerInfo,
	handler grpc.UnaryHandler,
) (any, error) {
	if err := s.checkAuth(ctx); err != nil {
		return nil, err
	}
	return handler(ctx, req)
}

func (s *Server) streamAuthInterceptor(
	srv any,
	ss grpc.ServerStream,
	_ *grpc.StreamServerInfo,
	handler grpc.StreamHandler,
) error {
	if err := s.checkAuth(ss.Context()); err != nil {
		return err
	}
	return handler(srv, ss)
}

func (s *Server) version() string {
	if s.editorVersion != "" {
		return s.editorVersion
	}
	return "0.1.0"
}

func (s *Server) isReadOnly() bool {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.readOnly
}

func (s *Server) serverInfoPayload() *rpcv1.ServerInfoResponse {
	s.mu.RLock()
	readOnly := s.readOnly
	projName := s.projectName
	projRoot := s.projectRoot
	s.mu.RUnlock()

	return &rpcv1.ServerInfoResponse{
		Version:     s.version(),
		Endpoint:    s.endpoint,
		ReadOnly:    readOnly,
		ToolCount:   uint32(len(catalogue.All())),
		Pid:         s.pid,
		ProjectName: projName,
		ProjectRoot: projRoot,
	}
}

func (s *Server) invokeHost(ctx context.Context, tool, argsJSON string, timeout time.Duration) (Reply, error) {
	if s.timeoutOver > 0 {
		timeout = s.timeoutOver
	}
	if deadline, ok := ctx.Deadline(); ok {
		if rem := time.Until(deadline); rem < timeout {
			timeout = rem
		}
	}
	if timeout <= 0 {
		return Reply{}, status.Error(codes.DeadlineExceeded, "editor did not respond")
	}

	replyCh := make(chan Reply, 1)
	callCtx, cancelCall := context.WithTimeout(ctx, timeout)
	defer cancelCall()

	if ctxHost, ok := s.host.(ContextHost); ok {
		ctxHost.InvokeContext(callCtx, tool, argsJSON, replyCh)
	} else {
		s.host.Invoke(tool, argsJSON, replyCh)
	}

	timer := time.NewTimer(timeout)
	defer timer.Stop()

	select {
	case reply, ok := <-replyCh:
		if !ok {
			return Reply{}, status.Error(codes.Unavailable, "editor did not respond")
		}
		return reply, nil
	case <-timer.C:
		return Reply{}, status.Error(codes.DeadlineExceeded, "editor did not respond")
	case <-ctx.Done():
		return Reply{}, status.FromContextError(ctx.Err()).Err()
	}
}

func (s *Server) Ping(ctx context.Context, _ *rpcv1.PingRequest) (*rpcv1.PingResponse, error) {
	reply, err := s.invokeHost(ctx, "ping", "{}", time.Duration(catalogue.DefaultTimeoutSecs)*time.Second)
	if err != nil {
		return nil, err
	}
	if !reply.OK {
		return nil, status.Errorf(codes.Internal, "ping failed: %s", reply.ResultJSON)
	}
	var payload struct {
		Pong          bool   `json:"pong"`
		EditorVersion string `json:"editor_version"`
	}
	if err := json.Unmarshal([]byte(reply.ResultJSON), &payload); err != nil {
		return nil, status.Errorf(codes.Internal, "invalid ping JSON: %v", err)
	}
	return &rpcv1.PingResponse{
		Pong:          payload.Pong,
		EditorVersion: payload.EditorVersion,
	}, nil
}

func (s *Server) GetServerInfo(_ context.Context, _ *rpcv1.GetServerInfoRequest) (*rpcv1.ServerInfoResponse, error) {
	return s.serverInfoPayload(), nil
}

func (s *Server) ListTools(_ context.Context, _ *rpcv1.ListToolsRequest) (*rpcv1.ListToolsResponse, error) {
	specs := catalogue.All()
	out := make([]*rpcv1.ToolInfo, 0, len(specs))
	for _, spec := range specs {
		out = append(out, &rpcv1.ToolInfo{
			Name:            spec.Name,
			Description:     spec.Description,
			Mode:            string(spec.Mode),
			TimeoutSecs:     spec.TimeoutSecs,
			InputSchemaJson: spec.InputSchemaJSON,
		})
	}
	return &rpcv1.ListToolsResponse{Tools: out}, nil
}

func (s *Server) InvokeTool(ctx context.Context, req *rpcv1.InvokeToolRequest) (*rpcv1.InvokeToolResponse, error) {
	name := req.GetTool()
	if strings.HasPrefix(name, "__") {
		return nil, status.Errorf(codes.InvalidArgument, "unknown tool %q", name)
	}

	argsJSON := req.GetArgsJson()
	if strings.TrimSpace(argsJSON) == "" {
		argsJSON = "{}"
	}

	switch name {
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
		return &rpcv1.InvokeToolResponse{
			Ok:         true,
			ResultJson: string(raw),
		}, nil
	case "list_jobs":
		return s.handleListJobs(), nil
	case "get_job":
		return s.handleGetJob(argsJSON), nil
	case "wait_job":
		return s.handleWaitJob(ctx, argsJSON)
	case "batch":
		return s.handleBatch(ctx, incomingClient(ctx), argsJSON, req.GetBackground())
	}

	spec, ok := catalogue.Find(name)
	if !ok {
		return nil, status.Errorf(codes.InvalidArgument, "unknown tool %q", name)
	}

	if s.isReadOnly() && !spec.IsReadOnly() {
		return &rpcv1.InvokeToolResponse{
			Ok:         false,
			ResultJson: `{"error":"read-only mode"}`,
		}, nil
	}

	clientName := incomingClient(ctx)

	if req.GetBackground() {
		j := s.jobs.start(s.bgCtx, spec.Name, func(bgCtx context.Context) (*rpcv1.InvokeToolResponse, error) {
			return s.runTool(WithClient(bgCtx, clientName), spec, argsJSON)
		})
		raw, _ := json.Marshal(map[string]any{
			"job_id": j.id,
			"tool":   spec.Name,
			"status": string(jobStateRunning),
		})
		return &rpcv1.InvokeToolResponse{
			Ok:         true,
			ResultJson: string(raw),
			JobId:      j.id,
		}, nil
	}

	return s.runTool(WithClient(ctx, clientName), spec, argsJSON)
}

func (s *Server) runTool(ctx context.Context, spec catalogue.ToolSpec, argsJSON string) (*rpcv1.InvokeToolResponse, error) {
	timeout := time.Duration(spec.TimeoutSecs) * time.Second
	reply, err := s.invokeHost(ctx, spec.Name, argsJSON, timeout)
	if err != nil {
		// Preserve structured tool-timeout response when the internal tool deadline
		// fires while the caller context is still active; propagate cancellations,
		// caller deadlines, and transport/shutdown errors as real gRPC statuses.
		if ctx.Err() == nil && status.Code(err) == codes.DeadlineExceeded {
			return &rpcv1.InvokeToolResponse{
				Ok:         false,
				ResultJson: `{"error":"editor did not respond"}`,
			}, nil
		}
		return nil, err
	}

	images := make([]*rpcv1.ImagePng, 0, len(reply.Images))
	for _, img := range reply.Images {
		images = append(images, &rpcv1.ImagePng{
			Data:  img.Data,
			Label: img.Label,
		})
	}
	return &rpcv1.InvokeToolResponse{
		Ok:         reply.OK,
		ResultJson: reply.ResultJSON,
		Images:     images,
	}, nil
}

func (s *Server) ListResources(ctx context.Context, _ *rpcv1.ListResourcesRequest) (*rpcv1.ListResourcesResponse, error) {
	timeout := time.Duration(catalogue.DefaultTimeoutSecs) * time.Second
	reply, err := s.invokeHost(ctx, resourcesListTool, "{}", timeout)
	if err != nil {
		return nil, err
	}
	if !reply.OK {
		return nil, status.Errorf(codes.Internal, "%s failed: %s", resourcesListTool, reply.ResultJSON)
	}
	var payload struct {
		Resources []struct {
			URI         string `json:"uri"`
			Name        string `json:"name"`
			MimeType    string `json:"mimeType"`
			Description string `json:"description"`
		} `json:"resources"`
		Templates []struct {
			URITemplate string `json:"uriTemplate"`
			Name        string `json:"name"`
			MimeType    string `json:"mimeType"`
		} `json:"templates"`
	}
	if err := json.Unmarshal([]byte(reply.ResultJSON), &payload); err != nil {
		return nil, status.Errorf(codes.Internal, "invalid %s JSON: %v", resourcesListTool, err)
	}

	resp := &rpcv1.ListResourcesResponse{
		Resources: make([]*rpcv1.ResourceInfo, 0, len(payload.Resources)),
		Templates: make([]*rpcv1.ResourceTemplateInfo, 0, len(payload.Templates)),
	}
	for _, r := range payload.Resources {
		resp.Resources = append(resp.Resources, &rpcv1.ResourceInfo{
			Uri:         r.URI,
			Name:        r.Name,
			MimeType:    r.MimeType,
			Description: r.Description,
		})
	}
	for _, t := range payload.Templates {
		resp.Templates = append(resp.Templates, &rpcv1.ResourceTemplateInfo{
			UriTemplate: t.URITemplate,
			Name:        t.Name,
			MimeType:    t.MimeType,
		})
	}
	return resp, nil
}

func (s *Server) ReadResource(ctx context.Context, req *rpcv1.ReadResourceRequest) (*rpcv1.ReadResourceResponse, error) {
	argsBytes, _ := json.Marshal(map[string]string{"uri": req.GetUri()})
	timeout := time.Duration(catalogue.DefaultTimeoutSecs) * time.Second
	reply, err := s.invokeHost(ctx, resourcesReadTool, string(argsBytes), timeout)
	if err != nil {
		return nil, err
	}
	if !reply.OK {
		var errPayload struct {
			Error      string `json:"error"`
			Suggestion string `json:"suggestion"`
		}
		if json.Unmarshal([]byte(reply.ResultJSON), &errPayload) == nil && errPayload.Error != "" {
			if errPayload.Suggestion != "" {
				return nil, status.Errorf(codes.NotFound, "%s (did you mean %q?)", errPayload.Error, errPayload.Suggestion)
			}
			return nil, status.Error(codes.NotFound, errPayload.Error)
		}
		return nil, status.Errorf(codes.Internal, "%s failed: %s", resourcesReadTool, reply.ResultJSON)
	}

	var payload struct {
		Contents []struct {
			URI      string `json:"uri"`
			MimeType string `json:"mimeType"`
			Text     string `json:"text"`
		} `json:"contents"`
	}
	if err := json.Unmarshal([]byte(reply.ResultJSON), &payload); err != nil {
		return nil, status.Errorf(codes.Internal, "invalid %s JSON: %v", resourcesReadTool, err)
	}
	resp := &rpcv1.ReadResourceResponse{
		Contents: make([]*rpcv1.ResourceContent, 0, len(payload.Contents)),
	}
	for _, c := range payload.Contents {
		resp.Contents = append(resp.Contents, &rpcv1.ResourceContent{
			Uri:      c.URI,
			MimeType: c.MimeType,
			Text:     c.Text,
		})
	}
	return resp, nil
}

func (s *Server) StreamConsole(req *rpcv1.StreamConsoleRequest, stream grpc.ServerStreamingServer[rpcv1.ConsoleEntry]) error {
	var cursor *uint64
	if req.Cursor != nil {
		v := *req.Cursor
		cursor = &v
	}
	return s.streamLogTool(stream.Context(), "read_console", func() map[string]any {
		args := map[string]any{"limit": 200}
		if cursor != nil {
			args["cursor"] = *cursor
		}
		if req.GetMinLevel() != "" {
			args["min_level"] = req.GetMinLevel()
		}
		return args
	}, &cursor, stream.Send)
}

func (s *Server) StreamPlayLogs(req *rpcv1.StreamPlayLogsRequest, stream grpc.ServerStreamingServer[rpcv1.ConsoleEntry]) error {
	var cursor *uint64
	if req.Cursor != nil {
		v := *req.Cursor
		cursor = &v
	}
	return s.streamLogTool(stream.Context(), "play_logs", func() map[string]any {
		args := map[string]any{"limit": 200}
		if cursor != nil {
			args["cursor"] = *cursor
		}
		if len(req.GetLevels()) > 0 {
			args["levels"] = req.GetLevels()
		}
		return args
	}, &cursor, stream.Send)
}

func (s *Server) streamLogTool(
	ctx context.Context,
	tool string,
	buildArgs func() map[string]any,
	cursor **uint64,
	send func(*rpcv1.ConsoleEntry) error,
) error {
	timeout := time.Duration(catalogue.DefaultTimeoutSecs) * time.Second
	for {
		if ctx.Err() != nil {
			return nil
		}
		rawArgs, _ := json.Marshal(buildArgs())
		reply, err := s.invokeHost(ctx, tool, string(rawArgs), timeout)
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		if !reply.OK {
			// If the editor restarted and cursor is ahead of latest_cursor, reset cursor.
			if *cursor != nil && strings.Contains(reply.ResultJSON, "cursor") {
				*cursor = nil
				continue
			}
			return status.Errorf(codes.Internal, "%s failed: %s", tool, reply.ResultJSON)
		}

		var page struct {
			Entries []struct {
				Seq    uint64 `json:"seq"`
				Level  string `json:"level"`
				Source string `json:"source"`
				Text   string `json:"text"`
			} `json:"entries"`
			NextCursor uint64 `json:"next_cursor"`
			Truncated  bool   `json:"truncated"`
		}
		if err := json.Unmarshal([]byte(reply.ResultJSON), &page); err != nil {
			return status.Errorf(codes.Internal, "invalid %s JSON: %v", tool, err)
		}
		for _, e := range page.Entries {
			if err := send(&rpcv1.ConsoleEntry{
				Seq:    e.Seq,
				Level:  e.Level,
				Source: e.Source,
				Text:   e.Text,
			}); err != nil {
				return err
			}
		}
		next := page.NextCursor
		*cursor = &next

		if page.Truncated {
			continue
		}

		timer := time.NewTimer(100 * time.Millisecond)
		select {
		case <-ctx.Done():
			timer.Stop()
			return nil
		case <-timer.C:
		}
	}
}
