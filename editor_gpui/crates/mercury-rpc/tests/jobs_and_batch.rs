// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tests for background jobs (`list_jobs`, `get_job`, `wait_job`, TTL sweep,
//! cancellation, image preservation) and `$from` batch chaining (dot paths,
//! JSON pointers, image label prefixing, stop-on-first-failure, read-only gate).

use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::{Duration, SystemTime};

use mercury_rpc::proto::editor_service_client::EditorServiceClient;
use mercury_rpc::proto::InvokeToolRequest;
use mercury_rpc::{
    CallContext, RpcHost, RpcServer, ServerConfig, ToolFuture, ToolImage, ToolOutput,
};
use serde_json::{Value as JsonValue, json};
use tokio::sync::Notify;
use tonic::Request;
use tonic::metadata::MetadataValue;
use tonic::transport::Channel;

type AsyncHandler = Arc<dyn Fn(&str, &str) -> ToolFuture<'static> + Send + Sync>;

struct FnHost {
    f: AsyncHandler,
}

impl FnHost {
    fn new<F>(f: F) -> Arc<Self>
    where
        F: Fn(&str, &str) -> ToolFuture<'static> + Send + Sync + 'static,
    {
        Arc::new(Self { f: Arc::new(f) })
    }
}

impl RpcHost for FnHost {
    fn invoke<'a>(
        &'a self,
        _ctx: CallContext,
        tool: &'a str,
        args_json: &'a str,
    ) -> ToolFuture<'a> {
        (self.f)(tool, args_json)
    }
}

async fn dial(endpoint: &str) -> EditorServiceClient<Channel> {
    EditorServiceClient::connect(endpoint.to_owned())
        .await
        .expect("connect")
}

fn authed<T>(token: &str, msg: T) -> Request<T> {
    let mut req = Request::new(msg);
    let val: MetadataValue<_> = format!("Bearer {token}").parse().unwrap();
    req.metadata_mut().insert("authorization", val);
    req
}

#[tokio::test]
async fn background_job_lifecycle_and_images() {
    let png_bytes = vec![0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a];
    let release = Arc::new(Notify::new());
    let started = Arc::new(Notify::new());

    let rel = release.clone();
    let st = started.clone();
    let png = png_bytes.clone();
    let host = FnHost::new(move |tool, _| {
        let tool = tool.to_owned();
        let rel = rel.clone();
        let st = st.clone();
        let png = png.clone();
        Box::pin(async move {
            if tool == "test_gameplay" {
                st.notify_one();
                rel.notified().await;
                ToolOutput::ok_with_images(
                    json!({"passed": true, "frames": 60}),
                    vec![ToolImage {
                        data: png,
                        label: "frame_60".to_owned(),
                    }],
                )
            } else {
                ToolOutput::ok(json!({"ok": true}))
            }
        })
    });

    let srv = RpcServer::start(ServerConfig::new("tok"), host)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    // Start in background -> immediate job_id.
    let start_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "test_gameplay".to_owned(),
                args_json: r#"{"frames":60}"#.to_owned(),
                background: true,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(start_resp.ok);
    assert!(!start_resp.job_id.is_empty());
    let job_id = start_resp.job_id.clone();

    started.notified().await;

    // list_jobs reports the running job.
    let list_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "list_jobs".to_owned(),
                args_json: "{}".to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(list_resp.ok);
    let list_val: JsonValue = serde_json::from_str(&list_resp.result_json).unwrap();
    assert_eq!(list_val["jobs"].as_array().unwrap().len(), 1);
    assert_eq!(list_val["jobs"][0]["job_id"], job_id);
    assert_eq!(list_val["jobs"][0]["status"], "running");

    // Short wait_job returns running.
    let short_wait = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "wait_job".to_owned(),
                args_json: json!({"job_id": job_id, "max_secs": 0.03}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(short_wait.ok);
    assert!(short_wait.result_json.contains(r#""status":"running""#));

    // Release job while wait_job waits.
    let rel2 = release.clone();
    tokio::spawn(async move {
        tokio::time::sleep(Duration::from_millis(25)).await;
        rel2.notify_one();
    });

    let wait_done = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "wait_job".to_owned(),
                args_json: json!({"job_id": job_id, "max_secs": 5}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(wait_done.ok);
    let detail: JsonValue = serde_json::from_str(&wait_done.result_json).unwrap();
    assert_eq!(detail["status"], "done");
    assert_eq!(detail["ok"], true);
    assert_eq!(detail["result"]["passed"], true);
    assert_eq!(detail["result"]["frames"], 60);
    assert_eq!(detail["image_count"], 1);
    assert_eq!(wait_done.images.len(), 1);
    assert_eq!(wait_done.images[0].data, png_bytes);

    // get_job returns the same finished result & images.
    let get_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "get_job".to_owned(),
                args_json: json!({"job_id": job_id}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(get_resp.ok);
    assert_eq!(get_resp.images.len(), 1);

    srv.stop().await;
}

#[tokio::test]
async fn background_job_expiry_cancel_and_read_only_gate() {
    let cur_time = Arc::new(Mutex::new(SystemTime::now()));
    let clock_ref = cur_time.clone();

    let host = FnHost::new(|tool, _| {
        let tool = tool.to_owned();
        Box::pin(async move {
            if tool == "build_scripts" {
                ToolOutput::err("compile failed")
            } else {
                tokio::time::sleep(Duration::from_secs(10)).await;
                ToolOutput::ok(json!({"ok": true}))
            }
        })
    });

    let mut cfg = ServerConfig::new("tok");
    cfg.read_only = true;
    cfg.job_ttl = Some(Duration::from_secs(600));
    let srv = RpcServer::start(cfg, host).await.unwrap();
    srv.jobs().set_clock(Arc::new(move || *clock_ref.lock().unwrap()));

    let mut client = dial(srv.endpoint()).await;

    // Read-only blocks background exec tool before creating a job.
    let ro = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "build_scripts".to_owned(),
                args_json: "{}".to_owned(),
                background: true,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!ro.ok);
    assert!(ro.job_id.is_empty());

    srv.update_metadata("Demo", "/tmp/demo", false);

    // Start failing background job.
    let start = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "build_scripts".to_owned(),
                args_json: "{}".to_owned(),
                background: true,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(start.ok);
    let job_id = start.job_id;

    let waited = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "wait_job".to_owned(),
                args_json: json!({"job_id": job_id, "max_secs": 5}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(waited.ok);
    assert!(waited.result_json.contains(r#""status":"error""#));
    assert!(waited.result_json.contains("compile failed"));

    // Advance virtual clock 11 minutes -> job expires via lazy sweep.
    *cur_time.lock().unwrap() += Duration::from_secs(11 * 60);
    let expired = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "get_job".to_owned(),
                args_json: json!({"job_id": job_id}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!expired.ok);
    assert!(expired.result_json.contains("unknown or expired"));

    // Invalid max_secs rejected cleanly.
    let bad_wait = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "wait_job".to_owned(),
                args_json: r#"{"job_id":"nope","max_secs":601}"#.to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!bad_wait.ok);

    // Explicit job cancellation works cleanly.
    let hang = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "package_project".to_owned(),
                args_json: "{}".to_owned(),
                background: true,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(hang.ok);
    assert!(srv.jobs().cancel_job(&hang.job_id));
    let after_cancel = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "get_job".to_owned(),
                args_json: json!({"job_id": hang.job_id}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(after_cancel.result_json.contains("job canceled"));

    srv.stop().await;
}

#[tokio::test]
async fn batch_pipeline_from_substitution_and_images() {
    let png_bytes = vec![0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3];
    let seen_args = Arc::new(Mutex::new(HashMap::<String, String>::new()));

    let seen = seen_args.clone();
    let png = png_bytes.clone();
    let host = FnHost::new(move |tool, args| {
        seen.lock()
            .unwrap()
            .insert(tool.to_owned(), args.to_owned());
        let tool = tool.to_owned();
        let png = png.clone();
        Box::pin(async move {
            match tool.as_str() {
                "apply_scene_operations" => ToolOutput::ok(json!({
                    "applied": 1,
                    "nodes": [{"uid": 4242, "name": "Crate", "position": [1, 2, 3]}],
                    "deleted": []
                })),
                "capture_viewport" => ToolOutput::ok_with_images(
                    json!({"width": 640, "height": 360}),
                    vec![ToolImage {
                        data: png,
                        label: "viewport".to_owned(),
                    }],
                ),
                _ => ToolOutput::ok(json!({"ok": true})),
            }
        })
    });

    let srv = RpcServer::start(ServerConfig::new("tok"), host)
        .await
        .unwrap();
    let mut client = dial(srv.endpoint()).await;

    let args_json = json!({
        "steps": [
            {"id": "create_crate", "tool": "apply_scene_operations", "args": {"operations": [{"op": "create", "name": "Crate"}]}},
            {"id": "shot", "tool": "capture_viewport", "args": {"highlight": [{"uid": {"$from": "create_crate.result.nodes.0.uid"}}]}},
            {"id": "inspect", "tool": "get_node", "args": {"uid": {"$from": "/create_crate/result/nodes/0/uid"}}}
        ]
    })
    .to_string();

    let resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "batch".to_owned(),
                args_json,
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(resp.ok, "batch failed: {}", resp.result_json);
    assert!(resp.job_id.is_empty());
    assert_eq!(resp.images.len(), 1);
    assert_eq!(resp.images[0].data, png_bytes);
    assert_eq!(resp.images[0].label, "shot_viewport");

    {
        let map = seen_args.lock().unwrap();
        assert!(map["capture_viewport"].contains(r#""uid":4242"#));
        assert!(map["get_node"].contains(r#""uid":4242"#));
    }

    let parsed: JsonValue = serde_json::from_str(&resp.result_json).unwrap();
    assert_eq!(parsed["ok"], true);
    assert_eq!(parsed["image_count"], 1);
    assert_eq!(parsed["steps"].as_array().unwrap().len(), 3);

    srv.stop().await;
}

#[tokio::test]
async fn batch_stops_on_first_failure_and_respects_read_only() {
    let called = Arc::new(Mutex::new(Vec::<String>::new()));
    let c = called.clone();
    let host = FnHost::new(move |tool, _| {
        c.lock().unwrap().push(tool.to_owned());
        let tool = tool.to_owned();
        Box::pin(async move {
            if tool == "get_node" {
                ToolOutput::err("node not found")
            } else {
                ToolOutput::ok(json!({"ok": true}))
            }
        })
    });

    let mut cfg = ServerConfig::new("tok");
    cfg.read_only = true;
    let srv = RpcServer::start(cfg, host).await.unwrap();
    let mut client = dial(srv.endpoint()).await;

    // Read-only allows batch of pure read tools; stops on step 1 failure.
    let ro = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "batch".to_owned(),
                args_json: r#"{"steps":[{"tool":"ping"},{"tool":"get_node","args":{"uid":99}},{"tool":"find_nodes"}]}"#.to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!ro.ok);
    assert!(ro.result_json.contains("node not found"));
    assert_eq!(*called.lock().unwrap(), vec!["ping", "get_node"]);

    // Read-only rejects batch with any write step BEFORE running any step.
    called.lock().unwrap().clear();
    let rw = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "batch".to_owned(),
                args_json: r#"{"steps":[{"tool":"ping"},{"tool":"save_map"}]}"#.to_owned(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(!rw.ok);
    assert!(rw.result_json.contains("read-only"));
    assert!(called.lock().unwrap().is_empty());

    srv.stop().await;
}

#[tokio::test]
async fn batch_background_transition_and_json_pointer_escaping() {
    let release = Arc::new(Notify::new());
    let rel = release.clone();
    let host = FnHost::new(move |tool, args| {
        let tool = tool.to_owned();
        let args = args.to_owned();
        let rel = rel.clone();
        Box::pin(async move {
            match tool.as_str() {
                "build_scripts" => {
                    rel.notified().await;
                    ToolOutput::ok(json!({"built": true}))
                }
                "ping" => ToolOutput::ok(json!({"a/b": {"c~d": "escaped-ok"}})),
                _ => ToolOutput::ok(json!({"echo_args": args})),
            }
        })
    });

    let mut cfg = ServerConfig::new("tok");
    cfg.tool_timeout_override = Some(Duration::from_millis(60));
    let srv = RpcServer::start(cfg, host).await.unwrap();
    let mut client = dial(srv.endpoint()).await;

    // JSON Pointer ~1 (/) and ~0 (~) unescaping.
    let ptr_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "batch".to_owned(),
                args_json: json!({
                    "steps": [
                        {"id": "p", "tool": "ping"},
                        {"id": "g", "tool": "find_nodes", "args": {"tag": {"$from": "/p/result/a~1b/c~0d"}}}
                    ]
                })
                .to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(ptr_resp.ok, "ptr batch failed: {}", ptr_resp.result_json);
    assert!(ptr_resp.result_json.contains("escaped-ok"));

    // Explicit background=true batch returns job_id immediately, then wait_job collects result.
    let bg_resp = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "batch".to_owned(),
                args_json: r#"{"steps":[{"tool":"ping"},{"tool":"build_scripts"}]}"#.to_owned(),
                background: true,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(bg_resp.ok);
    assert!(!bg_resp.job_id.is_empty());

    release.notify_one();
    let waited = client
        .invoke_tool(authed(
            "tok",
            InvokeToolRequest {
                tool: "wait_job".to_owned(),
                args_json: json!({"job_id": bg_resp.job_id, "max_secs": 5}).to_string(),
                background: false,
            },
        ))
        .await
        .unwrap()
        .into_inner();
    assert!(waited.ok);
    assert!(waited.result_json.contains(r#""built":true"#));

    srv.stop().await;
}
