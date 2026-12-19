// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Release build orchestration, asset cooking & `.mpk` v2 packaging, Web/Linux/macOS staging.
//!
//! Mirrors C++ `editor/release_build.{h,cc}` upgraded to cook assets via `mercury-cook`
//! and write `game.mpk` / `engine.mpk` via `mercury-mpack::PackWriter` (with optional
//! `strip_paths` and ChaCha20 `encrypt_key`).

use std::fs;
use std::io::Read;
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use mercury_cook::{CookOptions, TargetProfile, cook_project_dir};
use mercury_mpack::{
    CompressionLevel, CompressionMode, ENGINE_MATERIAL_FOLDER, ENGINE_PACK_NAME, ENGINE_UI_FOLDER,
    EXTENSION as MPK_EXT, GAME_PACK_NAME, INDEX_EXTENSION as MINDEX_EXT, LEGACY_EXTENSION,
    PackWriter, WriteOptions, archive_path,
};
use serde::{Deserialize, Serialize};
use walkdir::WalkDir;

use crate::cmake_build::{
    self, ManagedProcess, run_command_streaming,
};
use crate::fs_util::{
    bundle_resources_dir, copy_file_atomic, engine_material_dir, engine_sdk_dir,
    engine_ui_resource_dir, engine_web_material_dir, engine_web_player_dir,
    engine_web_template_dir, ensure_project_build_dir, executable_dir, lexically_normal,
    lexically_relative, to_generic_string, weakly_canonical, write_file_atomic,
};
use crate::pack_dependencies::collect_referenced_project_files;
use crate::play_session::PlaySession;
use crate::project::ProjectFile;
use crate::scaffold::{ensure_project_cmake_lists, refresh_project_compile_commands};
use crate::trust::ProjectTrust;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ReleaseTarget {
    MacOS,
    Linux,
    Web,
}

impl ReleaseTarget {
    pub const fn default_host() -> Self {
        #[cfg(target_os = "macos")]
        {
            Self::MacOS
        }
        #[cfg(not(target_os = "macos"))]
        {
            Self::Linux
        }
    }

    pub const fn slug(self) -> &'static str {
        match self {
            Self::MacOS => "macos",
            Self::Linux => "linux",
            Self::Web => "web",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::MacOS => "macOS",
            Self::Linux => "Linux",
            Self::Web => "Web (WebAssembly)",
        }
    }

    pub const fn cook_profile(self) -> TargetProfile {
        match self {
            Self::Web => TargetProfile::Web,
            Self::MacOS | Self::Linux => TargetProfile::Desktop,
        }
    }

    pub fn from_slug(s: &str) -> Self {
        match s {
            "linux" => Self::Linux,
            "web" => Self::Web,
            "macos" => Self::MacOS,
            _ => Self::default_host(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReleaseBuildState {
    Idle,
    Building,
    Packing,
}

#[derive(Debug, Clone, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct PackageMetadata {
    pub title: String,
    pub publisher: String,
    pub version: String,
    pub bundle_id: String,
    pub description: String,
    pub icon_path: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct MacOSOptions {
    pub bundle_name: String,
    pub min_macos: String,
    pub identity: String,
    pub no_sign: bool,
    pub verbose: bool,
}

impl Default for MacOSOptions {
    fn default() -> Self {
        Self {
            bundle_name: String::new(),
            min_macos: "26.0".to_string(),
            identity: "-".to_string(),
            no_sign: false,
            verbose: false,
        }
    }
}

#[derive(Debug, Clone)]
pub struct ReleaseBuildOptions {
    pub target: ReleaseTarget,
    pub max_archive_bytes: u64,
    pub compression: CompressionLevel,
    pub compression_mode: CompressionMode,
    pub pack_all_files: bool,
    pub create_archive: bool,
    pub cook_assets: bool,
    pub strip_paths: bool,
    pub encrypt_key: Option<[u8; 32]>,
    pub metadata: PackageMetadata,
    pub macos: MacOSOptions,
}

impl Default for ReleaseBuildOptions {
    fn default() -> Self {
        Self {
            target: ReleaseTarget::default_host(),
            max_archive_bytes: 0,
            compression: CompressionLevel::Balanced,
            compression_mode: CompressionMode::ZstdSolid,
            pack_all_files: false,
            create_archive: false,
            cook_assets: true,
            strip_paths: false,
            encrypt_key: None,
            metadata: PackageMetadata::default(),
            macos: MacOSOptions::default(),
        }
    }
}

/// UI snapshot payload matching `me_get_build_config_json` / `BuildConfigData`.
#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct BuildConfigSnapshot {
    pub has_project: bool,
    pub target: String,
    pub output_dir: String,
    pub pack_size_mb: i32,
    pub pack_compression: String,
    pub pack_all_files: bool,
    pub create_archive: bool,
    pub title: String,
    pub publisher: String,
    pub version: String,
    pub bundle_id: String,
    pub description: String,
    pub icon_path: String,
    pub render_pipeline: String,
    pub web_supported: bool,
    pub render_aa: String,
    pub render_fsr: bool,
    pub render_fsr_quality: String,
    pub render_scale: f32,
    pub render_fsr_sharpness: f32,
    pub render_gi: bool,
    pub render_sky: bool,
    pub render_ao_bent_normals: bool,
    pub render_contact_shadows: bool,
    pub render_ssct: bool,
    pub render_hq_ao: bool,
    pub game_crash_reporting: bool,
    pub game_sentry_dsn: String,
    pub busy: bool,
}

pub fn build_config_snapshot(
    project: &ProjectFile,
    trust: &ProjectTrust,
    busy: bool,
) -> BuildConfigSnapshot {
    let def_target = ReleaseTarget::default_host();
    let meta = resolve_metadata(project, &PackageMetadata::default());
    BuildConfigSnapshot {
        has_project: true,
        target: def_target.slug().to_string(),
        output_dir: default_output(project, def_target),
        pack_size_mb: trust.pack_size_mb,
        pack_compression: trust.pack_compression.clone(),
        pack_all_files: trust.pack_all_files,
        create_archive: false,
        title: meta.title,
        publisher: meta.publisher,
        version: meta.version,
        bundle_id: meta.bundle_id,
        description: meta.description,
        icon_path: meta.icon_path,
        render_pipeline: project.render_pipeline(),
        web_supported: project.is_web_export_supported(),
        render_aa: project.render_anti_aliasing(),
        render_fsr: project.render_fsr(),
        render_fsr_quality: project.render_fsr_quality(),
        render_scale: project.render_scale(),
        render_fsr_sharpness: project.render_fsr_sharpness(),
        render_gi: project.render_gi_enabled(),
        render_sky: project.render_procedural_sky(),
        render_ao_bent_normals: project.render_ao_bent_normals(),
        render_contact_shadows: project.render_contact_shadows(),
        render_ssct: project.render_ssct(),
        render_hq_ao: project.render_high_quality_ao(),
        game_crash_reporting: project.crash_reporting_enabled(),
        game_sentry_dsn: project.crash_reporting_sentry_dsn(),
        busy,
    }
}

pub fn compression_from_name(name: &str) -> CompressionLevel {
    match name {
        "none" => CompressionLevel::None,
        "fast" => CompressionLevel::Fast,
        "max" => CompressionLevel::Max,
        _ => CompressionLevel::Balanced,
    }
}

/// `"Builds/<project name>-<target>"`, relative to the project root.
pub fn default_output(project: &ProjectFile, target: ReleaseTarget) -> String {
    format!("Builds/{}-{}", project.name(), target.slug())
}

pub fn slugify(text: &str) -> String {
    let mut out = String::new();
    let mut last_dash = true;
    for b in text.bytes() {
        if b.is_ascii_alphanumeric() {
            out.push((b as char).to_ascii_lowercase());
            last_dash = false;
        } else if !last_dash {
            out.push('-');
            last_dash = true;
        }
    }
    while out.ends_with('-') {
        out.pop();
    }
    if out.is_empty() {
        "game".to_string()
    } else {
        out
    }
}

pub fn should_build_before_packing(native: bool, from_bundle: bool, has_checkout: bool) -> bool {
    native || (!from_bundle && has_checkout)
}

pub fn sanitize_bundle_name(text: &str) -> String {
    let mut clean = String::new();
    for ch in text.chars() {
        if (ch as u32) < 0x20 || matches!(ch, '/' | '\\' | ':') {
            clean.push('-');
        } else {
            clean.push(ch);
        }
    }
    let trimmed = clean.trim().trim_start_matches(['.', '-']);
    if trimmed.is_empty() {
        "Game".to_string()
    } else {
        trimmed.to_string()
    }
}

pub fn resolve_metadata(
    project: &ProjectFile,
    overrides: &PackageMetadata,
) -> PackageMetadata {
    let mut title = if !overrides.title.is_empty() {
        overrides.title.clone()
    } else {
        project.package_title()
    };
    if title.is_empty() {
        title = project.name();
    }
    let publisher = if !overrides.publisher.is_empty() {
        overrides.publisher.clone()
    } else {
        project.package_publisher()
    };
    let mut version = if !overrides.version.is_empty() {
        overrides.version.clone()
    } else {
        project.package_version()
    };
    if version.is_empty() {
        version = "1.0.0".to_string();
    }
    let mut bundle_id = if !overrides.bundle_id.is_empty() {
        overrides.bundle_id.clone()
    } else {
        project.package_bundle_id()
    };
    if bundle_id.is_empty() {
        bundle_id = format!("com.mercury.{}", slugify(&title));
    }
    let description = if !overrides.description.is_empty() {
        overrides.description.clone()
    } else {
        project.package_description()
    };
    let raw_icon = if !overrides.icon_path.is_empty() {
        overrides.icon_path.clone()
    } else {
        project.package_icon()
    };
    let icon_path = if !raw_icon.is_empty() {
        project
            .resolve(&raw_icon)
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or(raw_icon)
    } else {
        String::new()
    };

    PackageMetadata {
        title,
        publisher,
        version,
        bundle_id,
        description,
        icon_path,
    }
}

// ---------------------------------------------------------------------------
// Escaping & template helpers
// ---------------------------------------------------------------------------

fn replace_placeholders(text: &str, replacements: &[(&str, String)]) -> String {
    let mut out = String::with_capacity(text.len());
    let mut pos = 0usize;
    while pos < text.len() {
        let mut best: Option<(usize, usize)> = None;
        for (idx, (needle, _)) in replacements.iter().enumerate() {
            if needle.is_empty() {
                continue;
            }
            if let Some(rel) = text[pos..].find(needle) {
                let abs = pos + rel;
                if best.is_none_or(|(bpos, _)| abs < bpos) {
                    best = Some((abs, idx));
                }
            }
        }
        let Some((best_pos, best_idx)) = best else {
            out.push_str(&text[pos..]);
            break;
        };
        out.push_str(&text[pos..best_pos]);
        out.push_str(&replacements[best_idx].1);
        pos = best_pos + replacements[best_idx].0.len();
    }
    out
}

fn escape_for_html_script(js_or_json: &str) -> String {
    let mut out = String::with_capacity(js_or_json.len());
    for ch in js_or_json.chars() {
        match ch {
            '<' => out.push_str("\\u003c"),
            '>' => out.push_str("\\u003e"),
            '&' => out.push_str("\\u0026"),
            '\u{2028}' => out.push_str("\\u2028"),
            '\u{2029}' => out.push_str("\\u2029"),
            other => out.push(other),
        }
    }
    out
}

fn strip_control_chars(text: &str) -> String {
    text.chars()
        .filter(|&c| {
            let code = c as u32;
            code >= 0x20 && code != 0x7F
        })
        .collect()
}

fn escape_html(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' => out.push_str("&quot;"),
            '\'' => out.push_str("&#39;"),
            other => out.push(other),
        }
    }
    out
}

fn escape_json_inner(text: &str) -> String {
    let dumped = serde_json::to_string(text).unwrap_or_else(|_| "\"\"".to_string());
    if dumped.len() >= 2 && dumped.starts_with('"') && dumped.ends_with('"') {
        dumped[1..dumped.len() - 1].to_string()
    } else {
        dumped
    }
}

fn truncate_utf8(text: &str, max_bytes: usize) -> &str {
    if text.len() <= max_bytes {
        return text;
    }
    let mut len = max_bytes;
    while len > 0 && !text.is_char_boundary(len) {
        len -= 1;
    }
    &text[..len]
}

fn escape_js_single_quote(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '\'' => out.push_str("\\'"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            other => out.push(other),
        }
    }
    out
}

fn build_pack_metadata_json(output_dir: &Path, pack_files: &[String]) -> String {
    let mut out = String::from("{");
    let mut buf = [0u8; 65536];
    for (idx, name) in pack_files.iter().enumerate() {
        let mut size: u64 = 0;
        let mut hash_hex = String::new();
        let file_path = output_dir.join(name);
        if file_path.is_file()
            && let Ok(mut f) = fs::File::open(&file_path)
        {
            let mut fnv: u64 = 14695981039346656037;
            const FNV_PRIME: u64 = 1099511628211;
            loop {
                match f.read(&mut buf) {
                    Ok(0) | Err(_) => break,
                    Ok(n) => {
                        size += n as u64;
                        for &b in &buf[..n] {
                            fnv ^= u64::from(b);
                            fnv = fnv.wrapping_mul(FNV_PRIME);
                        }
                    }
                }
            }
            hash_hex = format!("{fnv:016x}");
        }
        if idx > 0 {
            out.push(',');
        }
        let key_json = serde_json::to_string(name).unwrap_or_else(|_| "\"\"".to_string());
        let hash_json = serde_json::to_string(&hash_hex).unwrap_or_else(|_| "\"\"".to_string());
        out.push_str(&format!("{key_json}:{{\"size\":{size},\"hash\":{hash_json}}}"));
    }
    out.push('}');
    out
}

fn lower_ext_equals(path: &Path, ext_without_dot: &str) -> bool {
    path.extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| e.eq_ignore_ascii_case(ext_without_dot))
}

fn convert_icon_to_png(icon_source: &Path, dest_png: &Path) -> Result<bool, String> {
    if icon_source.as_os_str().is_empty() || !icon_source.is_file() {
        return Ok(false);
    }
    if lower_ext_equals(icon_source, "png") {
        copy_file_atomic(icon_source, dest_png)
            .map_err(|e| format!("could not copy icon: {e}"))?;
        return Ok(true);
    }
    #[cfg(target_os = "macos")]
    {
        let parent = dest_png.parent().unwrap_or_else(|| Path::new("."));
        let fname = dest_png
            .file_name()
            .map(|n| n.to_string_lossy().into_owned())
            .unwrap_or_else(|| "icon.png".to_string());
        let tmp_png = parent.join(format!("{fname}.sips.tmp.png"));
        let _ = fs::remove_file(&tmp_png);
        let args = vec![
            "/usr/bin/sips".to_string(),
            "-s".to_string(),
            "format".to_string(),
            "png".to_string(),
            icon_source.to_string_lossy().into_owned(),
            "--out".to_string(),
            tmp_png.to_string_lossy().into_owned(),
        ];
        if let Ok(0) = run_command_streaming(&args, Some(parent), &[], None, None, |_| {})
            && tmp_png.is_file()
        {
            if fs::rename(&tmp_png, dest_png).is_ok() {
                return Ok(true);
            }
            let _ = fs::remove_file(&tmp_png);
        }
    }
    Ok(false)
}

/// Renders the WebAssembly HTML5 shell (`index.html`, `manifest.webmanifest`, `favicon.png`)
/// into `output_dir` from `template_dir`.
pub fn render_web_package(
    template_dir: &Path,
    output_dir: &Path,
    metadata: &PackageMetadata,
    js_filename: &str,
    wasm_filename: &str,
    pack_files: &[String],
    icon_source: Option<&Path>,
) -> Result<(), String> {
    fs::create_dir_all(output_dir)
        .map_err(|_| format!("could not create {}", output_dir.display()))?;

    let html_template = template_dir.join("index.html.in");
    let html_in = fs::read_to_string(&html_template)
        .map_err(|_| format!("could not read {}", html_template.display()))?;

    let favicon = output_dir.join("favicon.png");
    let has_icon = match icon_source {
        Some(src) => convert_icon_to_png(src, &favicon)?,
        None => false,
    };

    let title = if metadata.title.is_empty() {
        "Mercury Game"
    } else {
        metadata.title.as_str()
    };
    let cache_scope = if metadata.bundle_id.is_empty() {
        slugify(title)
    } else {
        metadata.bundle_id.clone()
    };
    let pack_files_json = serde_json::to_string(pack_files).unwrap_or_else(|_| "[]".to_string());
    let pack_meta_json = build_pack_metadata_json(output_dir, pack_files);

    let html = replace_placeholders(
        &html_in,
        &[
            ("@TITLE@", escape_html(title)),
            ("@PUBLISHER@", escape_html(&metadata.publisher)),
            ("@DESCRIPTION@", escape_html(&metadata.description)),
            (
                "@ICON_LINK@",
                if has_icon {
                    r#"<link rel="icon" type="image/png" href="favicon.png">"#.to_string()
                } else {
                    String::new()
                },
            ),
            ("@JS_FILE@", escape_html(js_filename)),
            (
                "@WASM_FILE@",
                escape_for_html_script(&escape_js_single_quote(wasm_filename)),
            ),
            ("@PACK_FILES@", escape_for_html_script(&pack_files_json)),
            ("@PACK_META@", escape_for_html_script(&pack_meta_json)),
            (
                "@CACHE_SCOPE@",
                escape_for_html_script(&escape_json_inner(&cache_scope)),
            ),
        ],
    );

    write_file_atomic(&output_dir.join("index.html"), html.as_bytes())
        .map_err(|_| "could not write index.html".to_string())?;

    let manifest_in_path = template_dir.join("manifest.webmanifest.in");
    if manifest_in_path.is_file() {
        let manifest_in = fs::read_to_string(&manifest_in_path)
            .map_err(|_| format!("could not read {}", manifest_in_path.display()))?;
        let manifest = replace_placeholders(
            &manifest_in,
            &[
                ("@TITLE_JSON@", escape_json_inner(title)),
                (
                    "@SHORT_NAME_JSON@",
                    escape_json_inner(truncate_utf8(title, 24)),
                ),
                ("@DESCRIPTION_JSON@", escape_json_inner(&metadata.description)),
                (
                    "@ICONS_JSON@",
                    if has_icon {
                        r#"[{"src": "favicon.png", "type": "image/png", "sizes": "any"}]"#
                            .to_string()
                    } else {
                        "[]".to_string()
                    },
                ),
            ],
        );
        write_file_atomic(
            &output_dir.join("manifest.webmanifest"),
            manifest.as_bytes(),
        )
        .map_err(|_| "could not write manifest.webmanifest".to_string())?;
    }

    Ok(())
}

/// Stages a standalone Linux bundle folder containing `<slug>`, `launch.sh`, `<slug>.desktop`,
/// `metadata.json`, and optional `icon.png`.
pub fn stage_linux_bundle(
    output_dir: &Path,
    executable_path: Option<&Path>,
    metadata: &PackageMetadata,
    icon_source: Option<&Path>,
) -> Result<(), String> {
    fs::create_dir_all(output_dir)
        .map_err(|_| format!("could not create {}", output_dir.display()))?;

    let title = if metadata.title.is_empty() {
        "Mercury Game"
    } else {
        metadata.title.as_str()
    };
    let slug = slugify(title);
    let target_exe = output_dir.join(&slug);

    if let Some(exe) = executable_path
        && !exe.as_os_str().is_empty()
        && exe.is_file()
    {
        let dst_is_symlink = fs::symlink_metadata(&target_exe)
            .map(|m| m.file_type().is_symlink())
            .unwrap_or(false);
        let same = !dst_is_symlink
            && weakly_canonical(exe).ok() == weakly_canonical(&target_exe).ok();
        if !same {
            copy_file_atomic(exe, &target_exe)
                .map_err(|e| format!("could not copy Linux executable: {e}"))?;
        }
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let _ = fs::set_permissions(&target_exe, fs::Permissions::from_mode(0o755));
        }
    }

    let has_icon = match icon_source {
        Some(src) => convert_icon_to_png(src, &output_dir.join("icon.png"))?,
        None => false,
    };

    let launch_script = format!(
        "#!/usr/bin/env sh\n\
         HERE=\"$(cd \"$(dirname \"$0\")\" && pwd)\"\n\
         exec \"$HERE/{slug}\" \"$@\"\n"
    );
    let launch_path = output_dir.join("launch.sh");
    write_file_atomic(&launch_path, launch_script.as_bytes())
        .map_err(|_| "could not write launch.sh".to_string())?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = fs::set_permissions(&launch_path, fs::Permissions::from_mode(0o755));
    }

    let mut desktop = format!(
        "[Desktop Entry]\n\
         Type=Application\n\
         Name={}\n",
        strip_control_chars(title)
    );
    if !metadata.description.is_empty() {
        desktop.push_str(&format!(
            "Comment={}\n",
            strip_control_chars(&metadata.description)
        ));
    }
    desktop.push_str("Exec=launch.sh\n");
    if has_icon {
        desktop.push_str("Icon=icon\n");
    }
    desktop.push_str("Categories=Game;\nTerminal=false\n");
    if !metadata.publisher.is_empty() {
        desktop.push_str(&format!(
            "X-Mercury-Publisher={}\n",
            strip_control_chars(&metadata.publisher)
        ));
    }
    if !metadata.version.is_empty() {
        desktop.push_str(&format!(
            "X-Mercury-Version={}\n",
            strip_control_chars(&metadata.version)
        ));
    }
    if !metadata.bundle_id.is_empty() {
        desktop.push_str(&format!(
            "X-Mercury-BundleId={}\n",
            strip_control_chars(&metadata.bundle_id)
        ));
    }
    write_file_atomic(&output_dir.join(format!("{slug}.desktop")), desktop.as_bytes())
        .map_err(|_| "could not write desktop entry".to_string())?;

    let meta_doc = serde_json::json!({
        "title": title,
        "publisher": metadata.publisher,
        "version": metadata.version,
        "bundle_id": metadata.bundle_id,
        "description": metadata.description,
        "target": "linux",
        "executable": slug,
    });
    let meta_json = format!(
        "{}\n",
        serde_json::to_string_pretty(&meta_doc).unwrap_or_else(|_| "{}".to_string())
    );
    write_file_atomic(&output_dir.join("metadata.json"), meta_json.as_bytes())
        .map_err(|_| "could not write metadata.json".to_string())?;

    Ok(())
}

// ---------------------------------------------------------------------------
// Cooking + `.mpk` v2 packing
// ---------------------------------------------------------------------------

fn format_bytes(bytes: u64) -> String {
    if bytes < 1024 {
        format!("{bytes} B")
    } else if bytes < 1024 * 1024 {
        format!("{:.1} KB", bytes as f64 / 1024.0)
    } else if bytes < 1024 * 1024 * 1024 {
        format!("{:.1} MB", bytes as f64 / (1024.0 * 1024.0))
    } else {
        format!("{:.2} GB", bytes as f64 / (1024.0 * 1024.0 * 1024.0))
    }
}

fn archive_sizes(dir: &Path, base: &str) -> (u64, u16) {
    let mut total = 0u64;
    let mut count = 0u16;
    loop {
        let p = archive_path(dir, base, count);
        match fs::metadata(&p) {
            Ok(meta) if meta.is_file() => {
                total += meta.len();
                count += 1;
            }
            _ => break,
        }
    }
    (total, count)
}

fn collect_pack_names(dir: &Path) -> Vec<String> {
    let mut names = Vec::new();
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            let p = entry.path();
            if !p.is_file() {
                continue;
            }
            let ext = p
                .extension()
                .and_then(|e| e.to_str())
                .map(|e| format!(".{e}"))
                .unwrap_or_default();
            if ext == MPK_EXT || ext == MINDEX_EXT || ext == LEGACY_EXTENSION {
                names.push(entry.file_name().to_string_lossy().into_owned());
            }
        }
    }
    names.sort();
    names
}

fn is_source_file(path: &Path) -> bool {
    let Some(ext) = path.extension().and_then(|e| e.to_str()) else {
        return false;
    };
    matches!(
        ext.to_ascii_lowercase().as_str(),
        "cc" | "cpp" | "cxx" | "c" | "h" | "hh" | "hpp" | "tmp" | "bzl"
    )
}

fn is_skipped_at_root(name: &str) -> bool {
    matches!(
        name,
        "CMakeLists.txt"
            | "CMakePresets.json"
            | "CMakeUserPresets.json"
            | "CMakeCache.txt"
            | "CMakeFiles"
            | "Cargo.toml"
            | "Cargo.lock"
            | "build"
            | "target"
            | "compile_commands.json"
            | "imgui.ini"
            | "tests"
            | "system"
            | "Tests"
            | "Extensions"
            | "Builds"
    ) || name.starts_with("cmake-build")
}

/// Result of cooking & packing `game.mpk` + `engine.mpk`.
#[derive(Debug, Clone, Default)]
pub struct PackOutcome {
    pub ok: bool,
    pub log: Vec<String>,
    pub error: String,
    pub game_entry_count: usize,
    pub engine_entry_count: usize,
}

/// Cooks the project (when `options.cook_assets` is true) via `mercury_cook::cook_project_dir`,
/// then packs `game.mpk` (from `.mercury/cooked/<profile>/` or referenced/all loose files) and
/// `engine.mpk` (from `materials_dir` + `ui_resources`) into `pack_dest` via `mercury-mpack`.
pub fn pack_game_and_engine(
    project_root: &Path,
    project_file: &Path,
    materials_dir: &Path,
    ui_resources: &Path,
    pack_dest: &Path,
    options: &ReleaseBuildOptions,
    cancel: Option<Arc<AtomicBool>>,
) -> PackOutcome {
    let mut outcome = PackOutcome::default();
    let is_cancelled = || cancel.as_ref().is_some_and(|c| c.load(Ordering::Relaxed));

    if let Err(err) = fs::create_dir_all(pack_dest) {
        outcome.error = format!("could not create {}: {err}", pack_dest.display());
        return outcome;
    }

    // Remove previous pack/index files (or planted symlinks) in pack_dest.
    if let Ok(entries) = fs::read_dir(pack_dest) {
        for entry in entries.flatten() {
            let p = entry.path();
            let ext = p
                .extension()
                .and_then(|e| e.to_str())
                .map(|e| format!(".{e}"))
                .unwrap_or_default();
            if (ext == MPK_EXT || ext == MINDEX_EXT || ext == LEGACY_EXTENSION)
                && let Ok(meta) = fs::symlink_metadata(&p)
                && (meta.file_type().is_file() || meta.file_type().is_symlink())
            {
                let _ = fs::remove_file(&p);
            }
        }
    }

    // Build game.mpk
    let mut game = PackWriter::new();
    let mut game_bytes: u64 = 0;

    if options.cook_assets {
        let cook_opts = CookOptions {
            project_dir: project_root.to_path_buf(),
            profile: options.target.cook_profile(),
            cache_dir: None,
            model_cook_bin: None,
            force_recook: false,
            quiet: true,
        };
        let report = match cook_project_dir(&cook_opts) {
            Ok(r) => r,
            Err(err) => {
                outcome.error = format!("asset cooking failed: {err}");
                return outcome;
            }
        };
        if is_cancelled() {
            outcome.error = "Build Game cancelled".to_string();
            return outcome;
        }
        outcome.log.push(format!(
            "Cooked {} assets ({} fresh, {} cached) into {}",
            report.total_assets,
            report.cooked,
            report.skipped,
            report.cache_dir.display()
        ));

        for entry in report.manifest.entries.values() {
            let abs = report.cache_dir.join(&entry.cooked_path);
            if !abs.is_file() {
                continue;
            }
            game_bytes += fs::metadata(&abs).map(|m| m.len()).unwrap_or(0);
            game.add_file(entry.cooked_path.clone(), abs);
        }
        if !options.strip_paths {
            let manifest_path = report.cache_dir.join("manifest.json");
            if manifest_path.is_file() {
                game_bytes += fs::metadata(&manifest_path).map(|m| m.len()).unwrap_or(0);
                game.add_file("manifest.json", manifest_path);
            }
        }
    } else if options.pack_all_files {
        let pack_canon = weakly_canonical(pack_dest).unwrap_or_else(|_| pack_dest.to_path_buf());
        let mut walker = WalkDir::new(project_root).follow_links(false).into_iter();
        while let Some(entry_res) = walker.next() {
            if is_cancelled() {
                outcome.error = "Build Game cancelled".to_string();
                return outcome;
            }
            let Ok(entry) = entry_res else {
                continue;
            };
            let path = entry.path();
            if path == project_root {
                continue;
            }
            let name = path
                .file_name()
                .map(|n| n.to_string_lossy().into_owned())
                .unwrap_or_default();
            let is_dir = entry.file_type().is_dir();
            let skip = name.starts_with('.')
                || (entry.depth() == 1 && is_skipped_at_root(&name))
                || (is_dir
                    && weakly_canonical(path).ok().as_deref() == Some(pack_canon.as_path()));
            if skip {
                if is_dir {
                    walker.skip_current_dir();
                }
                continue;
            }
            if entry.path_is_symlink() {
                if let Some(rel) = lexically_relative(path, project_root) {
                    outcome
                        .log
                        .push(format!("Skipped symlink (not packed): {}", to_generic_string(&rel)));
                }
                continue;
            }
            if !entry.file_type().is_file() || is_source_file(path) {
                continue;
            }
            if let Some(rel) = lexically_relative(path, project_root) {
                game_bytes += fs::metadata(path).map(|m| m.len()).unwrap_or(0);
                game.add_file(to_generic_string(&rel), path);
            }
        }
    } else {
        let icon = (!options.metadata.icon_path.is_empty())
            .then(|| PathBuf::from(&options.metadata.icon_path));
        let deps = collect_referenced_project_files(
            project_root,
            project_file,
            icon.as_deref(),
            cancel.as_deref(),
        );
        if deps.cancelled || is_cancelled() {
            outcome.error = "Build Game cancelled".to_string();
            return outcome;
        }
        const MAX_WARNINGS: usize = 20;
        for (i, w) in deps.warnings.iter().enumerate() {
            if i < MAX_WARNINGS {
                outcome.log.push(format!("WARNING: {w}"));
            } else {
                outcome.log.push(format!(
                    "WARNING: ... and {} more missing asset warnings",
                    deps.warnings.len() - MAX_WARNINGS
                ));
                break;
            }
        }
        for rel in &deps.files {
            let full = project_root.join(rel);
            let Ok(meta) = fs::metadata(&full) else {
                continue;
            };
            game.add_file(to_generic_string(rel), full);
            game_bytes += meta.len();
        }
    }

    // Build engine.mpk
    let mut engine = PackWriter::new();
    let mut engine_bytes: u64 = 0;

    if ui_resources.as_os_str().is_empty() || !ui_resources.is_dir() {
        outcome.error = format!(
            "the engine's UI resources are missing ({})",
            ui_resources.display()
        );
        return outcome;
    }
    for entry in WalkDir::new(ui_resources).follow_links(false).into_iter().flatten() {
        if !entry.file_type().is_file() {
            continue;
        }
        if entry.file_name() == "README.md" {
            continue;
        }
        if let Some(rel) = lexically_relative(entry.path(), ui_resources) {
            engine_bytes += fs::metadata(entry.path()).map(|m| m.len()).unwrap_or(0);
            engine.add_file(
                format!("{ENGINE_UI_FOLDER}{}", to_generic_string(&rel)),
                entry.path(),
            );
        }
    }

    let mut built_materials = 0usize;
    if let Ok(entries) = fs::read_dir(materials_dir) {
        for entry in entries.flatten() {
            let p = entry.path();
            if !p.is_file() || !lower_ext_equals(&p, "shbin") {
                continue;
            }
            let fname = entry.file_name().to_string_lossy().into_owned();
            engine_bytes += fs::metadata(&p).map(|m| m.len()).unwrap_or(0);
            engine.add_file(format!("{ENGINE_MATERIAL_FOLDER}{fname}"), p);
            built_materials += 1;
        }
    }
    if built_materials == 0 {
        outcome.error = format!("no compiled materials in {}", materials_dir.display());
        return outcome;
    }

    for (writer, base, raw_bytes) in [
        (&game, GAME_PACK_NAME, game_bytes),
        (&engine, ENGINE_PACK_NAME, engine_bytes),
    ] {
        if is_cancelled() {
            outcome.error = "Build Game cancelled".to_string();
            return outcome;
        }
        let write_opts = WriteOptions {
            max_archive_bytes: options.max_archive_bytes,
            compression_mode: options.compression_mode,
            compression_level: options.compression,
            strip_paths: options.strip_paths,
            encrypt_key: options.encrypt_key,
            cancel: cancel.clone(),
            ..Default::default()
        };
        let report = match writer.write(pack_dest, base, &write_opts) {
            Ok(r) => r,
            Err(err) => {
                outcome.error = if is_cancelled() {
                    "Build Game cancelled".to_string()
                } else {
                    err.to_string()
                };
                return outcome;
            }
        };
        if base == GAME_PACK_NAME {
            outcome.game_entry_count = report.entry_count;
        } else {
            outcome.engine_entry_count = report.entry_count;
        }
        let (packed, archives) = archive_sizes(pack_dest, base);
        let split_note = if archives > 1 {
            format!(" in {archives} archives")
        } else {
            String::new()
        };
        outcome.log.push(format!(
            "{base}{MPK_EXT}: {} files, {} -> {}{split_note}",
            report.entry_count,
            format_bytes(raw_bytes),
            format_bytes(packed)
        ));
    }

    outcome.ok = true;
    outcome
}

/// Checks that `output_dir` lies strictly inside `project_root` before creating any folders.
pub fn validate_output_inside_project(project_root: &Path, output_dir: &Path) -> Result<PathBuf, String> {
    let real_root = weakly_canonical(project_root)
        .map_err(|_| "the output folder is not inside the project".to_string())?;
    let abs_out = if output_dir.is_absolute() {
        lexically_normal(output_dir)
    } else {
        lexically_normal(&std::env::current_dir().unwrap_or_default().join(output_dir))
    };
    let real_out = weakly_canonical(&abs_out)
        .map_err(|_| "the output folder is not inside the project".to_string())?;
    let Some(rel) = lexically_relative(&real_out, &real_root) else {
        return Err("the output folder is not inside the project".to_string());
    };
    if rel.as_os_str().is_empty()
        || rel == Path::new(".")
        || matches!(rel.components().next(), Some(Component::ParentDir))
    {
        return Err("the output folder is not inside the project".to_string());
    }
    Ok(real_out)
}

#[derive(Debug, Clone)]
struct PackConfig {
    options: ReleaseBuildOptions,
    project_file: PathBuf,
    executable: PathBuf,
    source_dir: PathBuf,
    materials_dir: PathBuf,
    ui_resources: PathBuf,
    web_template_dir: PathBuf,
    build_target: String,
    build_dir: PathBuf,
    native: bool,
}

/// Asynchronous release build & packaging controller (`Project > Build Game`).
pub struct ReleaseBuild {
    state: ReleaseBuildState,
    process: Option<ManagedProcess>,
    packing_handle: Option<JoinHandle<PackOutcome>>,
    cancel_flag: Arc<AtomicBool>,
    configuring: bool,
    holds_build_lock: bool,
    last_build_succeeded: bool,
    last_error: String,
    project_root: PathBuf,
    output_dir: PathBuf,
    cmake_dir: PathBuf,
    build_dir: PathBuf,
    config: Option<PackConfig>,
    logs: Arc<Mutex<Vec<String>>>,
}

impl Default for ReleaseBuild {
    fn default() -> Self {
        Self::new()
    }
}

impl ReleaseBuild {
    pub fn new() -> Self {
        Self {
            state: ReleaseBuildState::Idle,
            process: None,
            packing_handle: None,
            cancel_flag: Arc::new(AtomicBool::new(false)),
            configuring: false,
            holds_build_lock: false,
            last_build_succeeded: false,
            last_error: String::new(),
            project_root: PathBuf::new(),
            output_dir: PathBuf::new(),
            cmake_dir: PathBuf::new(),
            build_dir: PathBuf::new(),
            config: None,
            logs: Arc::new(Mutex::new(Vec::new())),
        }
    }

    pub fn state(&self) -> ReleaseBuildState {
        self.state
    }

    pub fn is_busy(&self) -> bool {
        self.state != ReleaseBuildState::Idle
    }

    pub fn last_build_succeeded(&self) -> bool {
        self.last_build_succeeded
    }

    pub fn last_error(&self) -> &str {
        &self.last_error
    }

    pub fn last_output_dir(&self) -> &Path {
        &self.output_dir
    }

    pub fn take_logs(&self) -> Vec<String> {
        let mut g = self.logs.lock().unwrap_or_else(|e| e.into_inner());
        std::mem::take(&mut *g)
    }

    fn push_log(&self, line: impl Into<String>) {
        if let Ok(mut g) = self.logs.lock() {
            g.push(line.into());
        }
    }

    /// Starts an asynchronous release build & pack operation.
    pub fn start(
        &mut self,
        project: &ProjectFile,
        output_dir: &Path,
        mut options: ReleaseBuildOptions,
        trust: &ProjectTrust,
    ) {
        if self.is_busy() {
            return;
        }
        options.metadata = resolve_metadata(project, &options.metadata);
        self.project_root = project.root().to_path_buf();
        self.output_dir = output_dir.to_path_buf();
        self.cmake_dir.clear();
        self.build_dir.clear();
        self.configuring = false;
        self.last_build_succeeded = false;
        self.last_error.clear();
        self.cancel_flag.store(false, Ordering::Relaxed);

        #[cfg(not(target_os = "linux"))]
        if options.target == ReleaseTarget::Linux {
            self.finish(
                "Cross-building Linux binaries from this host is not supported. Build on Linux to compile the Linux player, or package for macOS or Web.",
                true,
            );
            return;
        }
        #[cfg(not(target_os = "macos"))]
        if options.target == ReleaseTarget::MacOS {
            self.finish(
                "Packaging macOS .app bundles requires macOS. Build on macOS or select Linux or Web.",
                true,
            );
            return;
        }

        // Validate output containment up front before creating any folders or launching builds!
        if let Err(err) = validate_output_inside_project(&self.project_root, output_dir) {
            self.finish(&err, true);
            return;
        }

        let build_target = project.build_target();
        let native = !build_target.is_empty();

        if options.target == ReleaseTarget::Web {
            if !project.is_web_export_supported() {
                self.finish(
                    "Web (WASM) export is disabled when using the Deferred renderer. Switch Project Settings -> Rendering -> Renderer to Forward+ to enable Web builds.",
                    true,
                );
                return;
            }
            if native {
                if !trust.is_project_trusted(&self.project_root) {
                    self.finish(
                        "This project is not trusted, so its C++ WebAssembly build was not run. Use Project > Trust Project… and accept the prompt first.",
                        true,
                    );
                    return;
                }
                if cmake_build::web_sdk_cmake_dir().is_none() {
                    self.finish(
                        "This project names a C++ build target, but the editor's Web SDK was not found (build web-release or bundle sdk-web first).",
                        true,
                    );
                    return;
                }
                if cmake_build::emscripten_toolchain_file().is_none() {
                    self.finish(
                        "Emscripten was not found (checked EMSDK, Homebrew, and PATH). Install emscripten to build C++ WebAssembly games.",
                        true,
                    );
                    return;
                }
                match ensure_project_cmake_lists(project) {
                    Ok(dir) => self.cmake_dir = dir,
                    Err(e) => {
                        self.finish(&format!("Web build: {e}"), true);
                        return;
                    }
                }
                match ensure_project_build_dir(&self.project_root, "web-release") {
                    Ok(dir) => self.build_dir = dir,
                    Err(e) => {
                        self.finish(&format!("Web build: {e}"), true);
                        return;
                    }
                }
                if !cmake_build::try_acquire_project_build(&self.project_root) {
                    self.finish(
                        "A project build is already running. Wait for it to finish before building for Web.",
                        true,
                    );
                    return;
                }
                self.holds_build_lock = true;
            }
        } else if native {
            if !trust.is_project_trusted(&self.project_root) {
                self.finish(
                    "This project is not trusted, so its C++ build was not run. Use Project > Trust Project… and accept the prompt first.",
                    true,
                );
                return;
            }
            if cmake_build::sdk_cmake_dir().is_none() {
                self.finish(
                    "This project names a C++ build target, but the editor's SDK has no CMake package. A development checkout must be configured once; a packaged editor should include Contents/Resources/sdk.",
                    true,
                );
                return;
            }
            match ensure_project_cmake_lists(project) {
                Ok(dir) => self.cmake_dir = dir,
                Err(e) => {
                    self.finish(&format!("Project build: {e}"), true);
                    return;
                }
            }
            match ensure_project_build_dir(&self.project_root, "release") {
                Ok(dir) => self.build_dir = dir,
                Err(e) => {
                    self.finish(&format!("Project build: {e}"), true);
                    return;
                }
            }
            if !cmake_build::try_acquire_project_build(&self.project_root) {
                self.finish(
                    "A project build is already running. Wait for it to finish before building the game.",
                    true,
                );
                return;
            }
            self.holds_build_lock = true;
        }

        self.push_log(format!(
            "Build Game ({}): packaging \"{}\" into {}",
            options.target.label(),
            options.metadata.title,
            self.output_dir.display()
        ));

        let materials_dir = if options.target == ReleaseTarget::Web {
            engine_web_material_dir()
        } else {
            engine_material_dir()
        };
        let web_template_dir = if options.target == ReleaseTarget::Web {
            engine_web_template_dir()
        } else {
            PathBuf::new()
        };

        let cfg = PackConfig {
            options: options.clone(),
            project_file: project.file().to_path_buf(),
            executable: PathBuf::new(),
            source_dir: engine_sdk_dir().root,
            materials_dir,
            ui_resources: engine_ui_resource_dir(),
            web_template_dir,
            build_target,
            build_dir: self.build_dir.clone(),
            native,
        };

        if !cfg.materials_dir.is_dir() {
            self.finish(
                if options.target == ReleaseTarget::Web {
                    "Compiled Web materials (materials_web) were not found. Build the mercury_materials_web target first."
                } else {
                    "Compiled materials were not found."
                },
                true,
            );
            return;
        }
        if options.target == ReleaseTarget::Web && !cfg.web_template_dir.is_dir() {
            self.finish(
                "Web shell templates (mercury/web/index.html.in) were not found.",
                true,
            );
            return;
        }

        self.config = Some(cfg);
        let from_bundle = bundle_resources_dir().is_some();
        let has_checkout = self
            .config
            .as_ref()
            .is_some_and(|c| c.source_dir.join("CMakeLists.txt").exists());

        if options.target == ReleaseTarget::Web {
            self.locate_executable();
            let has_exe = self
                .config
                .as_ref()
                .is_some_and(|c| !c.executable.as_os_str().is_empty());
            if !native && has_exe {
                self.push_log("Using the prebuilt WebAssembly player");
                self.start_packing();
                return;
            }
            if (!from_bundle && has_checkout) || native {
                self.start_build(true);
                return;
            }
            self.finish(
                "mercury_player.wasm was not found in the editor bundle or build/web-release. Build web-release or bundle web-player first.",
                true,
            );
            return;
        }

        if should_build_before_packing(native, from_bundle, has_checkout) {
            self.start_build(true);
            return;
        }
        self.locate_executable();
        let has_exe = self
            .config
            .as_ref()
            .is_some_and(|c| !c.executable.as_os_str().is_empty());
        if !has_exe {
            if has_checkout {
                self.start_build(true);
                return;
            }
            self.finish(
                if native {
                    "The Release build did not produce the C++ game executable."
                } else {
                    "mercury_player was not found next to the editor, and there is no engine checkout to build it from. Install the complete editor release."
                },
                true,
            );
            return;
        }
        self.push_log("Using the Release player bundled with the editor");
        self.start_packing();
    }

    fn locate_executable(&mut self) {
        let Some(cfg) = self.config.as_mut() else {
            return;
        };
        if cfg.options.target == ReleaseTarget::Web {
            if cfg.native {
                let candidate = cfg.build_dir.join("bin").join(format!("{}.js", cfg.build_target));
                let wasm = candidate.with_extension("wasm");
                if candidate.is_file() && wasm.is_file() {
                    cfg.executable = candidate;
                }
                return;
            }
            if let Some(dir) = engine_web_player_dir() {
                let candidate = dir.join("mercury_player.js");
                let wasm = dir.join("mercury_player.wasm");
                if candidate.is_file() && wasm.is_file() {
                    cfg.executable = candidate;
                }
            }
            return;
        }

        if cfg.native {
            let candidate = cmake_build::project_executable(&cfg.build_dir, &cfg.build_target);
            if candidate.is_file() {
                cfg.executable = candidate;
            }
            return;
        }
        if let Some(bundled) = PlaySession::player_path()
            && bundled.is_file()
        {
            cfg.executable = bundled;
            return;
        }
        let built = cmake_build::project_executable(&cmake_build::build_dir(), "mercury_player");
        if built.is_file() {
            cfg.executable = built;
        }
    }

    fn start_build(&mut self, allow_configure: bool) {
        let Some(cfg) = self.config.as_ref() else {
            return;
        };
        let native = cfg.native;
        let is_web = cfg.options.target == ReleaseTarget::Web;
        self.configuring = false;

        let args = if is_web {
            if native {
                let web_sdk = cmake_build::web_sdk_cmake_dir().unwrap_or_default();
                if allow_configure
                    && cmake_build::needs_configure(&self.cmake_dir, &self.build_dir, Some(&web_sdk))
                {
                    cmake_build::clean_stale_configure(
                        &self.cmake_dir,
                        &self.build_dir,
                        Some(&web_sdk),
                    );
                    self.configuring = true;
                    let mut a = cmake_build::web_configure_arguments(
                        &self.cmake_dir,
                        &self.build_dir,
                        &web_sdk,
                        "Release",
                    );
                    a.push("-DMERCURY_BUILD_EDITOR_SYSTEMS=OFF".to_string());
                    a
                } else {
                    cmake_build::build_arguments(&self.build_dir, &cfg.build_target)
                }
            } else {
                let web_build = cfg.source_dir.join("build").join("web-release");
                if allow_configure
                    && cmake_build::needs_configure(&cfg.source_dir, &web_build, None)
                {
                    cmake_build::clean_incomplete_configure(&web_build);
                    self.configuring = true;
                    vec![
                        "cmake".to_string(),
                        "--preset".to_string(),
                        "web-release".to_string(),
                        "-S".to_string(),
                        cfg.source_dir.to_string_lossy().into_owned(),
                        "-B".to_string(),
                        web_build.to_string_lossy().into_owned(),
                    ]
                } else {
                    cmake_build::build_arguments(&web_build, "mercury_player")
                }
            }
        } else if native {
            let sdk = cmake_build::sdk_cmake_dir().unwrap_or_default();
            if allow_configure
                && cmake_build::needs_configure(&self.cmake_dir, &self.build_dir, Some(&sdk))
            {
                cmake_build::clean_stale_configure(&self.cmake_dir, &self.build_dir, Some(&sdk));
                self.configuring = true;
                let mut a = cmake_build::configure_arguments(
                    &self.cmake_dir,
                    &self.build_dir,
                    &sdk,
                    "Release",
                );
                a.push("-DMERCURY_BUILD_EDITOR_SYSTEMS=OFF".to_string());
                a
            } else {
                cmake_build::build_arguments(&self.build_dir, &cfg.build_target)
            }
        } else {
            cmake_build::build_arguments(&cmake_build::build_dir(), "mercury_player")
        };

        let work_dir = if native && !cfg.build_dir.as_os_str().is_empty() {
            cfg.build_dir.clone()
        } else if !cfg.source_dir.as_os_str().is_empty() {
            cfg.source_dir.clone()
        } else {
            self.project_root.clone()
        };

        self.push_log(format!("> {}", args.join(" ")));
        match ManagedProcess::start(&args, Some(&work_dir), &[]) {
            Ok(proc) => {
                self.process = Some(proc);
                self.state = ReleaseBuildState::Building;
            }
            Err(err) => {
                self.finish(&err, true);
            }
        }
    }

    fn start_packing(&mut self) {
        let Some(cfg) = self.config.clone() else {
            return;
        };
        let root = self.project_root.clone();
        let output_dir = self.output_dir.clone();
        let cancel = Arc::clone(&self.cancel_flag);
        self.push_log("Packing assets into .mpk files...");
        self.state = ReleaseBuildState::Packing;

        self.packing_handle = Some(thread::spawn(move || {
            Self::run_pack_worker(cfg, root, output_dir, cancel)
        }));
    }

    fn run_pack_worker(
        cfg: PackConfig,
        root: PathBuf,
        output_dir: PathBuf,
        cancel: Arc<AtomicBool>,
    ) -> PackOutcome {
        let output = match validate_output_inside_project(&root, &output_dir) {
            Ok(_) => {
                if let Err(err) = fs::create_dir_all(&output_dir) {
                    return PackOutcome {
                        ok: false,
                        error: format!("could not create {}: {err}", output_dir.display()),
                        ..Default::default()
                    };
                }
                match validate_output_inside_project(&root, &output_dir) {
                    Ok(real) => real,
                    Err(e) => {
                        return PackOutcome {
                            ok: false,
                            error: e,
                            ..Default::default()
                        };
                    }
                }
            }
            Err(e) => {
                return PackOutcome {
                    ok: false,
                    error: e,
                    ..Default::default()
                };
            }
        };

        let pack_dest = if cfg.options.target == ReleaseTarget::MacOS {
            let staging = output.join(".mercury_packs_staging");
            let _ = fs::remove_dir_all(&staging);
            staging
        } else {
            output.clone()
        };

        let mut outcome = pack_game_and_engine(
            &root,
            &cfg.project_file,
            &cfg.materials_dir,
            &cfg.ui_resources,
            &pack_dest,
            &cfg.options,
            Some(Arc::clone(&cancel)),
        );
        if !outcome.ok {
            if cfg.options.target == ReleaseTarget::MacOS {
                let _ = fs::remove_dir_all(&pack_dest);
            }
            return outcome;
        }

        let icon_source = (!cfg.options.metadata.icon_path.is_empty())
            .then(|| PathBuf::from(&cfg.options.metadata.icon_path));
        let slug = slugify(&cfg.options.metadata.title);
        let version = sanitize_bundle_name(if cfg.options.metadata.version.is_empty() {
            "1.0.0"
        } else {
            &cfg.options.metadata.version
        });

        match cfg.options.target {
            ReleaseTarget::Web => {
                let js_src = cfg.executable.clone();
                let wasm_src = js_src.with_extension("wasm");
                let js_name = format!("{slug}.js");
                let wasm_name = format!("{slug}.wasm");
                if let Err(e) = copy_file_atomic(&js_src, &output.join(&js_name)) {
                    outcome.ok = false;
                    outcome.error = format!("could not copy {}: {e}", js_src.display());
                    return outcome;
                }
                if let Err(e) = copy_file_atomic(&wasm_src, &output.join(&wasm_name)) {
                    outcome.ok = false;
                    outcome.error = format!("could not copy {}: {e}", wasm_src.display());
                    return outcome;
                }
                let pack_files = collect_pack_names(&pack_dest);
                if let Err(e) = render_web_package(
                    &cfg.web_template_dir,
                    &output,
                    &cfg.options.metadata,
                    &js_name,
                    &wasm_name,
                    &pack_files,
                    icon_source.as_deref(),
                ) {
                    outcome.ok = false;
                    outcome.error = e;
                    return outcome;
                }
                outcome.log.push(format!(
                    "Generated WebAssembly package ({js_name}, {wasm_name}, index.html, manifest.webmanifest)"
                ));
                if cfg.options.create_archive {
                    let zip_staging = output.join(".mercury_zip_staging");
                    let folder = zip_staging.join(&slug);
                    let _ = fs::remove_dir_all(&zip_staging);
                    let _ = fs::create_dir_all(&folder);
                    if let Ok(entries) = fs::read_dir(&output) {
                        for entry in entries.flatten() {
                            let p = entry.path();
                            if p.is_file() && !lower_ext_equals(&p, "zip") {
                                let _ = copy_file_atomic(&p, &folder.join(entry.file_name()));
                            }
                        }
                    }
                    let zip_out = output.join(format!("{slug}-{version}-web.zip"));
                    let _ = fs::remove_file(&zip_out);
                    #[cfg(target_os = "macos")]
                    let args = vec![
                        "/usr/bin/ditto".to_string(),
                        "-c".to_string(),
                        "-k".to_string(),
                        "--sequesterRsrc".to_string(),
                        "--keepParent".to_string(),
                        folder.to_string_lossy().into_owned(),
                        zip_out.to_string_lossy().into_owned(),
                    ];
                    #[cfg(not(target_os = "macos"))]
                    let args = vec![
                        "zip".to_string(),
                        "-r".to_string(),
                        zip_out.to_string_lossy().into_owned(),
                        slug.clone(),
                    ];
                    let res = run_command_streaming(&args, Some(&zip_staging), &[], None, None, |_| {});
                    let _ = fs::remove_dir_all(&zip_staging);
                    if !matches!(res, Ok(0)) {
                        outcome.ok = false;
                        outcome.error = "could not create Web zip archive".to_string();
                        return outcome;
                    }
                    outcome.log.push(format!(
                        "Created archive {}",
                        zip_out.file_name().unwrap_or_default().to_string_lossy()
                    ));
                }
                outcome
            }
            ReleaseTarget::Linux => {
                if let Err(e) = stage_linux_bundle(
                    &output,
                    Some(&cfg.executable),
                    &cfg.options.metadata,
                    icon_source.as_deref(),
                ) {
                    outcome.ok = false;
                    outcome.error = e;
                    return outcome;
                }
                outcome
                    .log
                    .push(format!("Staged Linux application folder ({slug})"));
                if cfg.options.create_archive {
                    let tgz_out = output.join(format!("{slug}-{version}-linux.tar.gz"));
                    let tar_staging = output.join(".mercury_tar_staging");
                    let folder = tar_staging.join(&slug);
                    let _ = fs::remove_dir_all(&tar_staging);
                    if let Err(e) = fs::create_dir_all(&folder) {
                        outcome.ok = false;
                        outcome.error = format!("could not create Linux archive staging folder: {e}");
                        return outcome;
                    }
                    if let Ok(entries) = fs::read_dir(&output) {
                        for entry in entries.flatten() {
                            let p = entry.path();
                            if let Ok(meta) = fs::symlink_metadata(&p)
                                && meta.file_type().is_file()
                                && !lower_ext_equals(&p, "gz")
                            {
                                let _ = copy_file_atomic(&p, &folder.join(entry.file_name()));
                            }
                        }
                    }
                    let _ = fs::remove_file(&tgz_out);
                    let args = vec![
                        "tar".to_string(),
                        "-czf".to_string(),
                        tgz_out.to_string_lossy().into_owned(),
                        "-C".to_string(),
                        tar_staging.to_string_lossy().into_owned(),
                        slug.clone(),
                    ];
                    let res = run_command_streaming(&args, Some(&output), &[], None, None, |_| {});
                    let _ = fs::remove_dir_all(&tar_staging);
                    if !matches!(res, Ok(0)) {
                        outcome.ok = false;
                        outcome.error = "could not create Linux archive".to_string();
                        return outcome;
                    }
                    outcome.log.push(format!(
                        "Created archive {}",
                        tgz_out.file_name().unwrap_or_default().to_string_lossy()
                    ));
                }
                outcome
            }
            ReleaseTarget::MacOS => {
                // Stage native macOS .app bundle purely in Rust (no Go FFI required).
                let bundle_name = sanitize_bundle_name(if cfg.options.macos.bundle_name.is_empty() {
                    &cfg.options.metadata.title
                } else {
                    &cfg.options.macos.bundle_name
                });
                let app_dir = output.join(format!("{bundle_name}.app"));
                let contents = app_dir.join("Contents");
                let macos_dir = contents.join("MacOS");
                let res_dir = contents.join("Resources");
                let _ = fs::remove_dir_all(&app_dir);
                if let Err(e) = fs::create_dir_all(&macos_dir)
                    .and_then(|()| fs::create_dir_all(&res_dir))
                {
                    let _ = fs::remove_dir_all(&pack_dest);
                    outcome.ok = false;
                    outcome.error = format!("could not create .app bundle directories: {e}");
                    return outcome;
                }
                let exe_dest = macos_dir.join(&bundle_name);
                if cfg.executable.is_file()
                    && let Err(e) = copy_file_atomic(&cfg.executable, &exe_dest)
                {
                    let _ = fs::remove_dir_all(&pack_dest);
                    outcome.ok = false;
                    outcome.error = format!("could not copy executable into .app: {e}");
                    return outcome;
                }
                #[cfg(unix)]
                {
                    use std::os::unix::fs::PermissionsExt;
                    let _ = fs::set_permissions(&exe_dest, fs::Permissions::from_mode(0o755));
                }
                // Move staged packs into Contents/Resources/
                if let Ok(entries) = fs::read_dir(&pack_dest) {
                    for entry in entries.flatten() {
                        let p = entry.path();
                        if p.is_file() {
                            let _ = copy_file_atomic(&p, &res_dir.join(entry.file_name()));
                        }
                    }
                }
                let _ = fs::remove_dir_all(&pack_dest);

                // Copy Frameworks if running from a bundled editor
                if let Some(bundle) = bundle_resources_dir() {
                    let lib_list = bundle.join("engine").join("player-libs.txt");
                    if let Ok(text) = fs::read_to_string(&lib_list)
                        && let Some(src_fw) = executable_dir().parent().map(|p| p.join("Frameworks"))
                    {
                        let dst_fw = contents.join("Frameworks");
                        let _ = fs::create_dir_all(&dst_fw);
                        for line in text.lines().map(str::trim).filter(|l| !l.is_empty()) {
                            let src = src_fw.join(line);
                            if src.is_file() {
                                let _ = copy_file_atomic(&src, &dst_fw.join(line));
                            }
                        }
                    }
                }

                let bundle_id = if cfg.options.metadata.bundle_id.is_empty() {
                    format!("com.mercury.{slug}")
                } else {
                    cfg.options.metadata.bundle_id.clone()
                };
                let min_macos = if cfg.options.macos.min_macos.is_empty() {
                    "26.0"
                } else {
                    &cfg.options.macos.min_macos
                };
                let display_name = if cfg.options.metadata.title.is_empty() {
                    &bundle_name
                } else {
                    &cfg.options.metadata.title
                };
                let plist = format!(
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n\
                     <!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n\
                     <plist version=\"1.0\">\n\
                     <dict>\n\
                       <key>CFBundleExecutable</key><string>{}</string>\n\
                       <key>CFBundleIdentifier</key><string>{}</string>\n\
                       <key>CFBundleName</key><string>{}</string>\n\
                       <key>CFBundleDisplayName</key><string>{}</string>\n\
                       <key>CFBundleShortVersionString</key><string>{}</string>\n\
                       <key>CFBundleVersion</key><string>{}</string>\n\
                       <key>CFBundlePackageType</key><string>APPL</string>\n\
                       <key>LSMinimumSystemVersion</key><string>{}</string>\n\
                       <key>NSHighResolutionCapable</key><true/>\n\
                     </dict>\n\
                     </plist>\n",
                    escape_html(&bundle_name),
                    escape_html(&bundle_id),
                    escape_html(&bundle_name),
                    escape_html(display_name),
                    escape_html(&version),
                    escape_html(&version),
                    escape_html(min_macos),
                );
                if let Err(e) = write_file_atomic(&contents.join("Info.plist"), plist.as_bytes()) {
                    outcome.ok = false;
                    outcome.error = format!("could not write Info.plist: {e}");
                    return outcome;
                }
                if !cfg.options.macos.no_sign {
                    let identity = if cfg.options.macos.identity.is_empty() {
                        "-"
                    } else {
                        &cfg.options.macos.identity
                    };
                    let args = vec![
                        "/usr/bin/codesign".to_string(),
                        "--force".to_string(),
                        "--deep".to_string(),
                        "--sign".to_string(),
                        identity.to_string(),
                        app_dir.to_string_lossy().into_owned(),
                    ];
                    let _ = run_command_streaming(&args, Some(&output), &[], None, None, |_| {});
                }
                outcome.log.push(format!("Staged macOS bundle {bundle_name}.app"));
                outcome
            }
        }
    }

    /// Cancels an active build or packing job.
    pub fn cancel(&mut self) {
        self.cancel_flag.store(true, Ordering::Relaxed);
        if self.state == ReleaseBuildState::Packing {
            if let Some(handle) = self.packing_handle.take() {
                let _ = handle.join();
            }
            self.finish("Build Game cancelled", false);
            return;
        }
        if let Some(mut proc) = self.process.take() {
            proc.kill();
            for line in proc.take_output() {
                self.push_log(line);
            }
        }
        self.finish("Build Game cancelled", false);
    }

    /// Advances the release build state machine (call periodically or in a poll loop).
    pub fn update(&mut self) {
        if self.state == ReleaseBuildState::Packing {
            let finished = self
                .packing_handle
                .as_ref()
                .is_some_and(JoinHandle::is_finished);
            if !finished {
                return;
            }
            if let Some(handle) = self.packing_handle.take() {
                let outcome = handle.join().unwrap_or_else(|_| PackOutcome {
                    ok: false,
                    error: "packing worker panicked".to_string(),
                    ..Default::default()
                });
                for line in outcome.log {
                    self.push_log(line);
                }
                if !outcome.ok {
                    self.finish(&format!("Build Game failed: {}", outcome.error), true);
                } else {
                    self.finish(
                        &format!("Game built to {}", self.output_dir.display()),
                        false,
                    );
                }
            }
            return;
        }

        let (lines, still_running, exit_code) = {
            let Some(proc) = self.process.as_mut() else {
                return;
            };
            let mut lines = proc.take_output();
            if proc.is_running() {
                (lines, true, None)
            } else {
                lines.extend(proc.take_output());
                let code = proc.exit_code().unwrap_or(-1);
                (lines, false, Some(code))
            }
        };
        for line in lines {
            self.push_log(line);
        }
        if still_running {
            return;
        }
        let code = exit_code.unwrap_or(-1);
        self.process = None;

        if self.state == ReleaseBuildState::Building {
            if self.configuring {
                self.configuring = false;
                if code != 0 {
                    self.finish("Release build configuration failed", true);
                    return;
                }
                refresh_project_compile_commands(&self.project_root);
                self.start_build(false);
                return;
            }
            if code != 0 {
                self.finish("Release build failed", true);
                return;
            }
            self.locate_executable();
            let native = self.config.as_ref().is_some_and(|c| c.native);
            let missing_exe = self
                .config
                .as_ref()
                .is_none_or(|c| c.executable.as_os_str().is_empty());
            if missing_exe {
                self.finish(
                    if native {
                        "The Release build did not produce the C++ game executable"
                    } else {
                        "The Release build did not produce mercury_player"
                    },
                    true,
                );
                return;
            }
            self.start_packing();
        }
    }

    /// Blocks until the current build finishes or `timeout` elapses (helper for CLI/tests).
    pub fn wait_until_idle(&mut self, timeout: Duration) -> bool {
        let deadline = Instant::now() + timeout;
        while self.is_busy() && Instant::now() < deadline {
            self.update();
            thread::sleep(Duration::from_millis(10));
        }
        !self.is_busy()
    }

    fn finish(&mut self, message: &str, is_error: bool) {
        if self.holds_build_lock {
            cmake_build::release_project_build(&self.project_root);
            self.holds_build_lock = false;
        }
        self.last_build_succeeded = !is_error;
        self.last_error = if is_error {
            message.to_string()
        } else {
            String::new()
        };
        self.push_log(message);
        self.state = ReleaseBuildState::Idle;
    }
}

impl Drop for ReleaseBuild {
    fn drop(&mut self) {
        self.cancel_flag.store(true, Ordering::Relaxed);
        if let Some(handle) = self.packing_handle.take() {
            let _ = handle.join();
        }
        if let Some(mut proc) = self.process.take() {
            proc.kill();
        }
        if self.holds_build_lock {
            cmake_build::release_project_build(&self.project_root);
            self.holds_build_lock = false;
        }
    }
}
