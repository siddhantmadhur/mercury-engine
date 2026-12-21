// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `tonic` gRPC server implementing `mercury.rpc.v1.EditorService`
//! over loopback TCP (`127.0.0.1`), with constant-time bearer-token
//! authentication, modal-dialog fast-fail gate, consent broker + Review Mode,
//! activity journal, background jobs, `$from` batch chaining, streaming logs,
//! and per-process instance descriptor file management.

use std::future::Future;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::pin::Pin;
use std::sync::{Arc, Mutex, RwLock};
use std::time::{Duration, Instant};

use sentry::SentryFutureExt as _;
use serde_json::{Map, Value as JsonValue, json};
use tokio::net::TcpListener;
use tokio::sync::{mpsc, oneshot};
use tokio::task::JoinHandle;
use tokio_stream::Stream;
use tokio_stream::wrappers::{ReceiverStream, TcpListenerStream};
use tonic::metadata::MetadataMap;
use tonic::service::Interceptor;
use tonic::transport::Server;
use tonic::{Code, Request, Response, Status};

use crate::activity::{ActivityEntry, ActivityJournal};
use crate::backend::{CallContext, RpcHost};
use crate::batch::{DEFAULT_BATCH_SYNC_BUDGET, execute_batch_steps, validate_batch};
use crate::catalogue::{DEFAULT_TIMEOUT_SECS, ToolMode, ToolSpec, all_tools, find_tool};
use crate::consent::{
    ApprovalOutcome, ConsentBroker, ReviewOutcome, RpcClientScope, canonical_project_key,
};
use crate::instances::{
    InstanceDescriptor, remove_instance_file, write_instance_file,
};
use crate::jobs::{JobStore, background_started_response, tool_err_response};
use crate::proto::editor_service_server::{EditorService, EditorServiceServer};
use crate::proto::{
    ConsoleEntry, GetServerInfoRequest, ImagePng, InvokeToolRequest, InvokeToolResponse,
    ListResourcesRequest, ListResourcesResponse, ListToolsRequest, ListToolsResponse, PingRequest,
    PingResponse, ReadResourceRequest, ReadResourceResponse, ResourceContent, ResourceInfo,
    ResourceTemplateInfo, ServerInfoResponse, StreamConsoleRequest, StreamPlayLogsRequest,
    ToolInfo,
};
use crate::tools::{RESOURCES_LIST_TOOL, RESOURCES_READ_TOOL};
use crate::util::constant_time_eq;

/// Raises the gRPC message limit from 4 MiB to 64 MiB so high/max-resolution
/// PNG viewport captures transfer cleanly without chunking.
pub const MAX_MESSAGE_BYTES: usize = 64 * 1024 * 1024;

/// Configuration for [`RpcServer::start`].
#[derive(Debug, Clone)]
pub struct ServerConfig {
    /// TCP port on `127.0.0.1` (`0` picks an ephemeral port).
    pub port: u16,
    /// When `true`, write/exec tools are rejected before reaching the host.
    pub read_only: bool,
    /// Required non-empty bearer token checked on every unary & streaming RPC.
    pub token: String,
    /// Editor version reported by `Ping` and `GetServerInfo`.
    pub editor_version: String,
    /// Process ID reported by `GetServerInfo` and written into the instance file.
    pub pid: u32,
    /// Open project display name reported by `GetServerInfo`.
    pub project_name: String,
    /// Open project root path reported by `GetServerInfo`.
    pub project_root: String,
    /// Optional directory where `<pid>.json` instance descriptor is maintained.
    pub instances_dir: Option<PathBuf>,
    /// Test-only override for per-tool reply timeout (`None` uses catalogue defaults).
    pub tool_timeout_override: Option<Duration>,
    /// Test-only override for finished background job TTL (`None` uses 10 minutes).
    pub job_ttl: Option<Duration>,
    /// Test-only override for log stream poll interval (`None` uses 100ms).
    pub stream_poll_interval: Option<Duration>,
}

impl ServerConfig {
    /// Creates a config with sensible defaults (`port: 0`, current PID, crate version).
    pub fn new(token: impl Into<String>) -> Self {
        Self {
            port: 0,
            read_only: false,
            token: token.into(),
            editor_version: env!("CARGO_PKG_VERSION").to_owned(),
            pid: std::process::id(),
            project_name: String::new(),
            project_root: String::new(),
            instances_dir: None,
            tool_timeout_override: None,
            job_ttl: None,
            stream_poll_interval: None,
        }
    }
}

/// Errors returned when starting [`RpcServer`].
#[derive(Debug, thiserror::Error)]
pub enum ServerStartError {
    #[error("the RPC server refuses to start without a bearer token")]
    EmptyToken,
    #[error("failed to bind TCP listener on 127.0.0.1:{port}: {source}")]
    Bind {
        port: u16,
        #[source]
        source: std::io::Error,
    },
}

struct LiveMetadata {
    read_only: bool,
    project_name: String,
    project_root: String,
}

#[derive(Clone)]
struct AuthInterceptor {
    expected_header: Arc<Vec<u8>>,
}

impl AuthInterceptor {
    fn new(token: &str) -> Self {
        let mut expected = Vec::with_capacity("Bearer ".len() + token.len());
        expected.extend_from_slice(b"Bearer ");
        expected.extend_from_slice(token.as_bytes());
        Self {
            expected_header: Arc::new(expected),
        }
    }
}

impl Interceptor for AuthInterceptor {
    fn call(&mut self, request: Request<()>) -> Result<Request<()>, Status> {
        let Some(raw) = request.metadata().get("authorization") else {
            return Err(Status::unauthenticated("missing authorization header"));
        };
        if !constant_time_eq(raw.as_bytes(), self.expected_header.as_slice()) {
            return Err(Status::unauthenticated("invalid bearer token"));
        }
        Ok(request)
    }
}

struct RpcServiceInner {
    host: Arc<dyn RpcHost>,
    token: String,
    editor_version: String,
    pid: u32,
    endpoint: String,
    timeout_override: Option<Duration>,
    stream_poll_interval: Duration,
    jobs: Arc<JobStore>,
    consent: Arc<ConsentBroker>,
    activity: Arc<ActivityJournal>,
    modal_dialog: RwLock<String>,
    metadata: RwLock<LiveMetadata>,
    instances_dir: Option<PathBuf>,
    instance_file: Mutex<Option<PathBuf>>,
}

impl RpcServiceInner {
    fn version(&self) -> &str {
        if self.editor_version.is_empty() {
            "0.1.0"
        } else {
            &self.editor_version
        }
    }

    fn is_read_only(&self) -> bool {
        self.metadata
            .read()
            .unwrap_or_else(|e| e.into_inner())
            .read_only
    }

    fn modal_title(&self) -> String {
        self.modal_dialog
            .read()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    fn server_info_payload(&self) -> ServerInfoResponse {
        let meta = self.metadata.read().unwrap_or_else(|e| e.into_inner());
        ServerInfoResponse {
            version: self.version().to_owned(),
            endpoint: self.endpoint.clone(),
            read_only: meta.read_only,
            tool_count: all_tools().len() as u32,
            pid: self.pid,
            project_name: meta.project_name.clone(),
            project_root: meta.project_root.clone(),
        }
    }

    fn server_info_json(&self) -> String {
        let info = self.server_info_payload();
        serde_json::to_string(&json!({
            "version": info.version,
            "endpoint": info.endpoint,
            "read_only": info.read_only,
            "tool_count": info.tool_count,
            "pid": info.pid,
            "project_name": info.project_name,
            "project_root": info.project_root,
        }))
        .unwrap_or_default()
    }

    fn write_instance_descriptor(&self) {
        let Some(ref dir) = self.instances_dir else {
            return;
        };
        let meta = self.metadata.read().unwrap_or_else(|e| e.into_inner());
        let desc = InstanceDescriptor::new(
            self.pid,
            &self.endpoint,
            &self.token,
            &meta.project_name,
            &meta.project_root,
            self.version(),
            meta.read_only,
        );
        drop(meta);
        if let Ok(path) = write_instance_file(dir, &desc) {
            *self.instance_file.lock().unwrap_or_else(|e| e.into_inner()) = Some(path);
        }
    }

    fn remove_instance_descriptor(&self) {
        if let Some(path) = self
            .instance_file
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            remove_instance_file(&path);
        }
    }

    fn effective_timeout(&self, default_timeout: Duration) -> Duration {
        self.timeout_override.unwrap_or(default_timeout)
    }

    fn project_key(&self) -> String {
        let host_root = self.host.project_root();
        if host_root.is_some() {
            return canonical_project_key(host_root.as_deref());
        }
        let meta_root = self
            .metadata
            .read()
            .unwrap_or_else(|e| e.into_inner())
            .project_root
            .clone();
        if meta_root.is_empty() {
            "*".to_owned()
        } else {
            canonical_project_key(Some(std::path::Path::new(&meta_root)))
        }
    }

    async fn invoke_host_raw(
        &self,
        client: &str,
        tool: &str,
        args_json: &str,
        timeout: Duration,
    ) -> Result<InvokeToolResponse, Status> {
        let modal = self.modal_title();
        if !modal.is_empty() {
            return Ok(tool_err_response(&format!(
                "editor is showing a modal dialog: {modal}"
            )));
        }

        let effective = self.effective_timeout(timeout);
        if effective.is_zero() {
            return Err(Status::deadline_exceeded("editor did not respond"));
        }

        let ctx = CallContext {
            client: client.to_owned(),
            read_only: self.is_read_only(),
            server_endpoint: self.endpoint.clone(),
            editor_version: self.version().to_owned(),
        };

        let fut = self.host.invoke(ctx, tool, args_json);
        match tokio::time::timeout(effective, fut).await {
            Ok(out) => {
                let images = out
                    .images
                    .iter()
                    .map(|img| ImagePng {
                        data: img.data.clone(),
                        label: img.label.clone(),
                    })
                    .collect();
                Ok(InvokeToolResponse {
                    ok: out.ok,
                    result_json: out.result_json(),
                    images,
                    job_id: String::new(),
                })
            }
            Err(_) => Err(Status::deadline_exceeded("editor did not respond")),
        }
    }

    /// Full execution path for one catalogued tool:
    /// modal fast-fail -> consent approval -> scope check -> Review Mode ->
    /// host invocation -> activity journal recording.
    async fn run_tool(
        self: &Arc<Self>,
        client: String,
        spec: &'static ToolSpec,
        args_json: String,
    ) -> Result<InvokeToolResponse, Status> {
        let modal = self.modal_title();
        if !modal.is_empty() {
            return Ok(tool_err_response(&format!(
                "editor is showing a modal dialog: {modal}"
            )));
        }

        let proj_key = self.project_key();
        let bypass_approval = spec.name == "ping" || spec.name.starts_with("__");

        // 1. Per-client approval & scope enforcement (B1)
        let client_scope: Option<RpcClientScope> = if !bypass_approval
            && self.consent.require_client_approval()
        {
            if let Some(grant) = self.consent.find_grant(&proj_key, &client) {
                Some(grant.scope)
            } else {
                let wait = Duration::from_secs(self.consent.approval_timeout_secs());
                match self
                    .consent
                    .request_approval_async(&client, spec.name, &proj_key, wait)
                    .await
                {
                    ApprovalOutcome::Decided(scope) => Some(scope),
                    ApprovalOutcome::TimedOut(msg) => return Ok(tool_err_response(&msg)),
                }
            }
        } else {
            self.consent.find_grant(&proj_key, &client).map(|g| g.scope)
        };

        if let Some(scope) = client_scope
            && let Err(msg) = scope.check_tool(&client, spec.name, spec.scope)
        {
            return Ok(tool_err_response(&msg));
        }

        let should_journal = !spec.name.starts_with("__")
            && spec.name != "ping"
            && spec.name != "read_console"
            && spec.name != "play_logs";
        let args_summary = if should_journal {
            ActivityJournal::summarize_args(spec.name, &args_json)
        } else {
            String::new()
        };
        let undo_before = self.host.undo_depth();
        let started = Instant::now();

        // 2. Review Mode pause/resume for `apply_scene_operations` and
        //    `create_or_update_asset` when `dry_run` is not true (B2).
        let parsed_args = serde_json::from_str::<JsonValue>(&args_json).ok();
        let is_dry_run = parsed_args
            .as_ref()
            .and_then(|v| v.get("dry_run"))
            .and_then(JsonValue::as_bool)
            .unwrap_or(false);
        let review_tool = matches!(
            spec.name,
            "apply_scene_operations" | "create_or_update_asset"
        ) && !is_dry_run;

        let mut diff_summary: Option<String> = None;
        if review_tool && self.consent.should_review_agent_edits(&proj_key, &client) {
            let mut dry_obj = parsed_args
                .as_ref()
                .and_then(JsonValue::as_object)
                .cloned()
                .unwrap_or_default();
            dry_obj.insert("dry_run".to_owned(), JsonValue::Bool(true));
            let dry_json =
                serde_json::to_string(&JsonValue::Object(dry_obj)).unwrap_or_else(|_| "{}".into());

            let timeout = Duration::from_secs(u64::from(spec.timeout_secs));
            let dry_resp = match self
                .invoke_host_raw(&client, spec.name, &dry_json, timeout)
                .await
            {
                Ok(r) => r,
                Err(status) if status.code() == Code::DeadlineExceeded => {
                    return Ok(tool_err_response("editor did not respond"));
                }
                Err(e) => return Err(e),
            };
            if !dry_resp.ok {
                return Ok(dry_resp);
            }

            let diff_val = if spec.name == "apply_scene_operations" {
                let ops = parsed_args
                    .as_ref()
                    .and_then(|v| v.get("operations"))
                    .cloned()
                    .unwrap_or_else(|| json!([]));
                json!({
                    "kind": "scene",
                    "operations": ops,
                    "preview": serde_json::from_str::<JsonValue>(&dry_resp.result_json)
                        .unwrap_or(JsonValue::Null),
                })
            } else {
                let mut val = serde_json::from_str::<JsonValue>(&dry_resp.result_json)
                    .unwrap_or_else(|_| json!({}));
                if let Some(m) = val.as_object_mut() {
                    m.insert("kind".to_owned(), json!("asset"));
                }
                val
            };
            let diff_str = serde_json::to_string(&diff_val).unwrap_or_else(|_| "{}".into());
            diff_summary = Some(diff_str.clone());

            let summary = if args_summary.is_empty() {
                spec.name.to_owned()
            } else {
                format!("{}: {args_summary}", spec.name)
            };
            let review_wait = Duration::from_secs(self.consent.review_timeout_secs());
            match self
                .consent
                .request_review_async(&client, spec.name, summary, diff_str, review_wait)
                .await
            {
                ReviewOutcome::Accepted => {}
                ReviewOutcome::Rejected(note) => {
                    let mut payload = json!({"rejected": true});
                    if !note.is_empty() {
                        payload["note"] = json!(note);
                    }
                    return Ok(InvokeToolResponse {
                        ok: true,
                        result_json: serde_json::to_string(&payload).unwrap_or_default(),
                        images: Vec::new(),
                        job_id: String::new(),
                    });
                }
                ReviewOutcome::TimedOut(msg) => {
                    return Ok(tool_err_response(&msg));
                }
            }
        }

        // 3. Dispatch tool to host.
        let timeout = Duration::from_secs(u64::from(spec.timeout_secs));
        let result = match self
            .invoke_host_raw(&client, spec.name, &args_json, timeout)
            .await
        {
            Ok(resp) => resp,
            Err(status) if status.code() == Code::DeadlineExceeded => {
                tool_err_response("editor did not respond")
            }
            Err(e) => return Err(e),
        };

        // 4. Record in ActivityJournal.
        if should_journal {
            let undo_after = self.host.undo_depth();
            self.activity.record(ActivityEntry {
                seq: 0,
                time: String::new(),
                client,
                tool: spec.name.to_owned(),
                args_summary,
                ok: result.ok,
                mutating: spec.mode != ToolMode::Read || undo_after != undo_before,
                undo_depth_before: undo_before,
                undo_depth_after: undo_after,
                duration_ms: started.elapsed().as_millis() as u64,
                diff_summary,
            });
        }

        Ok(result)
    }

    async fn invoke_batch_single_tool(
        self: &Arc<Self>,
        client: String,
        spec: &'static ToolSpec,
        args_json: String,
    ) -> Result<InvokeToolResponse, Status> {
        match spec.name {
            "get_server_info" => Ok(InvokeToolResponse {
                ok: true,
                result_json: self.server_info_json(),
                images: Vec::new(),
                job_id: String::new(),
            }),
            "list_jobs" => Ok(self.jobs.handle_list_jobs()),
            "get_job" => Ok(self.jobs.handle_get_job(&args_json)),
            "wait_job" => self.jobs.handle_wait_job(&args_json).await,
            _ => self.run_tool(client, spec, args_json).await,
        }
    }

    async fn handle_batch(
        self: &Arc<Self>,
        client: String,
        args_json: &str,
        background: bool,
    ) -> Result<InvokeToolResponse, Status> {
        let validated = match validate_batch(args_json, self.is_read_only()) {
            Ok(v) => v,
            Err(err_resp) => return Ok(err_resp),
        };

        let total_timeout = validated.total_timeout_secs;

        if background {
            let inner = self.clone();
            let job = self.jobs.start("batch", async move {
                let resp = execute_batch_steps(
                    validated,
                    || inner.is_read_only(),
                    |sp, step_args| {
                        let inner = inner.clone();
                        let cl = client.clone();
                        async move { inner.invoke_batch_single_tool(cl, sp, step_args).await }
                    },
                )
                .await;
                Ok(resp)
            });
            return Ok(background_started_response(&job.id, "batch"));
        }

        if total_timeout > 60 {
            let inner = self.clone();
            let job = self.jobs.start("batch", async move {
                let resp = execute_batch_steps(
                    validated,
                    || inner.is_read_only(),
                    |sp, step_args| {
                        let inner = inner.clone();
                        let cl = client.clone();
                        async move { inner.invoke_batch_single_tool(cl, sp, step_args).await }
                    },
                )
                .await;
                Ok(resp)
            });

            let budget = self
                .timeout_override
                .map(|o| o.min(DEFAULT_BATCH_SYNC_BUDGET))
                .unwrap_or(DEFAULT_BATCH_SYNC_BUDGET);

            if tokio::time::timeout(budget, job.wait_done()).await.is_ok() {
                let (resp, err_msg) = job.terminal_outcome();
                if let Some(r) = resp {
                    return Ok(r);
                }
                return Ok(tool_err_response(&err_msg));
            }
            return Ok(background_started_response(&job.id, "batch"));
        }

        let inner = self.clone();
        let resp = execute_batch_steps(
            validated,
            || inner.is_read_only(),
            |sp, step_args| {
                let inner = inner.clone();
                let cl = client.clone();
                async move { inner.invoke_batch_single_tool(cl, sp, step_args).await }
            },
        )
        .await;
        Ok(resp)
    }

    fn spawn_log_stream(
        self: &Arc<Self>,
        client: String,
        tool: &'static str,
        initial_cursor: Option<u64>,
        min_level: Option<String>,
        levels: Vec<String>,
    ) -> ReceiverStream<Result<ConsoleEntry, Status>> {
        let (tx, rx) = mpsc::channel::<Result<ConsoleEntry, Status>>(128);
        let inner = self.clone();
        tokio::spawn(async move {
            let mut cursor = initial_cursor;
            let timeout = Duration::from_secs(u64::from(DEFAULT_TIMEOUT_SECS));
            loop {
                if tx.is_closed() {
                    break;
                }
                let mut args_map = Map::new();
                args_map.insert("limit".to_owned(), json!(200));
                if let Some(c) = cursor {
                    args_map.insert("cursor".to_owned(), json!(c));
                }
                if let Some(ref lvl) = min_level
                    && !lvl.is_empty()
                {
                    args_map.insert("min_level".to_owned(), json!(lvl));
                }
                if !levels.is_empty() {
                    args_map.insert("levels".to_owned(), json!(levels));
                }
                let raw_args =
                    serde_json::to_string(&JsonValue::Object(args_map)).unwrap_or_else(|_| "{}".into());

                let reply = match inner
                    .invoke_host_raw(&client, tool, &raw_args, timeout)
                    .await
                {
                    Ok(r) => r,
                    Err(status) => {
                        let _ = tx.send(Err(status)).await;
                        break;
                    }
                };

                if !reply.ok {
                    if cursor.is_some() && reply.result_json.contains("cursor") {
                        cursor = None;
                        continue;
                    }
                    let _ = tx
                        .send(Err(Status::internal(format!(
                            "{tool} failed: {}",
                            reply.result_json
                        ))))
                        .await;
                    break;
                }

                let page: JsonValue = match serde_json::from_str(&reply.result_json) {
                    Ok(v) => v,
                    Err(e) => {
                        let _ = tx
                            .send(Err(Status::internal(format!("invalid {tool} JSON: {e}"))))
                            .await;
                        break;
                    }
                };

                if let Some(entries) = page.get("entries").and_then(JsonValue::as_array) {
                    for e in entries {
                        let entry = ConsoleEntry {
                            seq: e.get("seq").and_then(JsonValue::as_u64).unwrap_or(0),
                            level: e
                                .get("level")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            source: e
                                .get("source")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            text: e
                                .get("text")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                        };
                        if tx.send(Ok(entry)).await.is_err() {
                            return;
                        }
                    }
                }

                if let Some(next_cursor) = page.get("next_cursor").and_then(JsonValue::as_u64) {
                    cursor = Some(next_cursor);
                }

                if page
                    .get("truncated")
                    .and_then(JsonValue::as_bool)
                    .unwrap_or(false)
                {
                    continue;
                }

                tokio::select! {
                    _ = tokio::time::sleep(inner.stream_poll_interval) => {}
                    _ = tx.closed() => { break; }
                }
            }
        });
        ReceiverStream::new(rx)
    }
}

fn incoming_client(md: &MetadataMap) -> String {
    md.get("x-mercury-client")
        .and_then(|v| v.to_str().ok())
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .unwrap_or("unknown")
        .to_owned()
}

/// Extracts Sentry distributed tracing headers (`sentry-trace`, `baggage`)
/// from incoming tonic gRPC request metadata.
fn extract_trace_headers(md: &MetadataMap) -> Vec<(&'static str, String)> {
    let mut headers = Vec::with_capacity(2);
    for key in ["sentry-trace", "baggage"] {
        if let Some(val) = md.get(key)
            && let Ok(s) = val.to_str()
        {
            let trimmed = s.trim();
            if !trimmed.is_empty() {
                headers.push((key, trimmed.to_owned()));
            }
        }
    }
    headers
}

/// Runs `fut` inside an isolated per-request Sentry [`sentry::Hub`] continuing
/// the caller's distributed trace when `sentry-trace` / `baggage` metadata is
/// present on the incoming gRPC request.
///
/// When `sentry-trace` / `baggage` headers are present, this starts a server
/// transaction via [`sentry::TransactionContext::continue_from_headers`] and
/// sets it as the active span on the request hub's scope so downstream
/// `rpc.tool` spans and structured logs attach to the caller's trace tree.
async fn with_incoming_trace<F, T>(
    md: &MetadataMap,
    tx_name: &str,
    op: &str,
    fut: F,
) -> Result<T, Status>
where
    F: Future<Output = Result<T, Status>>,
{
    let headers = extract_trace_headers(md);
    if headers.is_empty() {
        return fut.await;
    }
    let hub = Arc::new(sentry::Hub::new_from_top(sentry::Hub::current()));
    let header_refs: Vec<(&str, &str)> = headers.iter().map(|(k, v)| (*k, v.as_str())).collect();
    let tx_ctx = sentry::TransactionContext::continue_from_headers(tx_name, op, header_refs);
    let tx = hub.start_transaction(tx_ctx);
    hub.configure_scope(|scope| {
        scope.set_span(Some(tx.clone().into()));
    });
    let result = fut.bind_hub(Arc::clone(&hub)).await;
    tx.set_status(if result.is_ok() {
        sentry::protocol::SpanStatus::Ok
    } else {
        sentry::protocol::SpanStatus::InternalError
    });
    tx.finish();
    result
}

#[derive(Clone)]
struct EditorServiceImpl {
    inner: Arc<RpcServiceInner>,
}

#[tonic::async_trait]
impl EditorService for EditorServiceImpl {
    type StreamConsoleStream =
        Pin<Box<dyn Stream<Item = Result<ConsoleEntry, Status>> + Send + 'static>>;
    type StreamPlayLogsStream =
        Pin<Box<dyn Stream<Item = Result<ConsoleEntry, Status>> + Send + 'static>>;

    async fn ping(&self, request: Request<PingRequest>) -> Result<Response<PingResponse>, Status> {
        let md = request.metadata().clone();
        let client = incoming_client(&md);
        let inner = self.inner.clone();
        with_incoming_trace(&md, "ping", "rpc.server", async move {
            let timeout = Duration::from_secs(u64::from(DEFAULT_TIMEOUT_SECS));
            let reply = inner.invoke_host_raw(&client, "ping", "{}", timeout).await?;
            if !reply.ok {
                return Err(Status::internal(format!(
                    "ping failed: {}",
                    reply.result_json
                )));
            }
            let parsed: JsonValue = serde_json::from_str(&reply.result_json)
                .map_err(|e| Status::internal(format!("invalid ping JSON: {e}")))?;
            Ok(Response::new(PingResponse {
                pong: parsed.get("pong").and_then(JsonValue::as_bool).unwrap_or(false),
                editor_version: parsed
                    .get("editor_version")
                    .and_then(JsonValue::as_str)
                    .unwrap_or("")
                    .to_owned(),
            }))
        })
        .await
    }

    async fn get_server_info(
        &self,
        _request: Request<GetServerInfoRequest>,
    ) -> Result<Response<ServerInfoResponse>, Status> {
        Ok(Response::new(self.inner.server_info_payload()))
    }

    async fn list_tools(
        &self,
        _request: Request<ListToolsRequest>,
    ) -> Result<Response<ListToolsResponse>, Status> {
        let tools = all_tools()
            .iter()
            .map(|spec| ToolInfo {
                name: spec.name.to_owned(),
                description: spec.description.to_owned(),
                mode: spec.mode.as_str().to_owned(),
                timeout_secs: spec.timeout_secs,
                input_schema_json: spec.input_schema_json.clone(),
            })
            .collect();
        Ok(Response::new(ListToolsResponse { tools }))
    }

    async fn invoke_tool(
        &self,
        request: Request<InvokeToolRequest>,
    ) -> Result<Response<InvokeToolResponse>, Status> {
        let md = request.metadata().clone();
        let client = incoming_client(&md);
        let req = request.into_inner();
        let name = req.tool;

        if name.starts_with("__") {
            return Err(Status::invalid_argument(format!("unknown tool \"{name}\"")));
        }

        let args_json = if req.args_json.trim().is_empty() {
            "{}".to_owned()
        } else {
            req.args_json
        };

        let tx_name = name.clone();
        let inner = self.inner.clone();
        with_incoming_trace(&md, &tx_name, "rpc.server", async move {
            match name.as_str() {
                "get_server_info" => {
                    return Ok(Response::new(InvokeToolResponse {
                        ok: true,
                        result_json: inner.server_info_json(),
                        images: Vec::new(),
                        job_id: String::new(),
                    }));
                }
                "list_jobs" => return Ok(Response::new(inner.jobs.handle_list_jobs())),
                "get_job" => return Ok(Response::new(inner.jobs.handle_get_job(&args_json))),
                "wait_job" => {
                    let resp = inner.jobs.handle_wait_job(&args_json).await?;
                    return Ok(Response::new(resp));
                }
                "batch" => {
                    let resp = inner
                        .handle_batch(client, &args_json, req.background)
                        .await?;
                    return Ok(Response::new(resp));
                }
                _ => {}
            }

            let Some(spec) = find_tool(&name) else {
                return Err(Status::invalid_argument(format!("unknown tool \"{name}\"")));
            };

            if inner.is_read_only() && !spec.is_read_only() {
                return Ok(Response::new(InvokeToolResponse {
                    ok: false,
                    result_json: r#"{"error":"read-only mode"}"#.to_owned(),
                    images: Vec::new(),
                    job_id: String::new(),
                }));
            }

            if req.background {
                let job_inner = inner.clone();
                let job_hub = Arc::new(sentry::Hub::new_from_top(sentry::Hub::current()));
                let job = inner.jobs.start(spec.name, async move {
                    job_inner
                        .run_tool(client, spec, args_json)
                        .bind_hub(job_hub)
                        .await
                });
                return Ok(Response::new(background_started_response(
                    &job.id, spec.name,
                )));
            }

            let resp = inner.run_tool(client, spec, args_json).await?;
            Ok(Response::new(resp))
        })
        .await
    }

    async fn list_resources(
        &self,
        request: Request<ListResourcesRequest>,
    ) -> Result<Response<ListResourcesResponse>, Status> {
        let md = request.metadata().clone();
        let client = incoming_client(&md);
        let inner = self.inner.clone();
        with_incoming_trace(&md, RESOURCES_LIST_TOOL, "rpc.server", async move {
            let timeout = Duration::from_secs(u64::from(DEFAULT_TIMEOUT_SECS));
            let reply = inner
                .invoke_host_raw(&client, RESOURCES_LIST_TOOL, "{}", timeout)
                .await?;
            if !reply.ok {
                return Err(Status::internal(format!(
                    "{RESOURCES_LIST_TOOL} failed: {}",
                    reply.result_json
                )));
            }
            let parsed: JsonValue = serde_json::from_str(&reply.result_json)
                .map_err(|e| Status::internal(format!("invalid {RESOURCES_LIST_TOOL} JSON: {e}")))?;

            let resources = parsed
                .get("resources")
                .and_then(JsonValue::as_array)
                .map(|arr| {
                    arr.iter()
                        .map(|r| ResourceInfo {
                            uri: r
                                .get("uri")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            name: r
                                .get("name")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            mime_type: r
                                .get("mimeType")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            description: r
                                .get("description")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                        })
                        .collect()
                })
                .unwrap_or_default();

            let templates = parsed
                .get("templates")
                .and_then(JsonValue::as_array)
                .map(|arr| {
                    arr.iter()
                        .map(|t| ResourceTemplateInfo {
                            uri_template: t
                                .get("uriTemplate")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            name: t
                                .get("name")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            mime_type: t
                                .get("mimeType")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                        })
                        .collect()
                })
                .unwrap_or_default();

            Ok(Response::new(ListResourcesResponse {
                resources,
                templates,
            }))
        })
        .await
    }

    async fn read_resource(
        &self,
        request: Request<ReadResourceRequest>,
    ) -> Result<Response<ReadResourceResponse>, Status> {
        let md = request.metadata().clone();
        let client = incoming_client(&md);
        let uri = request.into_inner().uri;
        let inner = self.inner.clone();
        with_incoming_trace(&md, RESOURCES_READ_TOOL, "rpc.server", async move {
            let args_json =
                serde_json::to_string(&json!({"uri": uri})).unwrap_or_else(|_| "{}".into());
            let timeout = Duration::from_secs(u64::from(DEFAULT_TIMEOUT_SECS));
            let reply = inner
                .invoke_host_raw(&client, RESOURCES_READ_TOOL, &args_json, timeout)
                .await?;

            if !reply.ok {
                if let Ok(err_val) = serde_json::from_str::<JsonValue>(&reply.result_json)
                    && let Some(err_msg) = err_val
                        .get("error")
                        .and_then(JsonValue::as_str)
                        .filter(|s| !s.is_empty())
                {
                    if let Some(sug) = err_val
                        .get("suggestion")
                        .and_then(JsonValue::as_str)
                        .filter(|s| !s.is_empty())
                    {
                        return Err(Status::not_found(format!(
                            "{err_msg} (did you mean \"{sug}\"?)"
                        )));
                    }
                    return Err(Status::not_found(err_msg));
                }
                return Err(Status::internal(format!(
                    "{RESOURCES_READ_TOOL} failed: {}",
                    reply.result_json
                )));
            }

            let parsed: JsonValue = serde_json::from_str(&reply.result_json)
                .map_err(|e| Status::internal(format!("invalid {RESOURCES_READ_TOOL} JSON: {e}")))?;

            let contents = parsed
                .get("contents")
                .and_then(JsonValue::as_array)
                .map(|arr| {
                    arr.iter()
                        .map(|c| ResourceContent {
                            uri: c
                                .get("uri")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            mime_type: c
                                .get("mimeType")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                            text: c
                                .get("text")
                                .and_then(JsonValue::as_str)
                                .unwrap_or("")
                                .to_owned(),
                        })
                        .collect()
                })
                .unwrap_or_default();

            Ok(Response::new(ReadResourceResponse { contents }))
        })
        .await
    }

    async fn stream_console(
        &self,
        request: Request<StreamConsoleRequest>,
    ) -> Result<Response<Self::StreamConsoleStream>, Status> {
        let client = incoming_client(request.metadata());
        let req = request.into_inner();
        let min_level = if req.min_level.is_empty() {
            None
        } else {
            Some(req.min_level)
        };
        let stream = self
            .inner
            .spawn_log_stream(client, "read_console", req.cursor, min_level, Vec::new());
        Ok(Response::new(Box::pin(stream)))
    }

    async fn stream_play_logs(
        &self,
        request: Request<StreamPlayLogsRequest>,
    ) -> Result<Response<Self::StreamPlayLogsStream>, Status> {
        let client = incoming_client(request.metadata());
        let req = request.into_inner();
        let stream = self
            .inner
            .spawn_log_stream(client, "play_logs", req.cursor, None, req.levels);
        Ok(Response::new(Box::pin(stream)))
    }
}

/// Running pure-Rust `tonic` gRPC server bound to `127.0.0.1:<port>`.
pub struct RpcServer {
    inner: Arc<RpcServiceInner>,
    addr: SocketAddr,
    shutdown_tx: Mutex<Option<oneshot::Sender<()>>>,
    join_handle: Mutex<Option<JoinHandle<()>>>,
}

impl RpcServer {
    /// Binds `127.0.0.1:<cfg.port>`, writes the optional instance descriptor,
    /// and starts serving `mercury.rpc.v1.EditorService` on the current Tokio runtime.
    pub async fn start(cfg: ServerConfig, host: Arc<dyn RpcHost>) -> Result<Self, ServerStartError> {
        if cfg.token.is_empty() {
            return Err(ServerStartError::EmptyToken);
        }

        let listener = TcpListener::bind(("127.0.0.1", cfg.port))
            .await
            .map_err(|source| ServerStartError::Bind {
                port: cfg.port,
                source,
            })?;
        let addr = listener.local_addr().map_err(|source| ServerStartError::Bind {
            port: cfg.port,
            source,
        })?;
        let endpoint = format!("http://127.0.0.1:{}", addr.port());

        let jobs = Arc::new(JobStore::new(cfg.job_ttl.unwrap_or(Duration::ZERO)));
        let consent = Arc::new(ConsentBroker::new());
        let activity = Arc::new(ActivityJournal::new());
        if !cfg.project_root.is_empty() {
            activity.set_project_root(Some(PathBuf::from(&cfg.project_root)));
        }

        let inner = Arc::new(RpcServiceInner {
            host,
            token: cfg.token.clone(),
            editor_version: cfg.editor_version,
            pid: cfg.pid,
            endpoint,
            timeout_override: cfg.tool_timeout_override,
            stream_poll_interval: cfg
                .stream_poll_interval
                .unwrap_or_else(|| Duration::from_millis(100)),
            jobs,
            consent,
            activity,
            modal_dialog: RwLock::new(String::new()),
            metadata: RwLock::new(LiveMetadata {
                read_only: cfg.read_only,
                project_name: cfg.project_name,
                project_root: cfg.project_root,
            }),
            instances_dir: cfg.instances_dir,
            instance_file: Mutex::new(None),
        });

        inner.write_instance_descriptor();

        let base_service = EditorServiceServer::new(EditorServiceImpl {
            inner: inner.clone(),
        })
        .max_decoding_message_size(MAX_MESSAGE_BYTES)
        .max_encoding_message_size(MAX_MESSAGE_BYTES);
        let service = tonic::service::interceptor::InterceptedService::new(
            base_service,
            AuthInterceptor::new(&cfg.token),
        );

        let (shutdown_tx, shutdown_rx) = oneshot::channel::<()>();
        let incoming = TcpListenerStream::new(listener);

        let handle = tokio::spawn(async move {
            let _ = Server::builder()
                .add_service(service)
                .serve_with_incoming_shutdown(incoming, async {
                    let _ = shutdown_rx.await;
                })
                .await;
        });

        Ok(Self {
            inner,
            addr,
            shutdown_tx: Mutex::new(Some(shutdown_tx)),
            join_handle: Mutex::new(Some(handle)),
        })
    }

    /// Returns the bound `http://127.0.0.1:<port>` URL.
    pub fn endpoint(&self) -> &str {
        &self.inner.endpoint
    }

    /// Returns the bound loopback socket address.
    pub fn local_addr(&self) -> SocketAddr {
        self.addr
    }

    /// Returns the bearer token required by this server.
    pub fn token(&self) -> &str {
        &self.inner.token
    }

    /// Returns the path of the active instance descriptor file, if written.
    pub fn instance_file_path(&self) -> Option<PathBuf> {
        self.inner
            .instance_file
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone()
    }

    /// Updates live metadata reported by `GetServerInfo`, the read-only gate,
    /// the activity journal's project root, and the instance descriptor file.
    pub fn update_metadata(
        &self,
        project_name: impl Into<String>,
        project_root: impl Into<String>,
        read_only: bool,
    ) {
        let pn = project_name.into();
        let pr = project_root.into();
        {
            let mut meta = self
                .inner
                .metadata
                .write()
                .unwrap_or_else(|e| e.into_inner());
            meta.project_name = pn;
            meta.project_root = pr.clone();
            meta.read_only = read_only;
        }
        self.inner.activity.set_project_root(if pr.is_empty() {
            None
        } else {
            Some(PathBuf::from(pr))
        });
        self.inner.write_instance_descriptor();
    }

    /// Sets or clears an active blocking modal dialog title. While non-empty,
    /// incoming RPC calls fast-fail instead of stalling on the UI thread.
    pub fn set_modal_dialog(&self, title: impl Into<String>) {
        *self
            .inner
            .modal_dialog
            .write()
            .unwrap_or_else(|e| e.into_inner()) = title.into();
    }

    /// Returns the currently active modal dialog title (empty when clear).
    pub fn modal_dialog(&self) -> String {
        self.inner.modal_title()
    }

    /// Returns the server's [`ConsentBroker`] handle for UI approval/review cards.
    pub fn consent(&self) -> &Arc<ConsentBroker> {
        &self.inner.consent
    }

    /// Returns the server's [`ActivityJournal`] handle.
    pub fn activity(&self) -> &Arc<ActivityJournal> {
        &self.inner.activity
    }

    /// Returns the server's [`JobStore`] handle.
    pub fn jobs(&self) -> &Arc<JobStore> {
        &self.inner.jobs
    }

    /// Gracefully stops the server (giving in-flight RPCs up to 500ms before
    /// aborting), cancels background jobs, fails pending consent cards, and
    /// removes the instance descriptor file.
    pub async fn stop(&self) {
        self.inner.consent.fail_all("the RPC server stopped");
        self.inner.jobs.cancel_all();
        self.inner.remove_instance_descriptor();
        if let Some(tx) = self
            .shutdown_tx
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            let _ = tx.send(());
        }
        let handle = self
            .join_handle
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take();
        if let Some(h) = handle {
            let abort_handle = h.abort_handle();
            if tokio::time::timeout(Duration::from_millis(500), h)
                .await
                .is_err()
            {
                abort_handle.abort();
            }
        }
    }
}

impl Drop for RpcServer {
    fn drop(&mut self) {
        self.inner.consent.fail_all("the RPC server stopped");
        self.inner.jobs.cancel_all();
        self.inner.remove_instance_descriptor();
        if let Some(tx) = self
            .shutdown_tx
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            let _ = tx.send(());
        }
        if let Some(h) = self
            .join_handle
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .take()
        {
            h.abort();
        }
    }
}

#[cfg(test)]
mod trace_tests {
    use super::*;
    use tonic::metadata::MetadataValue;

    #[test]
    fn extracts_sentry_trace_and_baggage_headers() {
        let mut md = MetadataMap::new();
        assert!(extract_trace_headers(&md).is_empty());

        md.insert(
            "sentry-trace",
            MetadataValue::from_static("0123456789abcdef0123456789abcdef-1234567890abcdef-1"),
        );
        md.insert(
            "baggage",
            MetadataValue::from_static(
                "sentry-trace_id=0123456789abcdef0123456789abcdef,sentry-public_key=abc,sentry-sampled=true",
            ),
        );
        let headers = extract_trace_headers(&md);
        assert_eq!(headers.len(), 2);
        assert_eq!(headers[0].0, "sentry-trace");
        assert_eq!(headers[1].0, "baggage");
    }

    #[tokio::test]
    async fn continues_distributed_trace_from_incoming_metadata() {
        struct CaptureTransport {
            envelopes: Arc<Mutex<Vec<sentry::Envelope>>>,
        }
        impl sentry::Transport for CaptureTransport {
            fn send_envelope(&self, envelope: sentry::Envelope) {
                self.envelopes
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .push(envelope);
            }
        }
        struct CaptureFactory {
            envelopes: Arc<Mutex<Vec<sentry::Envelope>>>,
        }
        impl sentry::TransportFactory for CaptureFactory {
            fn create_transport(
                &self,
                _options: &sentry::ClientOptions,
            ) -> Arc<dyn sentry::Transport> {
                Arc::new(CaptureTransport {
                    envelopes: Arc::clone(&self.envelopes),
                })
            }
        }

        let envelopes: Arc<Mutex<Vec<sentry::Envelope>>> = Arc::new(Mutex::new(Vec::new()));
        let mut opts = sentry::ClientOptions::new();
        opts.dsn = Some("http://testkey@127.0.0.1:9/1".parse().unwrap());
        opts.traces_sampling_strategy = sentry::TracesSamplingStrategy::FixedRate(1.0);
        opts.transport = Some(Arc::new(CaptureFactory {
            envelopes: Arc::clone(&envelopes),
        }));
        let _guard = sentry::init(opts);

        let mut md = MetadataMap::new();
        let expected_trace_id = "0123456789abcdef0123456789abcdef";
        let expected_parent_span = "1234567890abcdef";
        let trace_header = format!("{expected_trace_id}-{expected_parent_span}-1");
        md.insert(
            "sentry-trace",
            MetadataValue::try_from(trace_header.as_str()).unwrap(),
        );
        md.insert(
            "baggage",
            MetadataValue::try_from(
                format!("sentry-trace_id={expected_trace_id},sentry-sampled=true").as_str(),
            )
            .unwrap(),
        );

        let observed = with_incoming_trace(&md, "get_editor_state", "rpc.server", async {
            let active = sentry::configure_scope(|scope| scope.get_span());
            let span = active.expect("request hub should have active continued span");
            let child = span.start_child("rpc.tool", "get_editor_state");
            child.set_tag("tool", "get_editor_state");
            child.finish();
            let ctx = span.get_trace_context();
            Ok((
                ctx.trace_id.to_string(),
                ctx.parent_span_id.map(|id| id.to_string()),
            ))
        })
        .await
        .unwrap();

        assert_eq!(observed.0, expected_trace_id);
        assert_eq!(observed.1.as_deref(), Some(expected_parent_span));

        let envs = envelopes.lock().unwrap();
        let mut saw_tx = false;
        for env in envs.iter() {
            for item in env.items() {
                if let sentry::protocol::EnvelopeItem::Transaction(tx) = item {
                    saw_tx = true;
                    assert_eq!(tx.name.as_deref(), Some("get_editor_state"));
                    assert!(
                        tx.spans.iter().any(|s| s.op.as_deref() == Some("rpc.tool")),
                        "expected child rpc.tool span attached to distributed trace"
                    );
                }
            }
        }
        assert!(saw_tx, "expected continued distributed trace transaction envelope");
    }
}
