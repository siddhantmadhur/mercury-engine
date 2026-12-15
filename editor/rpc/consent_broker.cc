// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "rpc/consent_broker.h"

#include <algorithm>
#include <chrono>
#include <format>

namespace Mercury::rpc {

namespace {

std::string IsoNowUtc() {
  const auto now = std::chrono::system_clock::now();
  const auto secs = std::chrono::floor<std::chrono::seconds>(now);
  return std::format("{:%Y-%m-%dT%H:%M:%SZ}", secs);
}

}  // namespace

uint64_t ConsentBroker::RequestApproval(std::string client, std::string tool,
                                        std::string project_root,
                                        int timeout_secs,
                                        ApprovalCallback on_decided,
                                        TimeoutCallback on_timeout) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(std::max(1, timeout_secs));
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& entry : approvals_) {
    if (entry.client == client) {
      entry.waiters.push_back(ApprovalWaiter{deadline, std::move(on_decided),
                                             std::move(on_timeout)});
      ++revision_;
      return entry.id;
    }
  }
  ApprovalEntry entry;
  entry.id = next_id_++;
  entry.client = std::move(client);
  entry.first_tool = std::move(tool);
  entry.project_root = std::move(project_root);
  entry.created_at = IsoNowUtc();
  entry.waiters.push_back(
      ApprovalWaiter{deadline, std::move(on_decided), std::move(on_timeout)});
  const uint64_t id = entry.id;
  approvals_.push_back(std::move(entry));
  ++revision_;
  return id;
}

bool ConsentBroker::ResolveApproval(const std::string& client,
                                    RpcClientScope scope) {
  std::vector<ApprovalWaiter> waiters;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(
        approvals_.begin(), approvals_.end(),
        [&](const ApprovalEntry& e) { return e.client == client; });
    if (it == approvals_.end()) return false;
    waiters = std::move(it->waiters);
    approvals_.erase(it);
    ++revision_;
  }
  for (auto& w : waiters) {
    if (w.on_decided) w.on_decided(scope);
  }
  return true;
}

uint64_t ConsentBroker::RequestReview(std::string client, std::string tool,
                                      std::string summary,
                                      std::string diff_json, int timeout_secs,
                                      ReviewAcceptCallback on_accept,
                                      ReviewRejectCallback on_reject,
                                      TimeoutCallback on_timeout) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(std::max(1, timeout_secs));
  std::lock_guard<std::mutex> lock(mutex_);
  ReviewEntry entry;
  entry.id = next_id_++;
  entry.client = std::move(client);
  entry.tool = std::move(tool);
  entry.summary = std::move(summary);
  entry.diff_json = std::move(diff_json);
  entry.created_at = IsoNowUtc();
  entry.deadline = deadline;
  entry.on_accept = std::move(on_accept);
  entry.on_reject = std::move(on_reject);
  entry.on_timeout = std::move(on_timeout);
  const uint64_t id = entry.id;
  reviews_.push_back(std::move(entry));
  ++revision_;
  return id;
}

bool ConsentBroker::ResolveReview(uint64_t review_id, bool accepted,
                                  std::string note) {
  ReviewEntry entry;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it =
        std::find_if(reviews_.begin(), reviews_.end(),
                     [&](const ReviewEntry& e) { return e.id == review_id; });
    if (it == reviews_.end()) return false;
    entry = std::move(*it);
    reviews_.erase(it);
    ++revision_;
  }
  if (accepted) {
    if (entry.on_accept) entry.on_accept();
  } else {
    if (entry.on_reject) entry.on_reject(std::move(note));
  }
  return true;
}

void ConsentBroker::Tick() {
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::pair<TimeoutCallback, std::string>> expired;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    bool changed = false;
    for (auto& entry : approvals_) {
      std::vector<ApprovalWaiter> remaining;
      for (auto& w : entry.waiters) {
        if (now >= w.deadline) {
          expired.emplace_back(std::move(w.on_timeout),
                               "waiting for the user to approve " +
                                   entry.client + " in Mercury Editor");
          changed = true;
        } else {
          remaining.push_back(std::move(w));
        }
      }
      entry.waiters = std::move(remaining);
    }

    std::vector<ReviewEntry> kept_reviews;
    for (auto& r : reviews_) {
      if (now >= r.deadline) {
        expired.emplace_back(
            std::move(r.on_timeout),
            "review timed out waiting for user decision in Mercury Editor");
        changed = true;
      } else {
        kept_reviews.push_back(std::move(r));
      }
    }
    reviews_ = std::move(kept_reviews);
    if (changed) ++revision_;
  }

  for (auto& [cb, msg] : expired) {
    if (cb) cb(std::move(msg));
  }
}

void ConsentBroker::FailAll(const std::string& reason) {
  std::vector<TimeoutCallback> callbacks;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : approvals_) {
      for (auto& w : entry.waiters) {
        callbacks.push_back(std::move(w.on_timeout));
      }
    }
    approvals_.clear();
    for (auto& r : reviews_) {
      callbacks.push_back(std::move(r.on_timeout));
    }
    reviews_.clear();
    ++revision_;
  }
  for (auto& cb : callbacks) {
    if (cb) cb(reason);
  }
}

std::vector<PendingApprovalInfo> ConsentBroker::PendingApprovals() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<PendingApprovalInfo> out;
  out.reserve(approvals_.size());
  for (const auto& e : approvals_) {
    out.push_back(PendingApprovalInfo{e.id, e.client, e.first_tool,
                                      e.project_root, e.created_at,
                                      e.waiters.size()});
  }
  return out;
}

std::vector<PendingReviewInfo> ConsentBroker::PendingReviews() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<PendingReviewInfo> out;
  out.reserve(reviews_.size());
  for (const auto& r : reviews_) {
    out.push_back(PendingReviewInfo{r.id, r.client, r.tool, r.summary,
                                    r.diff_json, r.created_at});
  }
  return out;
}

bool ConsentBroker::HasPending() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return !approvals_.empty() || !reviews_.empty();
}

uint64_t ConsentBroker::Revision() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return revision_;
}

}  // namespace Mercury::rpc
