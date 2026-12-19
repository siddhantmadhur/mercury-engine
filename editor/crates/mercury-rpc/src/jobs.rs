// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Background RPC job tracking, polling, waiting, cancellation, and lazy TTL
//! expiration (mirrors `cli/internal/rpcserver/jobs.go`).

use std::collections::HashMap;
use std::future::Future;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, SystemTime};

use serde_json::{Map, Value as JsonValue, json};
use tokio::sync::watch;
use tokio::task::JoinHandle;
use tonic::Status;

use crate::proto::InvokeToolResponse;
use crate::util::{fill_random_bytes, format_rfc3339_nano_utc};

/// Default retention period for finished background jobs (10 minutes).
pub const DEFAULT_JOB_TTL: Duration = Duration::from_secs(600);
/// Default `wait_job` maximum wait duration in seconds.
pub const DEFAULT_WAIT_SECS: f64 = 50.0;
/// Hard ceiling for `wait_job` `max_secs`.
pub const MAX_WAIT_SECS: f64 = 600.0;

/// Lifecycle state of one background RPC job.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum JobState {
    Running,
    Done,
    Error,
}

impl JobState {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Running => "running",
            Self::Done => "done",
            Self::Error => "error",
        }
    }
}

/// Injectable clock for deterministic TTL expiry tests.
pub type ClockFn = Arc<dyn Fn() -> SystemTime + Send + Sync>;

struct BgJobInner {
    state: JobState,
    finished_at: Option<SystemTime>,
    resp: Option<InvokeToolResponse>,
    err_msg: String,
    handle: Option<JoinHandle<()>>,
}

/// Handle to one background job tracked by [`JobStore`].
pub struct BgJob {
    pub id: String,
    pub tool: String,
    pub started_at: SystemTime,
    done_rx: watch::Receiver<bool>,
    inner: Mutex<BgJobInner>,
}

impl BgJob {
    /// Returns `true` if the job has reached a terminal state.
    pub fn is_done(&self) -> bool {
        *self.done_rx.borrow()
    }

    /// Waits asynchronously until the job completes.
    pub async fn wait_done(&self) {
        let mut rx = self.done_rx.clone();
        while !*rx.borrow() {
            if rx.changed().await.is_err() {
                break;
            }
        }
    }

    /// Returns the stored terminal response / error message if finished.
    pub fn terminal_outcome(&self) -> (Option<InvokeToolResponse>, String) {
        let g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        (g.resp.clone(), g.err_msg.clone())
    }

    /// Builds the compact summary object used by `list_jobs`.
    pub fn summary(&self, now: SystemTime) -> JsonValue {
        let (state, finished_at, image_count, err_msg) = {
            let g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            (
                g.state,
                g.finished_at,
                g.resp.as_ref().map(|r| r.images.len()).unwrap_or(0),
                g.err_msg.clone(),
            )
        };
        let elapsed_end = finished_at.unwrap_or(now);
        let elapsed_ms = elapsed_end
            .duration_since(self.started_at)
            .unwrap_or_default()
            .as_millis() as i64;

        let mut entry = Map::new();
        entry.insert("job_id".to_owned(), json!(self.id));
        entry.insert("tool".to_owned(), json!(self.tool));
        entry.insert("status".to_owned(), json!(state.as_str()));
        entry.insert(
            "started_at".to_owned(),
            json!(format_rfc3339_nano_utc(self.started_at)),
        );
        entry.insert("elapsed_ms".to_owned(), json!(elapsed_ms));
        if let Some(fin) = finished_at {
            entry.insert(
                "finished_at".to_owned(),
                json!(format_rfc3339_nano_utc(fin)),
            );
        }
        if state != JobState::Running {
            entry.insert("ok".to_owned(), json!(state == JobState::Done));
            if image_count > 0 {
                entry.insert("image_count".to_owned(), json!(image_count));
            }
            if !err_msg.is_empty() {
                entry.insert("error".to_owned(), json!(err_msg));
            }
        }
        JsonValue::Object(entry)
    }

    /// Builds the full `InvokeToolResponse` (including attached PNG images) used
    /// by `get_job` and `wait_job`.
    pub fn detail_response(&self, now: SystemTime) -> InvokeToolResponse {
        let (state, finished_at, resp, err_msg) = {
            let g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            (g.state, g.finished_at, g.resp.clone(), g.err_msg.clone())
        };
        let elapsed_end = finished_at.unwrap_or(now);
        let elapsed_ms = elapsed_end
            .duration_since(self.started_at)
            .unwrap_or_default()
            .as_millis() as i64;

        let mut payload = Map::new();
        payload.insert("job_id".to_owned(), json!(self.id));
        payload.insert("tool".to_owned(), json!(self.tool));
        payload.insert("status".to_owned(), json!(state.as_str()));
        payload.insert(
            "started_at".to_owned(),
            json!(format_rfc3339_nano_utc(self.started_at)),
        );
        payload.insert("elapsed_ms".to_owned(), json!(elapsed_ms));
        if let Some(fin) = finished_at {
            payload.insert(
                "finished_at".to_owned(),
                json!(format_rfc3339_nano_utc(fin)),
            );
        }

        let mut images = Vec::new();
        if state != JobState::Running {
            payload.insert("ok".to_owned(), json!(state == JobState::Done));
            if let Some(r) = resp {
                let raw = r.result_json.trim();
                if !raw.is_empty() {
                    match serde_json::from_str::<JsonValue>(raw) {
                        Ok(val) => {
                            payload.insert("result".to_owned(), val);
                        }
                        Err(_) => {
                            payload.insert("result".to_owned(), json!(raw));
                        }
                    }
                }
                if !r.images.is_empty() {
                    payload.insert("image_count".to_owned(), json!(r.images.len()));
                }
                images = r.images;
            }
            if !err_msg.is_empty() {
                payload.insert("error".to_owned(), json!(err_msg));
            }
        }

        InvokeToolResponse {
            ok: true,
            result_json: serde_json::to_string(&JsonValue::Object(payload)).unwrap_or_default(),
            images,
            job_id: self.id.clone(),
        }
    }
}

/// Thread-safe background job store owned by the RPC server.
pub struct JobStore {
    ttl: Duration,
    clock: Mutex<ClockFn>,
    seq: AtomicU64,
    jobs: Mutex<HashMap<String, Arc<BgJob>>>,
}

impl JobStore {
    /// Creates a new store with the given `ttl` (`Duration::ZERO` uses [`DEFAULT_JOB_TTL`]).
    pub fn new(ttl: Duration) -> Self {
        let ttl = if ttl.is_zero() { DEFAULT_JOB_TTL } else { ttl };
        Self {
            ttl,
            clock: Mutex::new(Arc::new(SystemTime::now)),
            seq: AtomicU64::new(0),
            jobs: Mutex::new(HashMap::new()),
        }
    }

    /// Replaces the wall-clock provider (intended for deterministic TTL tests).
    pub fn set_clock(&self, clock: ClockFn) {
        *self.clock.lock().unwrap_or_else(|e| e.into_inner()) = clock;
    }

    /// Reads the current timestamp from the configured clock.
    pub fn now(&self) -> SystemTime {
        let f = self.clock.lock().unwrap_or_else(|e| e.into_inner()).clone();
        f()
    }

    fn next_id(&self) -> String {
        let n = self.seq.fetch_add(1, Ordering::Relaxed) + 1;
        let mut bytes = [0u8; 4];
        fill_random_bytes(&mut bytes);
        format!("job-{n}-{}", hex::encode(bytes))
    }

    fn sweep_locked(&self, jobs: &mut HashMap<String, Arc<BgJob>>, now: SystemTime) {
        jobs.retain(|_, job| {
            let g = job.inner.lock().unwrap_or_else(|e| e.into_inner());
            if g.state == JobState::Running {
                return true;
            }
            let Some(fin) = g.finished_at else {
                return true;
            };
            now.duration_since(fin).unwrap_or_default() < self.ttl
        });
    }

    /// Spawns `fut` as a tracked background job on the current Tokio runtime.
    pub fn start<F>(self: &Arc<Self>, tool: impl Into<String>, fut: F) -> Arc<BgJob>
    where
        F: Future<Output = Result<InvokeToolResponse, Status>> + Send + 'static,
    {
        let now = self.now();
        let (done_tx, done_rx) = watch::channel(false);
        let job = Arc::new(BgJob {
            id: self.next_id(),
            tool: tool.into(),
            started_at: now,
            done_rx,
            inner: Mutex::new(BgJobInner {
                state: JobState::Running,
                finished_at: None,
                resp: None,
                err_msg: String::new(),
                handle: None,
            }),
        });

        {
            let mut jobs = self.jobs.lock().unwrap_or_else(|e| e.into_inner());
            self.sweep_locked(&mut jobs, now);
            jobs.insert(job.id.clone(), job.clone());
        }

        let store = self.clone();
        let job_task = job.clone();
        let handle = tokio::spawn(async move {
            let outcome = fut.await;
            let finished = store.now();
            {
                let mut g = job_task.inner.lock().unwrap_or_else(|e| e.into_inner());
                if g.state == JobState::Running {
                    g.finished_at = Some(finished);
                    match outcome {
                        Err(status) => {
                            g.state = JobState::Error;
                            g.err_msg = status.message().to_owned();
                        }
                        Ok(resp) => {
                            g.state = if resp.ok {
                                JobState::Done
                            } else {
                                JobState::Error
                            };
                            g.resp = Some(resp);
                        }
                    }
                }
                g.handle = None;
            }
            let _ = done_tx.send(true);
        });

        {
            let mut g = job.inner.lock().unwrap_or_else(|e| e.into_inner());
            if g.state == JobState::Running {
                g.handle = Some(handle);
            }
        }

        job
    }

    /// Retrieves a job by ID after lazy expiration sweep.
    pub fn get(&self, id: &str) -> Option<Arc<BgJob>> {
        let now = self.now();
        let mut jobs = self.jobs.lock().unwrap_or_else(|e| e.into_inner());
        self.sweep_locked(&mut jobs, now);
        jobs.get(id).cloned()
    }

    /// Lists all active and non-expired jobs sorted by `(started_at, id)`.
    pub fn list(&self) -> Vec<Arc<BgJob>> {
        let now = self.now();
        let mut jobs = self.jobs.lock().unwrap_or_else(|e| e.into_inner());
        self.sweep_locked(&mut jobs, now);
        let mut out: Vec<_> = jobs.values().cloned().collect();
        out.sort_by(|a, b| a.started_at.cmp(&b.started_at).then_with(|| a.id.cmp(&b.id)));
        out
    }

    /// Cancels a running background job by ID. Returns `true` if the job was
    /// running and is now canceled.
    pub fn cancel_job(&self, id: &str) -> bool {
        let Some(job) = self.get(id) else {
            return false;
        };
        let now = self.now();
        let mut g = job.inner.lock().unwrap_or_else(|e| e.into_inner());
        if g.state != JobState::Running {
            return false;
        }
        if let Some(handle) = g.handle.take() {
            handle.abort();
        }
        g.state = JobState::Error;
        g.finished_at = Some(now);
        g.err_msg = "job canceled".to_owned();
        true
    }

    /// Aborts all still-running background jobs (called on server shutdown).
    pub fn cancel_all(&self) {
        let jobs = self.list();
        for job in jobs {
            let mut g = job.inner.lock().unwrap_or_else(|e| e.into_inner());
            if let Some(handle) = g.handle.take() {
                handle.abort();
            }
            if g.state == JobState::Running {
                g.state = JobState::Error;
                g.finished_at = Some(self.now());
                g.err_msg = "the RPC server stopped".to_owned();
            }
        }
    }

    /// Implements the `list_jobs` pseudo-tool.
    pub fn handle_list_jobs(&self) -> InvokeToolResponse {
        let now = self.now();
        let items: Vec<JsonValue> = self.list().into_iter().map(|j| j.summary(now)).collect();
        InvokeToolResponse {
            ok: true,
            result_json: serde_json::to_string(&json!({"jobs": items})).unwrap_or_default(),
            images: Vec::new(),
            job_id: String::new(),
        }
    }

    /// Implements the `get_job` pseudo-tool.
    pub fn handle_get_job(&self, args_json: &str) -> InvokeToolResponse {
        let parsed: serde_json::Result<JsonValue> = serde_json::from_str(args_json);
        let obj = match parsed {
            Ok(JsonValue::Object(map)) => map,
            Ok(_) => return tool_err_response("invalid get_job arguments: expected JSON object"),
            Err(e) => return tool_err_response(&format!("invalid get_job arguments: {e}")),
        };
        let job_id = obj
            .get("job_id")
            .and_then(JsonValue::as_str)
            .map(str::trim)
            .unwrap_or("");
        if job_id.is_empty() {
            return tool_err_response("job_id is required");
        }
        let Some(job) = self.get(job_id) else {
            return tool_err_response(&format!("unknown or expired job \"{job_id}\""));
        };
        job.detail_response(self.now())
    }

    /// Implements the `wait_job` pseudo-tool.
    pub async fn handle_wait_job(&self, args_json: &str) -> Result<InvokeToolResponse, Status> {
        let parsed: serde_json::Result<JsonValue> = serde_json::from_str(args_json);
        let obj = match parsed {
            Ok(JsonValue::Object(map)) => map,
            Ok(_) => {
                return Ok(tool_err_response(
                    "invalid wait_job arguments: expected JSON object",
                ));
            }
            Err(e) => {
                return Ok(tool_err_response(&format!(
                    "invalid wait_job arguments: {e}"
                )));
            }
        };
        let job_id = obj
            .get("job_id")
            .and_then(JsonValue::as_str)
            .map(str::trim)
            .unwrap_or("");
        if job_id.is_empty() {
            return Ok(tool_err_response("job_id is required"));
        }

        let max_secs = match obj.get("max_secs") {
            None | Some(JsonValue::Null) => DEFAULT_WAIT_SECS,
            Some(v) => match v.as_f64() {
                Some(n) if n.is_finite() => n,
                _ => {
                    return Ok(tool_err_response(
                        "invalid wait_job arguments: max_secs must be a number",
                    ));
                }
            },
        };
        if !(0.0..=MAX_WAIT_SECS).contains(&max_secs) {
            return Ok(tool_err_response(&format!(
                "max_secs must be between 0 and {MAX_WAIT_SECS:.0}"
            )));
        }

        let Some(job) = self.get(job_id) else {
            return Ok(tool_err_response(&format!(
                "unknown or expired job \"{job_id}\""
            )));
        };

        if max_secs == 0.0 || job.is_done() {
            return Ok(job.detail_response(self.now()));
        }

        let dur = Duration::from_secs_f64(max_secs);
        let _ = tokio::time::timeout(dur, job.wait_done()).await;
        Ok(job.detail_response(self.now()))
    }
}

/// Builds a standard structured tool error `InvokeToolResponse`.
pub fn tool_err_response(msg: &str) -> InvokeToolResponse {
    InvokeToolResponse {
        ok: false,
        result_json: serde_json::to_string(&json!({"error": msg})).unwrap_or_default(),
        images: Vec::new(),
        job_id: String::new(),
    }
}

/// Builds the immediate response returned when a tool is launched in background.
pub fn background_started_response(job_id: &str, tool: &str) -> InvokeToolResponse {
    InvokeToolResponse {
        ok: true,
        result_json: serde_json::to_string(&json!({
            "job_id": job_id,
            "tool": tool,
            "status": JobState::Running.as_str(),
        }))
        .unwrap_or_default(),
        images: Vec::new(),
        job_id: job_id.to_owned(),
    }
}
