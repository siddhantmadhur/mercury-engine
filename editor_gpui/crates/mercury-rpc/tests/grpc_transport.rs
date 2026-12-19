// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Live loopback `tonic` gRPC client <-> server transport tests covering auth,
//! all 8 `EditorService` RPCs, PNG binary round-trip, modal fast-fail, timeouts,
//! streaming logs, and per-process instance descriptor lifecycle.

use std::sync::{Arc, Mutex};
use std::time::Duration;

use mercury_rpc::proto::editor_service_client::EditorServiceClient;
use mercury_rpc::proto::{
    GetServerInfoRequest, InvokeToolRequest, ListResourcesRequest, ListToolsRequest, PingRequest,
    ReadResourceRequest, StreamConsoleRequest, StreamPlayLogsRequest,
};
use mercury_rpc::{
    CallContext, InstanceDescriptor, RpcHost, RpcServer, ServerConfig, ToolFuture, ToolImage,
    ToolOutput, all_tools, list_live_in_dir, write_instance_file,
};
use serde_json::{Value as JsonValue, json};
use tempfile::TempDir;
use tokio_stream::StreamExt;
use tonic::metadata::MetadataValue;
use tonic::transport::Channel;
use tonic::{Code, Request};

type HandlerFn = Arc<dyn Fn(&str, &str) -> ToolFuture<'static> + Send + Sync>;

struct MockHost {
    calls: Mutex<Vec<(String, String, String)>>,
    handler: HandlerFn,
}

impl MockHost {
    fn new<F>(f: F) -> Arc<Self>
    where
        F: Fn(&str, &str) -> ToolOutput + Send + Sync + 'static,
    {
        Arc::new(Self {
            calls: Mutex::new(Vec::new()),
            handler: Arc::new(move |tool, args| {
                let out = f(tool, args);
                Box::pin(async move { out })
            }),
        })
    }

    fn new_async<F>(f: F) -> Arc<Self>
    where
        F: Fn(&str, &str) -> ToolFuture<'static> + Send + Sync + 'static,
    {
        Arc::new(Self {
            calls: Mutex::new(Vec::new()),
            handler: Arc::new(f),
        })
    }

    fn calls(&self) -> Vec<(String, String, String)> {
        self.calls.lock().unwrap().clone()
    }
}

impl RpcHost for MockHost {
    fn invoke<'a>(
        &'a self,
        ctx: CallContext,
        tool: &'a str,
        args_json: &'a str,
    ) -> ToolFuture<'a> {
        self.calls
            .lock()
            .unwrap()
            .push((ctx.client, tool.to_owned(), args_json.to_owned()));
        (self.handler)(tool, args_json)
    }
}

async fn dial(endpoint: &str) -> EditorServiceClient<Channel> {
    EditorServiceClient::connect(endpoint.to_owned())
        .await
        .expect("connect to loopback tonic server")
}

fn authed<T>(token: &str, msg: T) -> Request<T> {
    let mut req = Request::new(msg);
    let val: MetadataValue<_> = format!("Bearer {token}").parse().unwrap();
    req.metadata_mut().insert("authorization", val);
    req
}

#[tokio::test]
async fn server_refuses_empty_token() {
    let host = MockHost::new(|_, _| ToolOutput::ok(json!({})));
    let res = RpcServer::start(ServerConfig::new(""), host).await;
    assert!(res.is_err());
    let msg = res.err().unwrap().to_string();
    assert!(msg.contains("bearer token"), "unexpected error: {msg}");
}

#[tokio::test]
async fn auth_unary_and_stream_rejection() {
    let host = MockHost::new(|tool, _| {
        if tool == "ping" {
            ToolOutput::ok(json!({"pong": true, "editor_version": "1.0.0"}))
        } else {
            ToolOutput::ok(json!({"entries": [], "next_cursor": 1, "truncated": false}))
        }
    });
    let srv = RpcServer::start(ServerConfig::new("secret-token"), host)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    // Missing token -> Unauthenticated.
    let err = client.ping(Request::new(PingRequest {})).await.unwrap_err();
    assert_eq!(err.code(), Code::Unauthenticated);

    // Wrong token -> Unauthenticated.
    let err = client
        .ping(authed("wrong-token", PingRequest {}))
        .await
        .unwrap_err();
    assert_eq!(err.code(), Code::Unauthenticated);

    // Stream without token -> Unauthenticated.
    let stream_err = client
        .stream_console(Request::new(StreamConsoleRequest::default()))
        .await
        .unwrap_err();
    assert_eq!(stream_err.code(), Code::Unauthenticated);

    // Valid token succeeds.
    let pong = client
        .ping(authed("secret-token", PingRequest {}))
        .await
        .unwrap()
        .into_inner();
    assert!(pong.pong);
    assert_eq!(pong.editor_version, "1.0.0");

    srv.stop().await;
}

#[tokio::test]
async fn server_info_list_tools_invoke_and_png_round_trip() {
    let png_bytes = vec![0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a];
    let png_clone = png_bytes.clone();

    let host = MockHost::new(move |tool, _| match tool {
        "capture_viewport" => ToolOutput::ok_with_images(
            json!({"width": 672, "height": 378, "source": "offscreen"}),
            vec![ToolImage {
                data: png_clone.clone(),
                label: "viewport".to_owned(),
            }],
        ),
        "find_nodes" => ToolOutput::ok(json!({"nodes": [], "truncated": false})),
        _ => ToolOutput::ok(json!({"ok": true})),
    });

    let mut cfg = ServerConfig::new("tok");
    cfg.read_only = true;
    cfg.editor_version = "1.2.3".to_owned();
    cfg.pid = 4242;
    cfg.project_name = "RollABall".to_owned();
    cfg.project_root = "/tmp/roll".to_owned();

    let srv = RpcServer::start(cfg, host.clone()).await.unwrap();
    let mut client = dial(srv.endpoint()).await;

    let info = client
        .get_server_info(authed("tok", GetServerInfoRequest {}))
        .await
        .unwrap()
        .into_inner();
    assert_eq!(info.version, "1.2.3");
    assert!(info.read_only);
    assert_eq!(info.pid, 4242);
    assert_eq!(info.project_name, "RollABall");
    assert_eq!(info.project_root, "/tmp/roll");
    assert_eq!(info.tool_count, 61);

    let tools = client
        .list_tools(authed("tok", ListToolsRequest {}))
        .await
        .unwrap()
        .into_inner()
        .tools;
    assert_eq!(tools.len(), 61);
    assert_eq!(tools.len(), all_tools().len());
    for t in &tools {
        assert!(!t.name.is_empty());
        assert!(!t.description.is_empty());
        let schema: JsonValue = serde_json::from_str(&t.input_schema_json)
            .unwrap_or_else(|e| panic!("invalid JSON schema for {}: {e}", t.name));
        assert_eq!(schema["type"], "object", "tool {} schema not object", t.name);
    }

    // Read-only rejects write tool without reaching host.
    let write_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "save_map".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!write_resp.ok);
    assert!(write_resp.result_json.contains("read-only"));
    assert!(host.calls().is_empty());

    // Unknown tool -> InvalidArgument.
    let err = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "does_not_exist".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap_err();
    assert_eq!(err.code(), Code::InvalidArgument);

    // Reserved __resources/* cannot be called via InvokeTool.
    let err = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "__resources/list".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap_err();
    assert_eq!(err.code(), Code::InvalidArgument);

    // Binary PNG round-trip.
    let cap = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "capture_viewport".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(cap.ok);
    assert_eq!(cap.images.len(), 1);
    assert_eq!(cap.images[0].data, png_bytes);
    assert_eq!(cap.images[0].label, "viewport");

    // update_metadata reflects immediately in GetServerInfo and unlocks writes.
    srv.update_metadata("Pong", "/tmp/pong", false);
    let info2 = client
        .get_server_info(authed("tok", GetServerInfoRequest {}))
        .await
        .unwrap()
        .into_inner();
    assert!(!info2.read_only);
    assert_eq!(info2.project_name, "Pong");

    let write_ok = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "save_map".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(write_ok.ok);

    srv.stop().await;
}

#[tokio::test]
async fn resources_timeout_and_modal_fast_fail() {
    let host = MockHost::new_async(|tool, args| {
        let tool = tool.to_owned();
        let args = args.to_owned();
        Box::pin(async move {
            match tool.as_str() {
                "__resources/list" => ToolOutput::ok(json!({
                    "resources": [{
                        "uri": "mercury://project/structure",
                        "name": "project-structure",
                        "mimeType": "application/json",
                        "description": "files"
                    }],
                    "templates": [{
                        "uriTemplate": "mercury://asset/{+path}",
                        "name": "asset",
                        "mimeType": "application/json"
                    }]
                })),
                "__resources/read" => {
                    if args.contains("missing") {
                        ToolOutput::err_with_suggestion(
                            "resource not found",
                            "mercury://project/structure",
                        )
                    } else {
                        ToolOutput::ok(json!({
                            "contents": [{
                                "uri": "mercury://project/structure",
                                "mimeType": "application/json",
                                "text": "{\"total\":1}"
                            }]
                        }))
                    }
                }
                "find_nodes" => {
                    tokio::time::sleep(Duration::from_secs(5)).await;
                    ToolOutput::ok(json!({"nodes": []}))
                }
                _ => ToolOutput::ok(json!({"ok": true})),
            }
        })
    });

    let mut cfg = ServerConfig::new("tok");
    cfg.tool_timeout_override = Some(Duration::from_millis(80));
    let srv = RpcServer::start(cfg, host).await.unwrap();
    let mut client = dial(srv.endpoint()).await;

    let list = client
        .list_resources(authed("tok", ListResourcesRequest {}))
        .await
        .unwrap()
        .into_inner();
    assert_eq!(list.resources.len(), 1);
    assert_eq!(list.templates.len(), 1);

    let read = client
        .read_resource(authed(
            "tok",
            ReadResourceRequest {
                uri: "mercury://project/structure".to_owned(),
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert_eq!(read.contents.len(), 1);
    assert_eq!(read.contents[0].text, r#"{"total":1}"#);

    let err = client
        .read_resource(authed(
            "tok",
            ReadResourceRequest {
                uri: "mercury://missing".to_owned(),
            },
        ))
        .await
        .unwrap_err();
    assert_eq!(err.code(), Code::NotFound);
    assert!(err.message().contains("mercury://project/structure"));

    // Timeout produces structured ok=false response.
    let timeout_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "find_nodes".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!timeout_resp.ok);
    assert!(timeout_resp.result_json.contains("editor did not respond"));

    // Modal dialog fast-fails immediately without waiting.
    srv.set_modal_dialog("Save As");
    assert_eq!(srv.modal_dialog(), "Save As");
    let modal_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "find_nodes".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!modal_resp.ok);
    assert!(
        modal_resp
            .result_json
            .contains("editor is showing a modal dialog: Save As")
    );

    srv.set_modal_dialog("");
    assert!(srv.modal_dialog().is_empty());

    srv.stop().await;
}

#[tokio::test]
async fn stream_console_and_play_logs() {
    let poll_count = Arc::new(Mutex::new(0usize));
    let poll_clone = poll_count.clone();

    let host = MockHost::new(move |tool, args| {
        let mut count = poll_clone.lock().unwrap();
        *count += 1;
        let parsed: JsonValue = serde_json::from_str(args).unwrap_or(json!({}));

        if tool == "play_logs" {
            // Simulate cursor-ahead reset once.
            if parsed.get("cursor").and_then(JsonValue::as_u64) == Some(999) {
                return ToolOutput::err("cursor 999 is ahead of the console");
            }
            return ToolOutput::ok(json!({
                "entries": [{"seq": 10, "level": "error", "source": "game", "text": "boom"}],
                "next_cursor": 11,
                "truncated": false
            }));
        }

        match *count {
            1 => ToolOutput::ok(json!({
                "entries": [{"seq": 1, "level": "info", "source": "editor", "text": "first"}],
                "next_cursor": 2,
                "truncated": true
            })),
            2 => ToolOutput::ok(json!({
                "entries": [{"seq": 2, "level": "warning", "source": "build", "text": "second"}],
                "next_cursor": 3,
                "truncated": false
            })),
            _ => ToolOutput::ok(json!({
                "entries": [],
                "next_cursor": 3,
                "truncated": false
            })),
        }
    });

    let mut cfg = ServerConfig::new("tok");
    cfg.stream_poll_interval = Some(Duration::from_millis(20));
    let srv = RpcServer::start(cfg, host).await.unwrap();
    let mut client = dial(srv.endpoint()).await;

    let mut stream = client
        .stream_console(authed(
            "tok",
            StreamConsoleRequest {
                cursor: Some(1),
                min_level: "info".to_owned(),
            },
        ))
        .await
        .unwrap()
        .into_inner();

    let e1 = stream.next().await.unwrap().unwrap();
    let e2 = stream.next().await.unwrap().unwrap();
    assert_eq!(e1.seq, 1);
    assert_eq!(e1.text, "first");
    assert_eq!(e2.seq, 2);
    assert_eq!(e2.level, "warning");
    assert_eq!(e2.source, "build");
    assert_eq!(e2.text, "second");
    drop(stream);

    // StreamPlayLogs with stale cursor resets and delivers the entry.
    let mut play_stream = client
        .stream_play_logs(authed(
            "tok",
            StreamPlayLogsRequest {
                cursor: Some(999),
                levels: vec!["error".to_owned()],
            },
        ))
        .await
        .unwrap()
        .into_inner();
    let pe = play_stream.next().await.unwrap().unwrap();
    assert_eq!(pe.seq, 10);
    assert_eq!(pe.source, "game");
    assert_eq!(pe.text, "boom");
    drop(play_stream);

    srv.stop().await;
}

#[tokio::test]
async fn instance_descriptor_lifecycle_and_stale_pruning() {
    let dir = TempDir::new().unwrap();
    let host = MockHost::new(|_, _| ToolOutput::ok(json!({"pong": true, "editor_version": "1.0.0"})));

    // Write a stale descriptor for a dead PID.
    let stale = InstanceDescriptor::new(
        999_999,
        "http://127.0.0.1:1",
        "stale-tok",
        "Ghost",
        "/tmp/ghost",
        "0.0.1",
        false,
    );
    let stale_path = write_instance_file(dir.path(), &stale).unwrap();
    assert!(stale_path.exists());

    let mut cfg = ServerConfig::new("live-secret-token");
    cfg.pid = std::process::id();
    cfg.project_name = "DemoProject".to_owned();
    cfg.project_root = "/tmp/demo".to_owned();
    cfg.instances_dir = Some(dir.path().to_path_buf());

    let srv = RpcServer::start(cfg, host).await.unwrap();
    let file_path = srv.instance_file_path().expect("instance file created");
    assert!(file_path.exists());

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = std::fs::metadata(&file_path).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o600, "instance file must be owner-only 0600");
    }

    // list_live_in_dir finds our live instance and prunes the dead PID file.
    let live = list_live_in_dir(dir.path()).unwrap();
    assert_eq!(live.len(), 1);
    assert_eq!(live[0].pid, std::process::id());
    assert_eq!(live[0].endpoint, srv.endpoint());
    assert_eq!(live[0].token, "live-secret-token");
    assert_eq!(live[0].project_name, "DemoProject");
    assert!(!stale_path.exists(), "stale instance file should be pruned");

    // update_metadata updates the file on disk.
    srv.update_metadata("UpdatedProject", "/tmp/updated", true);
    let live2 = list_live_in_dir(dir.path()).unwrap();
    assert_eq!(live2[0].project_name, "UpdatedProject");
    assert!(live2[0].read_only);

    // stop() removes the instance descriptor file.
    srv.stop().await;
    assert!(!file_path.exists());
}
