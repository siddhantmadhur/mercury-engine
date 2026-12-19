// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust `tonic` + `prost` gRPC editor RPC server and trait-backed tool
//! dispatch registry (`mercury.rpc.v1.EditorService`).
//!
//! Replaces the embedded Go `libmercury_rpc.a` server (`cli/internal/rpcserver/`)
//! and C++ RPC infrastructure (`editor/rpc/`), maintaining 100% wire
//! compatibility with the Go `mercury` CLI and MCP clients.

pub mod activity;
pub mod backend;
pub mod batch;
pub mod catalogue;
pub mod consent;
pub mod instances;
pub mod jobs;
pub mod proto;
pub mod server;
pub mod tools;
pub mod util;

pub use activity::{ActivityEntry, ActivityJournal, MAX_IN_MEMORY_ENTRIES, RevertHook};
pub use backend::{
    BuildPlayHost, CallContext, ConsoleBuffer, ConsoleEntryData, ConsoleLevel, ConsolePage,
    ConsoleSource, CoreUiHost, DefaultCoreUiHost, LegacyToolFallback, ProjectSnapshot, RpcHost,
    SceneRuntimeHost, ToolFuture, ToolImage, ToolOutput, legacy_json_fallback,
};
pub use catalogue::{
    DEFAULT_TIMEOUT_SECS, ToolGroup, ToolMode, ToolScope, ToolSpec, all_tools, find_tool,
    group_for_tool, scope_for_tool,
};
pub use consent::{
    ApprovalOutcome, ConsentBroker, PendingApprovalInfo, PendingReviewInfo, ReviewOutcome,
    RpcClientGrant, RpcClientScope, canonical_project_key,
};
pub use instances::{
    InstanceDescriptor, config_dir, instance_file_path, instances_dir, is_process_alive,
    list_live_in_dir, remove_instance_file, write_instance_file,
};
pub use jobs::{DEFAULT_JOB_TTL, JobState, JobStore};
pub use server::{MAX_MESSAGE_BYTES, RpcServer, ServerConfig, ServerStartError};
pub use tools::{RESOURCES_LIST_TOOL, RESOURCES_READ_TOOL, RpcToolRouter};
