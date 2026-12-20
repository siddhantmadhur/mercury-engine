// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Incremental content-hashed asset cooker, file watcher, and `.mpk` pack integration.

use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, OnceLock};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::time::{Duration, Instant, SystemTime};

use mercury_fbs::fnv1a_64;
use mercury_mpack::{
    CompressionLevel, CompressionMode, GAME_PACK_NAME, PackWriter, WriteOptions, WriteReport,
};
use walkdir::WalkDir;

use crate::error::{CookError, Result};
use crate::manifest::{
    AssetKind, COOKER_VERSION, CookManifest, ManifestEntry, TargetProfile, blake3_hex,
    hash_file_blake3, hash_import_settings, normalize_rel_path, strip_res_prefix, to_res_path,
    write_bytes_atomic,
};
use crate::tier1::{cook_animator, cook_asset, cook_input_actions, cook_map, cook_project};
use crate::tier2::{cook_uss, cook_uxml};
use crate::tier3::{cook_audio, cook_model, cook_texture};

const SKIP_DIRS: &[&str] = &[
    ".git",
    ".mercury",
    ".vscode",
    ".idea",
    "build",
    "Build",
    "builds",
    "Builds",
    "target",
    "node_modules",
    "Source",
    "Tests",
];

/// Options controlling project cooking.
#[derive(Debug, Clone)]
pub struct CookOptions {
    /// Root directory of the Mercury project (containing `<name>.mproj`).
    pub project_dir: PathBuf,
    /// Target profile (`desktop` or `web`).
    pub profile: TargetProfile,
    /// Optional override for the cooked cache directory.
    /// Defaults to `<project_dir>/.mercury/cooked/<profile>`.
    pub cache_dir: Option<PathBuf>,
    /// Optional explicit path to `mercury_model_cook`.
    pub model_cook_bin: Option<PathBuf>,
    /// Ignore cache hits and force re-cooking every asset.
    pub force_recook: bool,
    /// Suppress non-error progress output.
    pub quiet: bool,
    /// Skip files and directories matched by `<project>/.gitignore` and `<project>/.mercuryignore`.
    pub respect_gitignore: bool,
    /// When true, record individual asset cook failures in `CookReport::failed_assets`
    /// and keep cooking the rest of the project (plus persist `manifest.json`).
    pub continue_on_error: bool,
}

impl CookOptions {
    pub fn new(project_dir: impl Into<PathBuf>, profile: TargetProfile) -> Self {
        Self {
            project_dir: project_dir.into(),
            profile,
            cache_dir: None,
            model_cook_bin: None,
            force_recook: false,
            quiet: false,
            respect_gitignore: true,
            continue_on_error: false,
        }
    }

    /// Returns the resolved cooked cache directory (`<project>/.mercury/cooked/<profile>` by default).
    pub fn resolved_cache_dir(&self) -> PathBuf {
        self.cache_dir.clone().unwrap_or_else(|| {
            self.project_dir
                .join(".mercury")
                .join("cooked")
                .join(self.profile.as_str())
        })
    }
}

/// Summary returned by [`cook_project_dir`].
#[derive(Debug, Clone)]
pub struct CookReport {
    pub profile: TargetProfile,
    pub cache_dir: PathBuf,
    pub total_assets: usize,
    pub cooked: usize,
    pub skipped: usize,
    pub removed: usize,
    pub elapsed_ms: f64,
    pub cooked_paths: Vec<String>,
    /// Per-asset failures collected when `CookOptions::continue_on_error` is true.
    pub failed_assets: Vec<(String, String)>,
    pub manifest: CookManifest,
}

/// Options controlling `--pack <out_dir>` `.mpk` v2 packaging.
#[derive(Clone)]
pub struct PackCookedOptions {
    pub pack_name: String,
    pub strip_paths: bool,
    pub encrypt_key: Option<[u8; 32]>,
    pub compression_mode: CompressionMode,
    pub compression_level: CompressionLevel,
}

impl std::fmt::Debug for PackCookedOptions {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("PackCookedOptions")
            .field("pack_name", &self.pack_name)
            .field("strip_paths", &self.strip_paths)
            .field(
                "encrypt_key",
                &self.encrypt_key.as_ref().map(|_| "[REDACTED]"),
            )
            .field("compression_mode", &self.compression_mode)
            .field("compression_level", &self.compression_level)
            .finish()
    }
}

impl Default for PackCookedOptions {
    fn default() -> Self {
        Self {
            pack_name: GAME_PACK_NAME.to_owned(),
            strip_paths: false,
            encrypt_key: None,
            compression_mode: CompressionMode::ZstdSolid,
            compression_level: CompressionLevel::Balanced,
        }
    }
}

/// Parses a 64-hex-character encryption key into a 32-byte ChaCha20 key.
pub fn parse_encrypt_key_hex(hex_str: &str) -> Result<[u8; 32]> {
    let trimmed = hex_str.trim().strip_prefix("0x").unwrap_or(hex_str.trim());
    let decoded = hex::decode(trimmed)
        .map_err(|e| CookError::InvalidEncryptKey(format!("invalid hex: {e}")))?;
    if decoded.len() != 32 {
        return Err(CookError::InvalidEncryptKey(format!(
            "expected 64 hex chars (32 bytes), got {} bytes",
            decoded.len()
        )));
    }
    let mut key = [0u8; 32];
    key.copy_from_slice(&decoded);
    Ok(key)
}

#[derive(Debug, Clone)]
struct DiscoveredAsset {
    abs_path: PathBuf,
    rel_path: String,
    res_path: String,
    kind: AssetKind,
}

fn should_skip_dir(name: &str) -> bool {
    name.starts_with('.') || SKIP_DIRS.contains(&name)
}

#[derive(Debug, Clone)]
struct IgnoreRule {
    pattern: String,
    dir_only: bool,
    anchored: bool,
    negated: bool,
}

#[derive(Debug, Default, Clone)]
struct IgnoreRules {
    rules: Vec<IgnoreRule>,
}

fn glob_match_segments(pat: &[u8], text: &[u8], cross_slash: bool) -> bool {
    let (mut pi, mut ti) = (0usize, 0usize);
    let mut star_pi: Option<usize> = None;
    let mut star_ti = 0usize;

    while ti < text.len() {
        if pi < pat.len() && pat[pi] == b'*' {
            if pi + 1 < pat.len() && pat[pi + 1] == b'*' {
                // `**` matches across slashes
                let mut next_pi = pi + 2;
                if next_pi < pat.len() && pat[next_pi] == b'/' {
                    next_pi += 1;
                }
                for k in ti..=text.len() {
                    if glob_match_segments(&pat[next_pi..], &text[k..], cross_slash) {
                        return true;
                    }
                }
                return false;
            }
            star_pi = Some(pi);
            star_ti = ti;
            pi += 1;
        } else if pi < pat.len()
            && (pat[pi] == b'?' && (cross_slash || text[ti] != b'/') || pat[pi] == text[ti])
        {
            pi += 1;
            ti += 1;
        } else if let Some(sp) = star_pi {
            if !cross_slash && text[star_ti] == b'/' {
                return false;
            }
            star_ti += 1;
            ti = star_ti;
            pi = sp + 1;
        } else {
            return false;
        }
    }

    while pi < pat.len() && pat[pi] == b'*' {
        pi += 1;
    }
    pi == pat.len()
}

impl IgnoreRules {
    fn load(project_root: &Path) -> Self {
        let mut out = Self::default();
        for name in [".gitignore", ".mercuryignore"] {
            let path = project_root.join(name);
            if let Ok(text) = fs::read_to_string(&path) {
                out.parse_text(&text);
            }
        }
        out
    }

    fn parse_text(&mut self, text: &str) {
        for raw_line in text.lines() {
            let line = raw_line.trim_end_matches('\r');
            let trimmed = line.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            let (negated, rest) = if let Some(r) = trimmed.strip_prefix('!') {
                (true, r)
            } else {
                (false, trimmed)
            };
            let rest = rest.trim_start_matches("./");
            let (dir_only, rest) = if let Some(r) = rest.strip_suffix('/') {
                (true, r)
            } else {
                (false, rest)
            };
            let (leading_slash, rest) = if let Some(r) = rest.strip_prefix('/') {
                (true, r)
            } else {
                (false, rest)
            };
            if rest.is_empty() {
                continue;
            }
            let anchored = leading_slash || rest.contains('/');
            self.rules.push(IgnoreRule {
                pattern: rest.replace('\\', "/"),
                dir_only,
                anchored,
                negated,
            });
        }
    }

    fn is_ignored(&self, rel_path: &str, is_dir: bool) -> bool {
        if self.rules.is_empty() || rel_path.is_empty() {
            return false;
        }
        let basename = rel_path.rsplit('/').next().unwrap_or(rel_path);
        let mut ignored = false;
        for rule in &self.rules {
            if rule.dir_only && !is_dir {
                continue;
            }
            let matched = if rule.anchored {
                glob_match_segments(rule.pattern.as_bytes(), rel_path.as_bytes(), false)
            } else {
                glob_match_segments(rule.pattern.as_bytes(), basename.as_bytes(), false)
            };
            if matched {
                ignored = !rule.negated;
            }
        }
        ignored
    }

    fn can_prune_dir(&self, rel_path: &str) -> bool {
        // Per gitignore semantics, files inside an excluded directory cannot be
        // re-included, so pruning any ignored directory is exact and avoids
        // traversing massive ignored trees (e.g. `private/`, `Builds/`).
        self.is_ignored(rel_path, true)
    }
}

fn rel_path_string(project_root: &Path, path: &Path) -> Option<String> {
    let rel = path.strip_prefix(project_root).ok()?;
    Some(normalize_rel_path(
        &rel.components()
            .map(|c| c.as_os_str().to_string_lossy())
            .collect::<Vec<_>>()
            .join("/"),
    ))
}

fn discover_assets(project_root: &Path, respect_gitignore: bool) -> Result<Vec<DiscoveredAsset>> {
    let ignore = if respect_gitignore {
        IgnoreRules::load(project_root)
    } else {
        IgnoreRules::default()
    };
    let mut assets = Vec::new();
    let walker = WalkDir::new(project_root)
        .follow_links(false)
        .into_iter()
        .filter_entry(|e| {
            if e.depth() == 0 {
                return true;
            }
            if e.file_type().is_dir() {
                let name = e.file_name().to_string_lossy();
                if should_skip_dir(&name) {
                    return false;
                }
                if respect_gitignore
                    && let Some(rel) = rel_path_string(project_root, e.path())
                    && ignore.can_prune_dir(&rel)
                {
                    return false;
                }
            }
            true
        });

    for entry in walker {
        let entry = entry.map_err(|e| CookError::Io {
            path: project_root.to_path_buf(),
            source: std::io::Error::other(e.to_string()),
        })?;
        if !entry.file_type().is_file() {
            continue;
        }
        let path = entry.path();
        let Some(kind) = AssetKind::from_path(path) else {
            continue;
        };
        let rel = path.strip_prefix(project_root).map_err(|e| CookError::Io {
            path: path.to_path_buf(),
            source: std::io::Error::other(e.to_string()),
        })?;
        let rel_str = normalize_rel_path(
            &rel.components()
                .map(|c| c.as_os_str().to_string_lossy())
                .collect::<Vec<_>>()
                .join("/"),
        );
        if respect_gitignore {
            // Check file and every ancestor directory against ignore rules.
            let mut ancestor_ignored = false;
            let mut cur = String::new();
            let parts: Vec<&str> = rel_str.split('/').collect();
            for part in &parts[..parts.len().saturating_sub(1)] {
                if !cur.is_empty() {
                    cur.push('/');
                }
                cur.push_str(part);
                if ignore.is_ignored(&cur, true) {
                    ancestor_ignored = true;
                }
            }
            if ancestor_ignored || ignore.is_ignored(&rel_str, false) {
                continue;
            }
        }
        let res_path = to_res_path(&rel_str);
        assets.push(DiscoveredAsset {
            abs_path: path.to_path_buf(),
            rel_path: rel_str,
            res_path,
            kind,
        });
    }

    // Deterministic order so manifest & pack builds are reproducible.
    assets.sort_by(|a, b| a.rel_path.cmp(&b.rel_path));
    Ok(assets)
}

fn resolve_dep_path(project_root: &Path, dep_res: &str) -> Option<PathBuf> {
    let rel = strip_res_prefix(dep_res);
    if rel.is_empty() || rel.split('/').any(|p| p == "..") {
        return None;
    }
    let full = project_root.join(rel);
    full.is_file().then_some(full)
}

fn compute_dependency_hashes(
    project_root: &Path,
    deps: &[String],
    hash_cache: &mut BTreeMap<String, Option<String>>,
) -> BTreeMap<String, String> {
    let mut out = BTreeMap::new();
    for dep in deps {
        let hash_opt = hash_cache
            .entry(dep.clone())
            .or_insert_with(|| {
                let p = resolve_dep_path(project_root, dep)?;
                hash_file_blake3(&p).ok()
            })
            .clone();
        if let Some(h) = hash_opt {
            out.insert(dep.clone(), h);
        }
    }
    out
}

fn is_entry_up_to_date(
    entry: &ManifestEntry,
    source_blake3: &str,
    import_settings_hash: &str,
    profile: TargetProfile,
    cache_dir: &Path,
    project_root: &Path,
    dep_hash_cache: &mut BTreeMap<String, Option<String>>,
) -> bool {
    if entry.cooker_version != COOKER_VERSION
        || entry.target_profile != profile
        || entry.source_blake3 != source_blake3
        || entry.import_settings_hash != import_settings_hash
    {
        return false;
    }

    let cooked_file = cache_dir.join(&entry.cooked_path);
    if !cooked_file.is_file() {
        return false;
    }

    // Every recorded dependency must still exist and match its BLAKE3 hash.
    for (dep_res, recorded_hash) in &entry.dependency_hashes {
        let current = dep_hash_cache
            .entry(dep_res.clone())
            .or_insert_with(|| {
                let p = resolve_dep_path(project_root, dep_res)?;
                hash_file_blake3(&p).ok()
            })
            .as_deref();
        if current != Some(recorded_hash.as_str()) {
            return false;
        }
    }

    true
}

fn cache_dir_cook_lock(cache_dir: &Path) -> Arc<Mutex<()>> {
    static LOCKS: OnceLock<Mutex<HashMap<PathBuf, Arc<Mutex<()>>>>> = OnceLock::new();
    let key = fs::canonicalize(cache_dir).unwrap_or_else(|_| cache_dir.to_path_buf());
    let map = LOCKS.get_or_init(|| Mutex::new(HashMap::new()));
    let mut guard = map.lock().unwrap_or_else(|e| e.into_inner());
    Arc::clone(
        guard
            .entry(key)
            .or_insert_with(|| Arc::new(Mutex::new(()))),
    )
}

/// Cooks an entire Mercury project incrementally into `<project>/.mercury/cooked/<profile>/`.
///
/// Unchanged assets (matching source BLAKE3, `.mimport` BLAKE3, cooker version, target profile,
/// and all transitive dependency BLAKE3 hashes) are skipped completely.
pub fn cook_project_dir(options: &CookOptions) -> Result<CookReport> {
    let started = Instant::now();
    let project_root = &options.project_dir;
    if !project_root.is_dir() {
        return Err(CookError::Io {
            path: project_root.to_path_buf(),
            source: std::io::Error::new(
                std::io::ErrorKind::NotFound,
                "project directory does not exist",
            ),
        });
    }

    let cache_dir = options.resolved_cache_dir();
    fs::create_dir_all(&cache_dir).map_err(|source| CookError::Io {
        path: cache_dir.clone(),
        source,
    })?;
    let _cook_lock = cache_dir_cook_lock(&cache_dir);
    let _cook_guard = _cook_lock.lock().unwrap_or_else(|e| e.into_inner());

    let manifest_path = cache_dir.join("manifest.json");
    let manifest_existed = manifest_path.is_file();
    let mut manifest = if options.force_recook {
        CookManifest::new(options.profile)
    } else {
        CookManifest::load_or_default(&manifest_path, options.profile)
    };

    let discovered = discover_assets(project_root, options.respect_gitignore)?;
    let live_res_paths: BTreeSet<String> = discovered.iter().map(|a| a.res_path.clone()).collect();

    // Prune stale entries for deleted source assets.
    let stale_keys: Vec<String> = manifest
        .entries
        .keys()
        .filter(|k| !live_res_paths.contains(*k))
        .cloned()
        .collect();
    let mut removed = 0usize;
    for key in stale_keys {
        if let Some(old) = manifest.entries.remove(&key) {
            let stale_file = cache_dir.join(&old.cooked_path);
            let _ = fs::remove_file(&stale_file);
            removed += 1;
        }
    }

    struct PendingCook {
        asset: DiscoveredAsset,
        source_bytes: Vec<u8>,
        source_blake3: String,
        import_settings_hash: String,
    }

    struct CookedItem {
        asset: DiscoveredAsset,
        source_blake3: String,
        import_settings_hash: String,
        cooked_rel: String,
        dependencies: Vec<String>,
        audio_meta: Option<crate::manifest::AudioMetadata>,
        texture_meta: Option<crate::manifest::TextureMetadata>,
        cooked_size: u64,
    }

    let mut dep_hash_cache: BTreeMap<String, Option<String>> = BTreeMap::new();
    let mut skipped = 0usize;
    let mut pending_fast: Vec<PendingCook> = Vec::new();
    let mut pending_models: Vec<PendingCook> = Vec::new();

    for asset in &discovered {
        let source_bytes = fs::read(&asset.abs_path).map_err(|source| CookError::Io {
            path: asset.abs_path.clone(),
            source,
        })?;
        let source_blake3 = blake3_hex(&source_bytes);
        dep_hash_cache.insert(asset.res_path.clone(), Some(source_blake3.clone()));
        let import_settings_hash = hash_import_settings(&asset.abs_path)?;

        if !options.force_recook
            && let Some(existing) = manifest.entries.get(&asset.res_path)
            && is_entry_up_to_date(
                existing,
                &source_blake3,
                &import_settings_hash,
                options.profile,
                &cache_dir,
                project_root,
                &mut dep_hash_cache,
            )
        {
            skipped += 1;
            continue;
        }

        let item = PendingCook {
            asset: asset.clone(),
            source_bytes,
            source_blake3,
            import_settings_hash,
        };
        if asset.kind == AssetKind::Model {
            pending_models.push(item);
        } else {
            pending_fast.push(item);
        }
    }

    // Cook Tier 1/2/Textures/Audio/Fonts/SVGs first (fast, in-process), then
    // 3D Models (subprocesses), parallelized across available CPU cores.
    let mut all_pending = pending_fast;
    all_pending.extend(pending_models);

    let cook_one = |item: PendingCook| -> Result<CookedItem> {
        let PendingCook {
            asset,
            source_bytes,
            source_blake3,
            import_settings_hash,
        } = item;
        let cooked_rel = asset.kind.cooked_rel_path(&asset.rel_path);
        let cooked_abs = cache_dir.join(&cooked_rel);
        let mut dependencies: Vec<String> = Vec::new();
        let mut audio_meta = None;
        let mut texture_meta = None;
        let cooked_size: u64;

        match asset.kind {
            AssetKind::Project => {
                let text = String::from_utf8(source_bytes).map_err(|e| CookError::InvalidAsset {
                    kind: "project",
                    path: asset.abs_path.clone(),
                    message: format!("invalid UTF-8: {e}"),
                })?;
                let bytes = cook_project(&text, &asset.abs_path)?;
                cooked_size = bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &bytes)?;
            }
            AssetKind::Map | AssetKind::Prefab => {
                let out = cook_map(&asset.abs_path, project_root)?;
                dependencies = out.prefab_dependencies;
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::Asset => {
                let text = String::from_utf8(source_bytes).map_err(|e| CookError::InvalidAsset {
                    kind: "masset",
                    path: asset.abs_path.clone(),
                    message: format!("invalid UTF-8: {e}"),
                })?;
                let out = cook_asset(&text, &asset.res_path, &asset.abs_path)?;
                dependencies = out.dependencies;
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::Animator => {
                let text = String::from_utf8(source_bytes).map_err(|e| CookError::InvalidAsset {
                    kind: "manim",
                    path: asset.abs_path.clone(),
                    message: format!("invalid UTF-8: {e}"),
                })?;
                let out = cook_animator(&text, &asset.abs_path)?;
                if let Some(m) = out.model_dependency {
                    dependencies.push(m);
                }
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::InputActions => {
                let text = String::from_utf8(source_bytes).map_err(|e| CookError::InvalidAsset {
                    kind: "minput",
                    path: asset.abs_path.clone(),
                    message: format!("invalid UTF-8: {e}"),
                })?;
                let bytes = cook_input_actions(&text, &asset.abs_path)?;
                cooked_size = bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &bytes)?;
            }
            AssetKind::Uxml => {
                let text = String::from_utf8(source_bytes).map_err(|e| CookError::UxmlParse {
                    path: asset.abs_path.clone(),
                    message: format!("invalid UTF-8: {e}"),
                })?;
                let out = cook_uxml(&text, &asset.res_path, &asset.abs_path)?;
                dependencies = out.dependencies;
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::Uss => {
                let text = String::from_utf8(source_bytes).map_err(|e| CookError::UssParse {
                    path: asset.abs_path.clone(),
                    message: format!("invalid UTF-8: {e}"),
                })?;
                let out = cook_uss(&text, &asset.res_path, &asset.abs_path)?;
                dependencies = out.imports;
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::Texture => {
                let out = cook_texture(&asset.abs_path)?;
                texture_meta = Some(out.metadata);
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::Audio => {
                let out = cook_audio(&asset.abs_path)?;
                audio_meta = Some(out.metadata);
                cooked_size = out.bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &out.bytes)?;
            }
            AssetKind::Model => {
                let out = cook_model(
                    &asset.abs_path,
                    &cooked_abs,
                    &asset.res_path,
                    project_root,
                    options.model_cook_bin.as_deref(),
                )?;
                dependencies = out.dependencies;
                cooked_size = out.bytes.len() as u64;
            }
            AssetKind::Font | AssetKind::Svg => {
                cooked_size = source_bytes.len() as u64;
                write_bytes_atomic(&cooked_abs, &source_bytes)?;
            }
        }

        Ok(CookedItem {
            asset,
            source_blake3,
            import_settings_hash,
            cooked_rel,
            dependencies,
            audio_meta,
            texture_meta,
            cooked_size,
        })
    };

    let worker_count = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4)
        .min(all_pending.len().max(1));

    let slots: Vec<Mutex<Option<PendingCook>>> = all_pending
        .into_iter()
        .map(|item| Mutex::new(Some(item)))
        .collect();
    let next_idx = AtomicUsize::new(0);
    let abort_flag = AtomicBool::new(false);
    let results: Mutex<Vec<CookedItem>> = Mutex::new(Vec::new());
    let first_err: Mutex<Option<CookError>> = Mutex::new(None);
    let failed_assets: Mutex<Vec<(String, String)>> = Mutex::new(Vec::new());

    if worker_count <= 1 {
        for slot in &slots {
            let Some(item) = slot.lock().unwrap().take() else {
                continue;
            };
            let res_path = item.asset.res_path.clone();
            match cook_one(item) {
                Ok(cooked_item) => results.lock().unwrap().push(cooked_item),
                Err(err) => {
                    if options.continue_on_error {
                        failed_assets.lock().unwrap().push((res_path, err.to_string()));
                    } else {
                        return Err(err);
                    }
                }
            }
        }
    } else {
        std::thread::scope(|scope| {
            for _ in 0..worker_count {
                scope.spawn(|| loop {
                    if abort_flag.load(Ordering::Relaxed) {
                        break;
                    }
                    let idx = next_idx.fetch_add(1, Ordering::Relaxed);
                    if idx >= slots.len() {
                        break;
                    }
                    let Some(item) = slots[idx].lock().unwrap().take() else {
                        continue;
                    };
                    let res_path = item.asset.res_path.clone();
                    match cook_one(item) {
                        Ok(cooked_item) => {
                            results.lock().unwrap().push(cooked_item);
                        }
                        Err(err) => {
                            if options.continue_on_error {
                                failed_assets.lock().unwrap().push((res_path, err.to_string()));
                            } else {
                                let mut slot_err = first_err.lock().unwrap();
                                if slot_err.is_none() {
                                    *slot_err = Some(err);
                                }
                                abort_flag.store(true, Ordering::Relaxed);
                                break;
                            }
                        }
                    }
                });
            }
        });
        if let Some(err) = first_err.into_inner().unwrap() {
            return Err(err);
        }
    }

    let mut cooked_items = results.into_inner().unwrap();
    cooked_items.sort_by(|a, b| a.asset.rel_path.cmp(&b.asset.rel_path));
    let mut failed_list = failed_assets.into_inner().unwrap();
    failed_list.sort_by(|a, b| a.0.cmp(&b.0));

    let mut cooked = 0usize;
    let mut cooked_paths = Vec::with_capacity(cooked_items.len());

    for item in cooked_items {
        // Only track dependency hashes that directly affect the cooked output bytes
        // (e.g. prefabs embedded into .mmap/.mprefab, .mtl files embedded into .obj).
        // For references like .masset -> texture or .uxml -> .uss, the cooked output
        // stores only the ResourceRef path, so we keep `dependencies` for the graph
        // while `dependency_hashes` tracks build-time embedded inputs that require recooking!
        let embedded_deps: &[String] = match item.asset.kind {
            AssetKind::Map | AssetKind::Prefab | AssetKind::Model => &item.dependencies,
            _ => &[],
        };
        let dependency_hashes =
            compute_dependency_hashes(project_root, embedded_deps, &mut dep_hash_cache);

        let entry = ManifestEntry {
            source_path: item.asset.res_path.clone(),
            relative_path: item.asset.rel_path.clone(),
            path_hash: fnv1a_64(item.asset.rel_path.as_bytes()),
            res_path_hash: fnv1a_64(item.asset.res_path.as_bytes()),
            cooked_path: item.cooked_rel.clone(),
            kind: item.asset.kind,
            source_blake3: item.source_blake3,
            import_settings_hash: item.import_settings_hash,
            cooker_version: COOKER_VERSION,
            target_profile: options.profile,
            dependencies: item.dependencies,
            dependency_hashes,
            cooked_size: item.cooked_size,
            audio_meta: item.audio_meta,
            texture_meta: item.texture_meta,
        };
        manifest.entries.insert(item.asset.res_path, entry);
        cooked += 1;
        cooked_paths.push(item.cooked_rel);
    }

    if !manifest_existed || cooked > 0 || removed > 0 || options.force_recook {
        manifest.save(&manifest_path)?;
    } else {
        manifest.rebuild_hash_index();
    }

    Ok(CookReport {
        profile: options.profile,
        cache_dir,
        total_assets: discovered.len(),
        cooked,
        skipped,
        removed,
        elapsed_ms: started.elapsed().as_secs_f64() * 1000.0,
        cooked_paths,
        failed_assets: failed_list,
        manifest,
    })
}

fn is_output_fresh(source: &Path, cooked: &Path) -> bool {
    let (Ok(sm), Ok(dm)) = (fs::metadata(source), fs::metadata(cooked)) else {
        return false;
    };
    if dm.len() == 0 {
        return false;
    }
    let mimport = crate::manifest::mimport_path_for(source);
    if let Ok(im) = fs::metadata(&mimport)
        && let (Ok(it), Ok(dt)) = (im.modified(), dm.modified())
        && it > dt
    {
        return false;
    }
    match (sm.modified(), dm.modified()) {
        (Ok(st), Ok(dt)) => st <= dt,
        _ => false,
    }
}

/// Fast targeted cook for a specific set of `res://...` materials (`.masset`) and external
/// textures (`.png`, `.jpg`, `.jpeg`, `.tga`, `.bmp`, `.webp`) referenced by the active map
/// or inspector edit.
///
/// Any `.masset` in `res_paths` is cooked to `.mbin` if missing/stale, and all texture
/// `res://...` dependencies it references are also cooked to `.ktx2` if missing/stale.
/// Returns the list of `(res_path, cooked_bytes)` pairs newly cooked on this call.
pub fn ensure_cooked_assets_for_res_paths(
    project_root: &Path,
    profile: TargetProfile,
    res_paths: &[String],
) -> Vec<(String, Vec<u8>)> {
    ensure_cooked_assets_for_res_paths_with_models(project_root, profile, res_paths, None)
}

/// Fast targeted cook for a specific set of `res://...` materials (`.masset`), external
/// textures (`.png`, `.jpg`, `.jpeg`, `.tga`, `.bmp`, `.webp`, `.hdr`), and optionally
/// 3D models (`.gltf`, `.glb`, `.obj`, `.fbx`, `.dae`) when `model_cook_bin` is provided.
///
/// For any 3D model cooked here, sibling textures inside the model's directory tree are
/// also cooked first so `--external-textures` references resolve immediately.
pub fn ensure_cooked_assets_for_res_paths_with_models(
    project_root: &Path,
    profile: TargetProfile,
    res_paths: &[String],
    model_cook_bin: Option<&Path>,
) -> Vec<(String, Vec<u8>)> {
    let cache_dir = project_root
        .join(".mercury")
        .join("cooked")
        .join(profile.as_str());

    let mut visited = BTreeSet::new();
    let mut queue: Vec<String> = res_paths.to_vec();
    let mut to_cook_textures: Vec<(String, PathBuf, PathBuf)> = Vec::new();
    let mut to_cook_models: Vec<(String, PathBuf, PathBuf)> = Vec::new();
    let mut newly_cooked: Vec<(String, Vec<u8>)> = Vec::new();

    while let Some(res) = queue.pop() {
        let rel = strip_res_prefix(&res);
        if rel.is_empty() || rel.split('/').any(|p| p == "..") {
            continue;
        }
        let canonical_res = to_res_path(&rel);
        if !visited.insert(canonical_res.clone()) {
            continue;
        }
        let src_abs = project_root.join(&rel);
        if !src_abs.is_file() {
            continue;
        }
        let Some(kind) = AssetKind::from_path(&src_abs) else {
            continue;
        };
        let cooked_abs = cache_dir.join(kind.cooked_rel_path(&rel));

        match kind {
            AssetKind::Asset => {
                let Ok(text) = fs::read_to_string(&src_abs) else {
                    continue;
                };
                let Ok(out) = cook_asset(&text, &canonical_res, &src_abs) else {
                    continue;
                };
                for dep in out.dependencies {
                    queue.push(dep);
                }
                if !is_output_fresh(&src_abs, &cooked_abs)
                    && write_bytes_atomic(&cooked_abs, &out.bytes).is_ok()
                {
                    newly_cooked.push((canonical_res, out.bytes));
                }
            }
            AssetKind::Texture => {
                if !is_output_fresh(&src_abs, &cooked_abs) {
                    to_cook_textures.push((canonical_res, src_abs, cooked_abs));
                }
            }
            AssetKind::Model if model_cook_bin.is_some() => {
                // Ensure sibling textures under the model's folder (e.g. `textures/*.png`)
                // are cooked first so external texture refs resolve immediately.
                if let Some(model_dir) = src_abs.parent() {
                    for entry in WalkDir::new(model_dir).max_depth(3).into_iter().flatten() {
                        if entry.file_type().is_file()
                            && AssetKind::from_path(entry.path()) == Some(AssetKind::Texture)
                            && let Some(tex_rel) = rel_path_string(project_root, entry.path())
                        {
                            queue.push(to_res_path(&tex_rel));
                        }
                    }
                }
                if !is_output_fresh(&src_abs, &cooked_abs) {
                    to_cook_models.push((canonical_res, src_abs, cooked_abs));
                }
            }
            _ => {}
        }
    }

    if !to_cook_textures.is_empty() {
        let worker_count = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4)
            .min(to_cook_textures.len());
        let next_idx = AtomicUsize::new(0);
        let tex_out: Mutex<Vec<(String, Vec<u8>)>> = Mutex::new(Vec::new());

        if worker_count <= 1 {
            for (res, src_abs, cooked_abs) in &to_cook_textures {
                if let Ok(out) = cook_texture(src_abs)
                    && write_bytes_atomic(cooked_abs, &out.bytes).is_ok()
                {
                    tex_out.lock().unwrap().push((res.clone(), out.bytes));
                }
            }
        } else {
            std::thread::scope(|scope| {
                for _ in 0..worker_count {
                    scope.spawn(|| loop {
                        let idx = next_idx.fetch_add(1, Ordering::Relaxed);
                        if idx >= to_cook_textures.len() {
                            break;
                        }
                        let (res, src_abs, cooked_abs) = &to_cook_textures[idx];
                        if let Ok(out) = cook_texture(src_abs)
                            && write_bytes_atomic(cooked_abs, &out.bytes).is_ok()
                        {
                            tex_out.lock().unwrap().push((res.clone(), out.bytes));
                        }
                    });
                }
            });
        }
        newly_cooked.extend(tex_out.into_inner().unwrap());
    }

    if let Some(model_bin) = model_cook_bin {
        for (res, src_abs, cooked_abs) in &to_cook_models {
            if let Ok(out) = cook_model(src_abs, cooked_abs, res, project_root, Some(model_bin)) {
                newly_cooked.push((res.clone(), out.bytes));
            }
        }
    }

    newly_cooked
}

/// Packs all cooked assets recorded in `<cache_dir>/manifest.json` into `<out_dir>/<pack_name>.mpk`
/// + `<out_dir>/<pack_name>.mindex` via `mercury-mpack`.
pub fn pack_cooked_dir(
    cache_dir: &Path,
    out_dir: &Path,
    options: &PackCookedOptions,
) -> Result<WriteReport> {
    let manifest_path = cache_dir.join("manifest.json");
    let manifest = CookManifest::load(&manifest_path)?;

    let mut writer = PackWriter::new();
    for entry in manifest.entries.values() {
        let abs = cache_dir.join(&entry.cooked_path);
        if !abs.is_file() {
            return Err(CookError::Io {
                path: abs,
                source: std::io::Error::new(
                    std::io::ErrorKind::NotFound,
                    "cooked output listed in manifest is missing",
                ),
            });
        }
        writer.add_file(entry.cooked_path.clone(), abs);
    }

    // Never leak cleartext paths from manifest.json into a `--strip-paths` archive.
    if !options.strip_paths && manifest_path.is_file() {
        writer.add_file("manifest.json", &manifest_path);
    }

    let write_opts = WriteOptions {
        compression_mode: options.compression_mode,
        compression_level: options.compression_level,
        strip_paths: options.strip_paths,
        encrypt_key: options.encrypt_key,
        ..Default::default()
    };

    let report = writer.write(out_dir, &options.pack_name, &write_opts)?;
    Ok(report)
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct FileStamp {
    len: u64,
    modified: Option<SystemTime>,
}

fn snapshot_project_stamps(
    project_root: &Path,
    respect_gitignore: bool,
) -> BTreeMap<PathBuf, FileStamp> {
    let ignore = if respect_gitignore {
        IgnoreRules::load(project_root)
    } else {
        IgnoreRules::default()
    };
    let mut map = BTreeMap::new();
    let walker = WalkDir::new(project_root)
        .follow_links(false)
        .into_iter()
        .filter_entry(|e| {
            if e.depth() == 0 {
                return true;
            }
            if e.file_type().is_dir() {
                if should_skip_dir(&e.file_name().to_string_lossy()) {
                    return false;
                }
                if respect_gitignore
                    && let Some(rel) = rel_path_string(project_root, e.path())
                    && ignore.can_prune_dir(&rel)
                {
                    return false;
                }
            }
            true
        });
    for entry in walker.flatten() {
        if !entry.file_type().is_file() {
            continue;
        }
        let path = entry.path();
        let is_mimport = path
            .extension()
            .and_then(|e| e.to_str())
            .is_some_and(|e| e.eq_ignore_ascii_case("mimport"));
        if AssetKind::from_path(path).is_none() && !is_mimport {
            continue;
        }
        if respect_gitignore
            && let Some(rel) = rel_path_string(project_root, path)
            && ignore.is_ignored(&rel, false)
        {
            continue;
        }
        if let Ok(meta) = entry.metadata() {
            map.insert(
                path.to_path_buf(),
                FileStamp {
                    len: meta.len(),
                    modified: meta.modified().ok(),
                },
            );
        }
    }
    map
}

/// Watches `options.project_dir` and incrementally re-cooks whenever cookable files change.
///
/// Stops cleanly when `stop` becomes `true`. Invokes `on_cook` after the initial cook and every
/// subsequent change cook.
pub fn watch_project_dir<F>(
    options: &CookOptions,
    poll_interval: Duration,
    stop: Arc<AtomicBool>,
    mut on_cook: F,
) -> Result<()>
where
    F: FnMut(Result<CookReport>),
{
    let initial = cook_project_dir(options);
    on_cook(initial);

    let mut prev = snapshot_project_stamps(&options.project_dir, options.respect_gitignore);
    while !stop.load(Ordering::Relaxed) {
        std::thread::sleep(poll_interval);
        if stop.load(Ordering::Relaxed) {
            break;
        }
        let next = snapshot_project_stamps(&options.project_dir, options.respect_gitignore);
        if next != prev {
            prev = next;
            let report = cook_project_dir(options);
            on_cook(report);
        }
    }
    Ok(())
}
