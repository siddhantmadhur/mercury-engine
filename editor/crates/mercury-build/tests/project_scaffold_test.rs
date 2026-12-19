// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 port of `tests/project_scaffold_test.cc`.

use std::fs::{self, FileTimes};
use std::path::Path;
use std::time::{Duration, SystemTime};

use mercury_build::{
    LEGACY_PROJECT_LAYOUT_VERSION, ProjectFile, engine_sdk_dir, ensure_project_build_dir,
    has_legacy_project_cmake_lists, is_project_build_busy, release_project_build,
    scaffold_project, try_acquire_project_build,
};
use mercury_mtext::Value;
use tempfile::TempDir;

fn make_project(root: &Path) -> ProjectFile {
    let proj = ProjectFile::create(root.join("scaffold.mproj"), "Scaffold Test", 2);
    proj.save().unwrap();
    proj
}

#[test]
fn writes_managed_cmake_and_clangd_without_root_cmake_files() {
    let tmp = TempDir::new().unwrap();
    let root = tmp.path();
    let _ = make_project(root);
    let mut project = ProjectFile::load(root.join("scaffold.mproj")).unwrap();
    assert!(project.set_build_defines(&["ENABLE_HUD=1", "DEMO_MODE"]));
    assert!(project.set_build_include_dirs(&["third_party/foo/include"]));
    assert!(project.set_build_libraries(&[
        "enet",
        "z",
        "Foo::Bar",
        "third_party/enet/libenet.a",
        "local.lib"
    ]));
    project.save().unwrap();

    scaffold_project(&project);

    // Project root stays free of CMakeLists.txt and CMake preset files.
    assert!(!root.join("CMakeLists.txt").exists());
    assert!(!root.join("CMakePresets.json").exists());
    assert!(!root.join("CMakeUserPresets.json").exists());
    assert!(!has_legacy_project_cmake_lists(root));

    let managed_cmake = root.join(".mercury/cmake/CMakeLists.txt");
    assert!(managed_cmake.is_file());
    let cmake = fs::read_to_string(&managed_cmake).unwrap();
    assert!(cmake.contains("mercury_add_game(scaffold_test"), "{cmake}");
    assert!(
        !cmake.contains("mercury_add_editor_system("),
        "C++ EditorExtension ABI v2 is retired:\n{cmake}"
    );
    assert!(cmake.contains("ENABLE_HUD=1"), "{cmake}");
    assert!(cmake.contains("DEMO_MODE"), "{cmake}");
    assert!(
        cmake.contains("${MERCURY_PROJECT_DIR}/third_party/foo/include"),
        "{cmake}"
    );
    assert!(cmake.contains("\"enet\""), "{cmake}");
    assert!(cmake.contains("\"z\""), "{cmake}");
    assert!(cmake.contains("\"Foo::Bar\""), "{cmake}");
    assert!(
        cmake.contains("\"${MERCURY_PROJECT_DIR}/third_party/enet/libenet.a\""),
        "{cmake}"
    );
    assert!(
        cmake.contains("\"${MERCURY_PROJECT_DIR}/local.lib\""),
        "{cmake}"
    );

    let clangd_file = root.join(".clangd");
    let clangd = fs::read_to_string(&clangd_file).unwrap();
    assert!(
        clangd.contains("CompilationDatabase: .mercury/build/debug"),
        "{clangd}"
    );
    assert!(clangd.contains("-std=c++20"), "{clangd}");
    assert!(clangd.contains("-DENABLE_HUD=1"), "{clangd}");
    assert!(clangd.contains("-DDEMO_MODE"), "{clangd}");
    assert!(
        clangd.contains(&root.join("third_party/foo/include").to_string_lossy().into_owned()),
        "{clangd}"
    );
    assert!(
        clangd.contains(&root.join("Source").to_string_lossy().into_owned()),
        "{clangd}"
    );
    assert!(
        clangd.contains(&root.join("Extensions").to_string_lossy().into_owned()),
        "{clangd}"
    );
    for dir in engine_sdk_dir().include_dirs {
        assert!(
            clangd.contains(&dir.to_string_lossy().into_owned()),
            "missing {} in .clangd",
            dir.display()
        );
    }

    // Re-scaffolding with unchanged settings preserves mtimes.
    let past = SystemTime::now() - Duration::from_secs(30);
    let times = FileTimes::new().set_modified(past);
    fs::File::options()
        .write(true)
        .open(&managed_cmake)
        .unwrap()
        .set_times(times)
        .unwrap();
    fs::File::options()
        .write(true)
        .open(&clangd_file)
        .unwrap()
        .set_times(times)
        .unwrap();
    let cmake_past = fs::metadata(&managed_cmake).unwrap().modified().unwrap();
    let clangd_past = fs::metadata(&clangd_file).unwrap().modified().unwrap();

    scaffold_project(&project);
    assert_eq!(
        fs::metadata(&managed_cmake).unwrap().modified().unwrap(),
        cmake_past
    );
    assert_eq!(
        fs::metadata(&clangd_file).unwrap().modified().unwrap(),
        clangd_past
    );

    // Changing a [build] setting regenerates both files.
    assert!(project.set_build_defines(&["ENABLE_HUD=2"]));
    scaffold_project(&project);
    let updated_cmake = fs::read_to_string(&managed_cmake).unwrap();
    assert!(updated_cmake.contains("ENABLE_HUD=2"), "{updated_cmake}");
    assert!(fs::metadata(&managed_cmake).unwrap().modified().unwrap() > cmake_past);
    assert!(fs::metadata(&clangd_file).unwrap().modified().unwrap() > clangd_past);

    // Legacy root CMakeLists.txt is detected and never touched.
    fs::write(root.join("CMakeLists.txt"), "# legacy\n").unwrap();
    assert!(has_legacy_project_cmake_lists(root));
    scaffold_project(&project);
    assert_eq!(
        fs::read_to_string(root.join("CMakeLists.txt")).unwrap(),
        "# legacy\n"
    );
}

#[test]
fn serializes_project_builds() {
    let tmp = TempDir::new().unwrap();
    let first = tmp.path().join("mercury_build_a");
    let second = tmp.path().join("mercury_build_b");
    assert!(try_acquire_project_build(&first));
    assert!(is_project_build_busy());
    assert!(!try_acquire_project_build(&second));
    release_project_build(&first);
    assert!(!is_project_build_busy());
    // Releasing a project that does not hold the lock is a no-op.
    release_project_build(&second);
    assert!(try_acquire_project_build(&second));
    release_project_build(&second);
    assert!(!is_project_build_busy());
}

#[test]
fn links_only_a_database_this_editor_configured() {
    let tmp = TempDir::new().unwrap();
    let root = tmp.path();
    let _ = make_project(root);
    let project = ProjectFile::load(root.join("scaffold.mproj")).unwrap();
    let build = root.join(".mercury/build/debug");
    let db = build.join("compile_commands.json");
    fs::create_dir_all(&build).unwrap();
    fs::write(&db, "[]\n").unwrap();

    let link = root.join("compile_commands.json");
    // Shipped build output has no editor marker: never expose it to clangd.
    scaffold_project(&project);
    assert!(!link.exists());

    // A database written after this editor configured the tree is linked.
    fs::remove_dir_all(root.join(".mercury/build")).unwrap();
    assert!(ensure_project_build_dir(root, "debug").is_ok());
    fs::write(&db, "[]\n").unwrap();
    scaffold_project(&project);
    assert!(link.exists());
    assert_eq!(fs::read_to_string(&link).unwrap(), "[]\n");
    #[cfg(unix)]
    assert!(fs::symlink_metadata(&link).unwrap().file_type().is_symlink());
}

#[test]
fn never_interpolates_a_malformed_target() {
    let tmp = TempDir::new().unwrap();
    let root = tmp.path();
    let _ = make_project(root);
    let mut project = ProjectFile::load(root.join("scaffold.mproj")).unwrap();

    project.document_mut().add("build").properties.set(
        "target",
        Value::String("game)\nexecute_process(COMMAND echo pwned)\n#".to_string()),
    );
    let managed_cmake = root.join(".mercury/cmake/CMakeLists.txt");
    assert!(!managed_cmake.exists());
    scaffold_project(&project);
    assert!(!managed_cmake.exists());
    assert!(!root.join("CMakeLists.txt").exists());
    assert!(root.join(".clangd").exists());
}

#[test]
fn preserves_legacy_v1_source_and_system_folders() {
    let tmp = TempDir::new().unwrap();
    let root = tmp.path();
    let project = ProjectFile::create(
        root.join("v1.mproj"),
        "V1 Game",
        LEGACY_PROJECT_LAYOUT_VERSION,
    );
    project.save().unwrap();

    scaffold_project(&project);

    let cmake = fs::read_to_string(root.join(".mercury/cmake/CMakeLists.txt")).unwrap();
    assert!(cmake.contains("Game code in src/"), "{cmake}");
    assert!(!cmake.contains("mercury_add_editor_system("), "{cmake}");

    let clangd = fs::read_to_string(root.join(".clangd")).unwrap();
    assert!(
        clangd.contains(&root.join("src").to_string_lossy().into_owned()),
        "{clangd}"
    );
    assert!(
        clangd.contains(&root.join("system").to_string_lossy().into_owned()),
        "{clangd}"
    );
}
