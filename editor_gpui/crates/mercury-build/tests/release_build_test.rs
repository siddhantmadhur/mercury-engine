// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! 1:1 port of `tests/release_build_test.cc` plus `mercury-cook` -> `mercury-mpack`
//! release packaging tests (including `strip_paths` and ChaCha20 `encrypt_key`).

use std::fs::{self, FileTimes};
use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime};

use mercury_build::fs_util::{to_generic_string, weakly_canonical};
use mercury_build::{
    PackageMetadata, ProjectFile, ProjectTrust, ReleaseBuild, ReleaseBuildOptions, ReleaseTarget,
    build_augmented_tool_path, clean_incomplete_configure, clean_stale_configure,
    collect_referenced_project_files, create_project, default_output, make_engine_sdk_paths,
    needs_configure, pack_game_and_engine, render_web_package, resolve_metadata,
    sanitize_bundle_name, should_build_before_packing, slugify, stage_linux_bundle,
};
use mercury_mpack::PackReader;
use tempfile::TempDir;

fn repo_web_template_dir() -> PathBuf {
    // editor_gpui/crates/mercury-build -> ../../.. -> repo root
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../../..")
        .join("mercury/web")
}

fn set_mtime(path: &Path, time: SystemTime) {
    let times = FileTimes::new().set_modified(time);
    fs::File::options()
        .write(true)
        .open(path)
        .unwrap()
        .set_times(times)
        .unwrap();
}

#[test]
fn slugify_and_bundle_names() {
    assert_eq!(slugify("Hello, Mercury! 2"), "hello-mercury-2");
    assert_eq!(slugify("___"), "game");
    assert_eq!(sanitize_bundle_name("../My:Game/Title"), "My-Game-Title");
}

#[test]
fn resolve_metadata_applies_defaults_and_overrides() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let mut project = ProjectFile::create(dir.join("pong.mproj"), "Neon Pong", 2);
    project.set_package_publisher("Indie Co");

    let from_proj = resolve_metadata(&project, &PackageMetadata::default());
    assert_eq!(from_proj.title, "Neon Pong");
    assert_eq!(from_proj.publisher, "Indie Co");
    assert_eq!(from_proj.version, "1.0.0");
    assert_eq!(from_proj.bundle_id, "com.indie-co.neon-pong");

    assert_eq!(
        default_output(&project, ReleaseTarget::Web),
        "Builds/Neon Pong-web"
    );
    assert_eq!(
        default_output(&project, ReleaseTarget::Linux),
        "Builds/Neon Pong-linux"
    );
    assert_eq!(
        default_output(&project, ReleaseTarget::MacOS),
        "Builds/Neon Pong-macos"
    );

    let over = PackageMetadata {
        title: "Override Title".into(),
        icon_path: "res://assets/icon.png".into(),
        ..Default::default()
    };
    let merged = resolve_metadata(&project, &over);
    assert_eq!(merged.title, "Override Title");
    assert_eq!(merged.publisher, "Indie Co");
    assert_eq!(
        merged.icon_path,
        weakly_canonical(&dir.join("assets/icon.png"))
            .unwrap()
            .to_string_lossy()
    );
}

#[test]
fn render_web_package_renders_template_and_escapes_metadata() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let template_dir = repo_web_template_dir();
    let out_dir = dir.join("web_out");
    let icon_src = dir.join("icon.png");
    fs::write(&icon_src, "PNG_PLACEHOLDER").unwrap();

    let meta = PackageMetadata {
        title: "Game <One> & \"Two\"".into(),
        publisher: "Acme & Co".into(),
        version: "1.2.0".into(),
        bundle_id: "com.acme.game-one".into(),
        description: "Desc with \"quotes\"".into(),
        icon_path: String::new(),
    };

    fs::create_dir_all(&out_dir).unwrap();
    fs::write(out_dir.join("game.mpack"), "MPACK_TEST_PAYLOAD").unwrap();

    let pack_files = vec![
        "engine.mindex".to_string(),
        "engine.mpack".to_string(),
        "game.mindex".to_string(),
        "game.mpack".to_string(),
    ];
    render_web_package(
        &template_dir,
        &out_dir,
        &meta,
        "game-one-two.js",
        "game-one-two.wasm",
        &pack_files,
        Some(&icon_src),
    )
    .unwrap();

    let html = fs::read_to_string(out_dir.join("index.html")).unwrap();
    assert!(html.contains("Game &lt;One&gt; &amp; &quot;Two&quot;"));
    assert!(html.contains("Acme &amp; Co"));
    assert!(html.contains("game-one-two.js"));
    assert!(html.contains("game-one-two.wasm"));
    assert!(html.contains("\"engine.mpack\""));
    assert!(html.contains("\"game.mpack\":{\"size\":18,\"hash\":\""));
    assert!(html.contains("\"engine.mpack\":{\"size\":0,\"hash\":\"\"}"));
    assert!(html.contains("const CACHE_SCOPE = \"com.acme.game-one\";"));
    assert!(html.contains("favicon.png"));
    assert!(out_dir.join("favicon.png").is_file());

    let manifest = fs::read_to_string(out_dir.join("manifest.webmanifest")).unwrap();
    assert!(manifest.contains(r#""Game <One> & \"Two\"""#));
    assert!(manifest.contains("favicon.png"));
}

#[test]
fn stage_linux_bundle_writes_desktop_launch_script_and_metadata() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let out_dir = dir.join("linux_out");
    let fake_exe = dir.join("mercury_player");
    let icon_src = dir.join("game.png");
    fs::write(&fake_exe, "#!/bin/sh\n").unwrap();
    fs::write(&icon_src, "PNG_PLACEHOLDER").unwrap();

    let meta = PackageMetadata {
        title: "Star Fighter".into(),
        publisher: "Nova Games".into(),
        version: "0.9.1".into(),
        bundle_id: "com.nova.starfighter".into(),
        description: "Space shooter".into(),
        icon_path: String::new(),
    };

    stage_linux_bundle(&out_dir, Some(&fake_exe), &meta, Some(&icon_src)).unwrap();

    assert!(out_dir.join("star-fighter").is_file());
    assert!(out_dir.join("launch.sh").is_file());
    assert!(out_dir.join("icon.png").is_file());
    assert!(out_dir.join("star-fighter.desktop").is_file());
    assert!(out_dir.join("metadata.json").is_file());

    let desktop = fs::read_to_string(out_dir.join("star-fighter.desktop")).unwrap();
    assert!(desktop.contains("Name=Star Fighter"));
    assert!(desktop.contains("Exec=launch.sh"));
    assert!(desktop.contains("Icon=icon"));

    let meta_json = fs::read_to_string(out_dir.join("metadata.json")).unwrap();
    assert!(meta_json.contains("\"publisher\": \"Nova Games\""));
    assert!(meta_json.contains("\"executable\": \"star-fighter\""));
}

#[test]
fn render_web_package_blocks_script_breakout_and_template_reeval() {
    let tmp = TempDir::new().unwrap();
    let template_dir = repo_web_template_dir();
    let out_dir = tmp.path().join("web_out");
    fs::create_dir_all(&out_dir).unwrap();

    let meta = PackageMetadata {
        title: "Title @CACHE_SCOPE@".into(),
        publisher: "Pub".into(),
        version: "../1.0".into(),
        bundle_id: "id</script><script>alert(1)</script>".into(),
        description: "Desc @ICON_LINK@".into(),
        icon_path: String::new(),
    };

    render_web_package(&template_dir, &out_dir, &meta, "app.js", "app.wasm", &[], None).unwrap();

    let html = fs::read_to_string(out_dir.join("index.html")).unwrap();
    assert!(!html.contains("</script><script>alert(1)</script>"));
    assert!(html.contains("\\u003c/script\\u003e"));
    assert!(html.contains("Title @CACHE_SCOPE@"));
    assert!(html.contains("Desc @ICON_LINK@"));
}

#[test]
fn stage_linux_bundle_strips_desktop_newlines() {
    let tmp = TempDir::new().unwrap();
    let out_dir = tmp.path().join("linux_out");

    let meta = PackageMetadata {
        title: "Game\nExec=evil".into(),
        description: "Desc\r\nExec=evil".into(),
        publisher: "Pub\nBadKey=1".into(),
        version: "1.0\nEvil=1".into(),
        bundle_id: "com.test\nEvil=1".into(),
        icon_path: String::new(),
    };

    stage_linux_bundle(&out_dir, None, &meta, None).unwrap();

    let desktop =
        fs::read_to_string(out_dir.join(format!("{}.desktop", slugify(&meta.title)))).unwrap();
    assert!(desktop.contains("Name=GameExec=evil\n"), "{desktop}");
    assert!(!desktop.contains("\nExec=evil"), "{desktop}");
    assert!(!desktop.contains("\nBadKey=1"), "{desktop}");
    assert!(!desktop.contains("\nEvil=1"), "{desktop}");
}

#[test]
fn start_rejects_output_directory_outside_project_before_creating() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let proj_dir = dir.join("project");
    let outside = dir.join("outside_out_dir");
    fs::create_dir_all(&proj_dir).unwrap();
    let mut project = ProjectFile::create(proj_dir.join("test.mproj"), "Test", 2);
    project.set_render_pipeline("forward_plus");

    let trust = ProjectTrust::with_config_dir(dir.join("cfg"));
    let mut release = ReleaseBuild::new();
    let opts = ReleaseBuildOptions {
        target: ReleaseTarget::Web,
        ..Default::default()
    };
    release.start(&project, &outside, opts, &trust);
    assert!(release.wait_until_idle(Duration::from_secs(10)));
    assert!(!release.is_busy());
    assert!(!release.last_build_succeeded());
    assert!(!outside.exists());
}

#[test]
fn build_augmented_tool_path_preserves_order_and_deduplicates() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let bin_a = dir.join("bin_a");
    let bin_b = dir.join("bin_b");
    let missing = dir.join("does_not_exist");
    fs::create_dir_all(&bin_a).unwrap();
    fs::create_dir_all(&bin_b).unwrap();

    #[cfg(windows)]
    let sep = ";";
    #[cfg(not(windows))]
    let sep = ":";

    let initial = format!("{}{sep}/usr/bin{sep}{}", bin_a.display(), bin_a.display());
    let augmented = build_augmented_tool_path(&initial, &[bin_a.clone(), missing.clone(), bin_b.clone()]);

    #[cfg(windows)]
    assert_eq!(
        augmented,
        format!("{}{sep}/usr/bin{sep}{}", bin_a.display(), bin_b.display())
    );
    #[cfg(not(windows))]
    {
        assert_eq!(
            augmented,
            format!("{}{sep}{}{sep}/usr/bin", bin_a.display(), bin_b.display())
        );
        assert_eq!(
            build_augmented_tool_path(
                "/usr/bin:/bin:/usr/sbin:/sbin",
                &[bin_a.clone(), missing, bin_b.clone()]
            ),
            format!(
                "{}{sep}{}:/usr/bin:/bin:/usr/sbin:/sbin",
                bin_a.display(),
                bin_b.display()
            )
        );
    }
}

#[test]
fn needs_configure_detects_incomplete_build_and_cleans_stale_cache() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let src = dir.join("src");
    let build = dir.join("build");
    fs::create_dir_all(&src).unwrap();
    fs::create_dir_all(build.join("CMakeFiles")).unwrap();
    fs::write(src.join("CMakeLists.txt"), "cmake_minimum_required(VERSION 3.20)\n").unwrap();
    fs::write(build.join("CMakeCache.txt"), "# partial\n").unwrap();
    fs::write(build.join("CMakeFiles/stale.txt"), "x").unwrap();

    assert!(needs_configure(&src, &build, None));
    clean_incomplete_configure(&build);
    assert!(!build.join("CMakeCache.txt").exists());
    assert!(!build.join("CMakeFiles").exists());

    fs::create_dir_all(build.join("CMakeFiles")).unwrap();
    fs::write(build.join("CMakeCache.txt"), "# complete\n").unwrap();
    fs::write(build.join("build.ninja"), "# ninja\n").unwrap();
    let src_time = fs::metadata(src.join("CMakeLists.txt")).unwrap().modified().unwrap();
    set_mtime(&build.join("CMakeCache.txt"), src_time + Duration::from_secs(5));
    set_mtime(&build.join("build.ninja"), src_time + Duration::from_secs(5));

    assert!(!needs_configure(&src, &build, None));
    clean_incomplete_configure(&build);
    assert!(build.join("CMakeCache.txt").exists());
    assert!(build.join("CMakeFiles").exists());

    set_mtime(&src.join("CMakeLists.txt"), src_time + Duration::from_secs(10));
    assert!(needs_configure(&src, &build, None));
    clean_incomplete_configure(&build);
    assert!(build.join("CMakeCache.txt").exists());

    set_mtime(&build.join("build.ninja"), src_time + Duration::from_secs(15));
    assert!(!needs_configure(&src, &build, None));
}

#[test]
fn needs_configure_detects_sdk_upgrade_source_move_and_sdk_file_updates() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let legacy_src = dir.join("project");
    let managed_src = legacy_src.join(".mercury/cmake");
    let build = legacy_src.join(".mercury/build/debug");
    let sdk_v1 = dir.join("sdk_v1/cmake");
    let sdk_v2 = dir.join("sdk_v2/cmake");
    fs::create_dir_all(&managed_src).unwrap();
    fs::create_dir_all(build.join("CMakeFiles")).unwrap();
    fs::create_dir_all(&sdk_v1).unwrap();
    fs::create_dir_all(&sdk_v2).unwrap();

    fs::write(managed_src.join("CMakeLists.txt"), "cmake_minimum_required(VERSION 3.25)\n").unwrap();
    fs::write(sdk_v1.join("MercuryConfig.cmake"), "# v1\n").unwrap();
    fs::write(sdk_v1.join("MercuryGame.cmake"), "# v1\n").unwrap();
    fs::write(sdk_v2.join("MercuryConfig.cmake"), "# v2\n").unwrap();
    fs::write(sdk_v2.join("MercuryGame.cmake"), "# v2\n").unwrap();

    fs::write(
        build.join("CMakeCache.txt"),
        format!(
            "CMAKE_HOME_DIRECTORY:INTERNAL={}\nMercury_DIR:PATH={}\n",
            to_generic_string(&managed_src),
            to_generic_string(&sdk_v1)
        ),
    )
    .unwrap();
    fs::write(build.join("build.ninja"), "# ninja\n").unwrap();

    let base_time = fs::metadata(managed_src.join("CMakeLists.txt")).unwrap().modified().unwrap();
    set_mtime(&sdk_v1.join("MercuryConfig.cmake"), base_time);
    set_mtime(&sdk_v1.join("MercuryGame.cmake"), base_time);
    set_mtime(&build.join("CMakeCache.txt"), base_time + Duration::from_secs(5));
    set_mtime(&build.join("build.ninja"), base_time + Duration::from_secs(5));
    assert!(!needs_configure(&managed_src, &build, Some(&sdk_v1)));

    // Updating MercuryGame.cmake triggers reconfigure.
    set_mtime(&sdk_v1.join("MercuryGame.cmake"), base_time + Duration::from_secs(10));
    assert!(needs_configure(&managed_src, &build, Some(&sdk_v1)));
    clean_stale_configure(&managed_src, &build, Some(&sdk_v1));
    assert!(build.join("CMakeCache.txt").exists());

    set_mtime(&build.join("build.ninja"), base_time + Duration::from_secs(15));
    assert!(!needs_configure(&managed_src, &build, Some(&sdk_v1)));

    set_mtime(&sdk_v1.join("MercuryGame.cmake"), base_time);
    assert!(!needs_configure(&managed_src, &build, Some(&sdk_v1)));

    // Switching to sdk_v2 triggers reconfigure and cleans cache.
    assert!(needs_configure(&managed_src, &build, Some(&sdk_v2)));
    clean_stale_configure(&managed_src, &build, Some(&sdk_v2));
    assert!(!build.join("CMakeCache.txt").exists());
    assert!(!build.join("build.ninja").exists());
    assert!(!build.join("CMakeFiles").exists());

    // Legacy cache pointing at project root triggers reconfigure and is wiped.
    fs::create_dir_all(build.join("CMakeFiles")).unwrap();
    fs::write(
        build.join("CMakeCache.txt"),
        format!(
            "CMAKE_HOME_DIRECTORY:INTERNAL={}\nMercury_DIR:PATH={}\n",
            to_generic_string(&legacy_src),
            to_generic_string(&sdk_v1)
        ),
    )
    .unwrap();
    fs::write(build.join("build.ninja"), "# ninja\n").unwrap();
    set_mtime(&build.join("CMakeCache.txt"), base_time + Duration::from_secs(20));
    assert!(needs_configure(&managed_src, &build, Some(&sdk_v1)));
    clean_stale_configure(&managed_src, &build, Some(&sdk_v1));
    assert!(!build.join("CMakeCache.txt").exists());
    assert!(!build.join("CMakeFiles").exists());
}

#[test]
fn packaged_bundle_sdk_paths_include_glfw_and_reject_dev_checkout() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let app = dir.join("Mercury.app");
    let exe = app.join("Contents/MacOS");
    let resources = app.join("Contents/Resources");
    let sdk = resources.join("sdk");
    let sdk_web = resources.join("sdk-web");
    fs::create_dir_all(&exe).unwrap();
    fs::create_dir_all(sdk.join("include/mercury")).unwrap();
    fs::create_dir_all(sdk.join("include/editor")).unwrap();
    fs::create_dir_all(sdk.join("include-glfw/GLFW")).unwrap();
    fs::create_dir_all(sdk.join("cmake")).unwrap();
    fs::create_dir_all(sdk.join("lib")).unwrap();
    fs::create_dir_all(sdk_web.join("cmake")).unwrap();
    fs::create_dir_all(sdk_web.join("lib")).unwrap();
    fs::write(sdk.join("cmake/MercuryConfig.cmake"), "# native sdk\n").unwrap();
    fs::write(sdk_web.join("cmake/MercuryConfig.cmake"), "# web sdk\n").unwrap();

    let paths = make_engine_sdk_paths(&exe, &resources, Path::new(""), Path::new(""));
    assert!(!paths.development);
    assert!(paths.build_dir.as_os_str().is_empty());
    assert_eq!(paths.root, sdk);
    assert_eq!(paths.cmake_dir, sdk.join("cmake"));
    assert!(paths.include_dirs.contains(&sdk.join("include")));
    assert!(paths.include_dirs.contains(&sdk.join("include/mercury")));
    assert!(paths.include_dirs.contains(&sdk.join("include/editor")));
    assert!(paths.include_dirs.contains(&sdk.join("include-glfw")));
}

#[test]
fn should_build_before_packing_honors_native_inside_bundle() {
    assert!(should_build_before_packing(true, true, false));
    assert!(!should_build_before_packing(false, true, false));
    assert!(!should_build_before_packing(false, true, true));

    assert!(should_build_before_packing(true, false, true));
    assert!(should_build_before_packing(false, false, true));

    assert!(should_build_before_packing(true, false, false));
    assert!(!should_build_before_packing(false, false, false));
}

#[test]
fn collect_referenced_project_files_walks_asset_graph_and_skips_unused() {
    let tmp = TempDir::new().unwrap();
    let root = tmp.path().join("project");
    let write = |p: PathBuf, content: &str| {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, content).unwrap();
    };

    let mproj = root.join("game.mproj");
    write(
        mproj.clone(),
        "[project]\nformat = 2\n[project.props]\nmain_map = \"res://maps/main.mmap\"\nname = \"Deps\"\n",
    );
    write(
        root.join("maps/main.mmap"),
        "[mmap]\nformat = 2\n\
         [[ext_resource]]\nid = \"1\"\n[ext_resource.props]\npath = \"res://ui/hud.uxml\"\n\
         [[node]]\nname = \"E\"\n[node.props]\ninstance = \"res://prefabs/enemy.mprefab\"\n\
         missing = { res = \"res://assets/missing_ref.masset\" }\n",
    );
    write(
        root.join("prefabs/enemy.mprefab"),
        "[mprefab]\nformat = 2\n[[ext_resource]]\nid = \"1\"\n[ext_resource.props]\npath = \"res://assets/mat.masset\"\n",
    );
    write(
        root.join("assets/mat.masset"),
        "[masset]\nformat = 2\n[[asset]]\ntype = \"Mesh\"\n[asset.props]\n\
         model = { res = \"res://assets/models/house.obj\" }\n\
         crate = { res = \"res://assets/models/crate.gltf\" }\n",
    );

    write(
        root.join("ui/hud.uxml"),
        "<ui:UXML xmlns:ui=\"Mercury.UI\">\n\
           <Style src=\"base.uss\" />\n\
           <ui:VisualElement style=\"background-image: url('../assets/ui/inline.png');\" />\n\
         </ui:UXML>\n",
    );
    write(
        root.join("ui/base.uss"),
        "@import url(\"cycle.uss\");\n\
         .btn { background-image: url(\"res://assets/ui/bg.png\"); }\n",
    );
    write(root.join("ui/cycle.uss"), "@import url(\"base.uss\");\n");
    write(root.join("assets/ui/inline.png"), "png");
    write(root.join("assets/ui/bg.png"), "png");

    write(root.join("assets/models/house.obj"), "mtllib house.mtl\nv 0 0 0\n");
    write(
        root.join("assets/models/house.obj.mimport"),
        "[mimport]\nformat = 2\n[mimport.props]\nscale = 0.01\nuse_file_scale = false\n",
    );
    write(
        root.join("assets/models/house.mtl"),
        "newmtl wall\nmap_Bump -bm 1.0 textures\\brick.png\n",
    );
    write(root.join("assets/models/Textures/Brick.PNG"), "png");

    write(
        root.join("assets/models/crate.gltf"),
        r#"{"buffers":[{"uri":"crate.bin"}],"images":[{"uri":"crate%20albedo.png"}]}"#,
    );
    write(root.join("assets/models/crate.bin"), "bin");
    write(root.join("assets/models/crate albedo.png"), "png");

    write(
        root.join("src/menu.cc"),
        "const char* next = \"res://maps/level2.mmap\";\n",
    );
    write(root.join("maps/level2.mmap"), "[mmap]\nformat = 2\n");

    // Unreferenced files that must NOT be packed.
    write(root.join("private_dir/San_Miguel.zip"), "bigzip");
    write(root.join("assets/unused.png"), "unused");
    write(root.join("assets/unused.obj"), "v 0 0 0\n");
    write(
        root.join("assets/unused.obj.mimport"),
        "[mimport]\nformat = 2\n[mimport.props]\nscale = 0.01\n",
    );
    write(root.join("maps/unused.mmap"), "[mmap]\nformat = 2\n");

    let deps = collect_referenced_project_files(&root, &mproj, None, None);
    assert!(!deps.cancelled);
    assert!(!deps.warnings.is_empty());
    assert!(deps.warnings[0].contains("missing_ref.masset"));

    let collected: Vec<String> = deps.files.iter().map(|p| to_generic_string(p)).collect();
    for expected in [
        "game.mproj",
        "maps/main.mmap",
        "maps/level2.mmap",
        "prefabs/enemy.mprefab",
        "assets/mat.masset",
        "ui/hud.uxml",
        "ui/base.uss",
        "ui/cycle.uss",
        "assets/ui/inline.png",
        "assets/ui/bg.png",
        "assets/models/house.obj",
        "assets/models/house.obj.mimport",
        "assets/models/house.mtl",
        "assets/models/Textures/Brick.PNG",
        "assets/models/crate.gltf",
        "assets/models/crate.bin",
        "assets/models/crate albedo.png",
    ] {
        assert!(
            collected.iter().any(|p| p == expected),
            "missing reachable file: {expected}\nactual: {collected:?}"
        );
    }
    for unexpected in [
        "private_dir/San_Miguel.zip",
        "assets/unused.png",
        "assets/unused.obj",
        "assets/unused.obj.mimport",
        "maps/unused.mmap",
        "src/menu.cc",
    ] {
        assert!(
            !collected.iter().any(|p| p == unexpected),
            "unexpected file: {unexpected}"
        );
    }
}

#[test]
fn start_rejects_web_export_when_pipeline_is_deferred() {
    let tmp = TempDir::new().unwrap();
    let dir = tmp.path();
    let mut project = ProjectFile::create(dir.join("test.mproj"), "DeferredWebBlock", 2);
    project.set_render_pipeline("deferred");
    assert!(!project.is_web_export_supported());

    let trust = ProjectTrust::with_config_dir(dir.join("cfg"));
    let mut release = ReleaseBuild::new();
    let opts = ReleaseBuildOptions {
        target: ReleaseTarget::Web,
        ..Default::default()
    };
    release.start(&project, &dir.join("out_web"), opts, &trust);
    assert!(release.wait_until_idle(Duration::from_secs(10)));
    assert!(!release.is_busy());
    assert!(!release.last_build_succeeded());
    assert!(release.last_error().contains("Deferred"));
}

#[test]
fn pack_cooked_game_and_engine_with_strip_paths_and_encryption() {
    let tmp = TempDir::new().unwrap();
    let mproj = create_project(tmp.path(), "CookedPack", false).unwrap();
    let root = mproj.parent().unwrap();

    // Fake engine materials and UI resources.
    let materials = tmp.path().join("sdk_materials");
    let ui = tmp.path().join("sdk_ui");
    fs::create_dir_all(&materials).unwrap();
    fs::create_dir_all(ui.join("themes")).unwrap();
    fs::write(materials.join("pbr.shbin"), b"SHBIN_DATA").unwrap();
    fs::write(ui.join("themes/default.uss"), b".root { color: white; }").unwrap();

    let key = [0x42_u8; 32];
    let opts = ReleaseBuildOptions {
        cook_assets: true,
        strip_paths: true,
        encrypt_key: Some(key),
        ..Default::default()
    };

    let out_dir = root.join("Builds/out");
    let res = pack_game_and_engine(root, &mproj, &materials, &ui, &out_dir, &opts, None);
    assert!(res.ok, "pack failed: {}", res.error);
    assert!(res.game_entry_count > 0);
    assert!(res.engine_entry_count >= 2);
    assert!(out_dir.join("game.mpk").is_file());
    assert!(out_dir.join("game.mindex").is_file());
    assert!(out_dir.join("engine.mpk").is_file());
    assert!(out_dir.join("engine.mindex").is_file());

    // Encrypted pack rejects opening without key and succeeds with the right key.
    assert!(PackReader::open(&out_dir.join("game.mpk")).is_err());
    let game_reader = PackReader::open_with_key(&out_dir.join("game.mpk"), Some(key)).unwrap();
    assert!(game_reader.is_encrypted());
    assert!(game_reader.is_paths_stripped());
    assert!(!game_reader.contains("manifest.json"));

    let engine_reader = PackReader::open_with_key(&out_dir.join("engine.mpk"), Some(key)).unwrap();
    assert!(engine_reader.contains("materials/pbr.shbin"));
    assert!(engine_reader.contains("ui/themes/default.uss"));
    assert_eq!(
        engine_reader.read_by_path("materials/pbr.shbin").unwrap(),
        b"SHBIN_DATA"
    );
}
