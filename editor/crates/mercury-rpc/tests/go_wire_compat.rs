// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! End-to-end wire-compatibility verification: compiles and invokes the real Go
//! `mercury` CLI binary (`cli/cmd/mercury`) against a live pure-Rust `tonic`
//! `RpcServer`, discovered via `<XDG_CONFIG_HOME>/mercury/instances/<pid>.json`.

use std::path::PathBuf;
use std::process::Command;
use std::sync::Arc;

use mercury_rpc::{
    ConsoleLevel, ConsoleSource, DefaultCoreUiHost, RpcServer, RpcToolRouter, ServerConfig,
    all_tools, util::generate_bearer_token,
};
use serde_json::Value as JsonValue;
use tempfile::TempDir;

fn repo_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../../..")
        .canonicalize()
        .expect("repo root")
}

#[test]
fn rust_catalogue_matches_go_catalogue_names_100_percent() {
    let go_cat_path = repo_root().join("cli/internal/catalogue/catalogue.go");
    let src = std::fs::read_to_string(&go_cat_path).expect("read Go catalogue.go");

    // Extract every `spec(\n\t\t"tool_name",` entry in order.
    let mut go_names = Vec::new();
    let lines: Vec<&str> = src.lines().collect();
    for i in 0..lines.len().saturating_sub(1) {
        let cur = lines[i].trim();
        if cur.ends_with("spec(") {
            let next = lines[i + 1].trim();
            if let Some(rest) = next.strip_prefix('"')
                && let Some(end) = rest.find('"')
            {
                go_names.push(rest[..end].to_owned());
            }
        }
    }

    let rust_names: Vec<String> = all_tools().iter().map(|t| t.name.to_owned()).collect();
    assert_eq!(
        rust_names, go_names,
        "Rust catalogue tool names/order must match Go cli/internal/catalogue/catalogue.go 100%"
    );
    assert_eq!(rust_names.len(), 61);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn real_go_mercury_cli_talks_to_rust_tonic_server() {
    // Skip cleanly if `go` is unavailable on this machine.
    if Command::new("go")
        .arg("version")
        .output()
        .map(|o| !o.status.success())
        .unwrap_or(true)
    {
        eprintln!("skipping Go CLI wire-compat test: `go` not found");
        return;
    }

    let root = repo_root();
    let cli_dir = root.join("cli");
    if !cli_dir.join("go.mod").is_file() {
        return;
    }

    let bin_dir = TempDir::new().unwrap();
    let cli_bin = bin_dir.path().join("mercury");
    let build = Command::new("go")
        .args(["build", "-o", cli_bin.to_str().unwrap(), "./cmd/mercury"])
        .current_dir(&cli_dir)
        .output()
        .expect("run go build");
    assert!(
        build.status.success(),
        "go build ./cmd/mercury failed:\nstdout: {}\nstderr: {}",
        String::from_utf8_lossy(&build.stdout),
        String::from_utf8_lossy(&build.stderr)
    );

    // Start live Rust tonic server with instance descriptor in temp XDG_CONFIG_HOME.
    let xdg_dir = TempDir::new().unwrap();
    let instances_dir = xdg_dir.path().join("mercury").join("instances");
    let proj_dir = TempDir::new().unwrap();
    std::fs::write(
        proj_dir.path().join("wire_test.mproj"),
        "[project]\nformat = 2\neditor_version = \"1.0.0\"\n[project.props]\nname = \"WireCompat\"\nmain_map = \"res://Content/Maps/main.mmap\"\n",
    )
    .unwrap();

    let core = Arc::new(DefaultCoreUiHost::with_project_dir(proj_dir.path()));
    core.console
        .push(ConsoleLevel::Info, ConsoleSource::Editor, "rust tonic ready");
    let router = Arc::new(RpcToolRouter::new(core));

    let token = generate_bearer_token();
    let mut cfg = ServerConfig::new(&token);
    cfg.editor_version = "1.0.0-rust-tonic".to_owned();
    cfg.project_name = "WireCompat".to_owned();
    cfg.project_root = proj_dir.path().to_string_lossy().into_owned();
    cfg.instances_dir = Some(instances_dir);

    let srv = RpcServer::start(cfg, router).await.unwrap();

    let run_cli = |args: &[&str]| -> JsonValue {
        let out = Command::new(&cli_bin)
            .args(args)
            .env("XDG_CONFIG_HOME", xdg_dir.path())
            .env("MERCURY_DISABLE_SENTRY", "1")
            .output()
            .expect("exec mercury cli");
        assert!(
            out.status.success(),
            "mercury {:?} failed (code {:?}):\nstdout: {}\nstderr: {}",
            args,
            out.status.code(),
            String::from_utf8_lossy(&out.stdout),
            String::from_utf8_lossy(&out.stderr)
        );
        serde_json::from_slice(&out.stdout).unwrap_or_else(|e| {
            panic!(
                "invalid JSON from mercury {:?}: {e}\nraw: {}",
                args,
                String::from_utf8_lossy(&out.stdout)
            )
        })
    };

    // 1. Instance discovery + Ping RPC
    let ping = run_cli(&["editor", "ping", "--json"]);
    assert_eq!(ping["pong"], true);
    assert_eq!(ping["editor_version"], "1.0.0-rust-tonic");

    // 2. GetServerInfo RPC
    let info = run_cli(&["editor", "info", "--json"]);
    assert_eq!(info["version"], "1.0.0-rust-tonic");
    assert_eq!(info["project_name"], "WireCompat");
    assert_eq!(info["tool_count"], 61);

    // 3. ListTools RPC
    let tools = run_cli(&["editor", "tools", "--json"]);
    let tools_arr = tools.as_array().or_else(|| tools["tools"].as_array()).unwrap();
    assert_eq!(tools_arr.len(), 61);

    // 4. InvokeTool RPC (read_console)
    let console = run_cli(&["editor", "call", "read_console", "{}", "--json"]);
    assert_eq!(console["entries"][0]["text"], "rust tonic ready");

    // 5. ListResources & ReadResource RPCs
    let res_list = run_cli(&["editor", "resources", "list", "--json"]);
    assert_eq!(res_list["resources"].as_array().unwrap().len(), 6);

    let res_read = run_cli(&[
        "editor",
        "resources",
        "read",
        "mercury://project/structure",
        "--json",
    ]);
    assert!(
        res_read["contents"][0]["text"]
            .as_str()
            .unwrap()
            .contains("WireCompat")
    );

    // 6. InvokeTool batch with $from chaining
    let batch = run_cli(&[
        "editor",
        "call",
        "batch",
        r#"{"steps":[{"id":"p","tool":"ping"},{"id":"c","tool":"read_console","args":{"limit":10}}]}"#,
        "--json",
    ]);
    assert_eq!(batch["ok"], true);
    assert_eq!(batch["steps"].as_array().unwrap().len(), 2);

    srv.stop().await;
}
