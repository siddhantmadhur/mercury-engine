// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * consent_broker.h
 *
 * Manages pending per-client connection approvals (B1) and pending edit review
 * cards (B2) for the local RPC host.
 *
 * Kept plain C++ (no nlohmann/json in this header) because editor_scene.h is
 * installed in the SDK.
 */
#ifndef MERCURY_EDITOR_RPC_CONSENT_BROKER_H
#define MERCURY_EDITOR_RPC_CONSENT_BROKER_H

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "editor_settings.h"

namespace Mercury::rpc {

struct PendingApprovalInfo {
  uint64_t id = 0;
  std::string client;
  std::string first_tool;
  std::string project_root;
  std::string created_at;
  size_t waiting_calls = 0;
};

struct PendingReviewInfo {
  uint64_t id = 0;
  std::string client;
  std::string tool;
  std::string summary;
  std::string diff_json;
  std::string created_at;
};

class ConsentBroker {
 public:
  using ApprovalCallback = std::function<void(RpcClientScope)>;
  using TimeoutCallback = std::function<void(std::string)>;
  using ReviewAcceptCallback = std::function<void()>;
  using ReviewRejectCallback = std::function<void(std::string)>;

  ConsentBroker() = default;

  // Parks a call from an unknown client until the user approves/denies or
  // `timeout_secs` elapses. Concurrent calls from the same client attach to
  // the same pending approval card.
  uint64_t RequestApproval(std::string client, std::string tool,
                           std::string project_root, int timeout_secs,
                           ApprovalCallback on_decided,
                           TimeoutCallback on_timeout);

  // User answered a pending approval prompt in the editor. Wakes all currently
  // waiting calls for `client` with `scope`.
  bool ResolveApproval(const std::string& client, RpcClientScope scope);

  // Parks a validated edit (`apply_scene_operations` or
  // `create_or_update_asset`) for user review.
  uint64_t RequestReview(std::string client, std::string tool,
                         std::string summary, std::string diff_json,
                         int timeout_secs, ReviewAcceptCallback on_accept,
                         ReviewRejectCallback on_reject,
                         TimeoutCallback on_timeout);

  // User clicked Accept or Reject (with optional note) on review `review_id`.
  bool ResolveReview(uint64_t review_id, bool accepted, std::string note = {});

  // Expires timed-out approval waiters and pending reviews. Call from the
  // editor frame tick / async tick.
  void Tick();

  // Fails all parked approvals and reviews (e.g. on project close / shutdown).
  void FailAll(const std::string& reason);

  std::vector<PendingApprovalInfo> PendingApprovals() const;
  std::vector<PendingReviewInfo> PendingReviews() const;
  bool HasPending() const;
  uint64_t Revision() const;

 private:
  struct ApprovalWaiter {
    std::chrono::steady_clock::time_point deadline;
    ApprovalCallback on_decided;
    TimeoutCallback on_timeout;
  };
  struct ApprovalEntry {
    uint64_t id = 0;
    std::string client;
    std::string first_tool;
    std::string project_root;
    std::string created_at;
    std::vector<ApprovalWaiter> waiters;
  };
  struct ReviewEntry {
    uint64_t id = 0;
    std::string client;
    std::string tool;
    std::string summary;
    std::string diff_json;
    std::string created_at;
    std::chrono::steady_clock::time_point deadline;
    ReviewAcceptCallback on_accept;
    ReviewRejectCallback on_reject;
    TimeoutCallback on_timeout;
  };

  mutable std::mutex mutex_;
  uint64_t next_id_ = 1;
  uint64_t revision_ = 1;
  std::vector<ApprovalEntry> approvals_;
  std::vector<ReviewEntry> reviews_;
};

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_CONSENT_BROKER_H
