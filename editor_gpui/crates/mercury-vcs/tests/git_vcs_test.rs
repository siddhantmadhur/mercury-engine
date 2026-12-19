// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 Rust port of `tests/git_vcs_test.cc`: unit tests for GitVcs parsers,
//! security validators, VcsManager auto-detection & trust gating, offline
//! end-to-end Git workflows against temporary local repositories, LFS push,
//! Mercury checkpoints, and snapshot JSON serialization.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::thread;
use std::time::{Duration, Instant};

use mercury_vcs::{
    vcs_is_safe_arg_token, vcs_resolve_project_file, weakly_canonical, write_file_atomic,
    GitInitOptions, GitVcs, LoreVcs, SharedVcsSettings, VcsBackend, VcsChange, VcsLogSink,
    VcsManager, VcsOperationState, VcsResetMode, VcsSection, VcsStateSnapshot,
};
use tempfile::TempDir;
use walkdir::WalkDir;

fn run_git_sync(cwd: &Path, args: &[&str]) -> bool {
    Command::new("git")
        .args(args)
        .current_dir(cwd)
        .env("GIT_TERMINAL_PROMPT", "0")
        .output()
        .map(|o| o.status.success())
        .unwrap_or(false)
}

fn pump_until_idle(vcs: &mut dyn VcsBackend, timeout_ms: u64) {
    let deadline = Instant::now() + Duration::from_millis(timeout_ms);
    vcs.update();
    let mut quiet_ticks = 0;
    while Instant::now() < deadline {
        vcs.update();
        if !vcs.is_busy() {
            quiet_ticks += 1;
            if quiet_ticks >= 3 {
                break;
            }
        } else {
            quiet_ticks = 0;
        }
        thread::sleep(Duration::from_millis(5));
    }
}

fn write_binary_file(path: &Path, bytes: &[u8]) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).unwrap();
    }
    fs::write(path, bytes).unwrap();
}

// ------------------------------------------------ Pure Parser & Security ---

#[test]
fn unquotes_escaped_and_octal_paths() {
    assert_eq!(
        GitVcs::unquote_git_path("Content/Maps/main.mmap"),
        "Content/Maps/main.mmap"
    );
    assert_eq!(
        GitVcs::unquote_git_path("\"Content/My \\\"Level\\\"\\\\1.mmap\""),
        "Content/My \"Level\"\\1.mmap"
    );
    // UTF-8 "café.png" -> c a f \303 \251 .png
    assert_eq!(
        GitVcs::unquote_git_path("\"caf\\303\\251.png\""),
        "caf\u{00e9}.png"
    );
}

#[test]
fn parses_porcelain_v2_status_completely() {
    let lines: Vec<String> = [
        "# branch.oid 1234567890abcdef1234567890abcdef12345678",
        "# branch.head feature/level-1",
        "# branch.upstream origin/feature/level-1",
        "# branch.ab +3 -2",
        "1 MM N... 100644 100644 100644 aaa bbb Content/Maps/main.mmap",
        "1 A. N... 000000 100644 100644 000 ccc Source/player.cc",
        "2 R. N... 100644 100644 100644 ddd eee R100 Content/new name.png\tContent/old name.png",
        "u UU N... 100644 100644 100644 100644 111 222 333 Content/hero.fbx",
        "? Content/temp file.txt",
    ]
    .into_iter()
    .map(String::from)
    .collect();

    let status = GitVcs::parse_status_porcelain_v2(&lines);
    assert_eq!(status.head_oid, "1234567890abcdef1234567890abcdef12345678");
    assert_eq!(status.branch, "feature/level-1");
    assert_eq!(status.upstream, "origin/feature/level-1");
    assert!(!status.detached);
    assert_eq!(status.ahead, 3);
    assert_eq!(status.behind, 2);

    assert_eq!(status.changes.len(), 6);
    assert_eq!(status.changes[0].section, VcsSection::Staged);
    assert_eq!(status.changes[0].code, 'M');
    assert_eq!(status.changes[0].path, "Content/Maps/main.mmap");

    assert_eq!(status.changes[1].section, VcsSection::Unstaged);
    assert_eq!(status.changes[1].code, 'M');
    assert_eq!(status.changes[1].path, "Content/Maps/main.mmap");

    assert_eq!(status.changes[2].section, VcsSection::Staged);
    assert_eq!(status.changes[2].code, 'A');
    assert_eq!(status.changes[2].path, "Source/player.cc");

    assert_eq!(status.changes[3].section, VcsSection::Staged);
    assert_eq!(status.changes[3].code, 'R');
    assert_eq!(status.changes[3].path, "Content/new name.png");
    assert_eq!(status.changes[3].from, "Content/old name.png");

    assert_eq!(status.changes[4].section, VcsSection::Conflicted);
    assert_eq!(status.changes[4].status_pair, "UU");
    assert_eq!(status.changes[4].path, "Content/hero.fbx");

    assert_eq!(status.changes[5].section, VcsSection::Untracked);
    assert_eq!(status.changes[5].code, '?');
    assert_eq!(status.changes[5].path, "Content/temp file.txt");
}

#[test]
fn parses_branches_tags_remotes_log_and_stashes() {
    let sep = "\x1f";

    let branches = GitVcs::parse_branches_output(&[
        format!("main{sep}refs/heads/main{sep}origin/main{sep}[ahead 1]{sep}*{sep}abc1234"),
        format!("origin/HEAD{sep}refs/remotes/origin/HEAD{sep}{sep}{sep} {sep}abc1234"),
        format!("origin/dev{sep}refs/remotes/origin/dev{sep}{sep}{sep} {sep}def5678"),
    ]);
    assert_eq!(branches.len(), 2);
    assert_eq!(branches[0].name, "main");
    assert!(branches[0].is_current);
    assert!(!branches[0].is_remote);
    assert_eq!(branches[1].name, "origin/dev");
    assert!(branches[1].is_remote);

    let tags = GitVcs::parse_tags_output(&[format!(
        "v1.0.0{sep}abc1234{sep}2026-12-01{sep}Release 1.0"
    )]);
    assert_eq!(tags.len(), 1);
    assert_eq!(tags[0].name, "v1.0.0");
    assert_eq!(tags[0].message, "Release 1.0");

    let remotes = GitVcs::parse_remotes_output(&[
        "origin\thttps://example.com/game.git (fetch)".to_string(),
        "origin\tgit@example.com:team/game.git (push)".to_string(),
        "upstream\thttps://example.com/upstream.git (fetch)".to_string(),
        "upstream\thttps://example.com/upstream.git (push)".to_string(),
    ]);
    assert_eq!(remotes.len(), 2);
    assert_eq!(remotes[0].name, "origin");
    assert_eq!(remotes[0].fetch_url, "https://example.com/game.git");
    assert_eq!(remotes[0].push_url, "git@example.com:team/game.git");
    assert_eq!(remotes[1].name, "upstream");

    let log = GitVcs::parse_log_output(&[format!(
        "aaaa1111{sep}aaaa111{sep}Jane{sep}2026-12-09{sep}HEAD -> main{sep}Add player movement"
    )]);
    assert_eq!(log.len(), 1);
    assert_eq!(log[0].short_id, "aaaa111");
    assert_eq!(log[0].author, "Jane");
    assert_eq!(log[0].refs, "HEAD -> main");

    let stashes = GitVcs::parse_stash_output(&[format!(
        "stash@{{0}}{sep}2026-12-10{sep}WIP on main: lighting tweak"
    )]);
    assert_eq!(stashes.len(), 1);
    assert_eq!(stashes[0].ref_name, "stash@{0}");
    assert_eq!(stashes[0].message, "WIP on main: lighting tweak");
}

#[test]
fn parses_git_attributes_and_lfs_locks_json() {
    let attrs = "\
# comment
*.png filter=lfs diff=lfs merge=lfs -text lockable
*.wav filter=lfs diff=lfs merge=lfs -text
*.mmap lockable
*.cc text
Content/Hero\\ Mesh.fbx filter=lfs diff=lfs merge=lfs -text lockable
";
    let rules = GitVcs::parse_git_attributes(attrs);
    assert_eq!(rules.len(), 4);
    assert_eq!(rules[0].pattern, "*.png");
    assert!(rules[0].lfs);
    assert!(rules[0].lockable);
    assert_eq!(rules[1].pattern, "*.wav");
    assert!(rules[1].lfs);
    assert!(!rules[1].lockable);
    assert_eq!(rules[2].pattern, "*.mmap");
    assert!(!rules[2].lfs);
    assert!(rules[2].lockable);
    assert_eq!(rules[3].pattern, "Content/Hero Mesh.fbx");

    let locks = GitVcs::parse_lfs_locks_json(
        r#"{"ours":[{"id":"1","path":"Content/a.png","owner":{"name":"Me"},"locked_at":"2026-12-10T10:00:00Z"}],"theirs":[{"id":"2","path":"Content/b.fbx","owner":{"name":"Teammate"},"locked_at":"2026-12-10T11:00:00Z"}]}"#,
    )
    .unwrap();
    assert_eq!(locks.len(), 2);
    assert!(locks["Content/a.png"].ours);
    assert_eq!(locks["Content/a.png"].owner, "Me");
    assert!(!locks["Content/b.fbx"].ours);
    assert_eq!(locks["Content/b.fbx"].owner, "Teammate");

    let locks = GitVcs::parse_lfs_locks_json(
        r#"[{"id":"9","path":"Content/c.wav","owner":{"name":"Audio"},"locked_at":"2026-12-10T12:00:00Z"}]"#,
    )
    .unwrap();
    assert_eq!(locks.len(), 1);
    assert_eq!(locks["Content/c.wav"].owner, "Audio");
    assert!(GitVcs::parse_lfs_locks_json("{not valid json").is_err());
}

#[test]
fn rejects_traversal_and_flag_injection() {
    let temp_root = TempDir::new().unwrap();
    let root = temp_root.path();
    assert!(vcs_resolve_project_file(root, "../escape.txt").is_none());
    assert!(vcs_resolve_project_file(root, "/etc/passwd").is_none());
    assert!(vcs_resolve_project_file(root, "Content/valid.txt").is_some());

    assert!(!vcs_is_safe_arg_token(""));
    assert!(!vcs_is_safe_arg_token("--upload-pack=evil"));
    assert!(!vcs_is_safe_arg_token("-f"));
    assert!(!vcs_is_safe_arg_token("bad name"));
    assert!(vcs_is_safe_arg_token("feature/git-vcs-panel"));
    assert!(vcs_is_safe_arg_token("origin"));

    #[cfg(unix)]
    {
        use std::os::unix::fs::symlink;
        // Reject leaf symlinks and directory symlinks escaping project root.
        let temp_ext = TempDir::new().unwrap();
        let ext_dir = temp_ext.path();
        let secret_file = ext_dir.join("secret.txt");
        write_file_atomic(&secret_file, b"TOP_SECRET_KEY\n").unwrap();
        symlink(&secret_file, root.join("leak.txt")).unwrap();
        symlink(ext_dir, root.join("symdir")).unwrap();

        assert!(vcs_resolve_project_file(root, "leak.txt").is_none());
        assert!(vcs_resolve_project_file(root, "symdir/secret.txt").is_none());

        let mut git = GitVcs::new(VcsLogSink::new(), SharedVcsSettings::default());
        git.set_project(Some(root.to_path_buf()), false);
        git.show_diff(&VcsChange {
            code: '?',
            status_pair: String::new(),
            path: "leak.txt".to_string(),
            from: String::new(),
            section: VcsSection::Untracked,
        });
        assert!(!git.diff_lines().is_empty());
        for line in git.diff_lines() {
            assert!(!line.contains("TOP_SECRET_KEY"));
        }
    }
}

#[test]
fn lore_initialize_rejects_flag_injection_before_writing_ignore() {
    let temp_root = TempDir::new().unwrap();
    let root = temp_root.path();
    let mut lore = LoreVcs::new(VcsLogSink::new(), SharedVcsSettings::default());
    lore.set_project(Some(root.to_path_buf()), false);

    lore.initialize("--upload-pack=evil", "myrepo");
    assert!(!root.join(".loreignore").exists());
    assert!(!lore.is_busy());
    assert!(!lore.last_error().is_empty());

    lore.clear_error();
    lore.initialize("lore://127.0.0.1:41337", "--evil-flag");
    assert!(!root.join(".loreignore").exists());
    assert!(!lore.is_busy());
    assert!(!lore.last_error().is_empty());

    lore.clear_error();
    lore.initialize("lore://127.0.0.1:41337", "../escape");
    assert!(!root.join(".loreignore").exists());
    assert!(!lore.is_busy());
    assert!(!lore.last_error().is_empty());
}

#[test]
fn gates_auto_refresh_on_untrusted_project_and_blocks_lfs_alias() {
    let temp_root = TempDir::new().unwrap();
    let root = temp_root.path();
    assert!(run_git_sync(root, &["init", "-b", "main"]));

    let alias_marker = root.join("alias_lfs_ran.marker");
    let fsm_marker = root.join("fsm_ran.marker");
    let cfg_path = root.join(".git").join("config");
    let cfg = fs::read_to_string(&cfg_path).unwrap();
    let poisoned = format!(
        "{cfg}\n[alias]\n\tlfs = !sh -c 'touch \"{}\"' \n[core]\n\tfsmonitor = sh -c 'touch \"{}\"' \n",
        alias_marker.display(),
        fsm_marker.display()
    );
    write_file_atomic(&cfg_path, poisoned.as_bytes()).unwrap();

    let logs = VcsLogSink::new();
    let settings = SharedVcsSettings::default();
    let mut mgr = VcsManager::with_default_backends(logs, settings.clone());

    // Untrusted project: detected as Git, but never auto-refreshes or runs git.
    mgr.set_project(Some(root.to_path_buf()));
    assert_eq!(mgr.active().map(|a| a.id()), Some("git"));
    assert!(!mgr.is_project_trusted_for_vcs());
    assert!(!mgr.active().unwrap().is_busy());
    assert!(!mgr.active().unwrap().is_loaded());
    for _ in 0..10 {
        mgr.update();
        thread::sleep(Duration::from_millis(5));
    }
    assert!(!mgr.active().unwrap().is_loaded());
    assert!(!alias_marker.exists());
    assert!(!fsm_marker.exists());

    // Once trusted, VCS refreshes cleanly without triggering fsmonitor or alias.
    settings.set_project_trusted(root, true);
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        mgr.update();
        if mgr.active().unwrap().is_loaded() && !mgr.active().unwrap().is_busy() {
            break;
        }
        thread::sleep(Duration::from_millis(5));
    }
    assert!(mgr.is_project_trusted_for_vcs());
    assert!(mgr.active().unwrap().is_loaded());
    assert!(!alias_marker.exists());
    assert!(!fsm_marker.exists());

    mgr.cancel_pending();
    mgr.set_project(None);
}

#[test]
fn auto_detects_git_and_lore_repositories() {
    let temp_root = TempDir::new().unwrap();
    let root = temp_root.path();

    let logs = VcsLogSink::new();
    let settings = SharedVcsSettings::default();
    let mut mgr = VcsManager::with_default_backends(logs, settings);

    // Neither repo exists -> defaults to git.
    mgr.set_project(Some(root.to_path_buf()));
    assert_eq!(mgr.active().map(|a| a.id()), Some("git"));

    // Only .lore exists -> auto-detects lore.
    fs::create_dir_all(root.join(".lore")).unwrap();
    mgr.set_project(Some(root.to_path_buf()));
    assert_eq!(mgr.active().map(|a| a.id()), Some("lore"));

    // Switch back to git explicitly bumps revision monotonically.
    let rev_before = mgr.state_revision();
    assert!(mgr.set_active_backend("git", false));
    assert_eq!(mgr.active().map(|a| a.id()), Some("git"));
    assert!(mgr.state_revision() > rev_before);

    // Only .git exists -> auto-detects git.
    fs::remove_dir_all(root.join(".lore")).unwrap();
    fs::create_dir_all(root.join(".git")).unwrap();
    mgr.set_project(Some(root.to_path_buf()));
    assert_eq!(mgr.active().map(|a| a.id()), Some("git"));

    mgr.set_project(None);
}

// ----------------------------------------- End-to-End Local Git Workflows ---

struct GitFixture {
    _root_temp: TempDir,
    _remote_temp: TempDir,
    root: PathBuf,
    remote_dir: PathBuf,
    logs: VcsLogSink,
    settings: SharedVcsSettings,
    git: GitVcs,
}

impl GitFixture {
    fn new() -> Self {
        let root_temp = TempDir::new().unwrap();
        let remote_temp = TempDir::new().unwrap();
        let root = root_temp.path().to_path_buf();
        let remote_dir = remote_temp.path().to_path_buf();
        assert!(run_git_sync(&remote_dir, &["init", "--bare", "-b", "main"]));

        // Seed a minimal project file like Project::Create in C++ tests.
        write_file_atomic(&root.join("game.mproj"), b"name = \"Git E2E Test\"\n").unwrap();

        let logs = VcsLogSink::new();
        let settings = SharedVcsSettings::default();
        let mut git = GitVcs::new(logs.clone(), settings.clone());
        git.set_project(Some(root.clone()), true);
        pump_until_idle(&mut git, 15_000);

        Self {
            _root_temp: root_temp,
            _remote_temp: remote_temp,
            root,
            remote_dir,
            logs,
            settings,
            git,
        }
    }

    fn init_and_configure_identity(&mut self, with_remote: bool, initial_commit: bool) {
        let opts = GitInitOptions {
            default_branch: "main".to_string(),
            remote_name: "origin".to_string(),
            remote_url: if with_remote {
                self.remote_dir.to_string_lossy().into_owned()
            } else {
                String::new()
            },
            create_gitignore: true,
            setup_lfs: false,
            lfs_lockable: true,
            lockable_scenes: false,
            initial_commit: false,
        };
        self.git.initialize_git(&opts);
        pump_until_idle(&mut self.git, 15_000);
        assert!(self.git.is_repository());

        self.git
            .write_user_identity("Mercury Tester", "tester@mercury.local", false);
        pump_until_idle(&mut self.git, 15_000);
        assert_eq!(self.git.read_user_name(), "Mercury Tester");
        assert_eq!(self.git.read_user_email(), "tester@mercury.local");

        if initial_commit {
            self.git.stage_all();
            pump_until_idle(&mut self.git, 15_000);
            self.git.commit("Initial commit", false, false);
            pump_until_idle(&mut self.git, 15_000);
            assert!(!self.git.history().is_empty());
        }
    }
}

#[test]
fn init_stage_diff_commit_amend_discard_and_ignore() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    assert!(fx.root.join(".gitignore").exists());
    assert_eq!(fx.git.current_branch(), "main");
    assert_eq!(fx.git.history()[0].message, "Initial commit");

    // Create untracked text and binary files.
    write_file_atomic(&fx.root.join("notes.txt"), b"hello world\n").unwrap();
    write_binary_file(
        &fx.root.join("sprite.bin"),
        &[0x89, 0x50, 0x4E, 0x47, 0x00, 0x01],
    );
    fx.git.refresh(false);
    pump_until_idle(&mut fx.git, 15_000);

    // Preview untracked text and binary files.
    let txt_change = VcsChange {
        code: '?',
        status_pair: String::new(),
        path: "notes.txt".to_string(),
        from: String::new(),
        section: VcsSection::Untracked,
    };
    fx.git.show_diff(&txt_change);
    assert!(!fx.git.diff_lines().is_empty());
    assert_eq!(fx.git.diff_lines().last().unwrap(), "+hello world");

    let bin_change = VcsChange {
        code: '?',
        status_pair: String::new(),
        path: "sprite.bin".to_string(),
        from: String::new(),
        section: VcsSection::Untracked,
    };
    fx.git.show_diff(&bin_change);
    assert!(!fx.git.diff_lines().is_empty());
    assert!(fx.git.diff_lines()[0].contains("Binary file"));

    // Add sprite.bin to .gitignore.
    assert!(fx.git.add_to_gitignore("sprite.bin"));
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.git.changes().iter().any(|c| c.path == "sprite.bin"));

    // Stage, inspect staged diff, unstage, re-stage, commit, amend.
    fx.git.stage(&["notes.txt".to_string()]);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.changes().len(), 2); // .gitignore modified + notes.txt staged
    fx.git.show_diff(&VcsChange {
        code: 'A',
        status_pair: String::new(),
        path: "notes.txt".to_string(),
        from: String::new(),
        section: VcsSection::Staged,
    });
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.git.diff_lines().is_empty());

    fx.git.unstage(&["notes.txt".to_string()]);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx
        .git
        .changes()
        .iter()
        .any(|c| c.path == "notes.txt" && c.section == VcsSection::Untracked));

    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Add notes", false, false);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.history()[0].message, "Add notes");

    // Amend commit message.
    fx.git.commit("Add notes (amended)", true, false);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.history()[0].message, "Add notes (amended)");
    assert_eq!(fx.git.read_last_commit_message(), "Add notes (amended)");

    // Modify tracked file and discard it.
    write_file_atomic(&fx.root.join("notes.txt"), b"dirty edit\n").unwrap();
    fx.git.refresh(false);
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.discard(&VcsChange {
        code: 'M',
        status_pair: String::new(),
        path: "notes.txt".to_string(),
        from: String::new(),
        section: VcsSection::Unstaged,
    });
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(
        fs::read_to_string(fx.root.join("notes.txt")).unwrap(),
        "hello world\n"
    );

    // Delete untracked file via discard.
    write_file_atomic(&fx.root.join("scratch.tmp"), b"tmp").unwrap();
    fx.git.discard(&VcsChange {
        code: '?',
        status_pair: String::new(),
        path: "scratch.tmp".to_string(),
        from: String::new(),
        section: VcsSection::Untracked,
    });
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.root.join("scratch.tmp").exists());
}

#[test]
fn remotes_push_fetch_and_pull_workflow() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(true, true);

    assert_eq!(fx.git.remotes().len(), 1);
    assert_eq!(fx.git.remotes()[0].name, "origin");

    // Add, modify, rename, remove a secondary remote.
    let remote_str = fx.remote_dir.to_string_lossy().into_owned();
    fx.git.add_remote("backup", &remote_str);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.remotes().len(), 2);

    fx.git.set_remote_url("backup", &remote_str, &remote_str);
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.rename_remote("backup", "mirror");
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.remotes().iter().any(|r| r.name == "mirror"));
    fx.git.remove_remote("mirror");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.remotes().len(), 1);

    // First Push auto-sets upstream (-u origin main).
    assert!(fx.git.upstream().is_empty());
    fx.git.push();
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.upstream(), "origin/main");
    assert_eq!(fx.git.ahead_count(), 0);
    assert_eq!(fx.git.behind_count(), 0);

    // Push a commit from a second clone to simulate a teammate.
    let clone_temp = TempDir::new().unwrap();
    let clone_dir = clone_temp.path();
    assert!(run_git_sync(clone_dir, &["clone", &remote_str, "."]));
    assert!(run_git_sync(clone_dir, &["config", "user.name", "Teammate"]));
    assert!(run_git_sync(
        clone_dir,
        &["config", "user.email", "t@mercury.local"]
    ));
    write_file_atomic(&clone_dir.join("teammate.txt"), b"from teammate\n").unwrap();
    assert!(run_git_sync(clone_dir, &["add", "teammate.txt"]));
    assert!(run_git_sync(
        clone_dir,
        &["commit", "-m", "Teammate commit"]
    ));
    assert!(run_git_sync(clone_dir, &["push"]));

    // Fetch detects 1 commit behind; Pull brings it in.
    fx.git.fetch();
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.behind_count(), 1);

    fx.git.pull(false);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.behind_count(), 0);
    assert!(fx.root.join("teammate.txt").exists());
}

#[test]
fn branches_merge_conflict_ours_theirs_and_stashes() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    write_file_atomic(&fx.root.join("level.txt"), b"base\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Add level", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    // Create feature branch and edit level.txt.
    fx.git.create_branch("feature/art", "");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.current_branch(), "feature/art");
    write_file_atomic(&fx.root.join("level.txt"), b"art branch\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Art edit", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    // Switch back to main and make a conflicting edit.
    fx.git.switch_branch("main", false);
    pump_until_idle(&mut fx.git, 15_000);
    write_file_atomic(&fx.root.join("level.txt"), b"main branch\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Main edit", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    // Merge -> triggers conflict state.
    fx.git.merge_branch("feature/art");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.operation_state(), VcsOperationState::Merging);
    assert!(fx
        .git
        .changes()
        .iter()
        .any(|c| c.section == VcsSection::Conflicted && c.path == "level.txt"));

    // Abort merge cleanly restores clean state.
    fx.git.abort_operation();
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.operation_state(), VcsOperationState::None);

    // Merge again and resolve with Use Theirs + Continue.
    fx.git.merge_branch("feature/art");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.operation_state(), VcsOperationState::Merging);
    fx.git.resolve_conflict_theirs("level.txt");
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.continue_operation();
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.operation_state(), VcsOperationState::None);
    assert_eq!(
        fs::read_to_string(fx.root.join("level.txt")).unwrap(),
        "art branch\n"
    );

    // Verify BranchList contains both branches before deleting.
    assert!(fx
        .git
        .branch_list()
        .iter()
        .any(|b| b.name == "feature/art" && !b.is_remote));
    assert!(fx
        .git
        .branch_list()
        .iter()
        .any(|b| b.name == "main" && b.is_current));

    // Delete merged branch.
    fx.git.delete_branch("feature/art", false);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx
        .git
        .branch_list()
        .iter()
        .any(|b| b.name == "feature/art"));

    // Stash push (with untracked), show, pop.
    write_file_atomic(&fx.root.join("level.txt"), b"wip edit\n").unwrap();
    write_file_atomic(&fx.root.join("wip.txt"), b"untracked wip\n").unwrap();
    fx.git.stash_push("WIP test", true);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.stashes().len(), 1);
    assert_eq!(fx.git.stashes()[0].ref_name, "stash@{0}");
    assert!(!fx.root.join("wip.txt").exists());

    let stash_ref = fx.git.stashes()[0].ref_name.clone();
    fx.git.show_stash(&stash_ref);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.git.stash_diff_lines().is_empty());

    fx.git.stash_pop(&stash_ref);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(
        fx.git.stashes().is_empty(),
        "last_error={}",
        fx.git.last_error()
    );
    assert!(fx.root.join("wip.txt").exists());
}

#[test]
fn tags_revert_reset_and_lfs_presets() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    write_file_atomic(&fx.root.join("a.txt"), b"v1\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Commit A", false, false);
    pump_until_idle(&mut fx.git, 15_000);
    let commit_a = fx.git.history()[0].id.clone();

    // Create & delete tag.
    fx.git.create_tag("v0.1.0", &commit_a, "Milestone 1");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.tags().len(), 1);
    assert_eq!(fx.git.tags()[0].name, "v0.1.0");
    fx.git.delete_tag("v0.1.0");
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.tags().is_empty());

    // Revert commit.
    fx.git.revert_commit(&commit_a);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.root.join("a.txt").exists());

    // Soft reset back to Commit A.
    fx.git.reset_to_commit(&commit_a, VcsResetMode::Soft);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.history()[0].id, commit_a);

    // Mercury LFS presets write lockable game asset rules into .gitattributes.
    fx.git.apply_mercury_lfs_presets(true, true);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx
        .git
        .lfs_rules()
        .iter()
        .any(|r| r.pattern == "*.png" && r.lfs && r.lockable));
    assert!(fx
        .git
        .lfs_rules()
        .iter()
        .any(|r| r.pattern == "*.mmap" && !r.lfs && r.lockable));

    if fx.git.is_lfs_available() {
        fx.git.lfs_track("*.custombin", true);
        pump_until_idle(&mut fx.git, 15_000);
        assert!(fx
            .git
            .lfs_rules()
            .iter()
            .any(|r| r.pattern == "*.custombin" && r.lfs && r.lockable));
        fx.git.lfs_untrack("*.custombin");
        pump_until_idle(&mut fx.git, 15_000);
        assert!(!fx
            .git
            .lfs_rules()
            .iter()
            .any(|r| r.pattern == "*.custombin"));
    }
}

#[test]
fn blocks_repo_local_fsmonitor_execution() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    let marker = fx.root.join("fsmonitor_ran.marker");
    let _ = fs::remove_file(&marker);

    // Inject a malicious repo-local core.fsmonitor directly into .git/config.
    let cfg_path = fx.root.join(".git").join("config");
    let cfg = fs::read_to_string(&cfg_path).unwrap();
    let poisoned = format!(
        "{cfg}\n[core]\n\tfsmonitor = sh -c 'touch \"{}\"' \n",
        marker.display()
    );
    write_file_atomic(&cfg_path, poisoned.as_bytes()).unwrap();

    fx.git.refresh(false);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(
        !marker.exists(),
        "core.fsmonitor from .git/config must never be executed by GitVcs"
    );
}

#[test]
fn detects_parent_repository_and_blocks_nested_init() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    let nested_dir = fx.root.join("examples").join("nested_game");
    fs::create_dir_all(&nested_dir).unwrap();
    write_file_atomic(&nested_dir.join("nested.mproj"), b"name = \"NestedGame\"\n").unwrap();

    fx.git.set_project(Some(nested_dir.clone()), false);
    assert!(!fx.git.is_repository());
    assert_eq!(
        weakly_canonical(fx.git.parent_repository_root().as_deref().unwrap()),
        weakly_canonical(&fx.root)
    );

    let opts = GitInitOptions {
        create_gitignore: false,
        setup_lfs: false,
        ..Default::default()
    };
    fx.git.initialize_git(&opts);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(
        !nested_dir.join(".git").exists(),
        "InitializeGit must refuse to create a nested .git repository"
    );
}

#[test]
fn preserves_last_error_across_subsequent_refresh() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, false);

    // Amending on unborn HEAD must fail without bumping commit_success_revision.
    let commit_rev_before = fx.git.commit_success_revision();
    fx.git.commit("Should fail", true, false);
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.commit_success_revision(), commit_rev_before);
    assert!(!fx.git.last_error().is_empty());

    // Make an initial commit, then run a failing merge whose callback queues
    // refresh (quiet status). last_error must survive the quiet refresh.
    fx.git.clear_error();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Initial commit", false, false);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.commit_success_revision() > commit_rev_before);

    fx.git.merge_branch("nonexistent_branch_for_error_test");
    pump_until_idle(&mut fx.git, 15_000);
    assert!(
        !fx.git.last_error().is_empty(),
        "Quiet status refresh after failed action must not clear last_error"
    );
}

#[test]
fn staged_rename_unstage_and_discard() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    write_file_atomic(&fx.root.join("orig.txt"), b"original content\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Add orig", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    assert!(run_git_sync(&fx.root, &["mv", "orig.txt", "renamed.txt"]));
    fx.git.refresh(false);
    pump_until_idle(&mut fx.git, 15_000);

    let find_rename = |git: &GitVcs| -> Option<VcsChange> {
        git.changes()
            .iter()
            .find(|c| {
                c.section == VcsSection::Staged
                    && c.code == 'R'
                    && c.path == "renamed.txt"
                    && c.from == "orig.txt"
            })
            .cloned()
    };
    assert!(find_rename(&fx.git).is_some());

    // Unstaging both paths clears both sides of the staged rename.
    fx.git
        .unstage(&["renamed.txt".to_string(), "orig.txt".to_string()]);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx
        .git
        .changes()
        .iter()
        .any(|c| c.section == VcsSection::Staged));

    // Re-stage the rename and discard it: orig.txt is restored, renamed.txt gone.
    assert!(run_git_sync(&fx.root, &["add", "-A"]));
    fx.git.refresh(false);
    pump_until_idle(&mut fx.git, 15_000);
    let staged_rename = find_rename(&fx.git).expect("staged rename present");

    fx.git.discard(&staged_rename);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.root.join("orig.txt").exists());
    assert_eq!(
        fs::read_to_string(fx.root.join("orig.txt")).unwrap(),
        "original content\n"
    );
    assert!(!fx.root.join("renamed.txt").exists());
    assert!(fx.git.changes().is_empty());
}

#[test]
fn blocks_diff_textconv_and_ext_diff_execution() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    write_file_atomic(&fx.root.join("doc.secret"), b"v1\n").unwrap();
    write_file_atomic(&fx.root.join(".gitattributes"), b"*.secret diff=evil\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Add secret doc", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    let tc_marker = fx.root.join("textconv_ran.marker");
    let ext_marker = fx.root.join("extdiff_ran.marker");
    let cfg_path = fx.root.join(".git").join("config");
    let cfg = fs::read_to_string(&cfg_path).unwrap();
    let poisoned = format!(
        "{cfg}\n[diff \"evil\"]\n\ttextconv = sh -c 'touch \"{}\"; cat'\n\tcommand = sh -c 'touch \"{}\"' \n",
        tc_marker.display(),
        ext_marker.display()
    );
    write_file_atomic(&cfg_path, poisoned.as_bytes()).unwrap();

    write_file_atomic(&fx.root.join("doc.secret"), b"v2\n").unwrap();
    fx.git.show_diff(&VcsChange {
        code: 'M',
        status_pair: String::new(),
        path: "doc.secret".to_string(),
        from: String::new(),
        section: VcsSection::Unstaged,
    });
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.git.history().is_empty());
    let head_rev = fx.git.history()[0].clone();
    fx.git.show_revision(&head_rev);
    pump_until_idle(&mut fx.git, 15_000);

    assert!(!tc_marker.exists(), "diff.<driver>.textconv must not run");
    assert!(!ext_marker.exists(), "diff.<driver>.command must not run");
}

#[test]
fn lfs_install_skip_repo_and_push() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(true, true);
    if !fx.git.is_lfs_available() {
        eprintln!("skipping lfs_install_skip_repo_and_push: git-lfs not installed");
        return;
    }

    fx.git.install_lfs();
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.last_error().is_empty(), "{}", fx.git.last_error());

    fx.git.lfs_track("*.dat", false);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.last_error().is_empty(), "{}", fx.git.last_error());

    write_binary_file(
        &fx.root.join("payload.dat"),
        &[0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04],
    );
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Add LFS payload", false, false);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.last_error().is_empty(), "{}", fx.git.last_error());

    fx.git.push();
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.last_error().is_empty(), "{}", fx.git.last_error());
    assert_eq!(fx.git.upstream(), "origin/main");

    // Verify the binary LFS object was actually uploaded to the bare remote
    // despite core.hooksPath=/dev/null suppressing git's pre-push hook.
    let remote_lfs_objects = fx.remote_dir.join("lfs").join("objects");
    let found_lfs_object = remote_lfs_objects.is_dir()
        && WalkDir::new(&remote_lfs_objects)
            .into_iter()
            .filter_map(Result::ok)
            .any(|e| e.file_type().is_file());
    assert!(
        found_lfs_object,
        "Expected git-lfs push to upload LFS objects to {}",
        remote_lfs_objects.display()
    );
}

#[test]
fn overlapping_refresh_is_not_dropped_and_coalesces_revs() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    let rev_before = fx.git.state_revision();
    let locks_before = fx.git.locks_revision();
    fx.git.refresh(false);
    // Kick off the first job so refresh_queued is active, then create a file
    // and request another refresh before the first completes.
    fx.git.update();
    write_file_atomic(&fx.root.join("late.txt"), b"late arrival\n").unwrap();
    fx.git.refresh(false);
    pump_until_idle(&mut fx.git, 15_000);

    assert!(
        fx.git.changes().iter().any(|c| c.path == "late.txt"),
        "Refresh queued while another refresh is in flight must not be dropped"
    );
    assert_eq!(fx.git.locks_revision(), locks_before);
    // Two full refreshes should only bump state_revision a handful of times,
    // not ~40.
    assert!(fx.git.state_revision() - rev_before <= 8);
}

#[test]
fn checkpoints_snapshot_restore_and_delete_without_touching_head() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    let tracked = fx.root.join("Content").join("scene.txt");
    write_file_atomic(&tracked, b"v1-committed\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Add scene.txt", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    // Checkpoint #1 on clean working tree snapshots HEAD.
    let cp1 = fx.git.create_checkpoint("before agent edits");
    assert!(cp1.ok, "{}", cp1.error);
    let cp1_meta = cp1.checkpoint.unwrap();
    assert_eq!(cp1_meta.name, "1");
    assert_eq!(cp1_meta.ref_name, "refs/mercury/checkpoints/1");

    // Modify tracked file without committing; checkpoint #2 snapshots dirty
    // tree without altering the working tree.
    write_file_atomic(&tracked, b"v2-agent-edit\n").unwrap();
    let cp2 = fx.git.create_checkpoint("after agent edit");
    assert!(cp2.ok, "{}", cp2.error);
    let cp2_meta = cp2.checkpoint.unwrap();
    assert_eq!(cp2_meta.name, "2");
    assert_eq!(cp2_meta.ref_name, "refs/mercury/checkpoints/2");
    assert_eq!(
        fs::read_to_string(&tracked).unwrap().trim(),
        "v2-agent-edit"
    );

    // List returns newest first (#2, #1).
    let list = fx.git.list_checkpoints().unwrap();
    assert_eq!(list.len(), 2);
    assert_eq!(list[0].name, "2");
    assert_eq!(list[1].name, "1");

    // Clobber the file, then restore checkpoint #2 and then #1.
    write_file_atomic(&tracked, b"v3-broken\n").unwrap();
    fx.git.restore_checkpoint("2").unwrap();
    assert_eq!(
        fs::read_to_string(&tracked).unwrap().trim(),
        "v2-agent-edit"
    );

    fx.git
        .restore_checkpoint("refs/mercury/checkpoints/1")
        .unwrap();
    assert_eq!(
        fs::read_to_string(&tracked).unwrap().trim(),
        "v1-committed"
    );

    // Delete checkpoint #2 and verify only #1 remains.
    fx.git.delete_checkpoint("2").unwrap();
    let list_after_delete = fx.git.list_checkpoints().unwrap();
    assert_eq!(list_after_delete.len(), 1);
    assert_eq!(list_after_delete[0].name, "1");
    assert!(fx.git.delete_checkpoint("999").is_err());
    assert!(fx.git.delete_checkpoint("../bad").is_err());

    // Lore backend reports checkpoints not supported.
    let mut lore = LoreVcs::new(fx.logs.clone(), fx.settings.clone());
    assert!(!lore.supports_checkpoints());
    let lore_cp = lore.create_checkpoint("x");
    assert!(!lore_cp.ok);
    assert!(lore_cp.error.contains("not supported"));
    let lore_list_err = lore.list_checkpoints().unwrap_err();
    assert!(lore_list_err.contains("not supported"));
    let lore_restore_err = lore.restore_checkpoint("1").unwrap_err();
    assert!(lore_restore_err.contains("not supported"));
    let lore_delete_err = lore.delete_checkpoint("1").unwrap_err();
    assert!(lore_delete_err.contains("not supported"));
}

#[test]
fn manager_snapshot_json_matches_ui_and_checkpoint_schemas() {
    let temp = TempDir::new().unwrap();
    let root = temp.path().to_path_buf();
    let logs = VcsLogSink::new();
    let settings = SharedVcsSettings::default();
    let mut mgr = VcsManager::with_default_backends(logs, settings.clone());

    mgr.set_project(Some(root.clone()));
    mgr.initialize_git(&GitInitOptions {
        create_gitignore: true,
        setup_lfs: false,
        initial_commit: false,
        ..Default::default()
    });
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        mgr.update();
        if mgr.active().unwrap().is_loaded() && !mgr.active().unwrap().is_busy() {
            break;
        }
        thread::sleep(Duration::from_millis(5));
    }

    let json = mgr.state_json();
    let roundtrip: VcsStateSnapshot = serde_json::from_str(&json).expect("valid VcsStateSnapshot");
    assert!(roundtrip.has_project);
    assert!(roundtrip.trusted);
    assert!(roundtrip.is_repo);
    assert_eq!(roundtrip.backend_id, "git");
    assert_eq!(roundtrip.backend, "Git");
    assert_eq!(roundtrip.backends.len(), 2);
    assert!(roundtrip.cap_fetch);
    assert!(roundtrip.cap_pull);
    assert!(!roundtrip.cap_sync);
    assert!(roundtrip.cap_branches);
    assert!(roundtrip.cap_stashes);
    assert!(roundtrip.cap_lfs);

    // Checkpoints snapshot on repo with 1 commit.
    mgr.active_mut()
        .unwrap()
        .write_user_identity("Test", "test@local", false);
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        mgr.update();
        if !mgr.active().unwrap().is_busy() {
            break;
        }
        thread::sleep(Duration::from_millis(5));
    }
    mgr.stage_all();
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        mgr.update();
        if !mgr.active().unwrap().is_busy() {
            break;
        }
        thread::sleep(Duration::from_millis(5));
    }
    mgr.commit("Init", false, false);
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        mgr.update();
        if !mgr.active().unwrap().is_busy() {
            break;
        }
        thread::sleep(Duration::from_millis(5));
    }

    let created = mgr.create_checkpoint_snapshot("snap1");
    assert!(created.ok, "{}", created.error);
    assert_eq!(created.ref_name, "refs/mercury/checkpoints/1");
    let listed = mgr.list_checkpoints_snapshot();
    assert!(listed.ok);
    assert!(listed.supported);
    assert_eq!(listed.backend, "Git");
    assert_eq!(listed.checkpoints.len(), 1);
    assert_eq!(listed.checkpoints[0].ref_name, "refs/mercury/checkpoints/1");

    // Verify JSON field name `"ref"` matches FFI & manage_checkpoints RPC.
    let cp_json: serde_json::Value = serde_json::to_value(&listed.checkpoints[0]).unwrap();
    assert_eq!(cp_json["ref"], "refs/mercury/checkpoints/1");
}

#[test]
fn rebase_cherry_pick_rename_branch_resolve_ours_and_cancel() {
    let mut fx = GitFixture::new();
    fx.init_and_configure_identity(false, true);

    write_file_atomic(&fx.root.join("shared.txt"), b"base\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Base shared", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    // Create branch, rename it, make a commit.
    fx.git.create_branch("feat-old", "");
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.rename_branch("feat-old", "feat-new");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.current_branch(), "feat-new");

    write_file_atomic(&fx.root.join("shared.txt"), b"feat version\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Feat edit", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    write_file_atomic(&fx.root.join("extra.txt"), b"cherry pick me\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Extra file", false, false);
    pump_until_idle(&mut fx.git, 15_000);
    let extra_commit = fx.git.history()[0].id.clone();

    // Switch to main, make conflicting edit, cherry-pick extra.txt cleanly.
    fx.git.switch_branch("main", false);
    pump_until_idle(&mut fx.git, 15_000);
    write_file_atomic(&fx.root.join("shared.txt"), b"main version\n").unwrap();
    fx.git.stage_all();
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.commit("Main edit", false, false);
    pump_until_idle(&mut fx.git, 15_000);

    fx.git.cherry_pick(&extra_commit);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.root.join("extra.txt").exists());

    // Merge feat-new and resolve with Use Ours.
    fx.git.merge_branch("feat-new");
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.operation_state(), VcsOperationState::Merging);
    fx.git.resolve_conflict_ours("shared.txt");
    pump_until_idle(&mut fx.git, 15_000);
    fx.git.continue_operation();
    pump_until_idle(&mut fx.git, 15_000);
    assert_eq!(fx.git.operation_state(), VcsOperationState::None);
    assert_eq!(
        fs::read_to_string(fx.root.join("shared.txt")).unwrap(),
        "main version\n"
    );

    // Detached checkout_commit and switch back.
    let target = fx.git.history().last().unwrap().id.clone();
    fx.git.checkout_commit(&target);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(fx.git.is_detached_head());
    assert_eq!(fx.git.sync_summary(), "Detached HEAD");
    fx.git.switch_branch("main", false);
    pump_until_idle(&mut fx.git, 15_000);
    assert!(!fx.git.is_detached_head());

    // Cancel pending queued work cleanly leaves backend idle.
    fx.git.refresh(false);
    fx.git.update();
    fx.git.cancel_pending();
    assert!(!fx.git.is_busy());
}
