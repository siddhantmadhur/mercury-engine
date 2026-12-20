// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Tier 3 3D model cooking via standalone `mercury_model_cook` CLI.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use mercury_fbs::{cooked_model_buffer_has_identifier, root_as_cooked_model_with_opts};

use crate::error::{CookError, Result};
use crate::manifest::to_res_path;

/// Output of cooking a 3D model into a verified `CookedModel` (`"MMDL"`) FlatBuffers binary.
#[derive(Debug, Clone)]
pub struct CookedModelOutput {
    pub bytes: Vec<u8>,
    /// Sidecar dependencies discovered (e.g. `.mtl` files referenced by `.obj`).
    pub dependencies: Vec<String>,
}

/// Resolves the `mercury_model_cook` binary via:
/// 1. Explicit `override_bin` (`--model-cook <path>`)
/// 2. `MERCURY_MODEL_COOK_BIN` environment variable
/// 3. Sibling of the current executable
/// 4. `PATH` lookup
pub fn resolve_model_cook_bin(override_bin: Option<&Path>) -> Option<PathBuf> {
    if let Some(p) = override_bin
        && p.is_file()
    {
        return Some(p.to_path_buf());
    }

    if let Ok(env_val) = env::var("MERCURY_MODEL_COOK_BIN") {
        let p = PathBuf::from(env_val);
        if p.is_file() {
            return Some(p);
        }
    }

    let bin_name = if cfg!(windows) {
        "mercury_model_cook.exe"
    } else {
        "mercury_model_cook"
    };

    if let Ok(exe) = env::current_exe()
        && let Some(dir) = exe.parent()
    {
        let sibling = dir.join(bin_name);
        if sibling.is_file() {
            return Some(sibling);
        }
    }

    if let Some(path_var) = env::var_os("PATH") {
        for dir in env::split_paths(&path_var) {
            let candidate = dir.join(bin_name);
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }

    None
}

/// Scans an `.obj` file for `mtllib <name>` dependencies relative to `project_root`.
fn scan_obj_mtl_deps(source_path: &Path, project_root: &Path) -> Vec<String> {
    let is_obj = source_path
        .extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| e.eq_ignore_ascii_case("obj"));
    if !is_obj {
        return Vec::new();
    }
    let Ok(text) = fs::read_to_string(source_path) else {
        return Vec::new();
    };
    let parent = source_path.parent().unwrap_or(project_root);
    let mut deps = Vec::new();
    for line in text.lines() {
        let trimmed = line.trim();
        if let Some(rest) = trimmed.strip_prefix("mtllib ") {
            let mtl_rel = rest.trim();
            if mtl_rel.is_empty() {
                continue;
            }
            let mtl_path = parent.join(mtl_rel);
            if mtl_path.is_file()
                && let Ok(rel) = mtl_path.strip_prefix(project_root)
            {
                let rel_str = rel
                    .components()
                    .map(|c| c.as_os_str().to_string_lossy())
                    .collect::<Vec<_>>()
                    .join("/");
                deps.push(to_res_path(&rel_str));
            }
        }
    }
    deps
}

/// Invokes `mercury_model_cook --input <src> --output <dst> --optimize` and verifies the emitted `MMDL` buffer.
pub fn cook_model(
    source_path: &Path,
    output_path: &Path,
    res_path: &str,
    project_root: &Path,
    model_cook_override: Option<&Path>,
) -> Result<CookedModelOutput> {
    let bin = resolve_model_cook_bin(model_cook_override).ok_or_else(|| {
        CookError::ModelCookerUnavailable {
            path: source_path.to_path_buf(),
            hint: "pass --model-cook <path>, set MERCURY_MODEL_COOK_BIN, or place mercury_model_cook on PATH".to_owned(),
        }
    })?;

    if let Some(parent) = output_path.parent() {
        fs::create_dir_all(parent).map_err(|source| CookError::Io {
            path: parent.to_path_buf(),
            source,
        })?;
    }

    let output = Command::new(&bin)
        .arg("--input")
        .arg(source_path)
        .arg("--output")
        .arg(output_path)
        .arg("--optimize")
        .arg("--external-textures")
        .arg("--source-ref")
        .arg(res_path)
        .arg("--allowed-root")
        .arg(project_root)
        .output()
        .map_err(|source| CookError::Io {
            path: bin.clone(),
            source,
        })?;

    if !output.status.success() {
        return Err(CookError::ModelCookFailed {
            path: source_path.to_path_buf(),
            code: output.status.code(),
            stderr: String::from_utf8_lossy(&output.stderr).trim().to_owned(),
        });
    }

    let bytes = fs::read(output_path).map_err(|source| CookError::Io {
        path: output_path.to_path_buf(),
        source,
    })?;

    if !cooked_model_buffer_has_identifier(&bytes) {
        return Err(CookError::FlatBufferVerify {
            kind: "model",
            path: output_path.to_path_buf(),
            message: "missing MMDL file identifier".to_owned(),
        });
    }
    let verify_opts = flatbuffers::VerifierOptions {
        max_tables: 10_000_000,
        ..Default::default()
    };
    root_as_cooked_model_with_opts(&verify_opts, &bytes).map_err(|e| {
        CookError::FlatBufferVerify {
            kind: "model",
            path: output_path.to_path_buf(),
            message: e.to_string(),
        }
    })?;

    let dependencies = scan_obj_mtl_deps(source_path, project_root);

    Ok(CookedModelOutput {
        bytes,
        dependencies,
    })
}
