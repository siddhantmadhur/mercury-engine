// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Mercury offline asset cooker (source text/XML/USS/textures/audio/models -> FlatBuffers, KTX2, & `.mpk`).
//!
//! Covers all 3 asset cooking tiers plus incremental content-hashed caching (`manifest.json`),
//! transitive prefab dependency invalidation, file watching, and `.mpk` v2 archive packaging:
//! - **Tier 1**: `.mproj`, `.mmap`, `.mprefab`, `.masset`, `.manim`, `.minput` -> FlatBuffers `.mbin`
//! - **Tier 2**: `.uxml`, `.uss` -> pre-parsed FlatBuffers `.mbin` (`MUIX` / `MUSS`)
//! - **Tier 3**: Textures -> mipmapped KTX2 v2.0 (`.ktx2`); Audio -> validated stream + metadata;
//!   3D Models -> `mercury_model_cook` (`MMDL`)

pub mod cooker;
pub mod error;
pub mod fbs_util;
pub mod manifest;
pub mod tier1;
pub mod tier2;
pub mod tier3;

pub use cooker::{
    CookOptions, CookReport, PackCookedOptions, cook_project_dir,
    ensure_cooked_assets_for_res_paths, ensure_cooked_assets_for_res_paths_with_models,
    pack_cooked_dir, parse_encrypt_key_hex, watch_project_dir,
};
pub use error::{CookError, Result};
pub use manifest::{
    AssetKind, AudioMetadata, COOKER_VERSION, CookManifest, MANIFEST_SCHEMA_VERSION, ManifestEntry,
    TargetProfile, TextureMetadata, blake3_hex,
};
