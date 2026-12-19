// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 Rust port of `tests/lore_config_test.cc`, plus Lore output parser tests.
//!
//! Tests `.lore/config.toml` handling: rewriting the remote URL leaves every
//! other key, table, and comment in the file byte-for-byte untouched.

use std::fs;
use std::path::{Path, PathBuf};

use mercury_vcs::{
    write_file_atomic, LoreVcs, SharedVcsSettings, VcsBackend, VcsLogSink, VcsSection,
};
use tempfile::TempDir;

struct LoreConfigFixture {
    _temp: TempDir,
    root: PathBuf,
    lore: LoreVcs,
}

impl LoreConfigFixture {
    fn new() -> Self {
        let temp = TempDir::new().expect("create temp dir");
        let root = temp.path().to_path_buf();
        let mut lore = LoreVcs::new(VcsLogSink::new(), SharedVcsSettings::default());
        // The .lore folder is created after the project is attached, so no
        // lore command is ever queued and the tests never talk to a lore server.
        lore.set_project(Some(root.clone()), true);
        Self {
            _temp: temp,
            root,
            lore,
        }
    }

    fn config_path(&self) -> PathBuf {
        self.root.join(".lore").join("config.toml")
    }
}

fn read_text(path: &Path) -> String {
    fs::read_to_string(path).unwrap_or_else(|_| "<unreadable>".to_string())
}

#[test]
fn rewrite_keeps_every_other_line() {
    let mut fx = LoreConfigFixture::new();
    fs::create_dir_all(fx.root.join(".lore")).unwrap();
    let original = "\
# Lore repository config
remote_url = \"https://example.com/repo.git\"
author = \"Jane Doe\"

[server]
port = 7
enabled = true  # keep this comment
";
    write_file_atomic(&fx.config_path(), original.as_bytes()).unwrap();

    assert_eq!(fx.lore.read_remote_url(), "https://example.com/repo.git");

    let escaped = "https://example.com/new \"quoted\"\\repo.git";
    assert!(fx.lore.write_remote_url(escaped));
    assert_eq!(fx.lore.read_remote_url(), escaped);

    assert_eq!(
        read_text(&fx.config_path()),
        "\
# Lore repository config
remote_url = \"https://example.com/new \\\"quoted\\\"\\\\repo.git\"
author = \"Jane Doe\"

[server]
port = 7
enabled = true  # keep this comment
"
    );
}

#[test]
fn rewrites_a_url_with_non_ascii_characters() {
    // The value spans more bytes than codepoints, so the rewrite must track
    // byte offsets accurately across UTF-8 characters.
    let mut fx = LoreConfigFixture::new();
    fs::create_dir_all(fx.root.join(".lore")).unwrap();
    let original = "remote_url = \"https://ex\u{00e4}mple.com/\u{00fc}/repo\"  # keep me\n\
                    \n\
                    [server]\n\
                    port = 7\n";
    write_file_atomic(&fx.config_path(), original.as_bytes()).unwrap();

    assert_eq!(
        fx.lore.read_remote_url(),
        "https://ex\u{00e4}mple.com/\u{00fc}/repo"
    );

    assert!(fx.lore.write_remote_url("https://example.com/repo"));
    assert_eq!(fx.lore.read_remote_url(), "https://example.com/repo");

    assert_eq!(
        read_text(&fx.config_path()),
        "remote_url = \"https://example.com/repo\"  # keep me\n\
         \n\
         [server]\n\
         port = 7\n"
    );
}

#[test]
fn adds_remote_url_above_the_tables() {
    let mut fx = LoreConfigFixture::new();
    fs::create_dir_all(fx.root.join(".lore")).unwrap();
    write_file_atomic(
        &fx.config_path(),
        b"author = \"Jane Doe\"\n\n[server]\nport = 7\n",
    )
    .unwrap();

    assert!(fx.lore.read_remote_url().is_empty());
    assert!(fx.lore.write_remote_url("https://example.com/repo.git"));
    assert_eq!(fx.lore.read_remote_url(), "https://example.com/repo.git");

    // Top-level keys come before the tables, and nothing else moved.
    assert_eq!(
        read_text(&fx.config_path()),
        "remote_url = \"https://example.com/repo.git\"\n\
         author = \"Jane Doe\"\n\
         \n\
         [server]\n\
         port = 7\n"
    );
}

#[test]
fn refuses_urls_with_line_breaks_and_leaves_the_file_alone() {
    let mut fx = LoreConfigFixture::new();
    fs::create_dir_all(fx.root.join(".lore")).unwrap();
    let original = "remote_url = \"https://example.com/repo.git\"\n";
    write_file_atomic(&fx.config_path(), original.as_bytes()).unwrap();

    assert!(!fx.lore.write_remote_url("https://example.com/bad\r\nurl"));
    assert_eq!(read_text(&fx.config_path()), original);
    assert_eq!(fx.lore.read_remote_url(), "https://example.com/repo.git");
}

#[test]
fn missing_config_reads_empty_and_writes() {
    let mut fx = LoreConfigFixture::new();
    assert!(fx.lore.read_remote_url().is_empty());
    assert!(fx.lore.write_remote_url("https://example.com/repo.git"));
    assert_eq!(
        read_text(&fx.config_path()),
        "remote_url = \"https://example.com/repo.git\"\n"
    );
    assert_eq!(fx.lore.read_remote_url(), "https://example.com/repo.git");
}

#[test]
fn lore_parsers_handle_status_history_locks_branches_and_info() {
    let mut fx = LoreConfigFixture::new();

    let status_lines: Vec<String> = [
        "On branch main revision 5",
        "Remote revision 4",
        "Local branch is ahead of remote by 1 revision",
        "Changes staged for commit:",
        "M Content/player.mmap",
        "V Content/old.png -> Content/new.png",
        "D Content/new.png",
        "Changes not staged for commit:",
        "M Source/game.cc",
        "Untracked files:",
        "A Content/temp.txt",
        "A Content/ignored_dir/",
    ]
    .into_iter()
    .map(String::from)
    .collect();

    fx.lore.parse_status(&status_lines);
    assert_eq!(fx.lore.current_branch(), "main");
    assert_eq!(fx.lore.local_revision(), 5);
    assert_eq!(fx.lore.remote_revision(), 4);
    assert_eq!(fx.lore.head_summary(), "r5");
    assert!(fx.lore.is_ahead_of_remote());
    assert!(fx.lore.can_push());

    // D entry matching V destination path in same section is deduplicated;
    // directory entries ending with '/' are skipped.
    assert_eq!(fx.lore.changes().len(), 4);
    assert_eq!(fx.lore.changes()[0].section, VcsSection::Staged);
    assert_eq!(fx.lore.changes()[0].path, "Content/player.mmap");
    assert_eq!(fx.lore.changes()[1].code, 'V');
    assert_eq!(fx.lore.changes()[1].from, "Content/old.png");
    assert_eq!(fx.lore.changes()[1].path, "Content/new.png");
    assert_eq!(fx.lore.changes()[2].section, VcsSection::Unstaged);
    assert_eq!(fx.lore.changes()[2].path, "Source/game.cc");
    assert_eq!(fx.lore.changes()[3].section, VcsSection::Untracked);
    assert_eq!(fx.lore.changes()[3].path, "Content/temp.txt");

    let history_lines: Vec<String> = [
        "Revision  : 5",
        "Signature : alice",
        "Date      : 2026-12-10",
        "    First line",
        "    Second line",
    ]
    .into_iter()
    .map(String::from)
    .collect();
    fx.lore.parse_history(&history_lines);
    assert_eq!(fx.lore.history().len(), 1);
    assert_eq!(fx.lore.history()[0].number, 5);
    assert_eq!(fx.lore.history()[0].short_id, "r5");
    assert_eq!(fx.lore.history()[0].id, "alice");
    assert_eq!(fx.lore.history()[0].message, "First line\nSecond line");
    assert!(fx.lore.has_unpushed_commit());

    let locks_rev_before = fx.lore.locks_revision();
    let lock_lines: Vec<String> = ["Content/hero.fbx by bob on branch main"]
        .into_iter()
        .map(String::from)
        .collect();
    fx.lore.parse_locks(&lock_lines);
    assert!(fx.lore.locks_revision() > locks_rev_before);
    assert_eq!(fx.lore.locks().len(), 1);
    assert_eq!(fx.lore.locks()["Content/hero.fbx"].owner, "bob");
    assert_eq!(fx.lore.locks()["Content/hero.fbx"].branch, "main");

    let branch_lines: Vec<String> = [
        "Local branches:",
        "* main",
        "  dev",
        "Remote branches:",
        "  main",
        "  release",
    ]
    .into_iter()
    .map(String::from)
    .collect();
    fx.lore.parse_branches(&branch_lines);
    assert_eq!(fx.lore.branch_list().len(), 3);
    assert!(fx.lore.branch_list()[0].is_current);
    assert_eq!(fx.lore.branch_list()[0].name, "main");
    assert_eq!(fx.lore.branch_list()[1].name, "dev");
    assert!(!fx.lore.branch_list()[1].is_remote);
    assert_eq!(fx.lore.branch_list()[2].name, "release");
    assert!(fx.lore.branch_list()[2].is_remote);

    fx.lore
        .parse_info(&["MyGameRepo (lore://127.0.0.1:41337)".to_string()]);
    assert_eq!(fx.lore.repository_name(), "MyGameRepo");
}
