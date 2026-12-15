// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Package main builds the C-archive (libmercury_rpc.a + libmercury_rpc.h)
// linked into mercury_editor so C++ hosts the Go gRPC server directly.
package main

/*
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct MercuryRpcImage {
	const uint8_t* data;
	size_t data_len;
	const char* label;
} MercuryRpcImage;

typedef void (*MercuryRpcInvokeFn)(
	void* user_data,
	uint64_t reply_id,
	const char* client,
	size_t client_len,
	const char* tool,
	size_t tool_len,
	const char* args_json,
	size_t args_len
);

static inline void mercury_rpc_call_invoke(
	MercuryRpcInvokeFn fn,
	void* user_data,
	uint64_t reply_id,
	const char* client,
	size_t client_len,
	const char* tool,
	size_t tool_len,
	const char* args_json,
	size_t args_len) {
	fn(user_data, reply_id, client, client_len, tool, tool_len, args_json, args_len);
}
*/
import "C"

import (
	"context"
	"encoding/json"
	"math"
	"sync"
	"sync/atomic"
	"time"
	"unsafe"

	"git.smadhur.dev/mercury/cli/internal/macospack"
	"git.smadhur.dev/mercury/cli/internal/rpcserver"
)

const maxPendingReplyAge = 15 * time.Minute

type cHost struct {
	serverHandle uint64
	userData     unsafe.Pointer
	invokeFn     C.MercuryRpcInvokeFn
}

type pendingReply struct {
	serverHandle uint64
	ch           chan<- rpcserver.Reply
	createdAt    time.Time
	stopCleanup  func() bool
}

var (
	nextServerHandle atomic.Uint64
	nextReplyID      atomic.Uint64

	serversMu sync.Mutex
	servers   = make(map[uint64]*rpcserver.Server)

	repliesMu sync.Mutex
	replies   = make(map[uint64]pendingReply)
)

func goStringPtr(p *C.char) string {
	if p == nil {
		return ""
	}
	return C.GoString(p)
}

func sizeFitsCInt(n uint64) bool {
	return n <= math.MaxInt32
}

func pruneExpiredRepliesLocked(now time.Time) {
	for id, pending := range replies {
		if now.Sub(pending.createdAt) > maxPendingReplyAge {
			if pending.stopCleanup != nil {
				pending.stopCleanup()
			}
			delete(replies, id)
		}
	}
}

func registerPendingReply(ctx context.Context, serverHandle uint64, replyCh chan<- rpcserver.Reply, now time.Time) uint64 {
	id := nextReplyID.Add(1)
	repliesMu.Lock()
	pruneExpiredRepliesLocked(now)
	replies[id] = pendingReply{
		serverHandle: serverHandle,
		ch:           replyCh,
		createdAt:    now,
	}
	repliesMu.Unlock()

	if ctx != nil && ctx.Done() != nil {
		stop := context.AfterFunc(ctx, func() {
			repliesMu.Lock()
			delete(replies, id)
			repliesMu.Unlock()
		})
		repliesMu.Lock()
		if pending, ok := replies[id]; ok {
			pending.stopCleanup = stop
			replies[id] = pending
		} else {
			stop()
		}
		repliesMu.Unlock()
	}
	return id
}

func (h *cHost) Invoke(tool string, argsJSON string, replyCh chan<- rpcserver.Reply) {
	h.InvokeContext(context.Background(), tool, argsJSON, replyCh)
}

func (h *cHost) InvokeContext(ctx context.Context, tool string, argsJSON string, replyCh chan<- rpcserver.Reply) {
	id := registerPendingReply(ctx, h.serverHandle, replyCh, time.Now())

	client := rpcserver.ClientFromContext(ctx)
	cClient := C.CString(client)
	cTool := C.CString(tool)
	cArgs := C.CString(argsJSON)
	defer C.free(unsafe.Pointer(cClient))
	defer C.free(unsafe.Pointer(cTool))
	defer C.free(unsafe.Pointer(cArgs))

	C.mercury_rpc_call_invoke(
		h.invokeFn,
		h.userData,
		C.uint64_t(id),
		cClient,
		C.size_t(len(client)),
		cTool,
		C.size_t(len(tool)),
		cArgs,
		C.size_t(len(argsJSON)),
	)
}

//export MercuryRpcStartServer
func MercuryRpcStartServer(
	port C.uint16_t,
	readOnly C.int,
	token *C.char,
	editorVersion *C.char,
	pid C.uint32_t,
	projectName *C.char,
	projectRoot *C.char,
	userData unsafe.Pointer,
	invokeFn C.MercuryRpcInvokeFn,
	errOut **C.char,
) C.uint64_t {
	if invokeFn == nil {
		if errOut != nil {
			*errOut = C.CString("invoke callback must not be null")
		}
		return 0
	}

	handle := nextServerHandle.Add(1)
	host := &cHost{
		serverHandle: handle,
		userData:     userData,
		invokeFn:     invokeFn,
	}

	cfg := rpcserver.Config{
		Port:          uint16(port),
		ReadOnly:      readOnly != 0,
		Token:         goStringPtr(token),
		EditorVersion: goStringPtr(editorVersion),
		PID:           uint32(pid),
		ProjectName:   goStringPtr(projectName),
		ProjectRoot:   goStringPtr(projectRoot),
	}

	srv, err := rpcserver.Start(cfg, host)
	if err != nil {
		if errOut != nil {
			*errOut = C.CString(err.Error())
		}
		return 0
	}

	serversMu.Lock()
	servers[handle] = srv
	serversMu.Unlock()
	return C.uint64_t(handle)
}

//export MercuryRpcUpdateMetadata
func MercuryRpcUpdateMetadata(
	handle C.uint64_t,
	projectName *C.char,
	projectRoot *C.char,
	readOnly C.int,
) {
	serversMu.Lock()
	srv := servers[uint64(handle)]
	serversMu.Unlock()
	if srv == nil {
		return
	}
	srv.UpdateMetadata(goStringPtr(projectName), goStringPtr(projectRoot), readOnly != 0)
}

//export MercuryRpcStopServer
func MercuryRpcStopServer(handle C.uint64_t) {
	h := uint64(handle)
	if h == 0 {
		return
	}
	serversMu.Lock()
	srv := servers[h]
	delete(servers, h)
	serversMu.Unlock()

	// Close any pending reply channels for this server so waiting RPCs finish cleanly.
	repliesMu.Lock()
	for id, pending := range replies {
		if pending.serverHandle == h {
			if pending.stopCleanup != nil {
				pending.stopCleanup()
			}
			close(pending.ch)
			delete(replies, id)
		}
	}
	repliesMu.Unlock()

	if srv != nil {
		srv.Stop()
	}
}

//export MercuryRpcServerUrl
func MercuryRpcServerUrl(handle C.uint64_t) *C.char {
	serversMu.Lock()
	srv := servers[uint64(handle)]
	serversMu.Unlock()
	if srv == nil {
		return nil
	}
	return C.CString(srv.Endpoint())
}

//export MercuryRpcCompleteReply
func MercuryRpcCompleteReply(
	replyID C.uint64_t,
	ok C.int,
	resultJSON *C.char,
	resultLen C.size_t,
	images *C.MercuryRpcImage,
	imageCount C.size_t,
) {
	id := uint64(replyID)
	repliesMu.Lock()
	pending, found := replies[id]
	if found {
		if pending.stopCleanup != nil {
			pending.stopCleanup()
		}
		delete(replies, id)
	}
	repliesMu.Unlock()

	if !found {
		return
	}

	var resStr string
	if resultJSON != nil && resultLen > 0 {
		if !sizeFitsCInt(uint64(resultLen)) {
			pending.ch <- rpcserver.Reply{
				OK:         false,
				ResultJSON: `{"error":"reply result exceeds maximum supported length"}`,
			}
			return
		}
		resStr = C.GoStringN(resultJSON, C.int(resultLen))
	} else if resultJSON != nil {
		resStr = goStringPtr(resultJSON)
	}

	var imgs []rpcserver.ImagePng
	if images != nil && imageCount > 0 {
		if !sizeFitsCInt(uint64(imageCount)) {
			pending.ch <- rpcserver.Reply{
				OK:         false,
				ResultJSON: `{"error":"reply image count exceeds maximum supported limit"}`,
			}
			return
		}
		count := int(imageCount)
		slice := unsafe.Slice(images, count)
		imgs = make([]rpcserver.ImagePng, count)
		for i := 0; i < count; i++ {
			var data []byte
			if slice[i].data != nil && slice[i].data_len > 0 {
				if !sizeFitsCInt(uint64(slice[i].data_len)) {
					pending.ch <- rpcserver.Reply{
						OK:         false,
						ResultJSON: `{"error":"reply image data exceeds maximum supported length"}`,
					}
					return
				}
				data = C.GoBytes(unsafe.Pointer(slice[i].data), C.int(slice[i].data_len))
			}
			imgs[i] = rpcserver.ImagePng{
				Data:  data,
				Label: goStringPtr(slice[i].label),
			}
		}
	}

	pending.ch <- rpcserver.Reply{
		OK:         ok != 0,
		ResultJSON: resStr,
		Images:     imgs,
	}
}

//export MercuryRpcPackageMacOS
func MercuryRpcPackageMacOS(
	requestJSON *C.char,
	resultJSONOut **C.char,
	errOut **C.char,
) C.int {
	if resultJSONOut != nil {
		*resultJSONOut = nil
	}
	if errOut != nil {
		*errOut = nil
	}
	if requestJSON == nil {
		if errOut != nil {
			*errOut = C.CString("request JSON must not be null")
		}
		return 0
	}

	var opts macospack.Options
	if err := json.Unmarshal([]byte(goStringPtr(requestJSON)), &opts); err != nil {
		if errOut != nil {
			*errOut = C.CString(err.Error())
		}
		return 0
	}

	res, err := macospack.Package(opts)
	if err != nil {
		if errOut != nil {
			*errOut = C.CString(err.Error())
		}
		return 0
	}

	encoded, err := json.Marshal(res)
	if err != nil {
		if errOut != nil {
			*errOut = C.CString(err.Error())
		}
		return 0
	}
	if resultJSONOut != nil {
		*resultJSONOut = C.CString(string(encoded))
	}
	return 1
}

//export MercuryRpcFreeString
func MercuryRpcFreeString(s *C.char) {
	if s != nil {
		C.free(unsafe.Pointer(s))
	}
}

func main() {}
