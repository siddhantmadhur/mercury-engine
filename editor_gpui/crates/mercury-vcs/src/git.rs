// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Git + Git LFS backend implementing [`VcsBackend`], driven through the system
//! `git` (and optional `git-lfs`) CLI run in the open project folder.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::time::Duration;

use crate::backend::VcsBackend;
use crate::runner::{
    run_command_sync, CommandSpec, ProcessResult, ResolveCommandFn, RunnerJob, StartEvent,
    VcsProcessRunner,
};
use crate::security::{
    is_valid_pattern, is_valid_remote_url, vcs_find_safe_executable, vcs_is_safe_arg_token,
    vcs_resolve_project_file, vcs_trim, weakly_canonical, write_file_atomic,
};
use crate::types::{
    GitInitOptions, SharedVcsSettings, VcsBranch, VcsCapabilities, VcsChange, VcsCheckpoint,
    VcsCheckpointResult, VcsLfsRule, VcsLock, VcsLogSink, VcsLogSource, VcsOperationState,
    VcsRemote, VcsResetMode, VcsRevision, VcsSection, VcsStash, VcsTag,
};

const HISTORY_LENGTH: usize = 200;
const MAX_UNTRACKED_PREVIEW_BYTES: usize = 64 * 1024;
const MAX_UNTRACKED_PREVIEW_LINES: usize = 500;
const UNIT_SEP: char = '\x1f';
const CHECKPOINT_PREFIX: &str = "refs/mercury/checkpoints/";
const SYNC_GIT_TIMEOUT: Duration = Duration::from_secs(15);

type GitCallback = Box<dyn FnOnce(&mut GitVcs, &ProcessResult) + Send>;

const BINARY_LFS_EXTENSIONS: &[&str] = &[
    // Textures & images
    "*.png", "*.jpg", "*.jpeg", "*.tga", "*.bmp", "*.hdr", "*.exr", "*.dds", "*.ktx", "*.ktx2",
    "*.webp", "*.psd", "*.tif", "*.tiff", // 3D models & scenes
    "*.fbx", "*.glb", "*.gltf", "*.obj", "*.blend", "*.dae", // Audio
    "*.wav", "*.ogg", "*.mp3", "*.flac", "*.aiff", // Fonts & video
    "*.ttf", "*.otf", "*.mp4", "*.webm",
];

const SCENE_LOCKABLE_EXTENSIONS: &[&str] = &["*.mmap", "*.mprefab", "*.manim"];

fn after_nth_space(line: &str, count: usize) -> Option<usize> {
    let bytes = line.as_bytes();
    let mut pos = 0;
    for _ in 0..count {
        let rel = bytes[pos..].iter().position(|&b| b == b' ')?;
        pos += rel + 1;
    }
    Some(pos)
}

fn build_git_environment(root: &Path) -> Vec<(String, String)> {
    let mut env = vec![
        ("GIT_TERMINAL_PROMPT".to_string(), "0".to_string()),
        ("GIT_PAGER".to_string(), "cat".to_string()),
        ("PAGER".to_string(), "cat".to_string()),
        ("GIT_EDITOR".to_string(), "true".to_string()),
        ("GIT_SEQUENCE_EDITOR".to_string(), "true".to_string()),
    ];
    if !root.as_os_str().is_empty() {
        let parent = root.parent().map(Path::to_path_buf);
        let canon_parent = weakly_canonical(root).and_then(|c| c.parent().map(Path::to_path_buf));
        let mut ceiling = String::new();
        if let Some(p) = &parent
            && !p.as_os_str().is_empty()
        {
            ceiling.push_str(&p.to_string_lossy());
        }
        if let Some(cp) = &canon_parent
            && !cp.as_os_str().is_empty()
            && parent.as_ref() != Some(cp)
        {
            if !ceiling.is_empty() {
                #[cfg(windows)]
                ceiling.push(';');
                #[cfg(not(windows))]
                ceiling.push(':');
            }
            ceiling.push_str(&cp.to_string_lossy());
        }
        if !ceiling.is_empty() {
            env.push(("GIT_CEILING_DIRECTORIES".to_string(), ceiling));
        }
    }
    env
}

fn build_git_prefix_args() -> Vec<String> {
    #[cfg(windows)]
    let disabled_hooks = "core.hooksPath=NUL";
    #[cfg(not(windows))]
    let disabled_hooks = "core.hooksPath=/dev/null";

    // Harden against untrusted repo-local .git/config (e.g. core.fsmonitor,
    // hooks, ext:: remotes, external diff drivers, interactive editors, and
    // custom gpg/ssh signing commands).
    [
        "--no-pager",
        "-c",
        "color.ui=never",
        "-c",
        "core.quotepath=false",
        "-c",
        "core.fsmonitor=false",
        "-c",
        disabled_hooks,
        "-c",
        "protocol.ext.allow=never",
        "-c",
        "diff.external=",
        "-c",
        "core.editor=true",
        "-c",
        "sequence.editor=true",
        "-c",
        "commit.gpgSign=false",
        "-c",
        "tag.gpgSign=false",
        "-c",
        "gpg.program=false",
        "-c",
        "gpg.ssh.program=false",
        "-c",
        "gpg.x509.program=false",
    ]
    .into_iter()
    .map(String::from)
    .collect()
}

/// Output of [`GitVcs::parse_status_porcelain_v2`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ParsedGitStatus {
    pub head_oid: String,
    pub branch: String,
    pub upstream: String,
    pub detached: bool,
    pub ahead: i32,
    pub behind: i32,
    pub changes: Vec<VcsChange>,
}

/// Git + Git LFS VCS backend.
pub struct GitVcs {
    logs: VcsLogSink,
    settings: SharedVcsSettings,
    project_root: Option<PathBuf>,

    state_revision: u64,
    locks_revision: u64,
    commit_success_rev: u64,
    amend_success_rev: u64,
    stash_success_rev: u64,
    initialized_in_session: bool,

    runner: VcsProcessRunner<GitCallback>,
    refresh_queued: bool,
    refresh_pending: bool,
    refresh_pending_network: bool,
    loaded: bool,
    show_all_branches: bool,

    head_oid: String,
    branch: String,
    upstream: String,
    detached: bool,
    ahead: i32,
    behind: i32,
    op_state: VcsOperationState,

    changes: Vec<VcsChange>,
    history: Vec<VcsRevision>,
    branches: Vec<VcsBranch>,
    tags: Vec<VcsTag>,
    remotes: Vec<VcsRemote>,
    stashes: Vec<VcsStash>,
    lfs_rules: Vec<VcsLfsRule>,
    locks: BTreeMap<String, VcsLock>,

    lfs_checked: bool,
    lfs_available: bool,
    lfs_version: String,
    lfs_status: String,

    user_name: String,
    user_email: String,
    last_commit_message: String,

    selected_path: String,
    diff_lines: Vec<String>,
    selected_revision_id: String,
    revision_lines: Vec<String>,
    selected_stash_ref: String,
    stash_diff_lines: Vec<String>,
}

impl GitVcs {
    pub fn new(logs: VcsLogSink, settings: SharedVcsSettings) -> Self {
        let resolver_settings = settings.clone();
        let resolve: ResolveCommandFn = Box::new(move |root: &Path| {
            let configured = resolver_settings.read().git_executable;
            CommandSpec {
                executable: vcs_find_safe_executable(&configured, "git", root),
                prefix_args: build_git_prefix_args(),
                environment: build_git_environment(root),
                display_name: "git".to_string(),
                missing_error: "git was not found outside the project; set an absolute path \
                                to the git executable in Options"
                    .to_string(),
            }
        });

        let runner = VcsProcessRunner::new(logs.clone(), VcsLogSource::Git, resolve);

        Self {
            logs,
            settings,
            project_root: None,
            state_revision: 1,
            locks_revision: 1,
            commit_success_rev: 0,
            amend_success_rev: 0,
            stash_success_rev: 0,
            initialized_in_session: false,
            runner,
            refresh_queued: false,
            refresh_pending: false,
            refresh_pending_network: false,
            loaded: false,
            show_all_branches: false,
            head_oid: String::new(),
            branch: String::new(),
            upstream: String::new(),
            detached: false,
            ahead: 0,
            behind: 0,
            op_state: VcsOperationState::None,
            changes: Vec::new(),
            history: Vec::new(),
            branches: Vec::new(),
            tags: Vec::new(),
            remotes: Vec::new(),
            stashes: Vec::new(),
            lfs_rules: Vec::new(),
            locks: BTreeMap::new(),
            lfs_checked: false,
            lfs_available: false,
            lfs_version: String::new(),
            lfs_status: String::new(),
            user_name: String::new(),
            user_email: String::new(),
            last_commit_message: String::new(),
            selected_path: String::new(),
            diff_lines: Vec::new(),
            selected_revision_id: String::new(),
            revision_lines: Vec::new(),
            selected_stash_ref: String::new(),
            stash_diff_lines: Vec::new(),
        }
    }

    // --- Git-specific getters ---
    pub fn is_detached_head(&self) -> bool {
        self.detached
    }

    pub fn head_oid(&self) -> &str {
        &self.head_oid
    }

    pub fn upstream(&self) -> &str {
        &self.upstream
    }

    fn bump_revision(&mut self) {
        self.state_revision += 1;
    }

    fn bump_locks_revision(&mut self) {
        self.locks_revision += 1;
    }

    fn bump_commit_success(&mut self) {
        self.commit_success_rev += 1;
        self.state_revision += 1;
    }

    fn bump_stash_success(&mut self) {
        self.stash_success_rev += 1;
        self.state_revision += 1;
    }

    fn run_git(
        &mut self,
        args: Vec<String>,
        done: Option<GitCallback>,
        quiet: bool,
        op_label: impl Into<String>,
        suppress_error: bool,
    ) {
        if self.project_root.is_none() {
            return;
        }
        self.runner.enqueue(RunnerJob {
            args,
            done,
            quiet,
            op_label: op_label.into(),
            error_extractor: None,
            suppress_error,
            custom_resolve: None,
        });
    }

    fn run_lfs(
        &mut self,
        args: Vec<String>,
        done: Option<GitCallback>,
        quiet: bool,
        op_label: impl Into<String>,
        suppress_error: bool,
    ) {
        if self.project_root.is_none() {
            return;
        }
        let resolver_settings = self.settings.clone();
        let resolve_lfs: ResolveCommandFn = Box::new(move |root: &Path| {
            let mut executable = vcs_find_safe_executable("", "git-lfs", root);
            if executable.is_none() {
                let git_exe = resolver_settings.read().git_executable;
                if !git_exe.is_empty()
                    && let Some(git_dir) = Path::new(&git_exe).parent()
                    && !git_dir.as_os_str().is_empty()
                {
                    #[cfg(windows)]
                    let sibling = git_dir.join("git-lfs.exe");
                    #[cfg(not(windows))]
                    let sibling = git_dir.join("git-lfs");
                    executable = vcs_find_safe_executable(
                        &sibling.to_string_lossy(),
                        "git-lfs",
                        root,
                    );
                }
            }
            CommandSpec {
                executable,
                prefix_args: Vec::new(),
                environment: build_git_environment(root),
                display_name: "git-lfs".to_string(),
                missing_error: "git-lfs is not installed or not on PATH".to_string(),
            }
        });

        self.runner.enqueue(RunnerJob {
            args,
            done,
            quiet,
            op_label: op_label.into(),
            error_extractor: None,
            suppress_error,
            custom_resolve: Some(resolve_lfs),
        });
    }

    fn run_git_sync(&self, args: &[String]) -> Result<Vec<String>, String> {
        let Some(root) = &self.project_root else {
            return Err("No project is open.".to_string());
        };
        let configured = self.settings.read().git_executable;
        let Some(exe) = vcs_find_safe_executable(&configured, "git", root) else {
            return Err(
                "git was not found outside the project; set an absolute path to the \
                 git executable in Options"
                    .to_string(),
            );
        };

        let mut full_args = build_git_prefix_args();
        full_args.extend(args.iter().cloned());
        let env = build_git_environment(root);

        let (exit_code, lines) = run_command_sync(&exe, &full_args, root, &env, SYNC_GIT_TIMEOUT)?;
        if exit_code != 0 {
            let mut msg = vcs_trim(&lines.join("\n"));
            if msg.is_empty() {
                msg = format!("git exited with code {exit_code}");
            }
            return Err(msg);
        }
        Ok(lines)
    }

    fn has_lfs_tracking_rules(&self) -> bool {
        self.lfs_rules.iter().any(|r| r.lfs)
    }

    fn pick_default_remote(&self) -> String {
        for r in &self.remotes {
            if r.name == "origin" {
                return r.name.clone();
            }
        }
        self.remotes
            .first()
            .map(|r| r.name.clone())
            .unwrap_or_default()
    }

    fn pick_push_remote(&self) -> String {
        if !self.upstream.is_empty() {
            for r in &self.remotes {
                if self.upstream.starts_with(&format!("{}/", r.name)) {
                    return r.name.clone();
                }
            }
            if let Some(slash) = self.upstream.find('/')
                && slash > 0
            {
                return self.upstream[..slash].to_string();
            }
        }
        self.pick_default_remote()
    }

    fn resolve_git_dir(&self) -> Option<PathBuf> {
        let root = self.project_root.as_deref()?;
        let dot_git = root.join(".git");
        if dot_git.is_dir() {
            return Some(dot_git);
        }
        if dot_git.is_file()
            && let Ok(text) = fs::read_to_string(&dot_git)
        {
            let line = vcs_trim(&text);
            if let Some(rest) = line.strip_prefix("gitdir:") {
                let target = PathBuf::from(vcs_trim(rest));
                return Some(if target.is_relative() {
                    root.join(target)
                } else {
                    target
                });
            }
        }
        None
    }

    fn detect_operation_state(&mut self) {
        self.op_state = VcsOperationState::None;
        let Some(git_dir) = self.resolve_git_dir() else {
            return;
        };
        if git_dir.join("rebase-merge").exists()
            || git_dir.join("rebase-apply").exists()
            || git_dir.join("REBASE_HEAD").exists()
        {
            self.op_state = VcsOperationState::Rebasing;
        } else if git_dir.join("MERGE_HEAD").exists() {
            self.op_state = VcsOperationState::Merging;
        } else if git_dir.join("CHERRY_PICK_HEAD").exists() {
            self.op_state = VcsOperationState::CherryPicking;
        } else if git_dir.join("REVERT_HEAD").exists() {
            self.op_state = VcsOperationState::Reverting;
        }
    }

    fn check_lfs_availability(&mut self) {
        if self.project_root.is_none() || self.lfs_checked {
            return;
        }
        self.lfs_checked = true;
        // Invoke `git-lfs` directly rather than `git lfs` so a malicious
        // repo-local `[alias] lfs = !...` can never execute.
        self.run_lfs(
            vec!["version".to_string()],
            Some(Box::new(|this, r| {
                if r.ok()
                    && let Some(first) = r.lines.first()
                {
                    this.lfs_available = true;
                    this.lfs_version = vcs_trim(first);
                } else {
                    this.lfs_available = false;
                    this.lfs_version.clear();
                    this.lfs_status = "git-lfs not detected on PATH".to_string();
                }
            })),
            true,
            "lfs version",
            true,
        );
    }

    fn refresh_git_attributes(&mut self) {
        self.lfs_rules.clear();
        let Some(root) = &self.project_root else {
            return;
        };
        let attr_path = root.join(".gitattributes");
        if let Ok(text) = fs::read_to_string(&attr_path) {
            self.lfs_rules = Self::parse_git_attributes(&text);
        }
    }

    fn write_merged_git_attributes(
        &self,
        lockable_binaries: bool,
        lockable_scenes: bool,
    ) -> bool {
        let Some(root) = &self.project_root else {
            return false;
        };
        let path = root.join(".gitattributes");
        let existing = fs::read_to_string(&path).unwrap_or_default();
        let current_rules = Self::parse_git_attributes(&existing);
        let existing_patterns: BTreeSet<String> =
            current_rules.into_iter().map(|r| r.pattern).collect();

        let mut additions = String::new();
        for ext in BINARY_LFS_EXTENSIONS {
            if existing_patterns.contains(*ext) {
                continue;
            }
            additions.push_str(ext);
            additions.push_str(" filter=lfs diff=lfs merge=lfs -text");
            if lockable_binaries {
                additions.push_str(" lockable");
            }
            additions.push('\n');
        }
        if lockable_scenes {
            for ext in SCENE_LOCKABLE_EXTENSIONS {
                if existing_patterns.contains(*ext) {
                    continue;
                }
                additions.push_str(ext);
                additions.push_str(" lockable\n");
            }
        }
        if additions.is_empty() {
            return true;
        }

        let mut merged = existing;
        if !merged.is_empty() && !merged.ends_with('\n') {
            merged.push('\n');
        }
        if !merged.is_empty() {
            merged.push('\n');
        }
        merged.push_str("# Mercury Editor Git LFS game asset rules\n");
        merged.push_str(&additions);
        write_file_atomic(&path, merged.as_bytes()).is_ok()
    }

    fn preview_untracked_file(&mut self, path: &str) {
        let Some(root) = &self.project_root else {
            return;
        };
        let Some(file) = vcs_resolve_project_file(root, path) else {
            self.diff_lines = vec!["Cannot preview path outside project".to_string()];
            self.bump_revision();
            return;
        };
        let Ok(meta) = fs::metadata(&file) else {
            self.diff_lines = vec!["Unable to read untracked file".to_string()];
            self.bump_revision();
            return;
        };
        let size = meta.len();
        let Ok(mut f) = fs::File::open(&file) else {
            self.diff_lines = vec!["Unable to open untracked file".to_string()];
            self.bump_revision();
            return;
        };

        let to_read = (size as usize).min(MAX_UNTRACKED_PREVIEW_BYTES);
        let mut buf = vec![0u8; to_read];
        let n = f.read(&mut buf).unwrap_or(0);
        buf.truncate(n);

        let probe_len = buf.len().min(8192);
        if buf[..probe_len].contains(&0) {
            self.diff_lines = vec![format!("Binary file ({size} bytes) — untracked")];
            self.bump_revision();
            return;
        }

        self.diff_lines.clear();
        self.diff_lines.push(format!("+++ b/{path} (untracked)"));
        let text = String::from_utf8_lossy(&buf);

        // Match std::getline exact semantics (splits on '\n', omits empty after
        // trailing '\n', preserves internal empty lines, strips trailing '\r').
        let mut line_count = 0usize;
        let mut rest: &str = &text;
        while !rest.is_empty() {
            let (line, next) = match rest.find('\n') {
                Some(idx) => (&rest[..idx], &rest[idx + 1..]),
                None => (rest, ""),
            };
            let line = line.strip_suffix('\r').unwrap_or(line);
            self.diff_lines.push(format!("+{line}"));
            line_count += 1;
            if line_count >= MAX_UNTRACKED_PREVIEW_LINES {
                self.diff_lines.push("... (preview truncated)".to_string());
                break;
            }
            rest = next;
        }

        if size > MAX_UNTRACKED_PREVIEW_BYTES as u64 && line_count < MAX_UNTRACKED_PREVIEW_LINES {
            self.diff_lines
                .push("... (preview truncated at 64 KiB)".to_string());
        }
        self.bump_revision();
    }

    fn query_lfs_locks(&mut self, interactive: bool) {
        if !self.lfs_available {
            if interactive {
                self.runner
                    .set_last_error("git-lfs is not installed or not on PATH");
                self.bump_revision();
            }
            return;
        }
        self.run_lfs(
            vec![
                "locks".to_string(),
                "--verify".to_string(),
                "--json".to_string(),
            ],
            Some(Box::new(move |this, r| {
                if r.ok()
                    && let Ok(parsed) = Self::parse_lfs_locks_json(&r.lines.join("\n"))
                {
                    if parsed != this.locks {
                        this.locks = parsed;
                        this.bump_locks_revision();
                    }
                    this.lfs_status = "Locks synced with remote".to_string();
                    return;
                }
                let err = r.error.clone();
                this.run_lfs(
                    vec![
                        "locks".to_string(),
                        "--cached".to_string(),
                        "--json".to_string(),
                    ],
                    Some(Box::new(move |this, cached_r| {
                        if cached_r.ok()
                            && let Ok(parsed) =
                                Self::parse_lfs_locks_json(&cached_r.lines.join("\n"))
                        {
                            if parsed != this.locks {
                                this.locks = parsed;
                                this.bump_locks_revision();
                            }
                            this.lfs_status = if err.is_empty() {
                                "Showing cached locks".to_string()
                            } else {
                                format!("Offline / cached locks ({err})")
                            };
                            return;
                        }
                        if interactive && !err.is_empty() {
                            this.runner.set_last_error(err);
                            this.bump_revision();
                        } else if !err.is_empty() {
                            this.lfs_status = err;
                        }
                    })),
                    true,
                    "lfs locks (cached)",
                    true,
                );
            })),
            !interactive,
            "lfs locks",
            !interactive,
        );
    }

    // --------------------------------------------------- Pure Parsing Helpers

    pub fn default_gitignore_text() -> &'static str {
        "\
# Generated by Mercury Editor and CMake
.mercury/
build/
cmake-build-*/
compile_commands.json
.clangd
Builds/
imgui.ini

# OS and IDE files
.DS_Store
Thumbs.db
.vs/
.idea/
*.user
*.dmp
"
    }

    pub fn mercury_lfs_attributes_block(
        lockable_binaries: bool,
        lockable_scenes: bool,
    ) -> String {
        let mut out = String::from("# Mercury Editor Git LFS game asset rules\n");
        for ext in BINARY_LFS_EXTENSIONS {
            out.push_str(ext);
            out.push_str(" filter=lfs diff=lfs merge=lfs -text");
            if lockable_binaries {
                out.push_str(" lockable");
            }
            out.push('\n');
        }
        if lockable_scenes {
            out.push_str("# Lockable Mercury scene, prefab, and animation assets\n");
            for ext in SCENE_LOCKABLE_EXTENSIONS {
                out.push_str(ext);
                out.push_str(" lockable\n");
            }
        }
        out
    }

    pub fn unquote_git_path(raw: &str) -> String {
        let bytes = raw.as_bytes();
        if bytes.len() < 2 || bytes[0] != b'"' || bytes[bytes.len() - 1] != b'"' {
            return raw.to_string();
        }
        let mut out = Vec::with_capacity(bytes.len() - 2);
        let mut i = 1;
        let end = bytes.len() - 1;
        while i < end {
            if bytes[i] == b'\\' && i + 1 < end {
                i += 1;
                match bytes[i] {
                    b'\\' => out.push(b'\\'),
                    b'"' => out.push(b'"'),
                    b't' => out.push(b'\t'),
                    b'n' => out.push(b'\n'),
                    b'r' => out.push(b'\r'),
                    b'a' => out.push(0x07),
                    b'b' => out.push(0x08),
                    b'f' => out.push(0x0C),
                    b'v' => out.push(0x0B),
                    d0 @ b'0'..=b'7'
                        if i + 2 < end
                            && matches!(bytes[i + 1], b'0'..=b'7')
                            && matches!(bytes[i + 2], b'0'..=b'7') =>
                    {
                        let val = ((d0 - b'0') << 6)
                            | ((bytes[i + 1] - b'0') << 3)
                            | (bytes[i + 2] - b'0');
                        out.push(val);
                        i += 2;
                    }
                    other => out.push(other),
                }
            } else {
                out.push(bytes[i]);
            }
            i += 1;
        }
        String::from_utf8_lossy(&out).into_owned()
    }

    pub fn parse_status_porcelain_v2(lines: &[String]) -> ParsedGitStatus {
        let mut out = ParsedGitStatus::default();
        for line in lines {
            if let Some(rest) = line.strip_prefix("# branch.oid ") {
                out.head_oid = vcs_trim(rest);
            } else if let Some(rest) = line.strip_prefix("# branch.head ") {
                let head = vcs_trim(rest);
                if head == "(detached)" {
                    out.detached = true;
                    out.branch = "(detached)".to_string();
                } else {
                    out.branch = head;
                }
            } else if let Some(rest) = line.strip_prefix("# branch.upstream ") {
                out.upstream = vcs_trim(rest);
            } else if let Some(rest) = line.strip_prefix("# branch.ab ") {
                let ab = vcs_trim(rest);
                if let Some((a, b)) = ab.split_once(' ') {
                    out.ahead = a.parse::<i32>().unwrap_or(0).abs();
                    out.behind = b.parse::<i32>().unwrap_or(0).abs();
                }
            } else if line.starts_with("1 ") && line.len() > 4 {
                // `1 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <path>`
                let bytes = line.as_bytes();
                let x = bytes[2] as char;
                let y = bytes[3] as char;
                let Some(path_pos) = after_nth_space(line, 8) else {
                    continue;
                };
                if path_pos >= line.len() {
                    continue;
                }
                let path = Self::unquote_git_path(&line[path_pos..]);
                if x != '.' && x != ' ' {
                    out.changes.push(VcsChange {
                        code: x,
                        status_pair: String::new(),
                        path: path.clone(),
                        from: String::new(),
                        section: VcsSection::Staged,
                    });
                }
                if y != '.' && y != ' ' {
                    out.changes.push(VcsChange {
                        code: y,
                        status_pair: String::new(),
                        path,
                        from: String::new(),
                        section: VcsSection::Unstaged,
                    });
                }
            } else if line.starts_with("2 ") && line.len() > 4 {
                // `2 <XY> <sub> <mH> <mI> <mW> <hH> <hI> <X><score> <path>\t<origPath>`
                let bytes = line.as_bytes();
                let x = bytes[2] as char;
                let y = bytes[3] as char;
                let Some(path_pos) = after_nth_space(line, 9) else {
                    continue;
                };
                if path_pos >= line.len() {
                    continue;
                }
                let rest = &line[path_pos..];
                let (new_path, orig_path) = match rest.split_once('\t') {
                    Some((new_p, orig_p)) => {
                        (Self::unquote_git_path(new_p), Self::unquote_git_path(orig_p))
                    }
                    None => (Self::unquote_git_path(rest), String::new()),
                };
                if x != '.' && x != ' ' {
                    out.changes.push(VcsChange {
                        code: x,
                        status_pair: String::new(),
                        path: new_path.clone(),
                        from: orig_path,
                        section: VcsSection::Staged,
                    });
                }
                if y != '.' && y != ' ' {
                    out.changes.push(VcsChange {
                        code: y,
                        status_pair: String::new(),
                        path: new_path,
                        from: String::new(),
                        section: VcsSection::Unstaged,
                    });
                }
            } else if line.starts_with("u ") && line.len() > 4 {
                // `u <XY> <sub> <m1> <m2> <m3> <mW> <h1> <h2> <h3> <path>`
                let Some(path_pos) = after_nth_space(line, 10) else {
                    continue;
                };
                if path_pos >= line.len() {
                    continue;
                }
                out.changes.push(VcsChange {
                    code: 'U',
                    status_pair: line[2..4].to_string(),
                    path: Self::unquote_git_path(&line[path_pos..]),
                    from: String::new(),
                    section: VcsSection::Conflicted,
                });
            } else if line.starts_with("? ") && line.len() > 2 {
                out.changes.push(VcsChange {
                    code: '?',
                    status_pair: String::new(),
                    path: Self::unquote_git_path(&line[2..]),
                    from: String::new(),
                    section: VcsSection::Untracked,
                });
            }
        }
        out
    }

    pub fn parse_branches_output(lines: &[String]) -> Vec<VcsBranch> {
        let mut result = Vec::new();
        for line in lines {
            if line.is_empty() {
                continue;
            }
            let fields: Vec<&str> = line.split(UNIT_SEP).collect();
            if fields.len() < 6 {
                continue;
            }
            let full_ref = fields[1];
            // Skip symbolic remote HEAD pointers like `refs/remotes/origin/HEAD`.
            if full_ref.ends_with("/HEAD") {
                continue;
            }
            result.push(VcsBranch {
                name: fields[0].to_string(),
                is_remote: full_ref.starts_with("refs/remotes/"),
                upstream: fields[2].to_string(),
                track_summary: fields[3].to_string(),
                is_current: fields[4] == "*",
                short_id: fields[5].to_string(),
            });
        }
        result
    }

    pub fn parse_tags_output(lines: &[String]) -> Vec<VcsTag> {
        let mut result = Vec::new();
        for line in lines {
            if line.is_empty() {
                continue;
            }
            let fields: Vec<&str> = line.split(UNIT_SEP).collect();
            if fields.len() < 4 {
                continue;
            }
            result.push(VcsTag {
                name: fields[0].to_string(),
                short_id: fields[1].to_string(),
                date: fields[2].to_string(),
                message: fields[3].to_string(),
            });
        }
        result
    }

    pub fn parse_remotes_output(lines: &[String]) -> Vec<VcsRemote> {
        let mut result: Vec<VcsRemote> = Vec::new();
        for line in lines {
            let Some((raw_name, raw_rest)) = line.split_once('\t') else {
                continue;
            };
            let name = vcs_trim(raw_name);
            let mut rest = vcs_trim(raw_rest);
            if name.is_empty() || rest.is_empty() {
                continue;
            }

            let mut is_push = false;
            let mut is_fetch = false;
            if let Some(stripped) = rest.strip_suffix(" (push)") {
                is_push = true;
                rest = vcs_trim(stripped);
            } else if let Some(stripped) = rest.strip_suffix(" (fetch)") {
                is_fetch = true;
                rest = vcs_trim(stripped);
            }

            let idx = if let Some(i) = result.iter().position(|r| r.name == name) {
                i
            } else {
                result.push(VcsRemote {
                    name,
                    fetch_url: String::new(),
                    push_url: String::new(),
                });
                result.len() - 1
            };

            let remote = &mut result[idx];
            if is_fetch {
                remote.fetch_url = rest.clone();
            }
            if is_push {
                remote.push_url = rest.clone();
            }
            if !is_fetch && !is_push && remote.fetch_url.is_empty() {
                remote.fetch_url = rest;
            }
        }
        for r in &mut result {
            if r.push_url.is_empty() {
                r.push_url = r.fetch_url.clone();
            }
            if r.fetch_url.is_empty() {
                r.fetch_url = r.push_url.clone();
            }
        }
        result
    }

    pub fn parse_log_output(lines: &[String]) -> Vec<VcsRevision> {
        let mut result = Vec::new();
        for line in lines {
            if line.is_empty() {
                continue;
            }
            let fields: Vec<&str> = line.split(UNIT_SEP).collect();
            if fields.len() < 6 {
                continue;
            }
            result.push(VcsRevision {
                id: fields[0].to_string(),
                short_id: fields[1].to_string(),
                author: fields[2].to_string(),
                date: fields[3].to_string(),
                refs: fields[4].to_string(),
                message: fields[5].to_string(),
                number: 0,
            });
        }
        result
    }

    pub fn parse_stash_output(lines: &[String]) -> Vec<VcsStash> {
        let mut result = Vec::new();
        for line in lines {
            if line.is_empty() {
                continue;
            }
            let fields: Vec<&str> = line.split(UNIT_SEP).collect();
            if fields.len() < 3 {
                continue;
            }
            result.push(VcsStash {
                ref_name: fields[0].to_string(),
                date: fields[1].to_string(),
                message: fields[2].to_string(),
            });
        }
        result
    }

    pub fn parse_git_attributes(text: &str) -> Vec<VcsLfsRule> {
        let mut result = Vec::new();
        for line in text.lines() {
            let trimmed = vcs_trim(line);
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }

            // First whitespace-delimited token (handling backslash-escaped
            // spaces) is the pattern; remaining tokens are attributes.
            let mut pattern = String::new();
            let mut chars = trimmed.char_indices().peekable();
            let mut attr_start = trimmed.len();
            while let Some((idx, ch)) = chars.next() {
                if ch == '\\' {
                    if let Some((_, next_ch)) = chars.next() {
                        pattern.push(next_ch);
                    } else {
                        pattern.push('\\');
                    }
                } else if ch.is_ascii_whitespace() {
                    attr_start = idx;
                    break;
                } else {
                    pattern.push(ch);
                }
            }
            if pattern.is_empty() || attr_start >= trimmed.len() {
                continue;
            }

            let mut is_lfs = false;
            let mut is_lockable = false;
            for tok in trimmed[attr_start..].split_whitespace() {
                if tok == "filter=lfs" {
                    is_lfs = true;
                }
                if tok == "lockable" {
                    is_lockable = true;
                }
            }
            if is_lfs || is_lockable {
                result.push(VcsLfsRule {
                    pattern,
                    lfs: is_lfs,
                    lockable: is_lockable,
                });
            }
        }
        result
    }

    pub fn parse_lfs_locks_json(json_text: &str) -> Result<BTreeMap<String, VcsLock>, String> {
        let mut out = BTreeMap::new();
        let trimmed = vcs_trim(json_text);
        if trimmed.is_empty() {
            return Ok(out);
        }

        let parsed: serde_json::Value =
            serde_json::from_str(&trimmed).map_err(|e| e.to_string())?;

        let mut parse_array = |arr: &serde_json::Value, ours_flag: bool| {
            let Some(items) = arr.as_array() else {
                return;
            };
            for item in items {
                let Some(obj) = item.as_object() else {
                    continue;
                };
                let Some(path) = obj.get("path").and_then(|v| v.as_str()) else {
                    continue;
                };
                if path.is_empty() {
                    continue;
                }
                let id = obj
                    .get("id")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let locked_at = obj
                    .get("locked_at")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let owner = obj
                    .get("owner")
                    .and_then(|v| v.as_object())
                    .and_then(|o| o.get("name"))
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                out.insert(
                    path.to_string(),
                    VcsLock {
                        id,
                        owner,
                        branch: String::new(),
                        locked_at,
                        ours: ours_flag,
                    },
                );
            }
        };

        if parsed.is_array() {
            parse_array(&parsed, false);
            return Ok(out);
        }
        if let Some(obj) = parsed.as_object() {
            if let Some(theirs) = obj.get("theirs") {
                parse_array(theirs, false);
            }
            if let Some(ours) = obj.get("ours") {
                parse_array(ours, true);
            }
            return Ok(out);
        }
        Err("unexpected JSON root type for git-lfs locks".to_string())
    }
}

impl VcsBackend for GitVcs {
    fn id(&self) -> &'static str {
        "git"
    }

    fn display_name(&self) -> &'static str {
        "Git"
    }

    fn lock_provider_name(&self) -> &'static str {
        "Git LFS"
    }

    fn log_source(&self) -> VcsLogSource {
        VcsLogSource::Git
    }

    fn capabilities(&self) -> VcsCapabilities {
        VcsCapabilities {
            fetch: true,
            pull: true,
            multi_remote: true,
            inline_amend: true,
            conflicts: true,
            branches_tab: true,
            stashes: true,
            lfs: true,
            locks: true,
            force_unlock: true,
            gitignore: true,
            history_ops: true,
            history_all_branches: true,
            ..Default::default()
        }
    }

    fn set_project(&mut self, project_root: Option<PathBuf>, auto_refresh: bool) {
        self.runner.reset();
        self.project_root = project_root;
        self.runner
            .set_working_dir(self.project_root.clone().unwrap_or_default());
        self.refresh_queued = false;
        self.refresh_pending = false;
        self.refresh_pending_network = false;
        self.initialized_in_session = false;
        self.loaded = false;
        self.head_oid.clear();
        self.branch.clear();
        self.upstream.clear();
        self.detached = false;
        self.ahead = 0;
        self.behind = 0;
        self.op_state = VcsOperationState::None;
        self.changes.clear();
        self.history.clear();
        self.branches.clear();
        self.tags.clear();
        self.remotes.clear();
        self.stashes.clear();
        self.lfs_rules.clear();
        if !self.locks.is_empty() {
            self.locks.clear();
            self.bump_locks_revision();
        }
        self.lfs_checked = false;
        self.lfs_available = false;
        self.lfs_version.clear();
        self.lfs_status.clear();
        self.user_name.clear();
        self.user_email.clear();
        self.last_commit_message.clear();
        self.selected_path.clear();
        self.diff_lines.clear();
        self.selected_revision_id.clear();
        self.revision_lines.clear();
        self.selected_stash_ref.clear();
        self.stash_diff_lines.clear();
        self.bump_revision();

        if let Some(root) = self.project_root.clone() {
            let is_repo = self.is_repository();
            if !is_repo || auto_refresh || self.settings.is_project_trusted(&root) {
                self.check_lfs_availability();
            }
            if auto_refresh && is_repo {
                self.refresh(false);
            }
        }
    }

    fn project_root(&self) -> Option<&Path> {
        self.project_root.as_deref()
    }

    fn update(&mut self) {
        if let Some(finished) = self.runner.poll_active() {
            if let Some(done) = finished.done {
                done(self, &finished.result);
            }
            let batch_finished = !self.runner.has_pending();
            if batch_finished {
                self.runner.set_in_batch(false);
            }
            if batch_finished || !finished.quiet || finished.surfaced_error {
                self.bump_revision();
            }
        }

        while let Some(event) = self.runner.start_next() {
            match event {
                StartEvent::Started { notify } => {
                    if notify {
                        self.bump_revision();
                    }
                    break;
                }
                StartEvent::ImmediateFinish(finished) => {
                    if let Some(done) = finished.done {
                        done(self, &finished.result);
                    }
                    if !self.runner.has_pending() {
                        self.runner.set_in_batch(false);
                        self.bump_revision();
                    } else if !finished.suppress_error {
                        self.bump_revision();
                    }
                }
            }
        }
    }

    fn is_repository(&self) -> bool {
        let Some(root) = &self.project_root else {
            return false;
        };
        let dot_git = root.join(".git");
        dot_git.is_dir() || dot_git.is_file()
    }

    fn parent_repository_root(&self) -> Option<PathBuf> {
        let root = self.project_root.as_deref()?;
        if self.is_repository() {
            return None;
        }
        let mut cur = root.parent()?;
        loop {
            let dot_git = cur.join(".git");
            if dot_git.is_dir() || dot_git.is_file() {
                return Some(cur.to_path_buf());
            }
            match cur.parent() {
                Some(next) if next != cur => cur = next,
                _ => break,
            }
        }
        None
    }

    fn state_revision(&self) -> u64 {
        self.state_revision
    }

    fn locks_revision(&self) -> u64 {
        self.locks_revision
    }

    fn commit_success_revision(&self) -> u64 {
        self.commit_success_rev
    }

    fn amend_success_revision(&self) -> u64 {
        self.amend_success_rev
    }

    fn stash_success_revision(&self) -> u64 {
        self.stash_success_rev
    }

    fn was_initialized_in_session(&self) -> bool {
        self.initialized_in_session
    }

    fn is_busy(&self) -> bool {
        self.runner.is_busy()
    }

    fn is_loaded(&self) -> bool {
        self.loaded
    }

    fn current_operation(&self) -> String {
        self.runner.current_operation()
    }

    fn cancel_current(&mut self) {
        if let Some(cancelled) = self.runner.cancel_current() {
            if let Some(done) = cancelled.done {
                done(self, &cancelled.result);
            }
            self.bump_revision();
        }
    }

    fn cancel_pending(&mut self) {
        self.refresh_queued = false;
        self.refresh_pending = false;
        self.refresh_pending_network = false;
        let (had_work, cancelled) = self.runner.cancel_all();
        if let Some(c) = cancelled
            && let Some(done) = c.done
        {
            done(self, &c.result);
        }
        if had_work {
            self.bump_revision();
        }
    }

    fn last_error(&self) -> &str {
        self.runner.last_error()
    }

    fn clear_error(&mut self) {
        self.runner.clear_error();
        self.bump_revision();
    }

    fn refresh(&mut self, include_network: bool) {
        if !self.is_repository() {
            return;
        }
        if self.refresh_queued {
            self.refresh_pending = true;
            self.refresh_pending_network = self.refresh_pending_network || include_network;
            return;
        }
        self.refresh_queued = true;
        self.refresh_pending = false;
        self.refresh_pending_network = false;
        self.detect_operation_state();
        self.refresh_git_attributes();

        if !self.lfs_checked {
            self.check_lfs_availability();
        }

        self.run_git(
            vec![
                "status".to_string(),
                "--porcelain=v2".to_string(),
                "--branch".to_string(),
                "--untracked-files=all".to_string(),
            ],
            Some(Box::new(|this, r| {
                if r.ok() {
                    let parsed = Self::parse_status_porcelain_v2(&r.lines);
                    this.head_oid = parsed.head_oid;
                    this.branch = parsed.branch;
                    this.upstream = parsed.upstream;
                    this.detached = parsed.detached;
                    this.ahead = parsed.ahead;
                    this.behind = parsed.behind;
                    this.changes = parsed.changes;
                    this.detect_operation_state();
                    if !this.selected_path.is_empty()
                        && !this.changes.iter().any(|c| c.path == this.selected_path)
                    {
                        this.selected_path.clear();
                        this.diff_lines.clear();
                    }
                }
            })),
            true,
            "status",
            false,
        );

        self.run_git(
            vec![
                "for-each-ref".to_string(),
                "--format=%(refname:short)%1f%(refname)%1f%(upstream:short)%1f\
                 %(upstream:track)%1f%(HEAD)%1f%(objectname:short)"
                    .to_string(),
                "refs/heads".to_string(),
                "refs/remotes".to_string(),
            ],
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.branches = Self::parse_branches_output(&r.lines);
                }
            })),
            true,
            "branches",
            true,
        );

        self.run_git(
            vec![
                "for-each-ref".to_string(),
                "--sort=-creatordate".to_string(),
                "--format=%(refname:short)%1f%(objectname:short)%1f\
                 %(creatordate:short)%1f%(contents:subject)"
                    .to_string(),
                "refs/tags".to_string(),
            ],
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.tags = Self::parse_tags_output(&r.lines);
                }
            })),
            true,
            "tags",
            true,
        );

        self.run_git(
            vec!["remote".to_string(), "-v".to_string()],
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.remotes = Self::parse_remotes_output(&r.lines);
                }
            })),
            true,
            "remotes",
            true,
        );

        let mut log_args = vec![
            "log".to_string(),
            "-n".to_string(),
            HISTORY_LENGTH.to_string(),
            "--date=short".to_string(),
            "--format=%H%x1f%h%x1f%an%x1f%ad%x1f%D%x1f%s".to_string(),
        ];
        if self.show_all_branches {
            log_args.push("--all".to_string());
        }
        self.run_git(
            log_args,
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.history = Self::parse_log_output(&r.lines);
                } else {
                    this.history.clear();
                }
            })),
            true,
            "log",
            true,
        );

        self.run_git(
            vec![
                "log".to_string(),
                "-1".to_string(),
                "--format=%B".to_string(),
            ],
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.last_commit_message = vcs_trim(&r.lines.join("\n"));
                } else {
                    this.last_commit_message.clear();
                }
            })),
            true,
            "last commit",
            true,
        );

        self.run_git(
            vec![
                "stash".to_string(),
                "list".to_string(),
                "--format=%gd%x1f%as%x1f%gs".to_string(),
            ],
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.stashes = Self::parse_stash_output(&r.lines);
                } else {
                    this.stashes.clear();
                }
            })),
            true,
            "stashes",
            true,
        );

        self.run_git(
            vec![
                "config".to_string(),
                "--get".to_string(),
                "user.name".to_string(),
            ],
            Some(Box::new(|this, r| {
                this.user_name = if r.ok() {
                    r.lines.first().map(|s| vcs_trim(s)).unwrap_or_default()
                } else {
                    String::new()
                };
            })),
            true,
            "user.name",
            true,
        );

        self.run_git(
            vec![
                "config".to_string(),
                "--get".to_string(),
                "user.email".to_string(),
            ],
            Some(Box::new(move |this, r| {
                this.user_email = if r.ok() {
                    r.lines.first().map(|s| vcs_trim(s)).unwrap_or_default()
                } else {
                    String::new()
                };
                this.refresh_queued = false;
                if !r.cancelled {
                    this.loaded = true;
                }
                if this.refresh_pending {
                    let net = this.refresh_pending_network || include_network;
                    this.refresh_pending = false;
                    this.refresh_pending_network = false;
                    this.refresh(net);
                    return;
                }
                let has_lfs_dir = this
                    .resolve_git_dir()
                    .is_some_and(|d| d.join("lfs").is_dir());
                if include_network
                    && this.lfs_available
                    && !this.remotes.is_empty()
                    && (!this.lfs_rules.is_empty() || has_lfs_dir)
                {
                    this.query_lfs_locks(false);
                } else if this.lfs_available && this.remotes.is_empty() {
                    if !this.locks.is_empty() {
                        this.locks.clear();
                        this.bump_locks_revision();
                    }
                    this.lfs_status = "Add a remote to use Git LFS file locking".to_string();
                }
            })),
            true,
            "user.email",
            true,
        );
    }

    fn current_branch(&self) -> &str {
        &self.branch
    }

    fn head_summary(&self) -> String {
        if self.head_oid.is_empty() || self.head_oid == "(initial)" {
            return "unborn".to_string();
        }
        if self.head_oid.len() > 7 {
            self.head_oid[..7].to_string()
        } else {
            self.head_oid.clone()
        }
    }

    fn sync_summary(&self) -> String {
        if self.detached {
            return "Detached HEAD".to_string();
        }
        if self.remotes.is_empty() {
            return "No remotes".to_string();
        }
        if self.upstream.is_empty() {
            return "No upstream".to_string();
        }
        if self.ahead == 0 && self.behind == 0 {
            return format!("Up to date ({})", self.upstream);
        }
        let mut out = String::new();
        if self.ahead > 0 {
            out.push_str(&format!("↑{}", self.ahead));
        }
        if self.behind > 0 {
            if !out.is_empty() {
                out.push(' ');
            }
            out.push_str(&format!("↓{}", self.behind));
        }
        out.push_str(&format!(" ({})", self.upstream));
        out
    }

    fn ahead_count(&self) -> i32 {
        self.ahead
    }

    fn behind_count(&self) -> i32 {
        self.behind
    }

    fn can_push(&self) -> bool {
        if self.detached || self.remotes.is_empty() {
            return false;
        }
        self.ahead > 0 || (self.upstream.is_empty() && !self.history.is_empty())
    }

    fn has_unpushed_commit(&self) -> bool {
        self.ahead > 0 || (self.upstream.is_empty() && !self.history.is_empty())
    }

    fn operation_state(&self) -> VcsOperationState {
        self.op_state
    }

    fn changes(&self) -> &[VcsChange] {
        &self.changes
    }

    fn history(&self) -> &[VcsRevision] {
        &self.history
    }

    fn branch_list(&self) -> &[VcsBranch] {
        &self.branches
    }

    fn locks(&self) -> &BTreeMap<String, VcsLock> {
        &self.locks
    }

    fn tags(&self) -> &[VcsTag] {
        &self.tags
    }

    fn remotes(&self) -> &[VcsRemote] {
        &self.remotes
    }

    fn stashes(&self) -> &[VcsStash] {
        &self.stashes
    }

    fn lfs_rules(&self) -> &[VcsLfsRule] {
        &self.lfs_rules
    }

    fn selected_path(&self) -> &str {
        &self.selected_path
    }

    fn diff_lines(&self) -> &[String] {
        &self.diff_lines
    }

    fn selected_revision_id(&self) -> &str {
        &self.selected_revision_id
    }

    fn revision_lines(&self) -> &[String] {
        &self.revision_lines
    }

    fn stash_diff_lines(&self) -> &[String] {
        &self.stash_diff_lines
    }

    // --------------------------------------------------------- Initialization

    fn initialize_git(&mut self, options: &GitInitOptions) {
        let Some(root) = self.project_root.clone() else {
            return;
        };
        if let Some(parent) = self.parent_repository_root() {
            self.logs.warning(
                VcsLogSource::Git,
                format!(
                    "Refusing to initialize a nested Git repository: project is \
                     already inside parent repository {}",
                    parent.display()
                ),
            );
            return;
        }

        let trimmed_branch = vcs_trim(&options.default_branch);
        let branch = if vcs_is_safe_arg_token(&trimmed_branch) {
            trimmed_branch
        } else {
            "main".to_string()
        };
        let trimmed_remote = vcs_trim(&options.remote_name);
        let remote_name = if vcs_is_safe_arg_token(&trimmed_remote) {
            trimmed_remote
        } else {
            "origin".to_string()
        };
        let remote_url = vcs_trim(&options.remote_url);

        if options.create_gitignore {
            let ignore_path = root.join(".gitignore");
            if !ignore_path.exists() {
                let _ = write_file_atomic(&ignore_path, Self::default_gitignore_text().as_bytes());
            }
        }

        let opts = options.clone();
        self.run_git(
            vec!["init".to_string(), "-b".to_string(), branch],
            Some(Box::new(move |this, r| {
                if !r.ok() {
                    return;
                }
                this.initialized_in_session = true;
                this.bump_revision();
                this.logs
                    .info(VcsLogSource::Git, "Initialized Git repository.");
                if !remote_url.is_empty() && is_valid_remote_url(&remote_url) {
                    this.run_git(
                        vec![
                            "remote".to_string(),
                            "add".to_string(),
                            remote_name,
                            remote_url,
                        ],
                        None,
                        false,
                        "remote add",
                        false,
                    );
                }
                if opts.setup_lfs {
                    this.write_merged_git_attributes(opts.lfs_lockable, opts.lockable_scenes);
                    this.refresh_git_attributes();
                    if this.lfs_available {
                        this.run_lfs(
                            vec![
                                "install".to_string(),
                                "--local".to_string(),
                                "--skip-repo".to_string(),
                            ],
                            None,
                            false,
                            "lfs install",
                            false,
                        );
                    }
                }
                if opts.initial_commit {
                    this.run_git(
                        vec!["add".to_string(), "-A".to_string()],
                        Some(Box::new(|this, add_r| {
                            if !add_r.ok() {
                                this.refresh(false);
                                return;
                            }
                            this.run_git(
                                vec![
                                    "commit".to_string(),
                                    "-m".to_string(),
                                    "Initial commit".to_string(),
                                ],
                                Some(Box::new(|this, _| this.refresh(false))),
                                false,
                                "commit",
                                false,
                            );
                        })),
                        false,
                        "stage all",
                        false,
                    );
                } else {
                    this.refresh(false);
                }
            })),
            false,
            "init",
            false,
        );
    }

    // ----------------------------------------------------------- Working Tree

    fn stage(&mut self, paths: &[String]) {
        if paths.is_empty() {
            return;
        }
        let mut args = vec!["add".to_string(), "--".to_string()];
        args.extend(paths.iter().cloned());
        self.run_git(
            args,
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "stage",
            false,
        );
    }

    fn stage_all(&mut self) {
        self.run_git(
            vec!["add".to_string(), "-A".to_string()],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "stage all",
            false,
        );
    }

    fn unstage(&mut self, paths: &[String]) {
        if paths.is_empty() {
            return;
        }
        let mut args = if self.head_oid.is_empty() || self.head_oid == "(initial)" {
            vec![
                "rm".to_string(),
                "--cached".to_string(),
                "-r".to_string(),
                "--".to_string(),
            ]
        } else {
            vec!["reset".to_string(), "HEAD".to_string(), "--".to_string()]
        };
        args.extend(paths.iter().cloned());
        self.run_git(
            args,
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "unstage",
            false,
        );
    }

    fn unstage_all(&mut self) {
        if self.head_oid.is_empty() || self.head_oid == "(initial)" {
            self.run_git(
                vec![
                    "rm".to_string(),
                    "--cached".to_string(),
                    "-r".to_string(),
                    ".".to_string(),
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "unstage all",
                false,
            );
        } else {
            self.run_git(
                vec!["reset".to_string(), "HEAD".to_string()],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "unstage all",
                false,
            );
        }
    }

    fn discard(&mut self, change: &VcsChange) {
        let Some(root) = self.project_root.clone() else {
            return;
        };

        if change.section == VcsSection::Untracked {
            let Some(file) = vcs_resolve_project_file(&root, &change.path) else {
                self.logs.error(
                    VcsLogSource::Git,
                    format!(
                        "Refusing to delete \"{}\": it is not inside the project",
                        change.path
                    ),
                );
                return;
            };
            match fs::remove_file(&file) {
                Ok(()) => self.logs.info(
                    VcsLogSource::Git,
                    format!("Deleted untracked file {}", change.path),
                ),
                Err(err) => self.logs.error(
                    VcsLogSource::Git,
                    format!("Could not delete {}: {err}", change.path),
                ),
            }
            if self.selected_path == change.path {
                self.selected_path.clear();
                self.diff_lines.clear();
            }
            self.refresh(false);
            self.bump_revision();
            return;
        }

        if change.section == VcsSection::Staged {
            if self.head_oid.is_empty() || self.head_oid == "(initial)" || change.code == 'A' {
                self.unstage(std::slice::from_ref(&change.path));
                return;
            }
            if (change.code == 'R' || change.code == 'C') && !change.from.is_empty() {
                let from = change.from.clone();
                let path = change.path.clone();
                self.run_git(
                    vec![
                        "reset".to_string(),
                        "HEAD".to_string(),
                        "--".to_string(),
                        from.clone(),
                        path.clone(),
                    ],
                    Some(Box::new(move |this, r| {
                        if !r.ok() {
                            this.refresh(false);
                            return;
                        }
                        this.run_git(
                            vec![
                                "checkout".to_string(),
                                "HEAD".to_string(),
                                "--".to_string(),
                                from,
                            ],
                            Some(Box::new(move |this, restore_r| {
                                if !restore_r.ok() {
                                    this.refresh(false);
                                    return;
                                }
                                // If destination existed in HEAD, restore it;
                                // otherwise remove the renamed/copied file.
                                let path_inner = path.clone();
                                this.run_git(
                                    vec![
                                        "checkout".to_string(),
                                        "HEAD".to_string(),
                                        "--".to_string(),
                                        path.clone(),
                                    ],
                                    Some(Box::new(move |this, dst_r| {
                                        if !dst_r.ok()
                                            && let Some(root) = &this.project_root
                                            && let Some(safe) =
                                                vcs_resolve_project_file(root, &path_inner)
                                        {
                                            let _ = fs::remove_file(safe);
                                        }
                                        if this.selected_path == path_inner {
                                            this.selected_path.clear();
                                            this.diff_lines.clear();
                                        }
                                        this.refresh(false);
                                    })),
                                    true,
                                    "discard",
                                    true,
                                );
                            })),
                            false,
                            "discard",
                            false,
                        );
                    })),
                    false,
                    "discard",
                    false,
                );
                return;
            }

            self.run_git(
                vec![
                    "checkout".to_string(),
                    "HEAD".to_string(),
                    "--".to_string(),
                    change.path.clone(),
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "discard",
                false,
            );
            return;
        }

        self.run_git(
            vec![
                "checkout".to_string(),
                "--".to_string(),
                change.path.clone(),
            ],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "discard",
            false,
        );
    }

    fn resolve_conflict_ours(&mut self, path: &str) {
        if path.is_empty() {
            return;
        }
        let path_owned = path.to_string();
        self.run_git(
            vec![
                "checkout".to_string(),
                "--ours".to_string(),
                "--".to_string(),
                path_owned.clone(),
            ],
            Some(Box::new(move |this, r| {
                if r.ok() {
                    this.mark_resolved(&path_owned);
                } else {
                    this.refresh(false);
                }
            })),
            false,
            "use ours",
            false,
        );
    }

    fn resolve_conflict_theirs(&mut self, path: &str) {
        if path.is_empty() {
            return;
        }
        let path_owned = path.to_string();
        self.run_git(
            vec![
                "checkout".to_string(),
                "--theirs".to_string(),
                "--".to_string(),
                path_owned.clone(),
            ],
            Some(Box::new(move |this, r| {
                if r.ok() {
                    this.mark_resolved(&path_owned);
                } else {
                    this.refresh(false);
                }
            })),
            false,
            "use theirs",
            false,
        );
    }

    fn mark_resolved(&mut self, path: &str) {
        if path.is_empty() {
            return;
        }
        self.run_git(
            vec!["add".to_string(), "--".to_string(), path.to_string()],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "mark resolved",
            false,
        );
    }

    fn add_to_gitignore(&mut self, raw_pattern: &str) -> bool {
        let Some(root) = self.project_root.clone() else {
            return false;
        };
        let pattern = vcs_trim(raw_pattern);
        if !is_valid_pattern(&pattern) {
            return false;
        }

        let ignore_path = root.join(".gitignore");
        let mut content = fs::read_to_string(&ignore_path).unwrap_or_default();
        for line in content.lines() {
            if vcs_trim(line) == pattern {
                return true;
            }
        }
        if !content.is_empty() && !content.ends_with('\n') {
            content.push('\n');
        }
        content.push_str(&pattern);
        content.push('\n');
        if write_file_atomic(&ignore_path, content.as_bytes()).is_err() {
            return false;
        }
        self.logs.info(
            VcsLogSource::Git,
            format!("Added '{pattern}' to .gitignore"),
        );
        self.refresh(false);
        true
    }

    fn show_diff(&mut self, change: &VcsChange) {
        self.selected_path = change.path.clone();
        if change.section == VcsSection::Untracked {
            self.preview_untracked_file(&change.path);
            return;
        }
        self.diff_lines = vec!["Loading...".to_string()];
        self.bump_revision();
        let mut args = vec![
            "diff".to_string(),
            "--no-ext-diff".to_string(),
            "--no-textconv".to_string(),
        ];
        if change.section == VcsSection::Staged {
            args.push("--cached".to_string());
        }
        args.push("--".to_string());
        args.push(change.path.clone());
        let path = change.path.clone();
        self.run_git(
            args,
            Some(Box::new(move |this, r| {
                if this.selected_path != path {
                    return;
                }
                this.diff_lines = if r.ok() {
                    r.lines.clone()
                } else {
                    vec![r.error.clone()]
                };
                if this.diff_lines.is_empty() {
                    this.diff_lines = vec!["No differences".to_string()];
                }
                this.bump_revision();
            })),
            true,
            "diff",
            true,
        );
    }

    // ------------------------------------------------------ Commits & History

    fn commit(&mut self, raw_message: &str, amend: bool, then_push: bool) {
        let message = vcs_trim(raw_message);
        if message.is_empty() {
            return;
        }
        if amend && (self.head_oid.is_empty() || self.head_oid == "(initial)") {
            self.runner
                .set_last_error("Cannot amend: repository has no commits yet");
            self.bump_revision();
            return;
        }
        let mut args = vec!["commit".to_string()];
        if amend {
            args.push("--amend".to_string());
        }
        args.push("-m".to_string());
        args.push(message);
        self.run_git(
            args,
            Some(Box::new(move |this, r| {
                if r.ok() {
                    this.selected_path.clear();
                    this.diff_lines.clear();
                    this.bump_commit_success();
                    if then_push {
                        this.push();
                        return;
                    }
                }
                this.refresh(false);
            })),
            false,
            if amend { "amend" } else { "commit" },
            false,
        );
    }

    fn show_all_branches(&self) -> bool {
        self.show_all_branches
    }

    fn set_show_all_branches(&mut self, show_all: bool) {
        if self.show_all_branches == show_all {
            return;
        }
        self.show_all_branches = show_all;
        self.refresh(false);
    }

    fn read_last_commit_message(&self) -> String {
        self.last_commit_message.clone()
    }

    fn show_revision(&mut self, revision: &VcsRevision) {
        if !vcs_is_safe_arg_token(&revision.id) {
            return;
        }
        let id = revision.id.clone();
        self.selected_revision_id = id.clone();
        self.revision_lines = vec!["Loading...".to_string()];
        self.bump_revision();
        self.run_git(
            vec![
                "show".to_string(),
                "--no-ext-diff".to_string(),
                "--no-textconv".to_string(),
                "--stat".to_string(),
                "--patch".to_string(),
                id.clone(),
            ],
            Some(Box::new(move |this, r| {
                if this.selected_revision_id != id {
                    return;
                }
                this.revision_lines = if r.ok() {
                    r.lines.clone()
                } else {
                    vec![r.error.clone()]
                };
                this.bump_revision();
            })),
            true,
            "show",
            true,
        );
    }

    fn checkout_commit(&mut self, hash: &str) {
        if !vcs_is_safe_arg_token(hash) {
            return;
        }
        self.run_git(
            vec![
                "checkout".to_string(),
                "--detach".to_string(),
                hash.to_string(),
            ],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "checkout",
            false,
        );
    }

    fn create_tag(&mut self, raw_name: &str, target: &str, raw_message: &str) {
        let name = vcs_trim(raw_name);
        if !vcs_is_safe_arg_token(&name) {
            return;
        }
        let mut args = vec!["tag".to_string()];
        let msg = vcs_trim(raw_message);
        if !msg.is_empty() {
            args.push("-a".to_string());
            args.push(name);
            args.push("-m".to_string());
            args.push(msg);
        } else {
            args.push(name);
        }
        if !target.is_empty() && vcs_is_safe_arg_token(target) {
            args.push(target.to_string());
        }
        self.run_git(
            args,
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "tag",
            false,
        );
    }

    fn delete_tag(&mut self, name: &str) {
        if !vcs_is_safe_arg_token(name) {
            return;
        }
        self.run_git(
            vec!["tag".to_string(), "-d".to_string(), name.to_string()],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "delete tag",
            false,
        );
    }

    fn push_tags(&mut self, remote: &str) {
        let target = if remote.is_empty() {
            self.pick_default_remote()
        } else {
            vcs_trim(remote)
        };
        if target.is_empty() || !vcs_is_safe_arg_token(&target) {
            self.runner
                .set_last_error("No remote configured to push tags");
            self.bump_revision();
            return;
        }
        self.run_git(
            vec!["push".to_string(), "--tags".to_string(), target],
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            "push tags",
            false,
        );
    }

    fn cherry_pick(&mut self, hash: &str) {
        if !vcs_is_safe_arg_token(hash) {
            return;
        }
        self.run_git(
            vec!["cherry-pick".to_string(), hash.to_string()],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "cherry-pick",
            false,
        );
    }

    fn revert_commit(&mut self, hash: &str) {
        if !vcs_is_safe_arg_token(hash) {
            return;
        }
        self.run_git(
            vec![
                "revert".to_string(),
                "--no-edit".to_string(),
                hash.to_string(),
            ],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "revert",
            false,
        );
    }

    fn reset_to_commit(&mut self, hash: &str, mode: VcsResetMode) {
        if !vcs_is_safe_arg_token(hash) {
            return;
        }
        let flag = match mode {
            VcsResetMode::Soft => "--soft",
            VcsResetMode::Mixed => "--mixed",
            VcsResetMode::Hard => "--hard",
        };
        self.run_git(
            vec!["reset".to_string(), flag.to_string(), hash.to_string()],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "reset",
            false,
        );
    }

    // ------------------------------------------------------ Remotes & Syncing

    fn fetch(&mut self) {
        self.run_git(
            vec![
                "fetch".to_string(),
                "--all".to_string(),
                "--prune".to_string(),
            ],
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            "fetch",
            false,
        );
    }

    fn fetch_remote(&mut self, remote: &str) {
        if !vcs_is_safe_arg_token(remote) {
            return;
        }
        self.run_git(
            vec![
                "fetch".to_string(),
                "--prune".to_string(),
                remote.to_string(),
            ],
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            "fetch",
            false,
        );
    }

    fn pull(&mut self, rebase: bool) {
        let mut args = vec!["pull".to_string()];
        if rebase {
            args.push("--rebase".to_string());
        } else {
            args.push("--no-edit".to_string());
        }
        self.run_git(
            args,
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            if rebase { "pull --rebase" } else { "pull" },
            false,
        );
    }

    fn push(&mut self) {
        if self.detached {
            self.runner
                .set_last_error("Cannot push from detached HEAD; create a branch first");
            self.bump_revision();
            return;
        }
        let (remote, push_args) = if self.upstream.is_empty() {
            let remote = self.pick_default_remote();
            if remote.is_empty() {
                self.runner
                    .set_last_error("No remote configured; add a remote first");
                self.bump_revision();
                return;
            }
            if !vcs_is_safe_arg_token(&self.branch) {
                return;
            }
            let args = vec![
                "push".to_string(),
                "-u".to_string(),
                remote.clone(),
                self.branch.clone(),
            ];
            (remote, args)
        } else {
            (self.pick_push_remote(), vec!["push".to_string()])
        };

        let has_lfs_dir = self
            .resolve_git_dir()
            .is_some_and(|d| d.join("lfs").is_dir());
        let should_lfs_push = self.lfs_available
            && (self.has_lfs_tracking_rules() || has_lfs_dir)
            && !remote.is_empty()
            && vcs_is_safe_arg_token(&remote)
            && !self.branch.is_empty()
            && vcs_is_safe_arg_token(&self.branch);

        if should_lfs_push {
            // Because GitVcs runs git with core.hooksPath=/dev/null (NUL on Windows)
            // to block untrusted repo hooks, git's pre-push LFS hook does not fire;
            // upload LFS binary objects explicitly before running git push.
            let branch = self.branch.clone();
            self.run_lfs(
                vec!["push".to_string(), remote, branch],
                Some(Box::new(move |this, r| {
                    if !r.ok() {
                        this.refresh(false);
                        return;
                    }
                    this.run_git(
                        push_args,
                        Some(Box::new(|this, _| this.refresh(true))),
                        false,
                        "push",
                        false,
                    );
                })),
                false,
                "lfs push",
                false,
            );
            return;
        }

        self.run_git(
            push_args,
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            "push",
            false,
        );
    }

    fn add_remote(&mut self, raw_name: &str, raw_url: &str) {
        let name = vcs_trim(raw_name);
        let url = vcs_trim(raw_url);
        if !vcs_is_safe_arg_token(&name) || !is_valid_remote_url(&url) {
            self.runner.set_last_error("Invalid remote name or URL");
            self.bump_revision();
            return;
        }
        self.run_git(
            vec!["remote".to_string(), "add".to_string(), name, url],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "add remote",
            false,
        );
    }

    fn set_remote_url(&mut self, raw_name: &str, raw_fetch_url: &str, raw_push_url: &str) {
        let name = vcs_trim(raw_name);
        let fetch_url = vcs_trim(raw_fetch_url);
        let push_url = vcs_trim(raw_push_url);
        if !vcs_is_safe_arg_token(&name) || !is_valid_remote_url(&fetch_url) {
            self.runner
                .set_last_error("Invalid remote name or fetch URL");
            self.bump_revision();
            return;
        }
        let name_cb = name.clone();
        let fetch_cb = fetch_url.clone();
        self.run_git(
            vec![
                "remote".to_string(),
                "set-url".to_string(),
                name,
                fetch_url,
            ],
            Some(Box::new(move |this, r| {
                if r.ok()
                    && !push_url.is_empty()
                    && push_url != fetch_cb
                    && is_valid_remote_url(&push_url)
                {
                    this.run_git(
                        vec![
                            "remote".to_string(),
                            "set-url".to_string(),
                            "--push".to_string(),
                            name_cb,
                            push_url,
                        ],
                        Some(Box::new(|this, _| this.refresh(false))),
                        false,
                        "set push url",
                        false,
                    );
                    return;
                }
                this.refresh(false);
            })),
            false,
            "set remote url",
            false,
        );
    }

    fn rename_remote(&mut self, old_name: &str, new_name: &str) {
        let old_t = vcs_trim(old_name);
        let new_t = vcs_trim(new_name);
        if !vcs_is_safe_arg_token(&old_t) || !vcs_is_safe_arg_token(&new_t) {
            self.runner.set_last_error("Invalid remote name");
            self.bump_revision();
            return;
        }
        self.run_git(
            vec!["remote".to_string(), "rename".to_string(), old_t, new_t],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "rename remote",
            false,
        );
    }

    fn remove_remote(&mut self, name: &str) {
        let t = vcs_trim(name);
        if !vcs_is_safe_arg_token(&t) {
            return;
        }
        self.run_git(
            vec!["remote".to_string(), "remove".to_string(), t],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "remove remote",
            false,
        );
    }

    fn set_upstream(&mut self, branch: &str, remote: &str, remote_branch: &str) {
        if !vcs_is_safe_arg_token(branch)
            || !vcs_is_safe_arg_token(remote)
            || !vcs_is_safe_arg_token(remote_branch)
        {
            return;
        }
        self.run_git(
            vec![
                "branch".to_string(),
                format!("--set-upstream-to={remote}/{remote_branch}"),
                branch.to_string(),
            ],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "set upstream",
            false,
        );
    }

    // --------------------------------------------- Branches, Merge & Rebase

    fn switch_branch(&mut self, raw_name: &str, is_remote: bool) {
        let name = vcs_trim(raw_name);
        if !vcs_is_safe_arg_token(&name) {
            return;
        }
        if is_remote {
            // e.g. `"origin/feature/x"` -> create local tracking branch `"feature/x"`.
            let local_name = match name.find('/') {
                Some(slash) => &name[slash + 1..],
                None => name.as_str(),
            };
            if !vcs_is_safe_arg_token(local_name) {
                return;
            }
            self.run_git(
                vec![
                    "checkout".to_string(),
                    "-b".to_string(),
                    local_name.to_string(),
                    "--track".to_string(),
                    name,
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "switch branch",
                false,
            );
            return;
        }
        self.run_git(
            vec!["checkout".to_string(), name],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "switch branch",
            false,
        );
    }

    fn create_branch(&mut self, raw_name: &str, start_point: &str) {
        let name = vcs_trim(raw_name);
        if !vcs_is_safe_arg_token(&name) {
            self.runner.set_last_error("Invalid branch name");
            self.bump_revision();
            return;
        }
        let mut args = vec!["checkout".to_string(), "-b".to_string(), name];
        let sp = vcs_trim(start_point);
        if !sp.is_empty() && vcs_is_safe_arg_token(&sp) {
            args.push(sp);
        }
        self.run_git(
            args,
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "create branch",
            false,
        );
    }

    fn delete_branch(&mut self, raw_name: &str, force: bool) {
        let name = vcs_trim(raw_name);
        if !vcs_is_safe_arg_token(&name) {
            return;
        }
        self.run_git(
            vec![
                "branch".to_string(),
                if force { "-D" } else { "-d" }.to_string(),
                name,
            ],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "delete branch",
            false,
        );
    }

    fn rename_branch(&mut self, old_name: &str, new_name: &str) {
        let o = vcs_trim(old_name);
        let n = vcs_trim(new_name);
        if !vcs_is_safe_arg_token(&o) || !vcs_is_safe_arg_token(&n) {
            self.runner.set_last_error("Invalid branch name");
            self.bump_revision();
            return;
        }
        self.run_git(
            vec!["branch".to_string(), "-m".to_string(), o, n],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "rename branch",
            false,
        );
    }

    fn merge_branch(&mut self, raw_name: &str) {
        let name = vcs_trim(raw_name);
        if !vcs_is_safe_arg_token(&name) {
            return;
        }
        self.run_git(
            vec!["merge".to_string(), "--no-edit".to_string(), name],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "merge",
            false,
        );
    }

    fn rebase_branch(&mut self, raw_onto: &str) {
        let onto = vcs_trim(raw_onto);
        if !vcs_is_safe_arg_token(&onto) {
            return;
        }
        self.run_git(
            vec!["rebase".to_string(), onto],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "rebase",
            false,
        );
    }

    fn continue_operation(&mut self) {
        match self.op_state {
            VcsOperationState::Merging => self.run_git(
                vec!["commit".to_string(), "--no-edit".to_string()],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "merge continue",
                false,
            ),
            VcsOperationState::Rebasing => self.run_git(
                vec![
                    "-c".to_string(),
                    "core.editor=true".to_string(),
                    "rebase".to_string(),
                    "--continue".to_string(),
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "rebase continue",
                false,
            ),
            VcsOperationState::CherryPicking => self.run_git(
                vec![
                    "-c".to_string(),
                    "core.editor=true".to_string(),
                    "cherry-pick".to_string(),
                    "--continue".to_string(),
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "cherry-pick continue",
                false,
            ),
            VcsOperationState::Reverting => self.run_git(
                vec![
                    "-c".to_string(),
                    "core.editor=true".to_string(),
                    "revert".to_string(),
                    "--continue".to_string(),
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "revert continue",
                false,
            ),
            VcsOperationState::None => {}
        }
    }

    fn abort_operation(&mut self) {
        match self.op_state {
            VcsOperationState::Merging => self.run_git(
                vec!["merge".to_string(), "--abort".to_string()],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "merge abort",
                false,
            ),
            VcsOperationState::Rebasing => self.run_git(
                vec!["rebase".to_string(), "--abort".to_string()],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "rebase abort",
                false,
            ),
            VcsOperationState::CherryPicking => self.run_git(
                vec!["cherry-pick".to_string(), "--abort".to_string()],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "cherry-pick abort",
                false,
            ),
            VcsOperationState::Reverting => self.run_git(
                vec!["revert".to_string(), "--abort".to_string()],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "revert abort",
                false,
            ),
            VcsOperationState::None => {}
        }
    }

    // ---------------------------------------------------------------- Stashes

    fn stash_push(&mut self, raw_message: &str, include_untracked: bool) {
        let mut args = vec!["stash".to_string(), "push".to_string()];
        if include_untracked {
            args.push("-u".to_string());
        }
        let msg = vcs_trim(raw_message);
        if !msg.is_empty() {
            args.push("-m".to_string());
            args.push(msg);
        }
        self.run_git(
            args,
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.bump_stash_success();
                }
                this.refresh(false);
            })),
            false,
            "stash push",
            false,
        );
    }

    fn stash_apply(&mut self, ref_name: &str) {
        if !vcs_is_safe_arg_token(ref_name) {
            return;
        }
        self.run_git(
            vec![
                "stash".to_string(),
                "apply".to_string(),
                ref_name.to_string(),
            ],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "stash apply",
            false,
        );
    }

    fn stash_pop(&mut self, ref_name: &str) {
        if !vcs_is_safe_arg_token(ref_name) {
            return;
        }
        self.run_git(
            vec!["stash".to_string(), "pop".to_string(), ref_name.to_string()],
            Some(Box::new(|this, _| this.refresh(false))),
            false,
            "stash pop",
            false,
        );
    }

    fn stash_drop(&mut self, ref_name: &str) {
        if !vcs_is_safe_arg_token(ref_name) {
            return;
        }
        self.run_git(
            vec![
                "stash".to_string(),
                "drop".to_string(),
                ref_name.to_string(),
            ],
            Some(Box::new(|this, _| {
                this.selected_stash_ref.clear();
                this.stash_diff_lines.clear();
                this.refresh(false);
            })),
            false,
            "stash drop",
            false,
        );
    }

    fn show_stash(&mut self, ref_name: &str) {
        if !vcs_is_safe_arg_token(ref_name) {
            return;
        }
        let ref_owned = ref_name.to_string();
        self.selected_stash_ref = ref_owned.clone();
        self.stash_diff_lines = vec!["Loading...".to_string()];
        self.bump_revision();
        self.run_git(
            vec![
                "stash".to_string(),
                "show".to_string(),
                "--no-ext-diff".to_string(),
                "--no-textconv".to_string(),
                "-p".to_string(),
                "--stat".to_string(),
                ref_owned.clone(),
            ],
            Some(Box::new(move |this, r| {
                if this.selected_stash_ref != ref_owned {
                    return;
                }
                this.stash_diff_lines = if r.ok() {
                    r.lines.clone()
                } else {
                    vec![r.error.clone()]
                };
                this.bump_revision();
            })),
            true,
            "stash show",
            true,
        );
    }

    // ------------------------------------------------------------ Checkpoints

    fn supports_checkpoints(&self) -> bool {
        true
    }

    fn create_checkpoint(&mut self, label: &str) -> VcsCheckpointResult {
        if self.project_root.is_none() {
            return VcsCheckpointResult {
                ok: false,
                checkpoint: None,
                error: "No project is open.".to_string(),
            };
        }
        if !self.is_repository() {
            return VcsCheckpointResult {
                ok: false,
                checkpoint: None,
                error: "The open project is not a Git repository.".to_string(),
            };
        }

        let existing = match self.list_checkpoints() {
            Ok(list) => list,
            Err(err) => {
                return VcsCheckpointResult {
                    ok: false,
                    checkpoint: None,
                    error: err,
                };
            }
        };
        let max_id = existing
            .iter()
            .filter_map(|cp| cp.name.parse::<u64>().ok())
            .max()
            .unwrap_or(0);

        let name = (max_id + 1).to_string();
        let ref_name = format!("{CHECKPOINT_PREFIX}{name}");
        let trimmed_label = vcs_trim(label);
        let message = if trimmed_label.is_empty() {
            format!("mercury checkpoint {name}")
        } else {
            trimmed_label
        };

        let stash_lines = match self.run_git_sync(&[
            "stash".to_string(),
            "create".to_string(),
            message.clone(),
        ]) {
            Ok(lines) => lines,
            Err(err) => {
                return VcsCheckpointResult {
                    ok: false,
                    checkpoint: None,
                    error: format!("git stash create failed: {err}"),
                };
            }
        };

        let mut oid = stash_lines
            .first()
            .map(|s| vcs_trim(s))
            .unwrap_or_default();
        if oid.is_empty() {
            match self.run_git_sync(&[
                "rev-parse".to_string(),
                "--verify".to_string(),
                "HEAD".to_string(),
            ]) {
                Ok(lines) if !lines.is_empty() => {
                    oid = vcs_trim(&lines[0]);
                }
                _ => {
                    return VcsCheckpointResult {
                        ok: false,
                        checkpoint: None,
                        error: "Cannot create checkpoint: repository has no commits yet."
                            .to_string(),
                    };
                }
            }
        }

        if let Err(err) = self.run_git_sync(&[
            "update-ref".to_string(),
            "-m".to_string(),
            message.clone(),
            ref_name.clone(),
            oid.clone(),
        ]) {
            return VcsCheckpointResult {
                ok: false,
                checkpoint: None,
                error: format!("git update-ref failed: {err}"),
            };
        }

        let date = self
            .run_git_sync(&[
                "show".to_string(),
                "-s".to_string(),
                "--format=%cI".to_string(),
                oid.clone(),
            ])
            .ok()
            .and_then(|lines| lines.first().map(|s| vcs_trim(s)))
            .unwrap_or_default();

        let short_oid = &oid[..oid.len().min(8)];
        self.logs.info(
            VcsLogSource::General,
            format!("Created Git checkpoint {name} ({short_oid})"),
        );
        self.bump_revision();

        VcsCheckpointResult {
            ok: true,
            checkpoint: Some(VcsCheckpoint {
                name,
                ref_name,
                commit: oid,
                date,
                message,
            }),
            error: String::new(),
        }
    }

    fn list_checkpoints(&self) -> Result<Vec<VcsCheckpoint>, String> {
        if self.project_root.is_none() {
            return Err("No project is open.".to_string());
        }
        if !self.is_repository() {
            return Err("The open project is not a Git repository.".to_string());
        }

        let lines = self.run_git_sync(&[
            "for-each-ref".to_string(),
            "--sort=-creatordate".to_string(),
            "--format=%(refname)%1f%(objectname)%1f%(creatordate:iso-strict)%1f%(contents:subject)"
                .to_string(),
            "refs/mercury/checkpoints".to_string(),
        ])?;

        let mut out = Vec::new();
        for line in lines {
            if line.is_empty() {
                continue;
            }
            let parts: Vec<&str> = line.split(UNIT_SEP).collect();
            if parts.len() < 4 {
                continue;
            }
            let ref_name = parts[0].to_string();
            let name = ref_name
                .strip_prefix(CHECKPOINT_PREFIX)
                .unwrap_or(&ref_name)
                .to_string();
            out.push(VcsCheckpoint {
                name,
                ref_name,
                commit: parts[1].to_string(),
                date: parts[2].to_string(),
                message: parts[3].to_string(),
            });
        }

        out.sort_by(|a, b| {
            let an = a.name.parse::<u64>().ok();
            let bn = b.name.parse::<u64>().ok();
            if let (Some(av), Some(bv)) = (an, bn)
                && av != bv
            {
                return bv.cmp(&av);
            }
            if a.date != b.date {
                return b.date.cmp(&a.date);
            }
            b.name.cmp(&a.name)
        });
        Ok(out)
    }

    fn restore_checkpoint(&mut self, name_or_ref: &str) -> Result<(), String> {
        if self.project_root.is_none() {
            return Err("No project is open.".to_string());
        }
        if !self.is_repository() {
            return Err("The open project is not a Git repository.".to_string());
        }
        let token = vcs_trim(name_or_ref);
        if !vcs_is_safe_arg_token(&token) || token.contains("..") {
            return Err("Invalid checkpoint name or ref.".to_string());
        }
        let ref_name = if token.starts_with(CHECKPOINT_PREFIX) {
            token
        } else {
            format!("{CHECKPOINT_PREFIX}{token}")
        };

        if self
            .run_git_sync(&[
                "rev-parse".to_string(),
                "--verify".to_string(),
                "--quiet".to_string(),
                format!("{ref_name}^{{commit}}"),
            ])
            .is_err()
        {
            return Err(format!("Checkpoint not found: {ref_name}"));
        }

        if let Err(err) = self.run_git_sync(&[
            "restore".to_string(),
            format!("--source={ref_name}"),
            "--worktree".to_string(),
            "--".to_string(),
            ".".to_string(),
        ]) {
            return Err(format!("git restore failed: {err}"));
        }

        self.logs.info(
            VcsLogSource::General,
            format!("Restored Git checkpoint {ref_name}"),
        );
        self.refresh(false);
        Ok(())
    }

    fn delete_checkpoint(&mut self, name_or_ref: &str) -> Result<(), String> {
        if self.project_root.is_none() {
            return Err("No project is open.".to_string());
        }
        if !self.is_repository() {
            return Err("The open project is not a Git repository.".to_string());
        }
        let token = vcs_trim(name_or_ref);
        if !vcs_is_safe_arg_token(&token) || token.contains("..") {
            return Err("Invalid checkpoint name or ref.".to_string());
        }
        let ref_name = if token.starts_with(CHECKPOINT_PREFIX) {
            token
        } else {
            format!("{CHECKPOINT_PREFIX}{token}")
        };

        if self
            .run_git_sync(&[
                "rev-parse".to_string(),
                "--verify".to_string(),
                "--quiet".to_string(),
                format!("{ref_name}^{{commit}}"),
            ])
            .is_err()
        {
            return Err(format!("Checkpoint not found: {ref_name}"));
        }

        if let Err(err) =
            self.run_git_sync(&["update-ref".to_string(), "-d".to_string(), ref_name.clone()])
        {
            return Err(format!("git update-ref -d failed: {err}"));
        }

        self.logs.info(
            VcsLogSource::General,
            format!("Deleted Git checkpoint {ref_name}"),
        );
        self.bump_revision();
        Ok(())
    }

    // ------------------------------------------------------ Git LFS & Locking

    fn is_lfs_available(&self) -> bool {
        self.lfs_available
    }

    fn lfs_version(&self) -> &str {
        &self.lfs_version
    }

    fn lfs_status_message(&self) -> &str {
        &self.lfs_status
    }

    fn install_lfs(&mut self) {
        if !self.lfs_available {
            self.runner.set_last_error(
                "git-lfs is not installed or not on PATH (install git-lfs first)",
            );
            self.bump_revision();
            return;
        }
        self.run_lfs(
            vec![
                "install".to_string(),
                "--local".to_string(),
                "--skip-repo".to_string(),
            ],
            Some(Box::new(|this, r| {
                if r.ok() {
                    this.lfs_status = "Git LFS installed locally".to_string();
                }
                this.refresh(false);
            })),
            false,
            "lfs install",
            false,
        );
    }

    fn apply_mercury_lfs_presets(&mut self, lockable_binaries: bool, lockable_scenes: bool) {
        if self.project_root.is_none() {
            return;
        }
        if !self.write_merged_git_attributes(lockable_binaries, lockable_scenes) {
            self.runner.set_last_error("Could not update .gitattributes");
            self.bump_revision();
            return;
        }
        self.refresh_git_attributes();
        self.logs.info(
            VcsLogSource::Git,
            "Updated .gitattributes with Mercury game asset LFS rules",
        );
        if self.lfs_available {
            self.run_lfs(
                vec![
                    "install".to_string(),
                    "--local".to_string(),
                    "--skip-repo".to_string(),
                ],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "lfs install",
                false,
            );
        } else {
            self.refresh(false);
        }
    }

    fn lfs_track(&mut self, raw_pattern: &str, lockable: bool) {
        let pattern = vcs_trim(raw_pattern);
        if !is_valid_pattern(&pattern) {
            self.runner.set_last_error("Invalid LFS pattern");
            self.bump_revision();
            return;
        }
        if !self.lfs_available {
            self.runner
                .set_last_error("git-lfs is not installed or not on PATH");
            self.bump_revision();
            return;
        }
        let mut args = vec!["track".to_string()];
        if lockable {
            args.push("--lockable".to_string());
        }
        args.push("--".to_string());
        args.push(pattern);
        self.run_lfs(
            args,
            Some(Box::new(|this, _| {
                this.refresh_git_attributes();
                this.refresh(false);
            })),
            false,
            "lfs track",
            false,
        );
    }

    fn lfs_untrack(&mut self, raw_pattern: &str) {
        let pattern = vcs_trim(raw_pattern);
        if !is_valid_pattern(&pattern) {
            return;
        }
        if !self.lfs_available {
            self.runner
                .set_last_error("git-lfs is not installed or not on PATH");
            self.bump_revision();
            return;
        }
        self.run_lfs(
            vec!["untrack".to_string(), "--".to_string(), pattern],
            Some(Box::new(|this, _| {
                this.refresh_git_attributes();
                this.refresh(false);
            })),
            false,
            "lfs untrack",
            false,
        );
    }

    fn lfs_pull(&mut self) {
        if !self.lfs_available {
            self.runner
                .set_last_error("git-lfs is not installed or not on PATH");
            self.bump_revision();
            return;
        }
        self.run_lfs(
            vec!["pull".to_string()],
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            "lfs pull",
            false,
        );
    }

    fn lfs_fetch(&mut self) {
        if !self.lfs_available {
            self.runner
                .set_last_error("git-lfs is not installed or not on PATH");
            self.bump_revision();
            return;
        }
        self.run_lfs(
            vec!["fetch".to_string()],
            Some(Box::new(|this, _| this.refresh(true))),
            false,
            "lfs fetch",
            false,
        );
    }

    fn refresh_locks(&mut self) {
        self.query_lfs_locks(true);
    }

    fn lock_paths(&mut self, paths: &[String], lock: bool, force: bool) {
        let Some(root) = self.project_root.clone() else {
            return;
        };
        if paths.is_empty() {
            return;
        }
        if !self.lfs_available {
            self.runner
                .set_last_error("git-lfs is not installed or not on PATH");
            self.bump_revision();
            return;
        }

        let mut valid_paths = Vec::with_capacity(paths.len());
        for raw in paths {
            let trimmed = vcs_trim(raw);
            let Some(safe) = vcs_resolve_project_file(&root, &trimmed) else {
                self.runner.set_last_error(format!(
                    "Refusing to lock/unlock path outside project: {trimmed}"
                ));
                self.bump_revision();
                continue;
            };
            let rel = self.relative_path(&safe);
            if !rel.is_empty() {
                valid_paths.push(rel);
            }
        }
        if valid_paths.is_empty() {
            return;
        }

        let last_idx = valid_paths.len() - 1;
        for (i, rel) in valid_paths.into_iter().enumerate() {
            let is_last = i == last_idx;
            let mut args = vec![if lock { "lock" } else { "unlock" }.to_string()];
            if !lock && force {
                args.push("--force".to_string());
            }
            args.push("--".to_string());
            args.push(rel);
            let done: Option<GitCallback> = if is_last {
                Some(Box::new(|this, _| this.refresh(true)))
            } else {
                None
            };
            let label = if lock {
                "lfs lock"
            } else if force {
                "lfs force-unlock"
            } else {
                "lfs unlock"
            };
            self.run_lfs(args, done, false, label, false);
        }
    }

    // ---------------------------------------------------------- User Identity

    fn read_user_name(&self) -> &str {
        &self.user_name
    }

    fn read_user_email(&self) -> &str {
        &self.user_email
    }

    fn write_user_identity(&mut self, raw_name: &str, raw_email: &str, global: bool) {
        let name = vcs_trim(raw_name);
        let email = vcs_trim(raw_email);
        let scope = if global { "--global" } else { "--local" }.to_string();
        if !name.is_empty() {
            let done: Option<GitCallback> = if email.is_empty() {
                Some(Box::new(|this, _| this.refresh(false)))
            } else {
                None
            };
            self.run_git(
                vec![
                    "config".to_string(),
                    scope.clone(),
                    "user.name".to_string(),
                    name,
                ],
                done,
                false,
                "config user.name",
                false,
            );
        }
        if !email.is_empty() {
            self.run_git(
                vec!["config".to_string(), scope, "user.email".to_string(), email],
                Some(Box::new(|this, _| this.refresh(false))),
                false,
                "config user.email",
                false,
            );
        }
    }
}
