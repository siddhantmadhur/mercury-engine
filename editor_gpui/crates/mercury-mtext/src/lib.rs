// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Mercury `mtext` (TOML format 2) parser, writer, and `Value` data model.
//!
//! Matches C++ `Mercury::mtext` (`mercury/serialization/mtext.{h,cc}`) semantics
//! for `.mproj`, `.mmap`, `.mprefab`, `.masset`, `.manim`, `.minput`, `.mimport`,
//! and `.mschema` files.

mod document;
mod parser;
mod value;
mod writer;

use std::fmt;
use std::fs;
use std::io::Write as _;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

pub use document::{
    Document, KeyIssue, KeyIssueKind, KeySpec, Property, PropertyList, Section,
    accept_misplaced_keys, check_keys, find_key, get_bool_key, get_float_key, get_int_key,
    get_string_key,
};
pub use glam::{Quat, Vec2, Vec3, Vec4};
pub use parser::{parse, parse_value};
pub use value::{Color, Value};
pub use writer::{write, write_value, write_with_editor_version};

/// The `mtext` format version supported by this parser and writer.
pub const CURRENT_FORMAT: i64 = 2;

/// Default `editor_version` written into headers (matches `MERCURY_VERSION_STRING`).
pub const DEFAULT_EDITOR_VERSION: &str = env!("CARGO_PKG_VERSION");

/// Error returned when parsing `mtext` source text fails.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParseError {
    pub line: usize,
    pub column: usize,
    pub message: String,
}

impl fmt::Display for ParseError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}:{}: {}", self.line, self.column, self.message)
    }
}

impl std::error::Error for ParseError {}

/// Error returned by file-level `mtext` load/save operations.
#[derive(Debug, thiserror::Error)]
pub enum MtextError {
    #[error("I/O error for {path}: {source}")]
    Io {
        path: PathBuf,
        #[source]
        source: std::io::Error,
    },
    #[error("{path}:{error}")]
    Parse { path: PathBuf, error: ParseError },
}

/// Loads and parses an `mtext` file from disk.
pub fn load_file(path: impl AsRef<Path>) -> Result<Document, MtextError> {
    let path = path.as_ref();
    let text = fs::read_to_string(path).map_err(|source| MtextError::Io {
        path: path.to_path_buf(),
        source,
    })?;
    parse(&text).map_err(|error| MtextError::Parse {
        path: path.to_path_buf(),
        error,
    })
}

/// Atomically writes `document` to `path` via a sibling temporary file + rename.
pub fn save_file(path: impl AsRef<Path>, document: &Document) -> Result<(), MtextError> {
    let path = path.as_ref();
    let content = write(document);
    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    if !parent.as_os_str().is_empty() {
        fs::create_dir_all(parent).map_err(|source| MtextError::Io {
            path: parent.to_path_buf(),
            source,
        })?;
    }
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let file_name = path
        .file_name()
        .and_then(|n| n.to_str())
        .unwrap_or("mtext");
    let tmp_path = parent.join(format!(".{file_name}.{}.{stamp}.tmp", std::process::id()));

    let write_res = (|| -> std::io::Result<()> {
        let mut file = fs::File::create(&tmp_path)?;
        file.write_all(content.as_bytes())?;
        file.sync_all()?;
        Ok(())
    })();

    if let Err(source) = write_res {
        let _ = fs::remove_file(&tmp_path);
        return Err(MtextError::Io {
            path: tmp_path,
            source,
        });
    }

    fs::rename(&tmp_path, path).map_err(|source| {
        let _ = fs::remove_file(&tmp_path);
        MtextError::Io {
            path: path.to_path_buf(),
            source,
        }
    })
}
