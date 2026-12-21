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

use std::sync::atomic::{AtomicU64, Ordering};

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

static COOK_CACHE_HITS: AtomicU64 = AtomicU64::new(0);
static COOK_CACHE_MISSES: AtomicU64 = AtomicU64::new(0);

/// Snapshot of incremental asset cook cache hit/miss counters.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct CookCacheStats {
    pub hits: u64,
    pub misses: u64,
}

impl CookCacheStats {
    pub const fn total(&self) -> u64 {
        self.hits.saturating_add(self.misses)
    }

    /// Cache hit rate in `[0.0, 1.0]` (`0.0` when `total() == 0`).
    pub fn hit_rate(&self) -> f64 {
        let total = self.total();
        if total == 0 {
            0.0
        } else {
            self.hits as f64 / total as f64
        }
    }
}

impl CookReport {
    /// Number of up-to-date assets skipped via the incremental cook cache.
    pub fn cache_hits(&self) -> u64 {
        self.skipped as u64
    }

    /// Number of assets that required re-cooking (cache misses).
    pub fn cache_misses(&self) -> u64 {
        self.cooked as u64
    }

    /// Per-run cook cache hit/miss breakdown.
    pub fn cache_stats(&self) -> CookCacheStats {
        CookCacheStats {
            hits: self.cache_hits(),
            misses: self.cache_misses(),
        }
    }

    /// Per-run cook cache hit rate in `[0.0, 1.0]`.
    pub fn cache_hit_rate(&self) -> f64 {
        self.cache_stats().hit_rate()
    }
}

/// Records incremental cook cache hits and misses into process-wide counters
/// and returns the updated cumulative [`CookCacheStats`].
pub fn record_cook_cache_outcome(hits: u64, misses: u64) -> CookCacheStats {
    let prev_hits = COOK_CACHE_HITS.fetch_add(hits, Ordering::Relaxed);
    let prev_misses = COOK_CACHE_MISSES.fetch_add(misses, Ordering::Relaxed);
    CookCacheStats {
        hits: prev_hits.saturating_add(hits),
        misses: prev_misses.saturating_add(misses),
    }
}

/// Returns cumulative process-wide cook cache hit/miss counters.
pub fn cook_cache_stats() -> CookCacheStats {
    CookCacheStats {
        hits: COOK_CACHE_HITS.load(Ordering::Relaxed),
        misses: COOK_CACHE_MISSES.load(Ordering::Relaxed),
    }
}

/// Resets cumulative process-wide cook cache counters (intended for tests).
pub fn reset_cook_cache_stats() {
    COOK_CACHE_HITS.store(0, Ordering::Relaxed);
    COOK_CACHE_MISSES.store(0, Ordering::Relaxed);
}

#[cfg(test)]
mod cache_counter_tests {
    use super::*;
    use std::path::PathBuf;

    #[test]
    fn cook_cache_stats_computes_hit_rate_and_report_helpers() {
        assert_eq!(CookCacheStats::default().total(), 0);
        assert_eq!(CookCacheStats::default().hit_rate(), 0.0);

        let stats = CookCacheStats { hits: 9, misses: 3 };
        assert_eq!(stats.total(), 12);
        assert!((stats.hit_rate() - 0.75).abs() < 1e-9);

        let report = CookReport {
            profile: TargetProfile::Desktop,
            cache_dir: PathBuf::from(".mercury/cooked/desktop"),
            total_assets: 10,
            cooked: 2,
            skipped: 8,
            removed: 0,
            elapsed_ms: 12.5,
            cooked_paths: Vec::new(),
            failed_assets: Vec::new(),
            manifest: CookManifest::new(TargetProfile::Desktop),
        };
        assert_eq!(report.cache_hits(), 8);
        assert_eq!(report.cache_misses(), 2);
        assert_eq!(report.cache_stats(), CookCacheStats { hits: 8, misses: 2 });
        assert!((report.cache_hit_rate() - 0.8).abs() < 1e-9);

        reset_cook_cache_stats();
        let after_first = record_cook_cache_outcome(report.cache_hits(), report.cache_misses());
        assert_eq!(after_first, CookCacheStats { hits: 8, misses: 2 });
        let after_second = record_cook_cache_outcome(2, 0);
        assert_eq!(after_second, CookCacheStats { hits: 10, misses: 2 });
        assert_eq!(cook_cache_stats(), CookCacheStats { hits: 10, misses: 2 });
    }
}
