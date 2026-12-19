// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Batch tool pipeline execution and `$from` dot-path / JSON-pointer value
//! substitution (mirrors `cli/internal/rpcserver/batch.go`).

use std::collections::{HashMap, HashSet};
use std::future::Future;
use std::time::Duration;

use serde::{Deserialize, Serialize};
use serde_json::{Map, Value as JsonValue, json};
use tonic::Status;

use crate::catalogue::{ToolSpec, find_tool};
use crate::jobs::tool_err_response;
use crate::proto::{ImagePng, InvokeToolResponse};

/// Maximum number of steps allowed in a single `batch` request.
pub const MAX_BATCH_STEPS: usize = 100;
/// Synchronous wait budget when an auto-backgrounded batch has aggregate timeout > 60s.
pub const DEFAULT_BATCH_SYNC_BUDGET: Duration = Duration::from_secs(60);

#[derive(Debug, Clone, Deserialize)]
pub struct BatchRequest {
    #[serde(default)]
    pub steps: Vec<BatchStep>,
}

#[derive(Debug, Clone, Deserialize)]
pub struct BatchStep {
    #[serde(default)]
    pub id: String,
    #[serde(default)]
    pub tool: String,
    #[serde(default)]
    pub args: Option<Map<String, JsonValue>>,
}

#[derive(Debug, Clone, Serialize)]
pub struct BatchStepOutcome {
    #[serde(skip_serializing_if = "String::is_empty")]
    pub id: String,
    pub tool: String,
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub result: Option<JsonValue>,
    #[serde(skip_serializing_if = "String::is_empty")]
    pub error: String,
    #[serde(skip_serializing_if = "is_zero")]
    pub image_count: usize,
}

fn is_zero(v: &usize) -> bool {
    *v == 0
}

/// Validated batch plan ready to execute.
pub struct ValidatedBatch {
    pub steps: Vec<BatchStep>,
    pub specs: Vec<&'static ToolSpec>,
    pub total_timeout_secs: u64,
}

/// Validates a raw `batch` JSON payload before executing any step.
pub fn validate_batch(args_json: &str, read_only: bool) -> Result<ValidatedBatch, InvokeToolResponse> {
    let req: BatchRequest = serde_json::from_str(args_json)
        .map_err(|e| tool_err_response(&format!("invalid batch arguments: {e}")))?;

    if req.steps.is_empty() {
        return Err(tool_err_response("batch requires at least one step"));
    }
    if req.steps.len() > MAX_BATCH_STEPS {
        return Err(tool_err_response(&format!(
            "batch exceeds maximum of {MAX_BATCH_STEPS} steps"
        )));
    }

    let mut specs = Vec::with_capacity(req.steps.len());
    let mut seen_ids = HashSet::with_capacity(req.steps.len());
    let mut total_timeout_secs: u64 = 0;

    for (i, step) in req.steps.iter().enumerate() {
        if !step.id.is_empty() && !seen_ids.insert(step.id.clone()) {
            return Err(tool_err_response(&format!(
                "duplicate step id \"{}\"",
                step.id
            )));
        }
        if step.tool.is_empty() || step.tool.starts_with("__") || step.tool == "batch" {
            return Err(tool_err_response(&format!(
                "step {i}: invalid tool \"{}\"",
                step.tool
            )));
        }
        let Some(sp) = find_tool(&step.tool) else {
            return Err(tool_err_response(&format!(
                "step {i}: unknown tool \"{}\"",
                step.tool
            )));
        };
        if read_only && !sp.is_read_only() {
            return Err(tool_err_response(&format!(
                "step {i} ({}): read-only mode",
                step.tool
            )));
        }
        specs.push(sp);
        total_timeout_secs += u64::from(sp.timeout_secs);
    }

    Ok(ValidatedBatch {
        steps: req.steps,
        specs,
        total_timeout_secs,
    })
}

/// Executes a validated batch sequentially using `invoke_step`, resolving `$from`
/// references from earlier step outputs and stopping on the first failure.
pub async fn execute_batch_steps<F, Fut, R>(
    validated: ValidatedBatch,
    is_read_only: R,
    mut invoke_step: F,
) -> InvokeToolResponse
where
    R: Fn() -> bool,
    F: FnMut(&'static ToolSpec, String) -> Fut,
    Fut: Future<Output = Result<InvokeToolResponse, Status>>,
{
    let mut outcomes = Vec::with_capacity(validated.steps.len());
    let mut results_by_id: HashMap<String, JsonValue> = HashMap::with_capacity(validated.steps.len());
    let mut all_images: Vec<ImagePng> = Vec::new();

    for (i, (step, sp)) in validated
        .steps
        .into_iter()
        .zip(validated.specs)
        .enumerate()
    {
        if is_read_only() && !sp.is_read_only() {
            let err_msg = format!("step {i} ({}): read-only mode", step.tool);
            outcomes.push(BatchStepOutcome {
                id: step.id,
                tool: step.tool,
                ok: false,
                result: None,
                error: err_msg.clone(),
                image_count: 0,
            });
            return batch_failure_response(&err_msg, i, outcomes, all_images);
        }

        let resolved_args = match step.args {
            Some(map) => match substitute_from_refs(&JsonValue::Object(map), &results_by_id) {
                Ok(val) => val,
                Err(err) => {
                    let err_msg = format!("step {i} ({}): {err}", step.tool);
                    outcomes.push(BatchStepOutcome {
                        id: step.id,
                        tool: step.tool,
                        ok: false,
                        result: None,
                        error: err_msg.clone(),
                        image_count: 0,
                    });
                    return batch_failure_response(&err_msg, i, outcomes, all_images);
                }
            },
            None => JsonValue::Object(Map::new()),
        };

        let raw_args = match serde_json::to_string(&resolved_args) {
            Ok(s) => s,
            Err(err) => {
                let err_msg = format!("step {i} ({}): marshal args: {err}", step.tool);
                outcomes.push(BatchStepOutcome {
                    id: step.id,
                    tool: step.tool,
                    ok: false,
                    result: None,
                    error: err_msg.clone(),
                    image_count: 0,
                });
                return batch_failure_response(&err_msg, i, outcomes, all_images);
            }
        };

        let resp = match invoke_step(sp, raw_args).await {
            Ok(r) => r,
            Err(status) => {
                let err_msg = format!("step {i} ({}): {}", step.tool, status.message());
                outcomes.push(BatchStepOutcome {
                    id: step.id,
                    tool: step.tool,
                    ok: false,
                    result: None,
                    error: err_msg.clone(),
                    image_count: 0,
                });
                return batch_failure_response(&err_msg, i, outcomes, all_images);
            }
        };

        let step_image_count = resp.images.len();
        for img in resp.images {
            let label = if !step.id.is_empty() && !img.label.is_empty() {
                format!("{}_{}", step.id, img.label)
            } else if !step.id.is_empty() {
                step.id.clone()
            } else {
                img.label
            };
            all_images.push(ImagePng {
                data: img.data,
                label,
            });
        }

        let trimmed = resp.result_json.trim();
        let parsed_result = if !trimmed.is_empty() {
            serde_json::from_str::<JsonValue>(trimmed).ok()
        } else {
            None
        };

        outcomes.push(BatchStepOutcome {
            id: step.id.clone(),
            tool: step.tool.clone(),
            ok: resp.ok,
            result: parsed_result.clone(),
            error: String::new(),
            image_count: step_image_count,
        });

        if !resp.ok {
            let err_msg = parsed_result
                .as_ref()
                .and_then(|v| v.get("error"))
                .and_then(JsonValue::as_str)
                .filter(|s| !s.is_empty())
                .map(|msg| format!("step {i} ({}): {msg}", step.tool))
                .unwrap_or_else(|| format!("step {i} ({}) failed", step.tool));
            return batch_failure_response(&err_msg, i, outcomes, all_images);
        }

        if !step.id.is_empty() {
            results_by_id.insert(
                step.id,
                json!({
                    "ok": resp.ok,
                    "result": parsed_result.unwrap_or(JsonValue::Null),
                }),
            );
        }
    }

    let payload = json!({
        "ok": true,
        "steps": outcomes,
        "image_count": all_images.len(),
    });
    InvokeToolResponse {
        ok: true,
        result_json: serde_json::to_string(&payload).unwrap_or_default(),
        images: all_images,
        job_id: String::new(),
    }
}

fn batch_failure_response(
    err_msg: &str,
    failed_step: usize,
    outcomes: Vec<BatchStepOutcome>,
    images: Vec<ImagePng>,
) -> InvokeToolResponse {
    let payload = json!({
        "ok": false,
        "error": err_msg,
        "failed_step": failed_step,
        "steps": outcomes,
        "image_count": images.len(),
    });
    InvokeToolResponse {
        ok: false,
        result_json: serde_json::to_string(&payload).unwrap_or_default(),
        images,
        job_id: String::new(),
    }
}

/// Recursively replaces `{"$from": "<expr>"}` objects with values resolved from
/// earlier step outputs.
pub fn substitute_from_refs(
    val: &JsonValue,
    results_by_id: &HashMap<String, JsonValue>,
) -> Result<JsonValue, String> {
    match val {
        JsonValue::Object(map) => {
            if map.len() == 1
                && let Some(raw_expr) = map.get("$from")
            {
                let Some(expr) = raw_expr.as_str().map(str::trim).filter(|s| !s.is_empty()) else {
                    return Err("$from must be a non-empty string".to_owned());
                };
                return resolve_from_path(expr, results_by_id);
            }
            let mut out = Map::with_capacity(map.len());
            for (k, child) in map {
                out.insert(k.clone(), substitute_from_refs(child, results_by_id)?);
            }
            Ok(JsonValue::Object(out))
        }
        JsonValue::Array(arr) => {
            let mut out = Vec::with_capacity(arr.len());
            for child in arr {
                out.push(substitute_from_refs(child, results_by_id)?);
            }
            Ok(JsonValue::Array(out))
        }
        other => Ok(other.clone()),
    }
}

/// Resolves both dot-separated paths (`"a.result.nodes.0.uid"`) and RFC 6901
/// JSON Pointer paths (`"/a/result/nodes/0/uid"`).
pub fn resolve_from_path(
    expr: &str,
    results_by_id: &HashMap<String, JsonValue>,
) -> Result<JsonValue, String> {
    let trimmed = expr.trim();
    let parts: Vec<String> = if let Some(rest) = trimmed.strip_prefix('/') {
        rest.split('/')
            .map(|p| p.replace("~1", "/").replace("~0", "~"))
            .collect()
    } else {
        trimmed.split('.').map(ToOwned::to_owned).collect()
    };

    if parts.is_empty() || parts[0].is_empty() {
        return Err(format!("invalid $from path \"{expr}\""));
    }

    let step_id = &parts[0];
    let mut cur = results_by_id
        .get(step_id)
        .ok_or_else(|| format!("$from \"{expr}\": unknown step id \"{step_id}\""))?;

    for seg in &parts[1..] {
        match cur {
            JsonValue::Object(map) => {
                cur = map
                    .get(seg)
                    .ok_or_else(|| format!("$from \"{expr}\": missing key \"{seg}\""))?;
            }
            JsonValue::Array(arr) => {
                let idx = seg.parse::<usize>().map_err(|_| {
                    format!(
                        "$from \"{expr}\": invalid array index \"{seg}\" (len={})",
                        arr.len()
                    )
                })?;
                cur = arr.get(idx).ok_or_else(|| {
                    format!(
                        "$from \"{expr}\": invalid array index \"{seg}\" (len={})",
                        arr.len()
                    )
                })?;
            }
            other => {
                return Err(format!(
                    "$from \"{expr}\": cannot traverse \"{seg}\" on {}",
                    json_type_name(other)
                ));
            }
        }
    }

    Ok(cur.clone())
}

fn json_type_name(v: &JsonValue) -> &'static str {
    match v {
        JsonValue::Null => "null",
        JsonValue::Bool(_) => "bool",
        JsonValue::Number(_) => "number",
        JsonValue::String(_) => "string",
        JsonValue::Array(_) => "array",
        JsonValue::Object(_) => "object",
    }
}
