// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! End-to-end tests of `RpcToolRouter` over live loopback `tonic` gRPC against
//! real temporary Mercury projects: core tools, guides, resources, API/example
//! search, asset listing, `mercury-schema` validation, `mercury-mtext` map &
//! settings management, `mercury-scene` InputActions & Animator tools,
//! `mercury-vcs` Git checkpoints, and trait-backed `BuildPlayHost` /
//! `SceneRuntimeHost` / `LegacyToolFallback` dispatch.

use std::fs;
use std::path::Path;
use std::process::Command;
use std::sync::Arc;

use mercury_rpc::proto::editor_service_client::EditorServiceClient;
use mercury_rpc::proto::{
    InvokeToolRequest, ListResourcesRequest, PingRequest, ReadResourceRequest,
};
use mercury_rpc::{
    BuildPlayHost, ConsoleLevel, ConsoleSource, DefaultCoreUiHost, RpcServer, RpcToolRouter,
    SceneRuntimeHost, ServerConfig, ToolFuture, ToolOutput, legacy_json_fallback,
};
use mercury_schema::{ComponentSchema, FieldSchema, FieldType};
use serde_json::{Value as JsonValue, json};
use tempfile::TempDir;
use tonic::Request;
use tonic::metadata::MetadataValue;
use tonic::transport::Channel;

fn write_test_project(root: &Path) {
    let mproj = r#"[project]
format = 2
editor_version = "1.0.0"
[project.props]
layout_version = 2
engine_version = "dev"
main_map = "res://Content/Maps/main.mmap"
name = "TestGame"

[[build]]
[build.props]
target = "test_game"

[[physics]]
[physics.props]
gravity = { vec3 = [0.0, -9.81, 0.0] }
tick_rate = 60

[[window]]
[window.props]
width = 1280
height = 720

[[render]]
[render.props]
renderer = "forward_plus"
"#;
    fs::write(root.join("test_game.mproj"), mproj).unwrap();

    fs::create_dir_all(root.join("Content/Maps")).unwrap();
    fs::write(
        root.join("Content/Maps/main.mmap"),
        r#"[map]
format = 2
editor_version = "1.0.0"

[[node]]
name = "Root"
"#,
    )
    .unwrap();

    fs::create_dir_all(root.join("Content/Materials")).unwrap();
    fs::write(
        root.join("Content/Materials/red.masset"),
        r#"[asset]
format = 2
editor_version = "1.0.0"
type = "Material"
[asset.props]
roughness = 0.5
"#,
    )
    .unwrap();

    fs::create_dir_all(root.join("Content/Textures")).unwrap();
    fs::write(root.join("Content/Textures/brick.png"), b"\x89PNG\r\n\x1a\n").unwrap();

    fs::create_dir_all(root.join("Source")).unwrap();
    fs::write(root.join("Source/player.cc"), "// player script\n").unwrap();
}

async fn dial(endpoint: &str) -> EditorServiceClient<Channel> {
    EditorServiceClient::connect(endpoint.to_owned())
        .await
        .expect("connect")
}

fn authed<T>(token: &str, msg: T) -> Request<T> {
    let mut req = Request::new(msg);
    req.metadata_mut().insert(
        "authorization",
        MetadataValue::try_from(format!("Bearer {token}")).unwrap(),
    );
    req
}

async fn invoke_json(
    client: &mut EditorServiceClient<Channel>,
    token: &str,
    tool: &str,
    args: JsonValue,
) -> (bool, JsonValue) {
    let resp = client
        .invoke_tool(authed(
            token,
            InvokeToolRequest {
                tool: tool.to_owned(),
                args_json: args.to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    let val = serde_json::from_str(&resp.result_json).unwrap_or(json!({"raw": resp.result_json}));
    (resp.ok, val)
}

#[tokio::test]
async fn core_guides_resources_search_and_diagnostics() {
    let proj_dir = TempDir::new().unwrap();
    write_test_project(proj_dir.path());

    // Prepare fake SDK headers, examples-index.json, and crash reports dir.
    let sdk_dir = TempDir::new().unwrap();
    fs::create_dir_all(sdk_dir.path().join("physics")).unwrap();
    fs::write(
        sdk_dir.path().join("physics/character_controller.h"),
        "// Controls kinematic player movement.\nclass CharacterController {\n  void Move(float dt);\n};\n",
    )
    .unwrap();

    let examples_dir = TempDir::new().unwrap();
    let examples_file = examples_dir.path().join("examples-index.json");
    fs::write(
        &examples_file,
        json!({
            "snippets": [{
                "id": "roll_a_ball/player_move",
                "example": "roll_a_ball",
                "file": "Source/player.cc",
                "kind": "cpp_behaviour",
                "title": "CharacterController jump and move",
                "tags": ["physics", "jump"],
                "start_line": 1,
                "end_line": 12,
                "content": "void Player::OnTick(float dt) { controller->Jump(); }"
            }]
        })
        .to_string(),
    )
    .unwrap();

    let crash_dir = TempDir::new().unwrap();
    fs::write(
        crash_dir.path().join("2026-12-19_crash.txt"),
        "Timestamp: 2026-12-19T12:00:00Z\nReason: SIGSEGV in test\nStack:\n  #0 main\n",
    )
    .unwrap();
    fs::write(crash_dir.path().join("2026-12-19_crash.unread"), "").unwrap();

    let core = Arc::new(DefaultCoreUiHost::with_project_dir(proj_dir.path()));
    core.console
        .push(ConsoleLevel::Info, ConsoleSource::Editor, "editor boot");
    core.console
        .push(ConsoleLevel::Warning, ConsoleSource::Build, "unused var");
    core.console
        .push(ConsoleLevel::Error, ConsoleSource::Game, "null deref");
    core.sdk_dirs
        .lock()
        .unwrap()
        .push(sdk_dir.path().to_path_buf());
    *core.examples_index.lock().unwrap() = Some(examples_file);
    *core.crash_dir.lock().unwrap() = Some(crash_dir.path().to_path_buf());
    core.schema.lock().unwrap().register_component(ComponentSchema {
        name: "Transform".to_owned(),
        category: "Core".to_owned(),
        description: "Node transform".to_owned(),
        is_script: false,
        removable: false,
        fields: vec![FieldSchema {
            name: "position".to_owned(),
            field_type: FieldType::Vector3,
            default: json!([0.0, 0.0, 0.0]),
            enum_values: Vec::new(),
            asset_type: String::new(),
            tooltip: String::new(),
            element: String::new(),
            runtime_writable: true,
            script_field_writable: true,
        }],
        methods: Vec::new(),
        from_schema: false,
    });

    let router = Arc::new(RpcToolRouter::new(core));
    let srv = RpcServer::start(ServerConfig::new("tok"), router)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    // 1. Ping
    let pong = client
        .ping(authed("tok", PingRequest {}))
        .await
        .unwrap()
        .into_inner();
    assert!(pong.pong);

    // 2. read_console & play_logs
    let (ok, val) = invoke_json(&mut client, "tok", "read_console", json!({"min_level": "warning"})).await;
    assert!(ok);
    assert_eq!(val["entries"].as_array().unwrap().len(), 2);

    let (ok, val) = invoke_json(&mut client, "tok", "play_logs", json!({"levels": ["error"]})).await;
    assert!(ok);
    assert_eq!(val["entries"].as_array().unwrap().len(), 1);
    assert_eq!(val["entries"][0]["source"], "game");

    // 3. get_agent_guides
    let (ok, val) = invoke_json(&mut client, "tok", "get_agent_guides", json!({"files": ["AGENTS.md", "cpp"]})).await;
    assert!(ok);
    let files = val["files"].as_array().unwrap();
    assert_eq!(files.len(), 2);
    assert!(files[0]["content"].as_str().unwrap().contains("TestGame"));
    assert!(files[0]["content"].as_str().unwrap().contains("61 tools"));

    // Unknown guide returns suggestion.
    let (ok, val) = invoke_json(&mut client, "tok", "get_agent_guides", json!({"files": ["AGENT.md"]})).await;
    assert!(!ok);
    assert_eq!(val["suggestion"], "AGENTS.md");

    // 4. ListResources & ReadResource
    let res_list = client
        .list_resources(authed("tok", ListResourcesRequest {}))
        .await
        .unwrap()
        .into_inner();
    assert_eq!(res_list.resources.len(), 6);
    assert_eq!(res_list.templates.len(), 3);

    let structure = client
        .read_resource(authed(
            "tok",
            ReadResourceRequest {
                uri: "mercury://project/structure".to_owned(),
            },
        ))
        .await
        .unwrap()
        .into_inner();
    let st_val: JsonValue = serde_json::from_str(&structure.contents[0].text).unwrap();
    assert_eq!(st_val["name"], "TestGame");
    assert_eq!(st_val["counts"]["maps"], 1);
    assert_eq!(st_val["counts"]["textures"], 1);
    assert_eq!(st_val["counts"]["scripts"], 1);

    let asset_res = client
        .read_resource(authed(
            "tok",
            ReadResourceRequest {
                uri: "mercury://asset/Content/Materials/red.masset".to_owned(),
            },
        ))
        .await
        .unwrap()
        .into_inner();
    let asset_val: JsonValue = serde_json::from_str(&asset_res.contents[0].text).unwrap();
    assert_eq!(asset_val["type"], "Material");

    // 5. search_api & mercury://api/<symbol>
    let (ok, val) = invoke_json(&mut client, "tok", "search_api", json!({"query": "CharacterController"})).await;
    assert!(ok);
    assert_eq!(val["results"][0]["name"], "CharacterController");
    assert!(
        val["results"][0]["doc"]
            .as_str()
            .unwrap()
            .contains("kinematic")
    );

    let api_res = client
        .read_resource(authed(
            "tok",
            ReadResourceRequest {
                uri: "mercury://api/CharacterController".to_owned(),
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(api_res.contents[0].text.contains("CharacterController"));

    // 6. search_examples & mercury://examples/<id>
    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "search_examples",
        json!({"query": "CharacterController jump", "include_content": true}),
    )
    .await;
    assert!(ok);
    assert_eq!(val["results"][0]["id"], "roll_a_ball/player_move");
    assert!(val["results"][0]["content"].as_str().unwrap().contains("Jump"));

    let ex_res = client
        .read_resource(authed(
            "tok",
            ReadResourceRequest {
                uri: "mercury://examples/roll_a_ball/player_move".to_owned(),
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(ex_res.contents[0].text.contains("controller->Jump()"));

    // 7. get_crash_reports (list -> mark_read -> clear)
    let (ok, val) = invoke_json(&mut client, "tok", "get_crash_reports", json!({})).await;
    assert!(ok);
    assert_eq!(val["count"], 1);
    assert_eq!(val["has_unread"], true);
    assert_eq!(val["reports"][0]["reason"], "SIGSEGV in test");

    let (ok, _) = invoke_json(&mut client, "tok", "get_crash_reports", json!({"action": "mark_read"})).await;
    assert!(ok);
    let (ok, val) = invoke_json(&mut client, "tok", "get_crash_reports", json!({})).await;
    assert!(ok);
    assert_eq!(val["has_unread"], false);

    let (ok, _) = invoke_json(&mut client, "tok", "get_crash_reports", json!({"action": "clear"})).await;
    assert!(ok);
    let (ok, val) = invoke_json(&mut client, "tok", "get_crash_reports", json!({})).await;
    assert!(ok);
    assert_eq!(val["count"], 0);

    // 8. get_editor_flamegraph & capture_editor_panel
    let (ok, val) = invoke_json(&mut client, "tok", "get_editor_flamegraph", json!({})).await;
    assert!(ok);
    assert_eq!(val["frame_count"], 0);

    let (ok, val) = invoke_json(&mut client, "tok", "capture_editor_panel", json!({"panel": "list"})).await;
    assert!(ok);
    assert!(val["panels"].as_array().unwrap().len() >= 10);

    // 9. get_component_schema (pure-Rust fallback via CoreUiHost::schema_registry)
    let (ok, val) = invoke_json(&mut client, "tok", "get_component_schema", json!({"type": "Transform"})).await;
    assert!(ok);
    assert_eq!(val["name"], "Transform");

    srv.stop().await;
}

#[tokio::test]
async fn assets_validate_maps_settings_input_actions_animator_and_checkpoints() {
    let proj_dir = TempDir::new().unwrap();
    write_test_project(proj_dir.path());

    // Initialize a real Git repo in proj_dir for manage_checkpoints.
    let git_ok = Command::new("git")
        .args(["init", "-q"])
        .current_dir(proj_dir.path())
        .status()
        .map(|s| s.success())
        .unwrap_or(false);
    if git_ok {
        let _ = Command::new("git")
            .args(["config", "user.email", "test@mercury.local"])
            .current_dir(proj_dir.path())
            .status();
        let _ = Command::new("git")
            .args(["config", "user.name", "Mercury Test"])
            .current_dir(proj_dir.path())
            .status();
        let _ = Command::new("git")
            .args(["add", "."])
            .current_dir(proj_dir.path())
            .status();
        let _ = Command::new("git")
            .args(["commit", "-q", "-m", "initial"])
            .current_dir(proj_dir.path())
            .status();
    }

    let core = Arc::new(DefaultCoreUiHost::with_project_dir(proj_dir.path()));
    let router = Arc::new(RpcToolRouter::new(core));
    let srv = RpcServer::start(ServerConfig::new("tok"), router)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    // 1. list_project_assets with glob & type filter
    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "list_project_assets",
        json!({"path_glob": "Content/**/*.png", "type": "Texture"}),
    )
    .await;
    assert!(ok, "list_project_assets failed: {val}");
    let assets = val["assets"].as_array().unwrap();
    assert_eq!(assets.len(), 1);
    assert_eq!(assets[0]["res_path"], "res://Content/Textures/brick.png");

    // 2. validate_project (via mercury-schema)
    let (ok, val) = invoke_json(&mut client, "tok", "validate_project", json!({})).await;
    assert!(ok, "validate_project failed: {val}");
    assert!(val.get("diagnostics").is_some());

    // 3. manage_maps_and_settings: create_map + set_main_map + update_settings
    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "manage_maps_and_settings",
        json!({
            "action": "create_map",
            "path": "res://Content/Maps/level2.mmap",
            "template": "3d",
            "open": true
        }),
    )
    .await;
    assert!(ok, "create_map failed: {val}");
    assert_eq!(val["opened"], true);
    assert!(proj_dir.path().join("Content/Maps/level2.mmap").is_file());

    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "manage_maps_and_settings",
        json!({
            "action": "set_main_map",
            "path": "res://Content/Maps/level2.mmap"
        }),
    )
    .await;
    assert!(ok, "set_main_map failed: {val}");
    assert_eq!(val["previous"], "res://Content/Maps/main.mmap");

    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "manage_maps_and_settings",
        json!({
            "action": "update_settings",
            "settings": {
                "name": "RenamedGame",
                "physics": {"tick_rate": 120, "gravity": [0.0, -20.0, 0.0]},
                "render.anti_aliasing": "taa"
            }
        }),
    )
    .await;
    assert!(ok, "update_settings failed: {val}");
    assert_eq!(val["stored"]["name"], "RenamedGame");
    assert_eq!(val["stored"]["physics.tick_rate"], 120);
    assert_eq!(val["stored"]["render.anti_aliasing"], "taa");

    // 4. manage_input_actions (via mercury-scene)
    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "manage_input_actions",
        json!({
            "ops": [
                {"op": "create_file"},
                {"op": "add_map", "map": "Combat"},
                {"op": "add_action", "map": "Combat", "name": "Fire", "type": "button"},
                {"op": "add_binding", "map": "Combat", "name": "Fire", "path": "<Keyboard>/space"}
            ]
        }),
    )
    .await;
    assert!(ok, "manage_input_actions failed: {val}");
    assert!(val["maps"].as_array().unwrap().iter().any(|m| m == "Combat"));
    assert!(proj_dir.path().join("Content/Input/actions.minput").is_file());

    // 5. inspect_or_edit_animator (via mercury-scene)
    let (ok, val) = invoke_json(
        &mut client,
        "tok",
        "inspect_or_edit_animator",
        json!({
            "path": "res://Content/Anim/hero.manim",
            "create": true,
            "ops": [
                {"op": "set_parameter", "name": "speed", "type": "float", "default": 0.0},
                {"op": "set_state", "name": "Idle", "clip": "idle", "default": true},
                {"op": "set_state", "name": "Run", "clip": "run"},
                {"op": "add_transition", "from": "Idle", "to": "Run", "duration": 0.2}
            ]
        }),
    )
    .await;
    assert!(ok, "inspect_or_edit_animator edit failed: {val}");
    assert_eq!(val["parameters"].as_array().unwrap().len(), 1);
    assert_eq!(val["layers"][0]["states"].as_array().unwrap().len(), 2);

    // Read-only inspect round-trip.
    let (ok, val2) = invoke_json(
        &mut client,
        "tok",
        "inspect_or_edit_animator",
        json!({"path": "res://Content/Anim/hero.manim"}),
    )
    .await;
    assert!(ok, "inspect_or_edit_animator read failed: {val2}");
    assert_eq!(val2["layers"][0]["transitions"].as_array().unwrap().len(), 1);

    // 6. manage_checkpoints (via mercury-vcs GitVcs)
    if git_ok {
        let (ok, created) = invoke_json(
            &mut client,
            "tok",
            "manage_checkpoints",
            json!({"action": "create", "label": "before-edit"}),
        )
        .await;
        assert!(ok, "checkpoint create failed: {created}");
        let cp_ref = created["checkpoint"]["ref"].as_str().unwrap().to_owned();
        assert!(cp_ref.starts_with("refs/mercury/checkpoints/"));

        let (ok, listed) = invoke_json(
            &mut client,
            "tok",
            "manage_checkpoints",
            json!({"action": "list"}),
        )
        .await;
        assert!(ok, "checkpoint list failed: {listed}");
        assert_eq!(listed["checkpoints"].as_array().unwrap().len(), 1);

        // Mutate a file, then verify restore requires confirm: true.
        fs::write(proj_dir.path().join("Source/player.cc"), "// broken\n").unwrap();
        let (ok, no_confirm) = invoke_json(
            &mut client,
            "tok",
            "manage_checkpoints",
            json!({"action": "restore", "ref": cp_ref}),
        )
        .await;
        assert!(!ok);
        assert!(no_confirm["error"].as_str().unwrap().contains("confirm: true"));

        let (ok, restored) = invoke_json(
            &mut client,
            "tok",
            "manage_checkpoints",
            json!({"action": "restore", "ref": cp_ref, "confirm": true}),
        )
        .await;
        assert!(ok, "checkpoint restore failed: {restored}");
        assert_eq!(restored["restored"], true);
        let content = fs::read_to_string(proj_dir.path().join("Source/player.cc")).unwrap();
        assert_eq!(content, "// player script\n");
    }

    srv.stop().await;
}

struct MockBuildPlay;
impl BuildPlayHost for MockBuildPlay {
    fn invoke_build_play<'a>(&'a self, tool: &'a str, args: &'a JsonValue) -> ToolFuture<'a> {
        let tool = tool.to_owned();
        let args = args.clone();
        Box::pin(async move { ToolOutput::ok(json!({"backend": "build_play", "tool": tool, "args": args})) })
    }
}

struct MockSceneHost;
impl SceneRuntimeHost for MockSceneHost {
    fn invoke_scene<'a>(&'a self, tool: &'a str, args: &'a JsonValue) -> ToolFuture<'a> {
        let tool = tool.to_owned();
        let args = args.clone();
        Box::pin(async move { ToolOutput::ok(json!({"backend": "scene", "tool": tool, "args": args})) })
    }
}

#[tokio::test]
async fn trait_backed_build_play_scene_and_legacy_fallback_routing() {
    let core = Arc::new(DefaultCoreUiHost::new());
    let router = Arc::new(
        RpcToolRouter::new(core.clone())
            .with_build_play(Arc::new(MockBuildPlay))
            .with_scene(Arc::new(MockSceneHost)),
    );

    let srv = RpcServer::start(ServerConfig::new("tok"), router)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    // BuildPlayHost receives validated scaffold_script.
    let (ok, bad) = invoke_json(
        &mut client,
        "tok",
        "scaffold_script",
        json!({"name": "Hero", "kind": "invalid_kind"}),
    )
    .await;
    assert!(!ok);
    assert!(bad["error"].as_str().unwrap().contains("cpp_behaviour"));

    let (ok, good) = invoke_json(
        &mut client,
        "tok",
        "scaffold_script",
        json!({"name": "Hero", "kind": "cpp_behaviour"}),
    )
    .await;
    assert!(ok);
    assert_eq!(good["backend"], "build_play");
    assert_eq!(good["tool"], "scaffold_script");

    // SceneRuntimeHost receives find_nodes.
    let (ok, sc) = invoke_json(&mut client, "tok", "find_nodes", json!({"tag": "Enemy"})).await;
    assert!(ok);
    assert_eq!(sc["backend"], "scene");
    assert_eq!(sc["tool"], "find_nodes");

    srv.stop().await;

    // LegacyToolFallback handles scene tools when no SceneRuntimeHost is attached.
    let fallback_router = Arc::new(RpcToolRouter::new(core).with_fallback(legacy_json_fallback(
        |tool, args| Ok(json!({"legacy": true, "tool": tool, "args": args}).to_string()),
    )));
    let srv2 = RpcServer::start(ServerConfig::new("tok"), fallback_router)
        .await
        .unwrap();
    let mut client2 = dial(srv2.endpoint()).await;

    let (ok, fb) = invoke_json(&mut client2, "tok", "save_map", json!({})).await;
    assert!(ok);
    assert_eq!(fb["legacy"], true);
    assert_eq!(fb["tool"], "save_map");

    srv2.stop().await;
}

#[tokio::test]
async fn play_start_and_build_scripts_schema_and_validation() {
    let play_spec = mercury_rpc::find_tool("play_start").expect("play_start in catalogue");
    let play_schema: JsonValue =
        serde_json::from_str(&play_spec.input_schema_json).expect("valid schema");
    assert!(play_schema["properties"].get("wait").is_some());
    assert!(play_schema["properties"].get("timeout_s").is_some());
    assert!(play_schema["properties"].get("skip_pre_build").is_some());
    assert_eq!(play_schema["properties"]["timeout_s"]["default"], 120);
    assert!(!play_spec.long_running);

    let build_spec = mercury_rpc::find_tool("build_scripts").expect("build_scripts in catalogue");
    let build_schema: JsonValue =
        serde_json::from_str(&build_spec.input_schema_json).expect("valid schema");
    assert!(build_schema["properties"].get("skip_pre_build").is_some());

    let core = Arc::new(DefaultCoreUiHost::new());
    let router = Arc::new(
        RpcToolRouter::new(core).with_build_play(Arc::new(MockBuildPlay)),
    );
    let srv = RpcServer::start(ServerConfig::new("tok"), router)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    // Invalid wait type rejected before host runs.
    let (ok, err) = invoke_json(&mut client, "tok", "play_start", json!({"wait": "yes"})).await;
    assert!(!ok);
    assert!(err["error"].as_str().unwrap().contains("wait"));

    // Invalid timeout_s rejected.
    let (ok, err) = invoke_json(&mut client, "tok", "play_start", json!({"timeout_s": 0})).await;
    assert!(!ok);
    assert!(err["error"].as_str().unwrap().contains("timeout_s"));

    // Invalid skip_pre_build on build_scripts rejected.
    let (ok, err) = invoke_json(
        &mut client,
        "tok",
        "build_scripts",
        json!({"skip_pre_build": 1}),
    )
    .await;
    assert!(!ok);
    assert!(err["error"].as_str().unwrap().contains("skip_pre_build"));

    // Valid play_start and build_scripts arguments reach BuildPlayHost.
    let (ok, res) = invoke_json(
        &mut client,
        "tok",
        "play_start",
        json!({"paused": true, "wait": true, "timeout_s": 90, "skip_pre_build": true}),
    )
    .await;
    assert!(ok, "play_start failed: {res}");
    assert_eq!(res["args"]["wait"], true);
    assert_eq!(res["args"]["timeout_s"], 90);
    assert_eq!(res["args"]["skip_pre_build"], true);

    let (ok, res) = invoke_json(
        &mut client,
        "tok",
        "build_scripts",
        json!({"skip_pre_build": true}),
    )
    .await;
    assert!(ok, "build_scripts failed: {res}");
    assert_eq!(res["args"]["skip_pre_build"], true);

    srv.stop().await;
}
