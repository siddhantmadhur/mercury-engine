// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust port of `editor/rpc/consent_broker.{h,cc}`: per-client grant scopes,
//! interactive approval queue (B1), and Review Mode edit pause/resume cards (B2).

use std::collections::HashMap;
use std::path::Path;
use std::sync::Mutex;
use std::time::{Duration, Instant};

use serde::{Deserialize, Serialize};
use tokio::sync::oneshot;

use crate::catalogue::ToolScope;
use crate::util::iso_now_utc;

/// Per-client access scope granted by the user in Mercury Editor.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum RpcClientScope {
    Deny,
    ReadOnly,
    AssetsAndScripts,
    Full,
}

impl RpcClientScope {
    /// Checks whether this client grant scope permits invoking a tool requiring
    /// `required`. Returns `Err(message)` matching C++ `ToolRegistry::Reject`.
    pub fn check_tool(
        self,
        client_name: &str,
        tool_name: &str,
        required: ToolScope,
    ) -> Result<(), String> {
        let who = if client_name.is_empty() {
            "client"
        } else {
            client_name
        };
        match self {
            Self::Deny => Err(format!("client '{who}' is denied access in Mercury Editor")),
            Self::ReadOnly => {
                if required != ToolScope::Read {
                    Err(format!(
                        "client '{who}' only has Read-only scope; tool '{tool_name}' is not allowed"
                    ))
                } else {
                    Ok(())
                }
            }
            Self::AssetsAndScripts => {
                if required == ToolScope::Full {
                    Err(format!(
                        "client '{who}' only has Assets & scripts scope; tool '{tool_name}' requires Full scope"
                    ))
                } else {
                    Ok(())
                }
            }
            Self::Full => Ok(()),
        }
    }
}

/// A persisted/in-memory per-client, per-project grant record.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct RpcClientGrant {
    pub client: String,
    pub project_key: String,
    pub scope: RpcClientScope,
    #[serde(default)]
    pub review_edits: Option<bool>,
}

/// Snapshot of a pending client-approval card shown in the editor UI.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PendingApprovalInfo {
    pub id: u64,
    pub client: String,
    pub first_tool: String,
    pub project_root: String,
    pub created_at: String,
    pub waiting_calls: usize,
}

/// Snapshot of a pending Review Mode edit card shown in the editor UI.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct PendingReviewInfo {
    pub id: u64,
    pub client: String,
    pub tool: String,
    pub summary: String,
    pub diff_json: String,
    pub created_at: String,
}

/// Result of an awaited approval request.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ApprovalOutcome {
    Decided(RpcClientScope),
    TimedOut(String),
}

/// Result of an awaited Review Mode card.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ReviewOutcome {
    Accepted,
    Rejected(String),
    TimedOut(String),
}

pub type ApprovalCallback = Box<dyn FnOnce(RpcClientScope) + Send>;
pub type TimeoutCallback = Box<dyn FnOnce(String) + Send>;
pub type ReviewAcceptCallback = Box<dyn FnOnce() + Send>;
pub type ReviewRejectCallback = Box<dyn FnOnce(String) + Send>;

struct ApprovalWaiter {
    deadline: Instant,
    on_decided: Option<ApprovalCallback>,
    on_timeout: Option<TimeoutCallback>,
}

struct ApprovalEntry {
    id: u64,
    client: String,
    first_tool: String,
    project_root: String,
    created_at: String,
    waiters: Vec<ApprovalWaiter>,
}

struct ReviewEntry {
    id: u64,
    client: String,
    tool: String,
    summary: String,
    diff_json: String,
    created_at: String,
    deadline: Instant,
    on_accept: Option<ReviewAcceptCallback>,
    on_reject: Option<ReviewRejectCallback>,
    on_timeout: Option<TimeoutCallback>,
}

struct BrokerState {
    next_id: u64,
    revision: u64,
    approvals: Vec<ApprovalEntry>,
    reviews: Vec<ReviewEntry>,
    require_client_approval: bool,
    review_agent_edits: bool,
    approval_timeout_secs: u64,
    review_timeout_secs: u64,
    /// Keyed by `(project_key, client)`.
    grants: HashMap<(String, String), RpcClientGrant>,
}

impl Default for BrokerState {
    fn default() -> Self {
        Self {
            next_id: 1,
            revision: 1,
            approvals: Vec::new(),
            reviews: Vec::new(),
            require_client_approval: false,
            review_agent_edits: false,
            approval_timeout_secs: 60,
            review_timeout_secs: 120,
            grants: HashMap::new(),
        }
    }
}

/// Canonical project key used for client grants (`"*"` when no project is open).
pub fn canonical_project_key(project_root: Option<&Path>) -> String {
    let Some(root) = project_root else {
        return "*".to_owned();
    };
    if root.as_os_str().is_empty() {
        return "*".to_owned();
    }
    std::fs::canonicalize(root)
        .unwrap_or_else(|_| root.to_path_buf())
        .to_string_lossy()
        .into_owned()
}

/// Thread-safe consent & Review Mode broker mirroring `Mercury::rpc::ConsentBroker`.
pub struct ConsentBroker {
    state: Mutex<BrokerState>,
}

impl Default for ConsentBroker {
    fn default() -> Self {
        Self::new()
    }
}

impl ConsentBroker {
    /// Creates a new broker with approval and review disabled by default.
    pub fn new() -> Self {
        Self {
            state: Mutex::new(BrokerState::default()),
        }
    }

    /// Configures whether unknown clients must be approved before invoking tools.
    pub fn set_require_client_approval(&self, require: bool) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.require_client_approval = require;
        st.revision += 1;
    }

    pub fn require_client_approval(&self) -> bool {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .require_client_approval
    }

    /// Configures default Review Mode (pausing `apply_scene_operations` and
    /// `create_or_update_asset` for interactive user confirmation).
    pub fn set_review_agent_edits(&self, review: bool) {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.review_agent_edits = review;
        st.revision += 1;
    }

    pub fn review_agent_edits(&self) -> bool {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .review_agent_edits
    }

    pub fn set_approval_timeout_secs(&self, secs: u64) {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .approval_timeout_secs = secs.max(1);
    }

    pub fn approval_timeout_secs(&self) -> u64 {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .approval_timeout_secs
    }

    pub fn set_review_timeout_secs(&self, secs: u64) {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .review_timeout_secs = secs.max(1);
    }

    pub fn review_timeout_secs(&self) -> u64 {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .review_timeout_secs
    }

    /// Sets or updates a grant for `(project_key, client)`.
    pub fn set_grant(
        &self,
        project_key: impl Into<String>,
        client: impl Into<String>,
        scope: RpcClientScope,
        review_edits: Option<bool>,
    ) {
        let pk = project_key.into();
        let cl = client.into();
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.grants.insert(
            (pk.clone(), cl.clone()),
            RpcClientGrant {
                client: cl,
                project_key: pk,
                scope,
                review_edits,
            },
        );
        st.revision += 1;
    }

    /// Removes a grant for `(project_key, client)`.
    pub fn revoke_grant(&self, project_key: &str, client: &str) -> bool {
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let removed = st
            .grants
            .remove(&(project_key.to_owned(), client.to_owned()))
            .is_some();
        if removed {
            st.revision += 1;
        }
        removed
    }

    /// Looks up a grant for `(project_key, client)`, falling back to `("*", client)`.
    pub fn find_grant(&self, project_key: &str, client: &str) -> Option<RpcClientGrant> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.grants
            .get(&(project_key.to_owned(), client.to_owned()))
            .or_else(|| st.grants.get(&("*".to_owned(), client.to_owned())))
            .cloned()
    }

    /// Returns whether Review Mode is active for `(project_key, client)`.
    pub fn should_review_agent_edits(&self, project_key: &str, client: &str) -> bool {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(grant) = st
            .grants
            .get(&(project_key.to_owned(), client.to_owned()))
            .or_else(|| st.grants.get(&("*".to_owned(), client.to_owned())))
            && let Some(override_val) = grant.review_edits
        {
            return override_val;
        }
        st.review_agent_edits
    }

    /// Lists all active client grants.
    pub fn grants(&self) -> Vec<RpcClientGrant> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let mut out: Vec<_> = st.grants.values().cloned().collect();
        out.sort_by(|a, b| {
            a.project_key
                .cmp(&b.project_key)
                .then_with(|| a.client.cmp(&b.client))
        });
        out
    }

    /// Parks a call from an unknown client until resolved or timed out.
    /// Concurrent calls from the same client attach to the same pending card.
    pub fn request_approval(
        &self,
        client: impl Into<String>,
        tool: impl Into<String>,
        project_root: impl Into<String>,
        timeout: Duration,
        on_decided: ApprovalCallback,
        on_timeout: TimeoutCallback,
    ) -> u64 {
        let client = client.into();
        let deadline = Instant::now() + timeout.max(Duration::from_millis(1));
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        for entry in &mut st.approvals {
            if entry.client == client {
                entry.waiters.push(ApprovalWaiter {
                    deadline,
                    on_decided: Some(on_decided),
                    on_timeout: Some(on_timeout),
                });
                let id = entry.id;
                st.revision += 1;
                return id;
            }
        }
        let id = st.next_id;
        st.next_id += 1;
        st.approvals.push(ApprovalEntry {
            id,
            client,
            first_tool: tool.into(),
            project_root: project_root.into(),
            created_at: iso_now_utc(),
            waiters: vec![ApprovalWaiter {
                deadline,
                on_decided: Some(on_decided),
                on_timeout: Some(on_timeout),
            }],
        });
        st.revision += 1;
        id
    }

    /// Async helper that parks in the approval queue and awaits resolution or timeout.
    pub async fn request_approval_async(
        &self,
        client: impl Into<String>,
        tool: impl Into<String>,
        project_root: impl Into<String>,
        timeout: Duration,
    ) -> ApprovalOutcome {
        let client_s = client.into();
        let (tx, rx) = oneshot::channel();
        let tx = std::sync::Arc::new(Mutex::new(Some(tx)));
        let tx_ok = tx.clone();
        let tx_to = tx.clone();
        self.request_approval(
            client_s.clone(),
            tool,
            project_root,
            timeout,
            Box::new(move |scope| {
                if let Some(sender) = tx_ok.lock().unwrap_or_else(|e| e.into_inner()).take() {
                    let _ = sender.send(ApprovalOutcome::Decided(scope));
                }
            }),
            Box::new(move |msg| {
                if let Some(sender) = tx_to.lock().unwrap_or_else(|e| e.into_inner()).take() {
                    let _ = sender.send(ApprovalOutcome::TimedOut(msg));
                }
            }),
        );

        match tokio::time::timeout(timeout, rx).await {
            Ok(Ok(outcome)) => outcome,
            Ok(Err(_)) => ApprovalOutcome::TimedOut("approval channel closed".to_owned()),
            Err(_) => {
                self.tick();
                ApprovalOutcome::TimedOut(format!(
                    "waiting for the user to approve {client_s} in Mercury Editor"
                ))
            }
        }
    }

    /// Resolves a pending approval for `client` with `scope`, optionally saving
    /// the grant for `project_root`. Wakes all waiting calls for that client.
    pub fn resolve_approval(&self, client: &str, scope: RpcClientScope) -> bool {
        let (waiters, project_root) = {
            let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let Some(pos) = st.approvals.iter().position(|e| e.client == client) else {
                return false;
            };
            let entry = st.approvals.remove(pos);
            st.grants.insert(
                (entry.project_root.clone(), client.to_owned()),
                RpcClientGrant {
                    client: client.to_owned(),
                    project_key: entry.project_root.clone(),
                    scope,
                    review_edits: None,
                },
            );
            st.revision += 1;
            (entry.waiters, entry.project_root)
        };
        let _ = project_root;
        for mut w in waiters {
            if let Some(cb) = w.on_decided.take() {
                cb(scope);
            }
        }
        true
    }

    /// Parks a validated edit (`apply_scene_operations` or `create_or_update_asset`)
    /// for user review.
    #[allow(clippy::too_many_arguments)]
    pub fn request_review(
        &self,
        client: impl Into<String>,
        tool: impl Into<String>,
        summary: impl Into<String>,
        diff_json: impl Into<String>,
        timeout: Duration,
        on_accept: ReviewAcceptCallback,
        on_reject: ReviewRejectCallback,
        on_timeout: TimeoutCallback,
    ) -> u64 {
        let deadline = Instant::now() + timeout.max(Duration::from_millis(1));
        let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let id = st.next_id;
        st.next_id += 1;
        st.reviews.push(ReviewEntry {
            id,
            client: client.into(),
            tool: tool.into(),
            summary: summary.into(),
            diff_json: diff_json.into(),
            created_at: iso_now_utc(),
            deadline,
            on_accept: Some(on_accept),
            on_reject: Some(on_reject),
            on_timeout: Some(on_timeout),
        });
        st.revision += 1;
        id
    }

    /// Async helper that parks a review card and awaits user accept/reject/timeout.
    pub async fn request_review_async(
        &self,
        client: impl Into<String>,
        tool: impl Into<String>,
        summary: impl Into<String>,
        diff_json: impl Into<String>,
        timeout: Duration,
    ) -> ReviewOutcome {
        let (tx, rx) = oneshot::channel();
        let tx = std::sync::Arc::new(Mutex::new(Some(tx)));
        let tx_acc = tx.clone();
        let tx_rej = tx.clone();
        let tx_to = tx.clone();
        self.request_review(
            client,
            tool,
            summary,
            diff_json,
            timeout,
            Box::new(move || {
                if let Some(sender) = tx_acc.lock().unwrap_or_else(|e| e.into_inner()).take() {
                    let _ = sender.send(ReviewOutcome::Accepted);
                }
            }),
            Box::new(move |note| {
                if let Some(sender) = tx_rej.lock().unwrap_or_else(|e| e.into_inner()).take() {
                    let _ = sender.send(ReviewOutcome::Rejected(note));
                }
            }),
            Box::new(move |msg| {
                if let Some(sender) = tx_to.lock().unwrap_or_else(|e| e.into_inner()).take() {
                    let _ = sender.send(ReviewOutcome::TimedOut(msg));
                }
            }),
        );

        match tokio::time::timeout(timeout, rx).await {
            Ok(Ok(outcome)) => outcome,
            Ok(Err(_)) => ReviewOutcome::TimedOut("review channel closed".to_owned()),
            Err(_) => {
                self.tick();
                ReviewOutcome::TimedOut(
                    "review timed out waiting for user decision in Mercury Editor".to_owned(),
                )
            }
        }
    }

    /// User clicked Accept or Reject (with optional note) on review `review_id`.
    pub fn resolve_review(&self, review_id: u64, accepted: bool, note: impl Into<String>) -> bool {
        let mut entry = {
            let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let Some(pos) = st.reviews.iter().position(|r| r.id == review_id) else {
                return false;
            };
            let entry = st.reviews.remove(pos);
            st.revision += 1;
            entry
        };
        if accepted {
            if let Some(cb) = entry.on_accept.take() {
                cb();
            }
        } else if let Some(cb) = entry.on_reject.take() {
            cb(note.into());
        }
        true
    }

    /// Expires timed-out approval waiters and pending reviews.
    pub fn tick(&self) {
        let now = Instant::now();
        let mut expired: Vec<(TimeoutCallback, String)> = Vec::new();
        {
            let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let mut changed = false;

            for entry in &mut st.approvals {
                let mut remaining = Vec::with_capacity(entry.waiters.len());
                for mut w in entry.waiters.drain(..) {
                    if now >= w.deadline {
                        if let Some(cb) = w.on_timeout.take() {
                            expired.push((
                                cb,
                                format!(
                                    "waiting for the user to approve {} in Mercury Editor",
                                    entry.client
                                ),
                            ));
                        }
                        changed = true;
                    } else {
                        remaining.push(w);
                    }
                }
                entry.waiters = remaining;
            }
            st.approvals.retain(|e| !e.waiters.is_empty());

            let mut kept_reviews = Vec::with_capacity(st.reviews.len());
            for mut r in st.reviews.drain(..) {
                if now >= r.deadline {
                    if let Some(cb) = r.on_timeout.take() {
                        expired.push((
                            cb,
                            "review timed out waiting for user decision in Mercury Editor"
                                .to_owned(),
                        ));
                    }
                    changed = true;
                } else {
                    kept_reviews.push(r);
                }
            }
            st.reviews = kept_reviews;

            if changed {
                st.revision += 1;
            }
        }

        for (cb, msg) in expired {
            cb(msg);
        }
    }

    /// Fails all parked approvals and reviews (e.g. on project close / shutdown).
    pub fn fail_all(&self, reason: impl Into<String>) {
        let reason = reason.into();
        let mut callbacks: Vec<TimeoutCallback> = Vec::new();
        {
            let mut st = self.state.lock().unwrap_or_else(|e| e.into_inner());
            for mut entry in st.approvals.drain(..) {
                for mut w in entry.waiters.drain(..) {
                    if let Some(cb) = w.on_timeout.take() {
                        callbacks.push(cb);
                    }
                }
            }
            for mut r in st.reviews.drain(..) {
                if let Some(cb) = r.on_timeout.take() {
                    callbacks.push(cb);
                }
            }
            st.revision += 1;
        }
        for cb in callbacks {
            cb(reason.clone());
        }
    }

    pub fn pending_approvals(&self) -> Vec<PendingApprovalInfo> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.approvals
            .iter()
            .map(|e| PendingApprovalInfo {
                id: e.id,
                client: e.client.clone(),
                first_tool: e.first_tool.clone(),
                project_root: e.project_root.clone(),
                created_at: e.created_at.clone(),
                waiting_calls: e.waiters.len(),
            })
            .collect()
    }

    pub fn pending_reviews(&self) -> Vec<PendingReviewInfo> {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        st.reviews
            .iter()
            .map(|r| PendingReviewInfo {
                id: r.id,
                client: r.client.clone(),
                tool: r.tool.clone(),
                summary: r.summary.clone(),
                diff_json: r.diff_json.clone(),
                created_at: r.created_at.clone(),
            })
            .collect()
    }

    pub fn has_pending(&self) -> bool {
        let st = self.state.lock().unwrap_or_else(|e| e.into_inner());
        !st.approvals.is_empty() || !st.reviews.is_empty()
    }

    pub fn revision(&self) -> u64 {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .revision
    }
}
