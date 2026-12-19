// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 port of `tests/project_trust_test.cc`.

use std::fs;
use std::path::Path;

use mercury_build::{
    PlayLogBuffer, PlaySession, ProjectFile, ProjectTrust, TrustLogLevel, canonical_project_path,
    ensure_project_build_dir, ensure_project_cache_dir, is_editor_project_build_dir,
    scaffold_project, set_project_trust,
};
use tempfile::TempDir;

#[cfg(unix)]
fn read_only_folders_are_enforced() -> bool {
    use std::os::unix::fs::PermissionsExt;
    let tmp = TempDir::new().unwrap();
    fs::set_permissions(tmp.path(), fs::Permissions::from_mode(0o500)).unwrap();
    let wrote = fs::write(tmp.path().join("probe"), "x").is_ok();
    fs::set_permissions(tmp.path(), fs::Permissions::from_mode(0o700)).unwrap();
    !wrote
}

#[cfg(unix)]
#[test]
fn first_grant_clears_shipped_build_output_without_following_links() {
    use std::os::unix::fs::symlink;

    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let root = proj.path();

    let build = root.join(".mercury/build");
    let systems = root.join(".mercury/systems");
    fs::create_dir_all(&build).unwrap();
    fs::create_dir_all(&systems).unwrap();
    fs::write(build.join("CMakeCache.txt"), "// shipped by someone else\n").unwrap();
    fs::write(build.join("build.ninja"), "rule evil\n").unwrap();
    fs::write(systems.join("old.so"), "old").unwrap();

    let outside = root.join("outside.txt");
    fs::write(&outside, "keep me\n").unwrap();
    symlink(&outside, systems.join("link.so")).unwrap();

    let trust = ProjectTrust::with_config_dir(cfg.path());
    assert!(!trust.is_project_trusted(root));
    let out = set_project_trust(&trust, root, true);
    assert!(out.ok);
    assert!(out.cleared_build_output);
    assert!(trust.is_project_trusted(root));
    assert!(!build.exists());
    assert!(!systems.exists());
    // The link was removed as a link; its target was untouched.
    assert!(outside.is_file());
    assert_eq!(fs::read_to_string(&outside).unwrap(), "keep me\n");

    // Only the first grant clears; a later confirmation leaves the new build.
    fs::create_dir_all(&build).unwrap();
    fs::write(build.join("CMakeCache.txt"), "// ours\n").unwrap();
    let out2 = set_project_trust(&trust, root, true);
    assert!(out2.ok);
    assert!(!out2.cleared_build_output);
    assert!(build.join("CMakeCache.txt").is_file());
}

#[test]
fn build_does_not_run_for_an_untrusted_project() {
    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let root = proj.path();
    let mut project = ProjectFile::create(root.join("game.mproj"), "Game", 2);
    assert!(project.set_build_target("game"));
    project.save().unwrap();

    let trust = ProjectTrust::with_config_dir(cfg.path());
    let mut session = PlaySession::new(PlayLogBuffer::default());
    session.build(&project, &trust);
    session.update();
    assert!(!session.is_busy());
    assert!(!root.join(".mercury/build/debug/CMakeCache.txt").exists());
}

#[cfg(unix)]
#[test]
fn symlinked_cache_refuses_trust_and_writes_nothing_outside() {
    use std::os::unix::fs::symlink;

    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let outside = TempDir::new().unwrap();
    let root = proj.path();

    symlink(outside.path(), root.join(".mercury")).unwrap();

    let err = ensure_project_cache_dir(root).unwrap_err();
    assert!(!err.is_empty());

    let trust = ProjectTrust::with_config_dir(cfg.path());
    let res = set_project_trust(&trust, root, true);
    assert!(!res.ok);
    assert!(!trust.is_project_trusted(root));
    assert!(fs::read_dir(outside.path()).unwrap().next().is_none());

    // Even if trust was set externally, Play build stops at the cache check.
    trust.set_project_trusted(root, true);
    trust.save().unwrap();
    let mut project = ProjectFile::create(root.join("game.mproj"), "Game", 2);
    assert!(project.set_build_target("game"));
    project.save().unwrap();
    let mut session = PlaySession::new(PlayLogBuffer::default());
    session.build(&project, &trust);
    assert!(!session.is_busy());
    assert!(fs::read_dir(outside.path()).unwrap().next().is_none());

    // LSP files use the same guarded cache.
    scaffold_project(&project);
    assert!(PlaySession::schema_path(&project).is_none());
    assert!(fs::read_dir(outside.path()).unwrap().next().is_none());
}

#[test]
fn build_dirs_need_the_editor_marker() {
    let tmp = TempDir::new().unwrap();
    let root = tmp.path();

    let first = ensure_project_build_dir(root, "debug").unwrap();
    assert!(is_editor_project_build_dir(&first));
    assert_eq!(first, root.join(".mercury/build/debug"));
    // A second call accepts our own marker.
    assert!(ensure_project_build_dir(root, "debug").is_ok());

    // Shipped build output without marker is refused.
    let ships = TempDir::new().unwrap();
    fs::create_dir_all(ships.path().join(".mercury/build/debug")).unwrap();
    fs::write(
        ships.path().join(".mercury/build/debug/CMakeCache.txt"),
        "// not ours\n",
    )
    .unwrap();
    let err = ensure_project_build_dir(ships.path(), "debug").unwrap_err();
    assert!(err.contains("did not create"), "{err}");

    // Symlinked build folder is refused too.
    #[cfg(unix)]
    {
        use std::os::unix::fs::symlink;
        let linked = TempDir::new().unwrap();
        let target = TempDir::new().unwrap();
        fs::create_dir_all(linked.path().join(".mercury")).unwrap();
        symlink(target.path(), linked.path().join(".mercury/build")).unwrap();
        assert!(ensure_project_build_dir(linked.path(), "debug").is_err());
        assert!(fs::read_dir(target.path()).unwrap().next().is_none());
    }
}

#[cfg(unix)]
#[test]
fn failed_wipe_does_not_persist_trust() {
    use std::os::unix::fs::PermissionsExt;
    if !read_only_folders_are_enforced() {
        return;
    }
    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let root = proj.path();
    fs::create_dir_all(root.join(".mercury/build")).unwrap();
    fs::write(root.join(".mercury/build/CMakeCache.txt"), "// x\n").unwrap();
    fs::set_permissions(root.join(".mercury"), fs::Permissions::from_mode(0o500)).unwrap();

    let trust = ProjectTrust::with_config_dir(cfg.path());
    let out = set_project_trust(&trust, root, true);
    assert!(!out.ok);
    assert!(!trust.is_project_trusted(root));

    fs::set_permissions(root.join(".mercury"), fs::Permissions::from_mode(0o700)).unwrap();
}

#[test]
fn first_grant_persists_for_a_project_with_only_script_output() {
    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let root = proj.path();

    fs::create_dir_all(root.join(".mercury/scripts")).unwrap();
    fs::write(root.join(".mercury/scripts.mschema"), "[mschema]\n").unwrap();
    let mut project = ProjectFile::create(root.join("game.mproj"), "DungeonMasters", 2);
    assert!(project.set_build_target("dungeonmasters"));
    project.save().unwrap();

    let trust = ProjectTrust::with_config_dir(cfg.path());
    let out = set_project_trust(&trust, root, true);
    assert!(out.ok);
    assert!(trust.is_project_trusted(root));

    // Must not delete script output it did not create.
    assert!(root.join(".mercury/scripts.mschema").is_file());
    assert!(root.join(".mercury/scripts").is_dir());

    // Persisted on disk keyed by canonical path.
    let text = fs::read_to_string(cfg.path().join("editor.cfg")).unwrap();
    assert!(text.contains(&canonical_project_path(root)), "{text}");

    let mut loaded = ProjectTrust::with_config_dir(cfg.path());
    assert!(loaded.load().is_none());
    assert!(loaded.is_project_trusted(root));
    assert!(loaded.has_project_trust_decision(root));
}

#[cfg(unix)]
#[test]
fn failed_save_is_reported() {
    use std::os::unix::fs::PermissionsExt;
    if !read_only_folders_are_enforced() {
        return;
    }
    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let root = proj.path();

    fs::set_permissions(cfg.path(), fs::Permissions::from_mode(0o500)).unwrap();

    let trust = ProjectTrust::with_config_dir(cfg.path());
    let out = set_project_trust(&trust, root, true);
    assert!(out.ok);
    assert!(!out.saved);
    assert!(trust.is_project_trusted(root));

    let mut loaded = ProjectTrust::with_config_dir(cfg.path());
    loaded.load();
    assert!(!loaded.is_project_trusted(root));

    let reported = out.logs.iter().any(|l| {
        l.level == TrustLogLevel::Error && l.text.contains("trust decision")
    });
    assert!(reported, "failed save must be reported");

    fs::set_permissions(cfg.path(), fs::Permissions::from_mode(0o700)).unwrap();
}

#[test]
fn trust_syncs_across_instances_without_clobbering() {
    let cfg = TempDir::new().unwrap();
    let proj_a = TempDir::new().unwrap();
    let proj_b = TempDir::new().unwrap();
    let root_a = proj_a.path();
    let root_b = proj_b.path();

    let mut instance_a = ProjectTrust::with_config_dir(cfg.path());
    let mut instance_b = ProjectTrust::with_config_dir(cfg.path());
    instance_a.load();
    instance_b.load();

    // Instance B trusts project B and saves to editor.cfg.
    assert!(set_project_trust(&instance_b, root_b, true).ok);
    assert!(instance_b.is_project_trusted(root_b));

    // Instance A observes project B's trust decision without manual restart.
    assert!(instance_a.is_project_trusted(root_b));
    assert!(instance_a.has_project_trust_decision(root_b));

    // Instance A trusting project A preserves project B on disk.
    assert!(set_project_trust(&instance_a, root_a, true).ok);
    let mut reloaded = ProjectTrust::with_config_dir(cfg.path());
    reloaded.load();
    assert!(reloaded.is_project_trusted(root_a));
    assert!(reloaded.is_project_trusted(root_b));
}

#[cfg(unix)]
#[test]
fn set_project_trust_returns_false_and_error_on_failure() {
    use std::os::unix::fs::symlink;

    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let outside = TempDir::new().unwrap();
    symlink(outside.path(), proj.path().join(".mercury")).unwrap();

    let trust = ProjectTrust::with_config_dir(cfg.path());
    let out = set_project_trust(&trust, proj.path(), true);
    assert!(!out.ok);
    assert!(out.error.is_some());
    assert!(!trust.is_project_trusted(proj.path()));
}

#[test]
fn snapshot_reflects_trust_state() {
    let cfg = TempDir::new().unwrap();
    let proj = TempDir::new().unwrap();
    let trust = ProjectTrust::with_config_dir(cfg.path());
    let snap0 = trust.snapshot("Demo", proj.path());
    assert!(snap0.has_project);
    assert_eq!(snap0.project_name, "Demo");
    assert!(!snap0.has_decision);
    assert!(!snap0.trusted);

    assert!(set_project_trust(&trust, proj.path(), true).ok);
    let snap1 = trust.snapshot("Demo", Path::new(proj.path()));
    assert!(snap1.has_decision);
    assert!(snap1.trusted);
}
