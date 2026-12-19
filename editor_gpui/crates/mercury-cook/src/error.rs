// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::path::PathBuf;

use thiserror::Error;

/// Errors returned by asset cooking, incremental caching, and `.mpk` packing.
#[derive(Debug, Error)]
pub enum CookError {
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },

    #[error("failed to parse mtext {path}: {message}")]
    MtextParse { path: PathBuf, message: String },

    #[error("invalid {kind} asset {path}: {message}")]
    InvalidAsset {
        kind: &'static str,
        path: PathBuf,
        message: String,
    },

    #[error("prefab resolution error in {path}: {message}")]
    PrefabError { path: PathBuf, message: String },

    #[error("failed to parse UXML {path}: {message}")]
    UxmlParse { path: PathBuf, message: String },

    #[error("failed to parse USS {path}: {message}")]
    UssParse { path: PathBuf, message: String },

    #[error("failed to decode texture {path}: {message}")]
    TextureDecode { path: PathBuf, message: String },

    #[error("invalid audio asset {path}: {message}")]
    AudioInvalid { path: PathBuf, message: String },

    #[error("mercury_model_cook binary not found for model {path}: {hint}")]
    ModelCookerUnavailable { path: PathBuf, hint: String },

    #[error("mercury_model_cook failed for {path} (exit {code:?}): {stderr}")]
    ModelCookFailed {
        path: PathBuf,
        code: Option<i32>,
        stderr: String,
    },

    #[error("FlatBuffers verification failed for cooked {kind} {path}: {message}")]
    FlatBufferVerify {
        kind: &'static str,
        path: PathBuf,
        message: String,
    },

    #[error("manifest error at {path}: {message}")]
    Manifest { path: PathBuf, message: String },

    #[error("invalid target profile \"{0}\" (expected \"desktop\" or \"web\")")]
    InvalidProfile(String),

    #[error("invalid encryption key: {0}")]
    InvalidEncryptKey(String),

    #[error("pack error: {0}")]
    Pack(#[from] mercury_mpack::PackError),
}

pub type Result<T> = std::result::Result<T, CookError>;
