// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package main

import (
	"context"
	"math"
	"testing"
	"time"

	"git.smadhur.dev/mercury/cli/internal/rpcserver"
)

func TestSizeFitsCInt(t *testing.T) {
	if !sizeFitsCInt(0) || !sizeFitsCInt(math.MaxInt32) {
		t.Fatal("expected values up to MaxInt32 to fit C.int")
	}
	if sizeFitsCInt(uint64(math.MaxInt32) + 1) {
		t.Fatal("expected value > MaxInt32 to be rejected")
	}
}

func TestRegisterPendingReplyCleanupOnCancelAndExpiry(t *testing.T) {
	// Reset global replies map for isolation.
	repliesMu.Lock()
	replies = make(map[uint64]pendingReply)
	repliesMu.Unlock()

	ctx, cancel := context.WithCancel(context.Background())
	ch := make(chan rpcserver.Reply, 1)
	now := time.Now()

	id := registerPendingReply(ctx, 1, ch, now)
	repliesMu.Lock()
	_, present := replies[id]
	repliesMu.Unlock()
	if !present {
		t.Fatalf("expected reply %d to be registered", id)
	}

	cancel()
	deadline := time.Now().Add(time.Second)
	for {
		repliesMu.Lock()
		_, stillPresent := replies[id]
		repliesMu.Unlock()
		if !stillPresent {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("expected reply %d to be removed after context cancellation", id)
		}
		time.Sleep(5 * time.Millisecond)
	}

	// Entries older than maxPendingReplyAge are pruned on subsequent registrations.
	staleID := registerPendingReply(context.Background(), 2, ch, now.Add(-maxPendingReplyAge-time.Minute))
	freshID := registerPendingReply(context.Background(), 2, ch, now)

	repliesMu.Lock()
	_, staleExists := replies[staleID]
	_, freshExists := replies[freshID]
	delete(replies, freshID)
	repliesMu.Unlock()

	if staleExists {
		t.Fatalf("expected stale reply %d to be pruned", staleID)
	}
	if !freshExists {
		t.Fatalf("expected fresh reply %d to remain", freshID)
	}
}
