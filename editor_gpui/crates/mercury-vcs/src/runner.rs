// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Asynchronous single-process FIFO command queue backed by background worker
//! threads with immediate cancellation (`Arc<AtomicBool>` + child kill).

use std::collections::VecDeque;
use std::io::{BufRead, BufReader};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use crate::security::{vcs_strip_ansi, vcs_trim};
use crate::types::{VcsLogSink, VcsLogSource};

/// Result of a completed (or cancelled / failed-to-start) CLI invocation.
#[derive(Clone, Debug, Default)]
pub struct ProcessResult {
    pub exit_code: i32,
    pub lines: Vec<String>,
    pub error: String,
    pub cancelled: bool,
}

impl ProcessResult {
    pub fn ok(&self) -> bool {
        !self.cancelled && self.exit_code == 0 && self.error.is_empty()
    }
}

/// Specification describing how to invoke a VCS executable.
#[derive(Clone, Debug, Default)]
pub struct CommandSpec {
    pub executable: Option<PathBuf>,
    pub prefix_args: Vec<String>,
    pub environment: Vec<(String, String)>,
    pub display_name: String,
    pub missing_error: String,
}

pub type ErrorExtractor = fn(&[String], i32) -> String;
pub type ResolveCommandFn = Box<dyn Fn(&Path) -> CommandSpec + Send + Sync>;

/// A single queued VCS subprocess job.
pub struct RunnerJob<Cb> {
    pub args: Vec<String>,
    pub done: Option<Cb>,
    pub quiet: bool,
    pub op_label: String,
    pub error_extractor: Option<ErrorExtractor>,
    pub suppress_error: bool,
    pub custom_resolve: Option<ResolveCommandFn>,
}

/// Event returned when a running job finishes (either normally or via cancel).
pub struct FinishedJob<Cb> {
    pub done: Option<Cb>,
    pub result: ProcessResult,
    pub quiet: bool,
    pub suppress_error: bool,
    pub surfaced_error: bool,
}

/// Event returned when attempting to start the next queued job.
pub enum StartEvent<Cb> {
    Started { notify: bool },
    ImmediateFinish(FinishedJob<Cb>),
}

enum WorkerMessage {
    Line(String),
    Exited(i32),
}

struct ActiveProcess {
    rx: mpsc::Receiver<WorkerMessage>,
    cancel_flag: Arc<AtomicBool>,
    wake: Arc<(Mutex<bool>, Condvar)>,
    worker: Option<JoinHandle<()>>,
    exited: Option<i32>,
}

impl ActiveProcess {
    fn spawn(
        exe: &Path,
        args: &[String],
        cwd: &Path,
        env: &[(String, String)],
    ) -> Result<Self, String> {
        let mut cmd = Command::new(exe);
        cmd.args(args)
            .current_dir(cwd)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        for (k, v) in env {
            cmd.env(k, v);
        }

        let mut child = cmd.spawn().map_err(|e| e.to_string())?;
        let stdout = child.stdout.take();
        let stderr = child.stderr.take();

        let (tx, rx) = mpsc::channel::<WorkerMessage>();
        let cancel_flag = Arc::new(AtomicBool::new(false));
        let wake = Arc::new((Mutex::new(false), Condvar::new()));

        let worker_cancel = Arc::clone(&cancel_flag);
        let worker_wake = Arc::clone(&wake);

        let worker = thread::spawn(move || {
            let open_pipes = Arc::new(AtomicUsize::new(
                usize::from(stdout.is_some()) + usize::from(stderr.is_some()),
            ));

            let spawn_reader = |stream: Box<dyn std::io::Read + Send>,
                                tx: mpsc::Sender<WorkerMessage>,
                                pipes: Arc<AtomicUsize>,
                                wake: Arc<(Mutex<bool>, Condvar)>| {
                thread::spawn(move || {
                    let mut reader = BufReader::new(stream);
                    let mut buf = Vec::new();
                    loop {
                        buf.clear();
                        match reader.read_until(b'\n', &mut buf) {
                            Ok(0) => break,
                            Ok(_) => {
                                while matches!(buf.last(), Some(b'\n' | b'\r')) {
                                    buf.pop();
                                }
                                let line = String::from_utf8_lossy(&buf).into_owned();
                                if tx.send(WorkerMessage::Line(line)).is_err() {
                                    break;
                                }
                            }
                            Err(_) => break,
                        }
                    }
                    if pipes.fetch_sub(1, Ordering::AcqRel) == 1 {
                        let (lock, cvar) = &*wake;
                        if let Ok(mut guard) = lock.lock() {
                            *guard = true;
                            cvar.notify_all();
                        }
                    }
                })
            };

            let out_handle = stdout.map(|s| {
                spawn_reader(
                    Box::new(s),
                    tx.clone(),
                    Arc::clone(&open_pipes),
                    Arc::clone(&worker_wake),
                )
            });
            let err_handle = stderr.map(|s| {
                spawn_reader(
                    Box::new(s),
                    tx.clone(),
                    Arc::clone(&open_pipes),
                    Arc::clone(&worker_wake),
                )
            });

            let exit_code = loop {
                if worker_cancel.load(Ordering::Acquire) {
                    let _ = child.kill();
                    let _ = child.wait();
                    break -1;
                }
                match child.try_wait() {
                    Ok(Some(status)) => break status.code().unwrap_or(-1),
                    Ok(None) => {}
                    Err(_) => break -1,
                }
                let (lock, cvar) = &*worker_wake;
                if let Ok(guard) = lock.lock() {
                    if !worker_cancel.load(Ordering::Acquire) {
                        let _ = cvar.wait_timeout(guard, Duration::from_millis(5));
                    }
                } else {
                    thread::sleep(Duration::from_millis(5));
                }
            };

            if let Some(h) = out_handle {
                let _ = h.join();
            }
            if let Some(h) = err_handle {
                let _ = h.join();
            }
            let _ = tx.send(WorkerMessage::Exited(exit_code));
        });

        Ok(Self {
            rx,
            cancel_flag,
            wake,
            worker: Some(worker),
            exited: None,
        })
    }

    fn drain_lines(&mut self) -> Vec<String> {
        let mut lines = Vec::new();
        while let Ok(msg) = self.rx.try_recv() {
            match msg {
                WorkerMessage::Line(line) => lines.push(line),
                WorkerMessage::Exited(code) => {
                    self.exited = Some(code);
                }
            }
        }
        lines
    }

    fn exit_code(&self) -> Option<i32> {
        self.exited
    }

    fn kill_and_join(&mut self) {
        self.cancel_flag.store(true, Ordering::Release);
        let (lock, cvar) = &*self.wake;
        if let Ok(mut guard) = lock.lock() {
            *guard = true;
            cvar.notify_all();
        }
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

impl Drop for ActiveProcess {
    fn drop(&mut self) {
        self.kill_and_join();
    }
}

/// Runs a command synchronously with a timeout, capturing combined stdout/stderr
/// lines without pipe deadlock.
pub fn run_command_sync(
    exe: &Path,
    args: &[String],
    cwd: &Path,
    env: &[(String, String)],
    timeout: Duration,
) -> Result<(i32, Vec<String>), String> {
    let mut active = ActiveProcess::spawn(exe, args, cwd, env)?;
    let deadline = Instant::now() + timeout;
    let mut lines = Vec::new();
    loop {
        lines.extend(active.drain_lines());
        if let Some(code) = active.exit_code() {
            lines.extend(active.drain_lines());
            return Ok((code, lines));
        }
        if Instant::now() >= deadline {
            active.kill_and_join();
            return Err("command timed out".to_string());
        }
        thread::sleep(Duration::from_millis(2));
    }
}

/// Reusable single-process FIFO command queue.
pub struct VcsProcessRunner<Cb> {
    logs: VcsLogSink,
    source: VcsLogSource,
    resolve_command: ResolveCommandFn,
    working_dir: PathBuf,
    queue: VecDeque<RunnerJob<Cb>>,
    active: Option<ActiveProcess>,
    current: Option<RunnerJob<Cb>>,
    output: Vec<String>,
    last_error: String,
    in_batch: bool,
}

impl<Cb> VcsProcessRunner<Cb> {
    pub fn new(logs: VcsLogSink, source: VcsLogSource, resolve_command: ResolveCommandFn) -> Self {
        Self {
            logs,
            source,
            resolve_command,
            working_dir: PathBuf::new(),
            queue: VecDeque::new(),
            active: None,
            current: None,
            output: Vec::new(),
            last_error: String::new(),
            in_batch: false,
        }
    }

    pub fn set_working_dir(&mut self, dir: PathBuf) {
        self.working_dir = dir;
    }

    pub fn working_dir(&self) -> &Path {
        &self.working_dir
    }

    pub fn reset(&mut self) {
        self.queue.clear();
        self.active = None;
        self.current = None;
        self.output.clear();
        self.last_error.clear();
        self.in_batch = false;
    }

    pub fn enqueue(&mut self, job: RunnerJob<Cb>) {
        if self.working_dir.as_os_str().is_empty() {
            return;
        }
        self.queue.push_back(job);
    }

    pub fn is_busy(&self) -> bool {
        self.active.is_some() || !self.queue.is_empty()
    }

    pub fn has_pending(&self) -> bool {
        !self.queue.is_empty()
    }

    pub fn set_in_batch(&mut self, in_batch: bool) {
        self.in_batch = in_batch;
    }

    pub fn current_operation(&self) -> String {
        let Some(cur) = &self.current else {
            return String::new();
        };
        if !cur.op_label.is_empty() {
            return cur.op_label.clone();
        }
        cur.args.first().cloned().unwrap_or_default()
    }

    pub fn last_error(&self) -> &str {
        &self.last_error
    }

    pub fn clear_error(&mut self) {
        self.last_error.clear();
    }

    pub fn set_last_error(&mut self, error: impl Into<String>) {
        self.last_error = error.into();
    }

    /// Polls the active process for output and completion.
    pub fn poll_active(&mut self) -> Option<FinishedJob<Cb>> {
        let active = self.active.as_mut()?;
        let quiet = self.current.as_ref().is_some_and(|c| c.quiet);
        for raw in active.drain_lines() {
            let line = vcs_strip_ansi(&raw);
            if !quiet && !vcs_trim(&line).is_empty() {
                self.logs.process_output(self.source, &line);
            }
            self.output.push(line);
        }
        let exit_code = active.exit_code()?;

        // Drain any remaining buffered lines after exit.
        for raw in active.drain_lines() {
            let line = vcs_strip_ansi(&raw);
            if !quiet && !vcs_trim(&line).is_empty() {
                self.logs.process_output(self.source, &line);
            }
            self.output.push(line);
        }
        self.active = None;

        let op_name = self.current_operation();
        let job = self.current.take()?;
        let lines = std::mem::take(&mut self.output);

        let mut error = job
            .error_extractor
            .map(|f| f(&lines, exit_code))
            .unwrap_or_default();

        if exit_code != 0 && error.is_empty() {
            for line in lines.iter().rev() {
                let trimmed = vcs_trim(line);
                if !trimmed.is_empty() {
                    error = trimmed;
                    break;
                }
            }
        }
        if exit_code != 0 && error.is_empty() {
            error = format!("{op_name} failed (exit code {exit_code})");
        }

        let mut surfaced_error = false;
        if !error.is_empty() {
            if !job.suppress_error {
                if job.quiet && self.last_error != error {
                    self.logs
                        .error(self.source, format!("{op_name}: {error}"));
                }
                self.last_error = error.clone();
                surfaced_error = true;
            }
        } else if !job.quiet && !self.last_error.is_empty() {
            self.last_error.clear();
        }

        Some(FinishedJob {
            done: job.done,
            result: ProcessResult {
                exit_code,
                lines,
                error,
                cancelled: false,
            },
            quiet: job.quiet,
            suppress_error: job.suppress_error,
            surfaced_error,
        })
    }

    /// Starts the next queued job if no process is currently active.
    pub fn start_next(&mut self) -> Option<StartEvent<Cb>> {
        if self.active.is_some() {
            return None;
        }
        let job = self.queue.pop_front()?;

        // Starting a new explicit user action clears any stale error from an
        // earlier failed command; quiet background refreshes keep the last
        // error visible until dismissed or superseded by a new user action.
        if !job.quiet && !self.last_error.is_empty() {
            self.last_error.clear();
        }

        let spec = if let Some(custom) = &job.custom_resolve {
            custom(&self.working_dir)
        } else {
            (self.resolve_command)(&self.working_dir)
        };

        let Some(executable) = spec.executable else {
            let error = spec.missing_error;
            if !job.suppress_error {
                if self.last_error != error {
                    self.logs.error(self.source, &error);
                }
                self.last_error = error.clone();
            }
            return Some(StartEvent::ImmediateFinish(FinishedJob {
                done: job.done,
                result: ProcessResult {
                    exit_code: -1,
                    lines: Vec::new(),
                    error,
                    cancelled: false,
                },
                quiet: job.quiet,
                suppress_error: job.suppress_error,
                surfaced_error: !job.suppress_error,
            }));
        };

        let mut full_args = Vec::with_capacity(spec.prefix_args.len() + job.args.len());
        full_args.extend(spec.prefix_args.iter().cloned());
        full_args.extend(job.args.iter().cloned());

        if !job.quiet {
            let mut cmd_str = spec.display_name.clone();
            for arg in &job.args {
                cmd_str.push(' ');
                if arg.contains(' ') {
                    cmd_str.push('"');
                    cmd_str.push_str(arg);
                    cmd_str.push('"');
                } else {
                    cmd_str.push_str(arg);
                }
            }
            self.logs.info(self.source, format!("> {cmd_str}"));
        }

        self.output.clear();
        match ActiveProcess::spawn(&executable, &full_args, &self.working_dir, &spec.environment) {
            Ok(active) => {
                let notify = !self.in_batch || !job.quiet;
                self.in_batch = true;
                self.active = Some(active);
                self.current = Some(job);
                Some(StartEvent::Started { notify })
            }
            Err(err) => {
                let error = format!(
                    "{err} (set the {} executable in Options)",
                    spec.display_name
                );
                if !job.suppress_error {
                    if self.last_error != error {
                        self.logs.error(self.source, &error);
                    }
                    self.last_error = error.clone();
                }
                Some(StartEvent::ImmediateFinish(FinishedJob {
                    done: job.done,
                    result: ProcessResult {
                        exit_code: -1,
                        lines: Vec::new(),
                        error,
                        cancelled: false,
                    },
                    quiet: job.quiet,
                    suppress_error: job.suppress_error,
                    surfaced_error: !job.suppress_error,
                }))
            }
        }
    }

    /// Cancels and kills the currently running subprocess, leaving queued jobs
    /// intact.
    pub fn cancel_current(&mut self) -> Option<FinishedJob<Cb>> {
        let mut active = self.active.take()?;
        active.kill_and_join();
        self.output.clear();
        let job = self.current.take()?;
        self.logs
            .warning(self.source, "Cancelled running command");
        self.in_batch = !self.queue.is_empty();
        Some(FinishedJob {
            done: job.done,
            result: ProcessResult {
                exit_code: -1,
                lines: Vec::new(),
                error: "Command cancelled".to_string(),
                cancelled: true,
            },
            quiet: job.quiet,
            suppress_error: job.suppress_error,
            surfaced_error: false,
        })
    }

    /// Cancels all queued jobs and kills any currently running subprocess.
    pub fn cancel_all(&mut self) -> (bool, Option<FinishedJob<Cb>>) {
        let had_work = self.active.is_some() || !self.queue.is_empty();
        self.queue.clear();
        self.output.clear();
        self.in_batch = false;
        if let Some(mut active) = self.active.take() {
            active.kill_and_join();
            let job = self.current.take();
            let finished = job.map(|j| FinishedJob {
                done: j.done,
                result: ProcessResult {
                    exit_code: -1,
                    lines: Vec::new(),
                    error: "Command cancelled".to_string(),
                    cancelled: true,
                },
                quiet: j.quiet,
                suppress_error: j.suppress_error,
                surfaced_error: false,
            });
            (had_work, finished)
        } else {
            self.current = None;
            (had_work, None)
        }
    }
}
