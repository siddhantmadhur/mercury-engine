// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use thiserror::Error;

/// Errors produced when writing, opening, reading, or verifying `.mpk` archives.
#[derive(Debug, Error)]
pub enum PackError {
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),

    #[error("invalid pack entry path: {0:?}")]
    InvalidPath(String),

    #[error("duplicate 64-bit path hash 0x{hash:016x} for {first:?} and {second:?}")]
    DuplicatePathHash {
        hash: u64,
        first: String,
        second: String,
    },

    #[error("invalid pack format: {0}")]
    InvalidFormat(String),

    #[error("unsupported pack version: {0}")]
    UnsupportedVersion(u32),

    #[error("integrity verification failed: {0}")]
    IntegrityError(String),

    #[error("archive is encrypted and requires a 32-byte encryption key")]
    EncryptionKeyRequired,

    #[error("invalid encryption key for archive")]
    InvalidEncryptionKey,

    #[error("entry not found: {0}")]
    NotFound(String),

    #[error("pack write cancelled")]
    Cancelled,

    #[error("pack exceeds maximum archive volume count")]
    TooManyArchives,

    #[error("pack exceeds maximum entry count or path string table size")]
    TooManyEntries,
}

pub type Result<T> = std::result::Result<T, PackError>;
