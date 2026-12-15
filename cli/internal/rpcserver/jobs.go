// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package rpcserver

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	rpcv1 "git.smadhur.dev/mercury/cli/gen/mercury/rpc/v1"
	"google.golang.org/grpc/status"
)

const (
	defaultJobTTL   = 10 * time.Minute
	defaultWaitSecs = 50.0
	maxWaitSecs     = 600.0
)

type jobState string

const (
	jobStateRunning jobState = "running"
	jobStateDone    jobState = "done"
	jobStateError   jobState = "error"
)

type bgJob struct {
	id        string
	tool      string
	startedAt time.Time
	done      chan struct{}

	mu         sync.Mutex
	state      jobState
	finishedAt time.Time
	resp       *rpcv1.InvokeToolResponse
	errMsg     string
}

type jobStore struct {
	ttl time.Duration
	now func() time.Time
	seq atomic.Uint64

	mu   sync.Mutex
	jobs map[string]*bgJob
}

func newJobStore(ttl time.Duration) *jobStore {
	if ttl <= 0 {
		ttl = defaultJobTTL
	}
	return &jobStore{
		ttl:  ttl,
		now:  time.Now,
		jobs: make(map[string]*bgJob),
	}
}

func (st *jobStore) nextID() string {
	n := st.seq.Add(1)
	var b [4]byte
	_, _ = rand.Read(b[:])
	return fmt.Sprintf("job-%d-%s", n, hex.EncodeToString(b[:]))
}

// sweepLocked drops jobs whose results have been finished longer than st.ttl.
// Caller must hold st.mu.
func (st *jobStore) sweepLocked(now time.Time) {
	for id, j := range st.jobs {
		j.mu.Lock()
		expired := j.state != jobStateRunning && !j.finishedAt.IsZero() && now.Sub(j.finishedAt) >= st.ttl
		j.mu.Unlock()
		if expired {
			delete(st.jobs, id)
		}
	}
}

func (st *jobStore) start(bgCtx context.Context, tool string, fn func(context.Context) (*rpcv1.InvokeToolResponse, error)) *bgJob {
	now := st.now()
	j := &bgJob{
		id:        st.nextID(),
		tool:      tool,
		startedAt: now,
		done:      make(chan struct{}),
		state:     jobStateRunning,
	}

	st.mu.Lock()
	st.sweepLocked(now)
	st.jobs[j.id] = j
	st.mu.Unlock()

	go func() {
		defer close(j.done)
		resp, err := fn(bgCtx)
		finished := st.now()

		j.mu.Lock()
		j.finishedAt = finished
		if err != nil {
			j.state = jobStateError
			j.errMsg = err.Error()
		} else if resp == nil {
			j.state = jobStateError
			j.errMsg = "tool returned empty response"
		} else {
			j.resp = resp
			if resp.GetOk() {
				j.state = jobStateDone
			} else {
				j.state = jobStateError
			}
		}
		j.mu.Unlock()
	}()

	return j
}

func (st *jobStore) get(id string) (*bgJob, bool) {
	now := st.now()
	st.mu.Lock()
	st.sweepLocked(now)
	j, ok := st.jobs[id]
	st.mu.Unlock()
	return j, ok
}

func (st *jobStore) list() []*bgJob {
	now := st.now()
	st.mu.Lock()
	st.sweepLocked(now)
	out := make([]*bgJob, 0, len(st.jobs))
	for _, j := range st.jobs {
		out = append(out, j)
	}
	st.mu.Unlock()

	sort.Slice(out, func(i, k int) bool {
		if !out[i].startedAt.Equal(out[k].startedAt) {
			return out[i].startedAt.Before(out[k].startedAt)
		}
		return out[i].id < out[k].id
	})
	return out
}

func (j *bgJob) summary(now time.Time) map[string]any {
	j.mu.Lock()
	state := j.state
	finishedAt := j.finishedAt
	resp := j.resp
	errMsg := j.errMsg
	j.mu.Unlock()

	elapsedEnd := now
	if !finishedAt.IsZero() {
		elapsedEnd = finishedAt
	}
	entry := map[string]any{
		"job_id":     j.id,
		"tool":       j.tool,
		"status":     string(state),
		"started_at": j.startedAt.UTC().Format(time.RFC3339Nano),
		"elapsed_ms": elapsedEnd.Sub(j.startedAt).Milliseconds(),
	}
	if !finishedAt.IsZero() {
		entry["finished_at"] = finishedAt.UTC().Format(time.RFC3339Nano)
	}
	if state != jobStateRunning {
		entry["ok"] = state == jobStateDone
		if resp != nil && len(resp.GetImages()) > 0 {
			entry["image_count"] = len(resp.GetImages())
		}
		if errMsg != "" {
			entry["error"] = errMsg
		}
	}
	return entry
}

func (j *bgJob) detailResponse(now time.Time) *rpcv1.InvokeToolResponse {
	j.mu.Lock()
	state := j.state
	finishedAt := j.finishedAt
	resp := j.resp
	errMsg := j.errMsg
	j.mu.Unlock()

	elapsedEnd := now
	if !finishedAt.IsZero() {
		elapsedEnd = finishedAt
	}
	payload := map[string]any{
		"job_id":     j.id,
		"tool":       j.tool,
		"status":     string(state),
		"started_at": j.startedAt.UTC().Format(time.RFC3339Nano),
		"elapsed_ms": elapsedEnd.Sub(j.startedAt).Milliseconds(),
	}
	if !finishedAt.IsZero() {
		payload["finished_at"] = finishedAt.UTC().Format(time.RFC3339Nano)
	}

	var images []*rpcv1.ImagePng
	if state != jobStateRunning {
		payload["ok"] = state == jobStateDone
		if resp != nil {
			if raw := strings.TrimSpace(resp.GetResultJson()); raw != "" {
				if json.Valid([]byte(raw)) {
					payload["result"] = json.RawMessage(raw)
				} else {
					payload["result"] = raw
				}
			}
			images = resp.GetImages()
			if len(images) > 0 {
				payload["image_count"] = len(images)
			}
		}
		if errMsg != "" {
			payload["error"] = errMsg
		}
	}

	raw, _ := json.Marshal(payload)
	return &rpcv1.InvokeToolResponse{
		Ok:         true,
		ResultJson: string(raw),
		Images:     images,
		JobId:      j.id,
	}
}

func (s *Server) handleListJobs() *rpcv1.InvokeToolResponse {
	now := s.jobs.now()
	jobs := s.jobs.list()
	items := make([]map[string]any, 0, len(jobs))
	for _, j := range jobs {
		items = append(items, j.summary(now))
	}
	raw, _ := json.Marshal(map[string]any{"jobs": items})
	return &rpcv1.InvokeToolResponse{
		Ok:         true,
		ResultJson: string(raw),
	}
}

func (s *Server) handleGetJob(argsJSON string) *rpcv1.InvokeToolResponse {
	var args struct {
		JobID string `json:"job_id"`
	}
	if err := json.Unmarshal([]byte(argsJSON), &args); err != nil {
		return toolErrResponse(fmt.Sprintf("invalid get_job arguments: %v", err))
	}
	args.JobID = strings.TrimSpace(args.JobID)
	if args.JobID == "" {
		return toolErrResponse("job_id is required")
	}
	j, ok := s.jobs.get(args.JobID)
	if !ok {
		return toolErrResponse(fmt.Sprintf("unknown or expired job %q", args.JobID))
	}
	return j.detailResponse(s.jobs.now())
}

func (s *Server) handleWaitJob(ctx context.Context, argsJSON string) (*rpcv1.InvokeToolResponse, error) {
	var args struct {
		JobID   string   `json:"job_id"`
		MaxSecs *float64 `json:"max_secs"`
	}
	if err := json.Unmarshal([]byte(argsJSON), &args); err != nil {
		return toolErrResponse(fmt.Sprintf("invalid wait_job arguments: %v", err)), nil
	}
	args.JobID = strings.TrimSpace(args.JobID)
	if args.JobID == "" {
		return toolErrResponse("job_id is required"), nil
	}

	maxSecs := defaultWaitSecs
	if args.MaxSecs != nil {
		maxSecs = *args.MaxSecs
	}
	if maxSecs < 0 || maxSecs > maxWaitSecs {
		return toolErrResponse(fmt.Sprintf("max_secs must be between 0 and %.0f", maxWaitSecs)), nil
	}

	j, ok := s.jobs.get(args.JobID)
	if !ok {
		return toolErrResponse(fmt.Sprintf("unknown or expired job %q", args.JobID)), nil
	}

	if maxSecs == 0 {
		return j.detailResponse(s.jobs.now()), nil
	}

	waitDur := time.Duration(maxSecs * float64(time.Second))
	timer := time.NewTimer(waitDur)
	defer timer.Stop()

	select {
	case <-j.done:
		return j.detailResponse(s.jobs.now()), nil
	case <-timer.C:
		return j.detailResponse(s.jobs.now()), nil
	case <-ctx.Done():
		return nil, status.FromContextError(ctx.Err()).Err()
	}
}

func toolErrResponse(msg string) *rpcv1.InvokeToolResponse {
	raw, _ := json.Marshal(map[string]any{"error": msg})
	return &rpcv1.InvokeToolResponse{
		Ok:         false,
		ResultJson: string(raw),
	}
}
