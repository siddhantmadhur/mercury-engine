// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Generates the `mercury.rpc.v1.EditorService` tonic server and client stubs
//! matching `cli/proto/mercury_editor.proto` using `tonic-build`'s pure-Rust
//! manual service generator + `tonic_prost::ProstCodec`, so builds never
//! require an external `protoc` binary while remaining 100% protobuf/gRPC
//! wire-compatible with the Go CLI client.

use tonic_build::manual::{Builder, Method, Service};

fn main() {
    println!("cargo:rerun-if-changed=../../../cli/proto/mercury_editor.proto");
    println!("cargo:rerun-if-changed=build.rs");

    let codec = "tonic_prost::ProstCodec";

    let editor_service = Service::builder()
        .name("EditorService")
        .package("mercury.rpc.v1")
        .method(
            Method::builder()
                .name("ping")
                .route_name("Ping")
                .input_type("crate::proto::PingRequest")
                .output_type("crate::proto::PingResponse")
                .codec_path(codec)
                .build(),
        )
        .method(
            Method::builder()
                .name("get_server_info")
                .route_name("GetServerInfo")
                .input_type("crate::proto::GetServerInfoRequest")
                .output_type("crate::proto::ServerInfoResponse")
                .codec_path(codec)
                .build(),
        )
        .method(
            Method::builder()
                .name("list_tools")
                .route_name("ListTools")
                .input_type("crate::proto::ListToolsRequest")
                .output_type("crate::proto::ListToolsResponse")
                .codec_path(codec)
                .build(),
        )
        .method(
            Method::builder()
                .name("invoke_tool")
                .route_name("InvokeTool")
                .input_type("crate::proto::InvokeToolRequest")
                .output_type("crate::proto::InvokeToolResponse")
                .codec_path(codec)
                .build(),
        )
        .method(
            Method::builder()
                .name("list_resources")
                .route_name("ListResources")
                .input_type("crate::proto::ListResourcesRequest")
                .output_type("crate::proto::ListResourcesResponse")
                .codec_path(codec)
                .build(),
        )
        .method(
            Method::builder()
                .name("read_resource")
                .route_name("ReadResource")
                .input_type("crate::proto::ReadResourceRequest")
                .output_type("crate::proto::ReadResourceResponse")
                .codec_path(codec)
                .build(),
        )
        .method(
            Method::builder()
                .name("stream_console")
                .route_name("StreamConsole")
                .input_type("crate::proto::StreamConsoleRequest")
                .output_type("crate::proto::ConsoleEntry")
                .codec_path(codec)
                .server_streaming()
                .build(),
        )
        .method(
            Method::builder()
                .name("stream_play_logs")
                .route_name("StreamPlayLogs")
                .input_type("crate::proto::StreamPlayLogsRequest")
                .output_type("crate::proto::ConsoleEntry")
                .codec_path(codec)
                .server_streaming()
                .build(),
        )
        .build();

    Builder::new()
        .build_server(true)
        .build_client(true)
        .build_transport(true)
        .compile(&[editor_service]);
}
