// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tests for `ConsentBroker` (per-client approval queue, scope enforcement,
//! Review Mode accept/reject/dry-run-fail) and `ActivityJournal` (in-memory
//! ring buffer, JSONL persistence, args summarization, undo depth tracking,
//! revert hook).

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use mercury_rpc::proto::editor_service_client::EditorServiceClient;
use mercury_rpc::proto::InvokeToolRequest;
use mercury_rpc::{
    ActivityEntry, ActivityJournal, CallContext, ConsentBroker, RpcClientScope, RpcHost, RpcServer,
    ServerConfig, ToolFuture, ToolOutput,
};
use serde_json::{Value as JsonValue, json};
use tempfile::TempDir;
use tonic::Request;
use tonic::metadata::MetadataValue;
use tonic::transport::Channel;

struct RecordingHost {
    undo_depth: AtomicUsize,
    calls: Mutex<Vec<(String, String)>>,
    fail_dry_run: Mutex<bool>,
}

impl RecordingHost {
    fn new() -> Arc<Self> {
        Arc::new(Self {
            undo_depth: AtomicUsize::new(0),
            calls: Mutex::new(Vec::new()),
            fail_dry_run: Mutex::new(false),
        })
    }

    #[allow(dead_code)]
    fn calls(&self) -> Vec<(String, String)> {
        self.calls.lock().unwrap().clone()
    }
}

impl RpcHost for RecordingHost {
    fn invoke<'a>(
        &'a self,
        _ctx: CallContext,
        tool: &'a str,
        args_json: &'a str,
    ) -> ToolFuture<'a> {
        self.calls
            .lock()
            .unwrap()
            .push((tool.to_owned(), args_json.to_owned()));
        let parsed: JsonValue = serde_json::from_str(args_json).unwrap_or(json!({}));
        let dry_run = parsed
            .get("dry_run")
            .and_then(JsonValue::as_bool)
            .unwrap_or(false);
        let fail_dry = *self.fail_dry_run.lock().unwrap();
        let tool = tool.to_owned();
        if tool == "apply_scene_operations" && !dry_run {
            self.undo_depth.fetch_add(1, Ordering::Relaxed);
        }
        Box::pin(async move {
            if dry_run && fail_dry {
                return ToolOutput::err("invalid scene op in dry run");
            }
            ToolOutput::ok(json!({
                "tool": tool,
                "dry_run": dry_run,
                "applied": if dry_run { 0 } else { 1 },
            }))
        })
    }

    fn undo_depth(&self) -> usize {
        self.undo_depth.load(Ordering::Relaxed)
    }
}

async fn dial(endpoint: &str) -> EditorServiceClient<Channel> {
    EditorServiceClient::connect(endpoint.to_owned())
        .await
        .expect("connect")
}

fn authed_client<T>(token: &str, client_name: &str, msg: T) -> Request<T> {
    let mut req = Request::new(msg);
    req.metadata_mut().insert(
        "authorization",
        MetadataValue::try_from(format!("Bearer {token}")).unwrap(),
    );
    req.metadata_mut().insert(
        "x-mercury-client",
        MetadataValue::try_from(client_name).unwrap(),
    );
    req
}

#[tokio::test]
async fn approval_queue_coalesces_waiters_and_enforces_scopes() {
    let host = RecordingHost::new();
    let srv = RpcServer::start(ServerConfig::new("tok"), host.clone())
        .await
        .unwrap();
    srv.consent().set_require_client_approval(true);
    srv.consent().set_approval_timeout_secs(5);

    let endpoint = srv.endpoint().to_owned();

    // Launch two concurrent calls from the same unknown client; both should
    // attach to ONE pending approval card.
    let ep1 = endpoint.clone();
    let call1 = tokio::spawn(async move {
        let mut c = dial(&ep1).await;
        c.invoke_tool(authed_client(
            "tok",
            "claude-code",
            InvokeToolRequest {
                tool: "find_nodes".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner()
    });

    let ep2 = endpoint.clone();
    let call2 = tokio::spawn(async move {
        let mut c = dial(&ep2).await;
        c.invoke_tool(authed_client(
            "tok",
            "claude-code",
            InvokeToolRequest {
                tool: "save_map".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner()
    });

    // Wait until both calls are parked on the same pending approval card.
    let deadline = tokio::time::Instant::now() + Duration::from_secs(3);
    loop {
        let pending = srv.consent().pending_approvals();
        if pending.len() == 1 && pending[0].waiting_calls == 2 {
            assert_eq!(pending[0].client, "claude-code");
            break;
        }
        assert!(
            tokio::time::Instant::now() < deadline,
            "timed out waiting for coalesced approval card: {pending:?}"
        );
        tokio::time::sleep(Duration::from_millis(10)).await;
    }

    // Approve with ReadOnly scope: find_nodes succeeds, save_map is rejected.
    assert!(
        srv.consent()
            .resolve_approval("claude-code", RpcClientScope::ReadOnly)
    );
    assert!(!srv.consent().has_pending());

    let r1 = call1.await.unwrap();
    let r2 = call2.await.unwrap();
    assert!(r1.ok, "find_nodes should succeed under ReadOnly: {}", r1.result_json);
    assert!(!r2.ok, "save_map should fail under ReadOnly");
    assert!(r2.result_json.contains("Read-only scope"));

    // Upgrade to AssetsAndScripts: manage_maps_and_settings passes scope check,
    // save_map still requires Full scope.
    srv.consent()
        .set_grant("*", "claude-code", RpcClientScope::AssetsAndScripts, None);
    let mut client = dial(&endpoint).await;
    let denied_full = client
        .invoke_tool(authed_client(
            "tok",
            "claude-code",
            InvokeToolRequest {
                tool: "save_map".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!denied_full.ok);
    assert!(denied_full.result_json.contains("requires Full scope"));

    let allowed_assets = client
        .invoke_tool(authed_client(
            "tok",
            "claude-code",
            InvokeToolRequest {
                tool: "manage_maps_and_settings".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(allowed_assets.ok);

    // Deny scope blocks even read tools.
    srv.consent()
        .set_grant("*", "blocked-bot", RpcClientScope::Deny, None);
    let denied = client
        .invoke_tool(authed_client(
            "tok",
            "blocked-bot",
            InvokeToolRequest {
                tool: "find_nodes".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!denied.ok);
    assert!(denied.result_json.contains("denied access"));

    srv.stop().await;
}

#[tokio::test]
async fn review_mode_accept_reject_and_dry_run_bypass() {
    let dir = TempDir::new().unwrap();
    let host = RecordingHost::new();
    let mut cfg = ServerConfig::new("tok");
    cfg.project_root = dir.path().to_string_lossy().into_owned();
    let srv = RpcServer::start(cfg, host.clone()).await.unwrap();
    srv.consent().set_review_agent_edits(true);
    srv.consent().set_review_timeout_secs(5);

    let endpoint = srv.endpoint().to_owned();

    // 1. Accept flow: dry_run runs first, review card parks, accept triggers real apply.
    let ep1 = endpoint.clone();
    let accept_task = tokio::spawn(async move {
        let mut c = dial(&ep1).await;
        c.invoke_tool(authed_client(
            "tok",
            "cursor",
            InvokeToolRequest {
                tool: "apply_scene_operations".to_owned(),
                args_json: r#"{"operations":[{"op":"create","name":"Box"}]}"#.to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner()
    });

    let review_id = loop {
        let revs = srv.consent().pending_reviews();
        if !revs.is_empty() {
            assert_eq!(revs[0].client, "cursor");
            assert_eq!(revs[0].tool, "apply_scene_operations");
            assert!(revs[0].summary.contains("1 op: create"));
            break revs[0].id;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    };

    assert!(srv.consent().resolve_review(review_id, true, ""));
    let acc_resp = accept_task.await.unwrap();
    assert!(acc_resp.ok);
    let acc_val: JsonValue = serde_json::from_str(&acc_resp.result_json).unwrap();
    assert_eq!(acc_val["applied"], 1);
    assert_eq!(acc_val["dry_run"], false);

    // Activity journal recorded the accepted mutating call + undo depth change + JSONL file.
    let entries = srv.activity().entries(0);
    assert_eq!(entries.len(), 1);
    assert_eq!(entries[0].client, "cursor");
    assert_eq!(entries[0].tool, "apply_scene_operations");
    assert!(entries[0].mutating);
    assert_eq!(entries[0].undo_depth_before, 0);
    assert_eq!(entries[0].undo_depth_after, 1);
    assert_eq!(srv.activity().agent_edit_count(), 1);
    let jsonl = std::fs::read_to_string(srv.activity().log_path().unwrap()).unwrap();
    assert!(jsonl.contains("apply_scene_operations"));

    // 2. Reject flow: returns ok=true with {"rejected": true, "note": "..."}.
    let ep2 = endpoint.clone();
    let reject_task = tokio::spawn(async move {
        let mut c = dial(&ep2).await;
        c.invoke_tool(authed_client(
            "tok",
            "cursor",
            InvokeToolRequest {
                tool: "create_or_update_asset".to_owned(),
                args_json: r#"{"path":"res://a.masset","fields":{}}"#.to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner()
    });

    let reject_id = loop {
        let revs = srv.consent().pending_reviews();
        if !revs.is_empty() {
            break revs[0].id;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    };
    assert!(
        srv.consent()
            .resolve_review(reject_id, false, "keep old material")
    );
    let rej_resp = reject_task.await.unwrap();
    assert!(rej_resp.ok);
    let rej_val: JsonValue = serde_json::from_str(&rej_resp.result_json).unwrap();
    assert_eq!(rej_val["rejected"], true);
    assert_eq!(rej_val["note"], "keep old material");

    // 3. Explicit dry_run: true bypasses Review Mode completely.
    let mut client = dial(&endpoint).await;
    let dry_only = client
        .invoke_tool(authed_client(
            "tok",
            "cursor",
            InvokeToolRequest {
                tool: "apply_scene_operations".to_owned(),
                args_json: r#"{"operations":[{"op":"create","name":"Preview"}],"dry_run":true}"#
                    .to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(dry_only.ok);
    assert!(!srv.consent().has_pending());

    // 4. Dry-run failure returns immediately without parking a review card.
    *host.fail_dry_run.lock().unwrap() = true;
    let failed = client
        .invoke_tool(authed_client(
            "tok",
            "cursor",
            InvokeToolRequest {
                tool: "apply_scene_operations".to_owned(),
                args_json: r#"{"operations":[{"op":"create","name":"Bad"}]}"#.to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!failed.ok);
    assert!(failed.result_json.contains("invalid scene op in dry run"));
    assert!(!srv.consent().has_pending());

    srv.stop().await;
}

#[test]
fn consent_broker_tick_timeout_and_activity_journal_revert_hook() {
    let broker = ConsentBroker::new();
    let timed_out = Arc::new(Mutex::new(Vec::<String>::new()));
    let to_ref = timed_out.clone();

    broker.request_approval(
        "slow-client",
        "save_map",
        "*",
        Duration::from_millis(10),
        Box::new(|_| {}),
        Box::new(move |msg| to_ref.lock().unwrap().push(msg)),
    );
    std::thread::sleep(Duration::from_millis(25));
    broker.tick();
    assert!(!broker.has_pending());
    assert_eq!(timed_out.lock().unwrap().len(), 1);
    assert!(timed_out.lock().unwrap()[0].contains("slow-client"));

    // ActivityJournal human edit count, args summary, and revert hook.
    let journal = ActivityJournal::new();
    assert_eq!(
        ActivityJournal::summarize_args(
            "apply_scene_operations",
            r#"{"operations":[{"op":"create"},{"op":"set_transform"},{"op":"add_component"},{"op":"set_property"},{"op":"delete"}]}"#
        ),
        "5 ops: create, set_transform, add_component, set_property, ..."
    );

    let seq_human = journal.record(ActivityEntry {
        client: "human".to_owned(),
        tool: "scene_edit".to_owned(),
        mutating: true,
        ..ActivityEntry::default()
    });
    assert_eq!(seq_human, 1);
    assert_eq!(journal.agent_edit_count(), 0);

    let seq_agent = journal.record(ActivityEntry {
        client: "claude-code".to_owned(),
        tool: "save_map".to_owned(),
        mutating: true,
        ..ActivityEntry::default()
    });
    assert_eq!(seq_agent, 2);
    assert_eq!(journal.agent_edit_count(), 1);

    let reverted = Arc::new(Mutex::new(Vec::<u64>::new()));
    let rev_ref = reverted.clone();
    journal.set_revert_hook(Some(Arc::new(move |entry| {
        rev_ref.lock().unwrap().push(entry.seq);
        Ok(())
    })));
    journal.revert_to_entry(seq_agent).unwrap();
    assert_eq!(*reverted.lock().unwrap(), vec![seq_agent]);
}
