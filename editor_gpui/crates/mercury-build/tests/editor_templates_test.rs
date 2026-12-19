// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 port of `tests/editor_templates_test.cc` (templates, settings persistence,
//! clickable console diagnostics, plus verification that retired `cpp_editor_system` is removed).

use std::fs;
use std::path::Path;

use mercury_build::{
    LAYOUT_V2, MAX_CONSOLE_TEXT_SCALE, MIN_CONSOLE_TEXT_SCALE, ProjectTrust, ScriptKind,
    compiled_version_string, create_animator_controller, create_asset, create_input_actions,
    create_project, create_script, create_uss, create_uxml, find_script_file, get_script_paths,
    to_snake_case,
};
use tempfile::TempDir;

fn rel_generic(root: &Path, path: &Path) -> String {
    path.strip_prefix(root)
        .unwrap()
        .components()
        .map(|c| c.as_os_str().to_string_lossy())
        .collect::<Vec<_>>()
        .join("/")
}

#[test]
fn new_project_has_src_and_generated_build_files() {
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "My Game", false).unwrap();
    let root = mproj.parent().unwrap();

    assert!(!root.join("scripts").exists());
    assert!(root.join("Source").is_dir());
    assert!(root.join("Extensions").is_dir());
    assert!(root.join("Content/Maps").is_dir());
    assert!(root.join("Content/Materials").is_dir());
    assert!(root.join("Content/Maps/main.mmap").is_file());
    assert!(root.join("Content/Materials/default.masset").is_file());

    // Project root stays free of CMakeLists.txt and preset files.
    assert!(!root.join("CMakeLists.txt").exists());
    assert!(!root.join("CMakePresets.json").exists());
    assert!(!root.join("CMakeUserPresets.json").exists());
    let cmake = fs::read_to_string(root.join(".mercury/cmake/CMakeLists.txt")).unwrap();
    assert!(cmake.contains("mercury_add_game(my_game"), "{cmake}");
    let clangd = fs::read_to_string(root.join(".clangd")).unwrap();
    assert!(
        clangd.contains("CompilationDatabase: .mercury/build/debug"),
        "{clangd}"
    );

    let ignores = fs::read_to_string(root.join(".gitignore")).unwrap();
    assert!(ignores.contains(".mercury/"));
    assert!(ignores.contains(".clangd"));
    assert!(ignores.contains("compile_commands.json"));
    assert!(!ignores.contains(".mcp.json"));
    assert!(!ignores.contains("CMakeUserPresets.json"));
}

#[test]
fn create_script_writes_a_cpp_behaviour_class() {
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "Demo", true).unwrap();
    let root = mproj.parent().unwrap();

    let script = create_script(root, "PlayerMover", ScriptKind::CppBehaviour, &LAYOUT_V2).unwrap();
    assert_eq!(script.file_name().unwrap(), "player_mover.cc");
    let text = fs::read_to_string(&script).unwrap();
    assert!(text.contains("MERCURY_SCRIPT(PlayerMover);"));

    // Duplicate & invalid names are refused.
    assert!(create_script(root, "PlayerMover", ScriptKind::CppBehaviour, &LAYOUT_V2).is_err());
    let err = create_script(root, "not valid", ScriptKind::CppBehaviour, &LAYOUT_V2).unwrap_err();
    assert!(err.contains("C++ class name"), "{err}");
}

#[test]
fn script_positions_are_clickable() {
    assert_eq!(
        find_script_file("Source/ball.cc:42:5: error: boom"),
        Some("Source/ball.cc".to_string())
    );
    assert_eq!(
        find_script_file("Extensions/sub/tool.h(12,3): error: bad"),
        Some("Extensions/sub/tool.h".to_string())
    );
    assert_eq!(
        find_script_file("src/ball.cc:42:5: error: boom"),
        Some("src/ball.cc".to_string())
    );
    assert_eq!(
        find_script_file("system/sub/tool.h(12,3): error: bad"),
        Some("system/sub/tool.h".to_string())
    );
    assert_eq!(find_script_file("saved src/ folder"), None);
    assert_eq!(find_script_file("src/ball.cc is fine"), None);
}

#[test]
fn script_kinds_write_the_right_files_and_content() {
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "Script Kinds", false).unwrap();
    let root = mproj.parent().unwrap();

    let check = |kind: ScriptKind, name: &str, expected_h: &str, expected_cc: &str| {
        let paths = get_script_paths(root, kind, name, &LAYOUT_V2);
        let source = create_script(root, name, kind, &LAYOUT_V2).unwrap();
        assert_eq!(source, paths.source);
        assert!(paths.source.is_file());
        assert!(paths.header.is_file());
        assert_eq!(
            rel_generic(root, &paths.header),
            format!("Source/{}.h", to_snake_case(name))
        );
        let h_text = fs::read_to_string(&paths.header).unwrap();
        let cc_text = fs::read_to_string(&paths.source).unwrap();
        assert!(h_text.contains(expected_h), "{h_text}");
        assert!(cc_text.contains(expected_cc), "{cc_text}");
        paths
    };

    let behaviour = check(
        ScriptKind::CppBehaviour,
        "PlayerController",
        "class PlayerController : public Mercury::Behaviour",
        "MERCURY_SCRIPT(PlayerController);",
    );
    let bh = fs::read_to_string(&behaviour.header).unwrap();
    let bc = fs::read_to_string(&behaviour.source).unwrap();
    assert!(bh.contains("#pragma once"));
    assert!(bh.contains("<scripting/behaviour.h>"));
    assert!(bh.contains("void OnFrame(double dt) override;"));
    assert!(bh.contains("Reflect"));
    assert!(bc.contains("OnStart()"));

    let system = check(
        ScriptKind::CppSystem,
        "NetworkSystem",
        "class NetworkSystem : public Mercury::System",
        "MERCURY_SYSTEM(NetworkSystem);",
    );
    let sh = fs::read_to_string(&system.header).unwrap();
    let sc = fs::read_to_string(&system.source).unwrap();
    assert!(sh.contains("kPostPhysics"));
    assert!(sc.contains("OnTick"));

    // Retired `cpp_editor_system` must be marked removed and rejected by strict parsing.
    assert!(ScriptKind::is_retired_name("cpp_editor_system"));
    let retired_err = ScriptKind::parse_strict("cpp_editor_system").unwrap_err();
    assert!(retired_err.contains("retired"), "{retired_err}");
    assert_eq!(
        ScriptKind::from_name_lossy("cpp_editor_system"),
        ScriptKind::CppBehaviour
    );
}

#[test]
fn cpp_scripts_never_overwrite() {
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "No Overwrite", false).unwrap();
    let root = mproj.parent().unwrap();

    let paths = get_script_paths(root, ScriptKind::CppBehaviour, "PlayerController", &LAYOUT_V2);
    assert!(create_script(root, "PlayerController", ScriptKind::CppBehaviour, &LAYOUT_V2).is_ok());
    let header_before = fs::read_to_string(&paths.header).unwrap();

    let err =
        create_script(root, "PlayerController", ScriptKind::CppBehaviour, &LAYOUT_V2).unwrap_err();
    assert!(err.contains("already exists"), "{err}");
    assert_eq!(fs::read_to_string(&paths.header).unwrap(), header_before);

    // Header-only existing file blocks creation and leaves no .cc behind.
    let taken = get_script_paths(root, ScriptKind::CppSystem, "Taken", &LAYOUT_V2);
    fs::create_dir_all(taken.header.parent().unwrap()).unwrap();
    fs::write(&taken.header, "// mine\n").unwrap();
    assert!(create_script(root, "Taken", ScriptKind::CppSystem, &LAYOUT_V2).is_err());
    assert!(!taken.source.exists());
    assert_eq!(fs::read_to_string(&taken.header).unwrap(), "// mine\n");
}

#[test]
fn cpp_script_names_are_validated() {
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "Identifiers", false).unwrap();
    let root = mproj.parent().unwrap();

    let too_long = "A".repeat(65);
    let names = [
        "1Bad",
        "bad name",
        "bad-name",
        "",
        "class",
        "and",
        "System",
        "Behaviour",
        "_hidden",
        "has__two",
        too_long.as_str(),
    ];
    for name in names {
        let err = create_script(root, name, ScriptKind::CppSystem, &LAYOUT_V2).unwrap_err();
        assert!(err.contains("C++ class name"), "{name}: {err}");
    }
    assert!(fs::read_dir(root.join("Source")).unwrap().next().is_none());
}

#[cfg(unix)]
#[test]
fn refuses_symlinked_content_folders() {
    use std::os::unix::fs::symlink;

    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "Symlink", false).unwrap();
    let root = mproj.parent().unwrap();
    let outside = TempDir::new().unwrap();

    fs::remove_dir_all(root.join("Source")).unwrap();
    symlink(outside.path(), root.join("Source")).unwrap();
    let err =
        create_script(root, "PlayerController", ScriptKind::CppBehaviour, &LAYOUT_V2).unwrap_err();
    assert!(err.contains("symlink"), "{err}");
    assert!(fs::read_dir(outside.path()).unwrap().next().is_none());
}

#[test]
fn open_script_after_create_round_trips() {
    let cfg = TempDir::new().unwrap();
    let mut saved = ProjectTrust::with_config_dir(cfg.path());
    saved.open_script_after_create = false;
    saved.new_script_kind = ScriptKind::CppSystem;
    saved.save().unwrap();

    let mut loaded = ProjectTrust::with_config_dir(cfg.path());
    assert!(loaded.load().is_none());
    assert!(!loaded.open_script_after_create);
    assert_eq!(loaded.new_script_kind, ScriptKind::CppSystem);
}

#[test]
fn unparsable_config_is_not_fatal() {
    let cfg = TempDir::new().unwrap();
    fs::write(
        cfg.path().join("editor.cfg"),
        "[editor\nexternal_editor = \"oops\n",
    )
    .unwrap();

    let mut loaded = ProjectTrust::with_config_dir(cfg.path());
    let warning = loaded.load();
    assert!(warning.is_some());
    assert!(loaded.open_script_after_create);
    assert_eq!(loaded.new_script_kind, ScriptKind::CppBehaviour);
    assert_eq!(loaded.pack_size_mb, 256);

    loaded.save().unwrap();
    let mut reloaded = ProjectTrust::with_config_dir(cfg.path());
    assert!(reloaded.load().is_none());
    assert_eq!(reloaded.new_script_kind, ScriptKind::CppBehaviour);
    assert_eq!(reloaded.pack_size_mb, 256);
}

#[test]
fn save_writes_format_2() {
    let cfg = TempDir::new().unwrap();
    let mut saved = ProjectTrust::with_config_dir(cfg.path());
    saved.pack_size_mb = 512;
    saved.console_text_scale = 150;
    saved.set_project_trusted(Path::new("/games/pong"), true);
    saved.add_recent_project(Path::new("/games/pong/pong.mproj"));
    saved.save().unwrap();

    let text = fs::read_to_string(cfg.path().join("editor.cfg")).unwrap();
    assert!(text.contains("format = 2\n"), "{text}");
    assert!(
        text.contains(&format!("editor_version = \"{}\"\n", compiled_version_string())),
        "{text}"
    );

    let mut loaded = ProjectTrust::with_config_dir(cfg.path());
    assert!(loaded.load().is_none());
    assert_eq!(loaded.pack_size_mb, 512);
    assert_eq!(loaded.console_text_scale, 150);
    assert!(loaded.is_project_trusted(Path::new("/games/pong")));
    assert_eq!(loaded.recent_projects, vec!["/games/pong/pong.mproj"]);
    loaded.save().unwrap();
    assert_eq!(fs::read_to_string(cfg.path().join("editor.cfg")).unwrap(), text);
}

#[test]
fn console_text_scale_clamps_out_of_range_values() {
    let cfg = TempDir::new().unwrap();
    fs::write(
        cfg.path().join("editor.cfg"),
        "[editor]\nformat = 2\n[editor.props]\nconsole_text_scale = 10\n",
    )
    .unwrap();
    let mut loaded = ProjectTrust::with_config_dir(cfg.path());
    assert!(loaded.load().is_none());
    assert_eq!(loaded.console_text_scale, MIN_CONSOLE_TEXT_SCALE);

    fs::write(
        cfg.path().join("editor.cfg"),
        "[editor]\nformat = 2\n[editor.props]\nconsole_text_scale = 999\n",
    )
    .unwrap();
    let mut loaded2 = ProjectTrust::with_config_dir(cfg.path());
    assert!(loaded2.load().is_none());
    assert_eq!(loaded2.console_text_scale, MAX_CONSOLE_TEXT_SCALE);
}

#[test]
fn ui_input_animator_and_asset_templates_write_valid_files() {
    let tmp = TempDir::new().unwrap();
    let uxml = tmp.path().join("hud.uxml");
    let uss = tmp.path().join("hud.uss");
    let minput = tmp.path().join("actions.minput");
    let manim = tmp.path().join("hero.manim");
    let masset = tmp.path().join("mat.masset");

    create_uxml(&uxml).unwrap();
    create_uss(&uss).unwrap();
    create_input_actions(&minput, &LAYOUT_V2).unwrap();
    create_animator_controller(&manim).unwrap();
    create_asset(&masset, "Material", None).unwrap();

    assert!(fs::read_to_string(&uxml).unwrap().contains("Mercury.UI"));
    assert!(fs::read_to_string(&uss).unwrap().contains("USS"));
    let input_doc = mercury_mtext::load_file(&minput).unwrap();
    assert_eq!(
        input_doc.find("minput").unwrap().attributes.get_string("class", ""),
        "GameInput"
    );
    let anim_doc = mercury_mtext::load_file(&manim).unwrap();
    assert_eq!(
        anim_doc.find("layer").unwrap().attributes.get_string("name", ""),
        "Base"
    );
    let asset_doc = mercury_mtext::load_file(&masset).unwrap();
    assert_eq!(
        asset_doc.find("masset").unwrap().attributes.get_string("type", ""),
        "Material"
    );
}
