// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Protobuf message types and generated `tonic` gRPC stubs for
//! `mercury.rpc.v1.EditorService` (`cli/proto/mercury_editor.proto`).

#![allow(clippy::all)]

/// `message PingRequest {}`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct PingRequest {}

/// `message PingResponse`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct PingResponse {
    #[prost(bool, tag = "1")]
    pub pong: bool,
    #[prost(string, tag = "2")]
    pub editor_version: String,
}

/// `message GetServerInfoRequest {}`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct GetServerInfoRequest {}

/// `message ServerInfoResponse`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ServerInfoResponse {
    #[prost(string, tag = "1")]
    pub version: String,
    #[prost(string, tag = "2")]
    pub endpoint: String,
    #[prost(bool, tag = "3")]
    pub read_only: bool,
    #[prost(uint32, tag = "4")]
    pub tool_count: u32,
    #[prost(uint32, tag = "5")]
    pub pid: u32,
    #[prost(string, tag = "6")]
    pub project_name: String,
    #[prost(string, tag = "7")]
    pub project_root: String,
}

/// `message ToolInfo`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ToolInfo {
    #[prost(string, tag = "1")]
    pub name: String,
    #[prost(string, tag = "2")]
    pub description: String,
    #[prost(string, tag = "3")]
    pub mode: String,
    #[prost(uint32, tag = "4")]
    pub timeout_secs: u32,
    #[prost(string, tag = "5")]
    pub input_schema_json: String,
}

/// `message ListToolsRequest {}`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ListToolsRequest {}

/// `message ListToolsResponse`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ListToolsResponse {
    #[prost(message, repeated, tag = "1")]
    pub tools: Vec<ToolInfo>,
}

/// `message ImagePng`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ImagePng {
    #[prost(bytes = "vec", tag = "1")]
    pub data: Vec<u8>,
    #[prost(string, tag = "2")]
    pub label: String,
}

/// `message InvokeToolRequest`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct InvokeToolRequest {
    #[prost(string, tag = "1")]
    pub tool: String,
    #[prost(string, tag = "2")]
    pub args_json: String,
    #[prost(bool, tag = "3")]
    pub background: bool,
}

/// `message InvokeToolResponse`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct InvokeToolResponse {
    #[prost(bool, tag = "1")]
    pub ok: bool,
    #[prost(string, tag = "2")]
    pub result_json: String,
    #[prost(message, repeated, tag = "3")]
    pub images: Vec<ImagePng>,
    #[prost(string, tag = "4")]
    pub job_id: String,
}

/// `message ResourceInfo`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ResourceInfo {
    #[prost(string, tag = "1")]
    pub uri: String,
    #[prost(string, tag = "2")]
    pub name: String,
    #[prost(string, tag = "3")]
    pub mime_type: String,
    #[prost(string, tag = "4")]
    pub description: String,
}

/// `message ResourceTemplateInfo`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ResourceTemplateInfo {
    #[prost(string, tag = "1")]
    pub uri_template: String,
    #[prost(string, tag = "2")]
    pub name: String,
    #[prost(string, tag = "3")]
    pub mime_type: String,
}

/// `message ListResourcesRequest {}`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ListResourcesRequest {}

/// `message ListResourcesResponse`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ListResourcesResponse {
    #[prost(message, repeated, tag = "1")]
    pub resources: Vec<ResourceInfo>,
    #[prost(message, repeated, tag = "2")]
    pub templates: Vec<ResourceTemplateInfo>,
}

/// `message ReadResourceRequest`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ReadResourceRequest {
    #[prost(string, tag = "1")]
    pub uri: String,
}

/// `message ResourceContent`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ResourceContent {
    #[prost(string, tag = "1")]
    pub uri: String,
    #[prost(string, tag = "2")]
    pub mime_type: String,
    #[prost(string, tag = "3")]
    pub text: String,
}

/// `message ReadResourceResponse`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ReadResourceResponse {
    #[prost(message, repeated, tag = "1")]
    pub contents: Vec<ResourceContent>,
}

/// `message StreamConsoleRequest`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct StreamConsoleRequest {
    #[prost(uint64, optional, tag = "1")]
    pub cursor: Option<u64>,
    #[prost(string, tag = "2")]
    pub min_level: String,
}

/// `message StreamPlayLogsRequest`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct StreamPlayLogsRequest {
    #[prost(uint64, optional, tag = "1")]
    pub cursor: Option<u64>,
    #[prost(string, repeated, tag = "2")]
    pub levels: Vec<String>,
}

/// `message ConsoleEntry`
#[derive(Clone, PartialEq, Eq, ::prost::Message)]
pub struct ConsoleEntry {
    #[prost(uint64, tag = "1")]
    pub seq: u64,
    #[prost(string, tag = "2")]
    pub level: String,
    #[prost(string, tag = "3")]
    pub source: String,
    #[prost(string, tag = "4")]
    pub text: String,
}

include!(concat!(env!("OUT_DIR"), "/mercury.rpc.v1.EditorService.rs"));
