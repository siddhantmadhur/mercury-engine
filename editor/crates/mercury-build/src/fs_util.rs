// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Symlink-safe atomic file I/O, project cache/build directory guards, and engine SDK path resolution.
//!
//! Mirrors the editor/build subset of C++ `mercury/os/filesystem.{h,cc}`.

use std::collections::BTreeSet;
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::path::{Component, Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

/// Marker file placed inside every editor-created `.mercury/build/<config>` directory.
pub const EDITOR_BUILD_MARKER: &str = ".mercury-build";

static TEMP_COUNTER: AtomicU64 = AtomicU64::new(0);

/// Lexically normalizes a path by resolving `.` and `..` without hitting the filesystem.
pub fn lexically_normal(path: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    let mut has_root = false;
    let mut stack: Vec<Component<'_>> = Vec::new();
    for comp in path.components() {
        match comp {
            Component::Prefix(p) => {
                stack.clear();
                stack.push(Component::Prefix(p));
            }
            Component::RootDir => {
                has_root = true;
                stack.push(Component::RootDir);
            }
            Component::CurDir => {}
            Component::ParentDir => match stack.last() {
                Some(Component::Normal(_)) => {
                    stack.pop();
                }
                Some(Component::RootDir | Component::Prefix(_)) => {}
                _ => {
                    if !has_root {
                        stack.push(Component::ParentDir);
                    }
                }
            },
            Component::Normal(seg) => stack.push(Component::Normal(seg)),
        }
    }
    for comp in stack {
        out.push(comp.as_os_str());
    }
    if out.as_os_str().is_empty() {
        PathBuf::from(".")
    } else {
        out
    }
}

/// Rust equivalent of C++ `std::filesystem::weakly_canonical`: canonicalizes the
/// deepest existing ancestor and appends any remaining non-existent components
/// lexically normalized.
pub fn weakly_canonical(path: &Path) -> io::Result<PathBuf> {
    let abs = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir()?.join(path)
    };
    let normalized = lexically_normal(&abs);
    if let Ok(canon) = fs::canonicalize(&normalized) {
        return Ok(canon);
    }

    let mut existing = normalized.as_path();
    let mut missing: Vec<&std::ffi::OsStr> = Vec::new();
    while !existing.exists() {
        if let Some(name) = existing.file_name() {
            missing.push(name);
        }
        match existing.parent() {
            Some(parent) if parent != existing => existing = parent,
            _ => break,
        }
    }

    let mut base = fs::canonicalize(existing).unwrap_or_else(|_| existing.to_path_buf());
    for part in missing.into_iter().rev() {
        base.push(part);
    }
    Ok(lexically_normal(&base))
}

/// Converts a path to a forward-slash separated string (matching C++ `generic_string()`).
pub fn to_generic_string(path: &Path) -> String {
    let mut parts = Vec::new();
    let mut prefix_or_root = String::new();
    for comp in path.components() {
        match comp {
            Component::Prefix(p) => prefix_or_root.push_str(&p.as_os_str().to_string_lossy()),
            Component::RootDir => prefix_or_root.push('/'),
            Component::CurDir => parts.push(".".to_string()),
            Component::ParentDir => parts.push("..".to_string()),
            Component::Normal(s) => parts.push(s.to_string_lossy().into_owned()),
        }
    }
    if prefix_or_root.is_empty() {
        parts.join("/")
    } else if parts.is_empty() {
        prefix_or_root
    } else if prefix_or_root.ends_with('/') {
        format!("{prefix_or_root}{}", parts.join("/"))
    } else {
        format!("{prefix_or_root}/{}", parts.join("/"))
    }
}

/// Computes a relative path from `base` to `target` lexically (matching C++ `lexically_relative`).
pub fn lexically_relative(target: &Path, base: &Path) -> Option<PathBuf> {
    let target_norm = lexically_normal(target);
    let base_norm = lexically_normal(base);
    let t_comps: Vec<Component<'_>> = target_norm.components().collect();
    let b_comps: Vec<Component<'_>> = base_norm.components().collect();

    if t_comps.is_empty() || b_comps.is_empty() {
        return None;
    }
    // Must share the same root / prefix if either is absolute.
    let t_abs = target_norm.is_absolute();
    let b_abs = base_norm.is_absolute();
    if t_abs != b_abs {
        return None;
    }
    if let (Some(Component::Prefix(tp)), Some(Component::Prefix(bp))) =
        (t_comps.first(), b_comps.first())
        && tp != bp
    {
        return None;
    }

    let mut common = 0usize;
    while common < t_comps.len() && common < b_comps.len() && t_comps[common] == b_comps[common] {
        common += 1;
    }

    let mut out = PathBuf::new();
    for comp in &b_comps[common..] {
        if matches!(comp, Component::Normal(_)) {
            out.push("..");
        } else if matches!(comp, Component::ParentDir) {
            return None;
        }
    }
    for comp in &t_comps[common..] {
        out.push(comp.as_os_str());
    }
    if out.as_os_str().is_empty() {
        Some(PathBuf::from("."))
    } else {
        Some(out)
    }
}

fn open_exclusive_temp(base_path: &Path) -> io::Result<(PathBuf, fs::File)> {
    let nonce = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos() as u64)
        .unwrap_or(0)
        ^ (std::process::id() as u64).rotate_left(17);

    let mut last_err = io::Error::new(io::ErrorKind::AlreadyExists, "failed to create temp file");
    for _ in 0..16 {
        let seq = TEMP_COUNTER.fetch_add(1, Ordering::Relaxed);
        let mut temp_os = base_path.as_os_str().to_os_string();
        temp_os.push(format!(".{nonce}.{seq}.tmp"));
        let temp = PathBuf::from(temp_os);

        let mut opts = OpenOptions::new();
        opts.write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            opts.mode(0o666);
        }
        match opts.open(&temp) {
            Ok(file) => return Ok((temp, file)),
            Err(err) => last_err = err,
        }
    }
    Err(last_err)
}

/// Atomically writes `data` to `path` via an exclusive sibling temp file + rename.
///
/// Never follows a symlink planted at `path`; an existing symlink is atomically replaced.
pub fn write_file_atomic(path: &Path, data: impl AsRef<[u8]>) -> io::Result<()> {
    if path.as_os_str().is_empty() || path.file_name().is_none() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "path must have a filename",
        ));
    }
    if let Some(parent) = path.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
    }

    let (temp, mut file) = open_exclusive_temp(path)?;
    if let Err(err) = file.write_all(data.as_ref()).and_then(|()| file.flush()) {
        drop(file);
        let _ = fs::remove_file(&temp);
        return Err(err);
    }
    drop(file);
    if let Err(err) = fs::rename(&temp, path) {
        let _ = fs::remove_file(&temp);
        return Err(err);
    }
    Ok(())
}

/// Atomically copies `source` to `dest` via an exclusive temp file + rename.
///
/// Refuses to copy if `source` is a symlink or not a regular file; never follows a
/// symlink at `dest`.
pub fn copy_file_atomic(source: &Path, dest: &Path) -> io::Result<()> {
    if source.as_os_str().is_empty() || dest.as_os_str().is_empty() || dest.file_name().is_none() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "source and dest must be non-empty paths",
        ));
    }
    let src_meta = fs::symlink_metadata(source)?;
    if src_meta.file_type().is_symlink() || !src_meta.file_type().is_file() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "source must be a regular non-symlink file",
        ));
    }
    if let Some(parent) = dest.parent()
        && !parent.as_os_str().is_empty()
    {
        fs::create_dir_all(parent)?;
    }

    let mut reader = fs::File::open(source)?;
    let (temp, mut writer) = open_exclusive_temp(dest)?;
    let mut buf = [0u8; 64 * 1024];
    let copy_res = (|| -> io::Result<()> {
        loop {
            let n = reader.read(&mut buf)?;
            if n == 0 {
                break;
            }
            writer.write_all(&buf[..n])?;
        }
        writer.flush()
    })();
    drop(writer);
    if let Err(err) = copy_res {
        let _ = fs::remove_file(&temp);
        return Err(err);
    }
    let _ = fs::set_permissions(&temp, src_meta.permissions());
    if let Err(err) = fs::rename(&temp, dest) {
        let _ = fs::remove_file(&temp);
        return Err(err);
    }
    Ok(())
}

/// Returns true if `candidate` resolves inside `root` without escaping via `..` or
/// traversing any symlink below `root`.
pub fn is_path_contained_in(candidate: &Path, root: &Path) -> bool {
    if candidate.as_os_str().is_empty() || root.as_os_str().is_empty() {
        return false;
    }
    if candidate.to_string_lossy().contains('\0') {
        return false;
    }

    let norm_root = lexically_normal(root);
    let norm_cand = if candidate.is_absolute() {
        lexically_normal(candidate)
    } else {
        lexically_normal(&norm_root.join(candidate))
    };

    let Ok(real_root) = weakly_canonical(&norm_root) else {
        return false;
    };
    let Ok(real_cand) = weakly_canonical(&norm_cand) else {
        return false;
    };

    let Some(rel_real) = lexically_relative(&real_cand, &real_root) else {
        return false;
    };
    if rel_real.as_os_str().is_empty()
        || matches!(rel_real.components().next(), Some(Component::ParentDir))
    {
        return false;
    }

    let rel_from_root = lexically_relative(&norm_cand, &norm_root)
        .filter(|r| !matches!(r.components().next(), Some(Component::ParentDir)))
        .or_else(|| lexically_relative(&norm_cand, &real_root));
    let Some(rel_from_root) = rel_from_root else {
        return false;
    };
    if rel_from_root.as_os_str().is_empty()
        || matches!(rel_from_root.components().next(), Some(Component::ParentDir))
    {
        return false;
    }

    let mut cur = real_root;
    for part in rel_from_root.components() {
        let Component::Normal(seg) = part else {
            continue;
        };
        cur.push(seg);
        match fs::symlink_metadata(&cur) {
            Ok(meta) => {
                if meta.file_type().is_symlink() {
                    return false;
                }
            }
            Err(err) if err.kind() == io::ErrorKind::NotFound => {}
            Err(_) => return false,
        }
    }
    true
}

fn ensure_real_directory(dir: &Path, what: &str) -> Result<PathBuf, String> {
    match fs::symlink_metadata(dir) {
        Err(err) if err.kind() == io::ErrorKind::NotFound => {
            fs::create_dir_all(dir)
                .map_err(|e| format!("could not create {}: {e}", dir.display()))?;
            let meta = fs::symlink_metadata(dir)
                .map_err(|e| format!("could not inspect {}: {e}", dir.display()))?;
            if meta.file_type().is_symlink() || !meta.file_type().is_dir() {
                return Err(format!(
                    "{} is not a real {what} (it is a symlink or not a directory)",
                    dir.display()
                ));
            }
            Ok(dir.to_path_buf())
        }
        Ok(meta) => {
            if meta.file_type().is_symlink() || !meta.file_type().is_dir() {
                return Err(format!(
                    "{} is not a real {what} (it is a symlink or not a directory)",
                    dir.display()
                ));
            }
            Ok(dir.to_path_buf())
        }
        Err(err) => Err(format!(
            "{} is not a real {what} (it is a symlink or not a directory): {err}",
            dir.display()
        )),
    }
}

/// Ensures `<project_root>/.mercury` is a real directory, never a symlink.
pub fn ensure_project_cache_dir(project_root: &Path) -> Result<PathBuf, String> {
    if project_root.as_os_str().is_empty() {
        return Err("the project has no root folder".to_string());
    }
    ensure_real_directory(&project_root.join(".mercury"), "project cache folder")
}

/// Ensures a direct child of `.mercury` (e.g. `cmake`, `build`, `tmp`, `backups`) is a real directory.
pub fn ensure_project_cache_subdir(cache_dir: &Path, name: &str) -> Result<PathBuf, String> {
    if name.is_empty()
        || name == "."
        || name == ".."
        || name.contains('/')
        || name.contains('\\')
    {
        return Err("invalid cache folder name".to_string());
    }
    if cache_dir.as_os_str().is_empty() {
        return Err("the project cache folder is unavailable".to_string());
    }
    ensure_real_directory(&cache_dir.join(name), "cache folder")
}

/// Ensures a project content folder (`Source`, `src`, etc.) is a real directory inside `project_root`.
pub fn ensure_project_content_dir(project_root: &Path, name: &str) -> Result<PathBuf, String> {
    if name.is_empty()
        || name == "."
        || name == ".."
        || name.contains('/')
        || name.contains('\\')
    {
        return Err("invalid project folder name".to_string());
    }
    let dir = ensure_real_directory(&project_root.join(name), "content folder")?;
    let real_root = weakly_canonical(project_root)
        .map_err(|_| format!("could not resolve {}", project_root.display()))?;
    let real_dir =
        weakly_canonical(&dir).map_err(|_| format!("could not resolve {}", dir.display()))?;
    let rel = lexically_relative(&real_dir, &real_root);
    let inside = rel.as_ref().is_some_and(|r| {
        !r.as_os_str().is_empty()
            && r != Path::new(".")
            && !matches!(r.components().next(), Some(Component::ParentDir))
    });
    if !inside {
        return Err(format!(
            "{} resolves outside the project folder",
            dir.display()
        ));
    }
    Ok(dir)
}

/// True when `dir` carries the editor's `.mercury-build` marker file (and it is not a symlink).
pub fn is_editor_project_build_dir(dir: &Path) -> bool {
    fs::symlink_metadata(dir.join(EDITOR_BUILD_MARKER))
        .map(|m| m.file_type().is_file() && !m.file_type().is_symlink())
        .unwrap_or(false)
}

/// Ensures `<project_root>/.mercury/build/<config>` exists and was created by this editor.
///
/// Refuses pre-existing build directories without the `.mercury-build` marker so shipped
/// untrusted build output is never executed.
pub fn ensure_project_build_dir(project_root: &Path, config: &str) -> Result<PathBuf, String> {
    if config.is_empty()
        || config == "."
        || config == ".."
        || !config
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
    {
        return Err("invalid build configuration".to_string());
    }
    let cache = ensure_project_cache_dir(project_root)?;
    let build = ensure_project_cache_subdir(&cache, "build")?;
    let dir = build.join(config);

    match fs::symlink_metadata(&dir) {
        Ok(meta) => {
            if meta.file_type().is_symlink() || !meta.file_type().is_dir() {
                return Err(format!(
                    "{} is a symlink or not a directory; remove it",
                    dir.display()
                ));
            }
            if !is_editor_project_build_dir(&dir) {
                return Err(format!(
                    "{} contains build output that this editor did not create; remove it before building",
                    dir.display()
                ));
            }
            return Ok(dir);
        }
        Err(err) if err.kind() == io::ErrorKind::NotFound => {}
        Err(err) => {
            return Err(format!(
                "{} is a symlink or not a directory; remove it ({err})",
                dir.display()
            ));
        }
    }

    fs::create_dir_all(&dir).map_err(|e| format!("could not create {}: {e}", dir.display()))?;
    let marker = dir.join(EDITOR_BUILD_MARKER);
    write_file_atomic(
        &marker,
        "Generated by the Mercury Editor. This folder may be deleted.\n",
    )
    .map_err(|_| format!("could not write {}", marker.display()))?;
    Ok(dir)
}

/// Ensures `<project_root>/.mercury/cmake` is a real directory.
pub fn ensure_project_cmake_dir(project_root: &Path) -> Result<PathBuf, String> {
    let cache = ensure_project_cache_dir(project_root)?;
    ensure_project_cache_subdir(&cache, "cmake")
}

/// Returns the folder holding the running executable.
pub fn executable_dir() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|p| weakly_canonical(&p).ok().or(Some(p)))
        .and_then(|p| p.parent().map(Path::to_path_buf))
        .unwrap_or_else(|| std::env::current_dir().unwrap_or_default())
}

/// On macOS, returns `<App>.app/Contents/Resources` when running from an app bundle.
pub fn bundle_resources_dir() -> Option<PathBuf> {
    #[cfg(target_os = "macos")]
    {
        let exe_dir = executable_dir();
        if exe_dir.file_name().and_then(|n| n.to_str()) != Some("MacOS") {
            return None;
        }
        let contents = exe_dir.parent()?;
        if contents.file_name().and_then(|n| n.to_str()) != Some("Contents") {
            return None;
        }
        let app = contents.parent()?;
        if app.extension().and_then(|e| e.to_str()) != Some("app") {
            return None;
        }
        let resources = app.join("Contents").join("Resources");
        resources.is_dir().then_some(resources)
    }
    #[cfg(not(target_os = "macos"))]
    {
        None
    }
}

/// Resolved locations for the Mercury C++ SDK (headers, CMake package, libraries).
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct EngineSdkPaths {
    pub root: PathBuf,
    pub include_dirs: Vec<PathBuf>,
    pub cmake_dir: PathBuf,
    pub lib_dir: PathBuf,
    pub build_dir: PathBuf,
    pub development: bool,
}

impl EngineSdkPaths {
    pub fn is_valid(&self) -> bool {
        !self.root.as_os_str().is_empty()
    }
}

fn is_sdk_root(root: &Path) -> bool {
    root.join("include").join("mercury").is_dir() && root.join("cmake").is_dir()
}

fn is_trusted_sdk_path(path: &Path) -> bool {
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        let Ok(meta) = fs::symlink_metadata(path) else {
            return false;
        };
        if !meta.file_type().is_dir() || meta.file_type().is_symlink() {
            return false;
        }
        let uid = current_uid();
        if meta.uid() != uid && meta.uid() != 0 {
            return false;
        }
        if (meta.mode() & 0o022) != 0 {
            return false;
        }
        true
    }
    #[cfg(not(unix))]
    {
        path.is_dir()
    }
}

#[cfg(unix)]
fn current_uid() -> u32 {
    // Check ownership of a process-specific path or fall back to reading uid via `id -u`
    // without requiring `libc`. `/proc/self` on Linux or `stat` on current_exe/temp works,
    // and we cache the result once per process.
    use std::os::unix::fs::MetadataExt;
    use std::sync::OnceLock;
    static UID: OnceLock<u32> = OnceLock::new();
    *UID.get_or_init(|| {
        if let Ok(meta) = fs::metadata("/proc/self") {
            return meta.uid();
        }
        if let Ok(out) = Command::new("/usr/bin/id").arg("-u").output()
            && out.status.success()
            && let Ok(s) = String::from_utf8(out.stdout)
            && let Ok(parsed) = s.trim().parse::<u32>()
        {
            return parsed;
        }
        0
    })
}

fn is_trusted_sdk_root(root: &Path) -> bool {
    is_trusted_sdk_path(root) && is_trusted_sdk_path(&root.join("cmake"))
}

fn installed_sdk_paths(root: &Path) -> EngineSdkPaths {
    let mut include_dirs = vec![
        root.join("include").join("mercury"),
        root.join("include").join("editor"),
        root.join("include"),
    ];
    let glfw = root.join("include-glfw");
    if glfw.is_dir() {
        include_dirs.push(glfw);
    }
    EngineSdkPaths {
        root: root.to_path_buf(),
        include_dirs,
        cmake_dir: root.join("cmake"),
        lib_dir: root.join("lib"),
        build_dir: PathBuf::new(),
        development: false,
    }
}

fn development_sdk_paths(engine_dir: &Path, build_dir: &Path) -> EngineSdkPaths {
    if engine_dir.as_os_str().is_empty() {
        return EngineSdkPaths::default();
    }
    let mut include_dirs = vec![
        engine_dir.join("mercury"),
        engine_dir.join("editor"),
        engine_dir.join("third_party"),
    ];
    if !build_dir.as_os_str().is_empty() {
        include_dirs.push(build_dir.join("generated"));
        include_dirs.push(build_dir.join("generated").join("mercury"));
    }
    let mut cmake_dir = engine_dir.join("cmake");
    if !build_dir.as_os_str().is_empty() {
        let dev_cmake = build_dir.join("dev-sdk");
        if dev_cmake.join("MercuryConfig.cmake").is_file() {
            cmake_dir = dev_cmake;
        }
    }
    let lib_dir = if build_dir.as_os_str().is_empty() {
        PathBuf::new()
    } else {
        build_dir.join("lib")
    };
    EngineSdkPaths {
        root: engine_dir.to_path_buf(),
        include_dirs,
        cmake_dir,
        lib_dir,
        build_dir: build_dir.to_path_buf(),
        development: true,
    }
}

/// Resolves SDK paths from explicit locations (mirrors C++ `os::MakeEngineSdkPaths`).
pub fn make_engine_sdk_paths(
    exe_dir: &Path,
    bundle_resources: &Path,
    engine_dir: &Path,
    build_dir: &Path,
) -> EngineSdkPaths {
    let mut candidates = Vec::new();
    if !bundle_resources.as_os_str().is_empty() {
        candidates.push(bundle_resources.join("sdk"));
    }
    if !exe_dir.as_os_str().is_empty() {
        candidates.push(exe_dir.join("sdk"));
        if let Some(parent) = exe_dir.parent() {
            candidates.push(parent.join("sdk"));
        }
    }
    for candidate in candidates {
        if !is_sdk_root(&candidate) || !is_trusted_sdk_root(&candidate) {
            continue;
        }
        let mut paths = installed_sdk_paths(&candidate);
        if !build_dir.as_os_str().is_empty() && build_dir.is_dir() {
            paths.build_dir = build_dir.to_path_buf();
        }
        return paths;
    }
    development_sdk_paths(engine_dir, build_dir)
}

fn is_dev_build_dir(cand: &Path) -> bool {
    cand.join("dev-sdk").join("MercuryConfig.cmake").is_file()
        || cand.join("CMakeCache.txt").is_file()
}

fn dev_build_dir_freshness(cand: &Path) -> std::time::SystemTime {
    for rel in [
        "lib/libmercury.a",
        "lib/mercury.lib",
        "dev-sdk/MercuryConfig.cmake",
        "CMakeCache.txt",
    ] {
        if let Ok(m) = fs::metadata(cand.join(rel))
            && let Ok(t) = m.modified()
        {
            return t;
        }
    }
    std::time::UNIX_EPOCH
}

/// Resolves the development CMake build directory from the running executable location
/// before falling back to the freshest `build/*` preset under `engine_dir`.
pub fn detect_dev_build_dir_from(exe_dir: &Path, engine_dir: &Path) -> Option<PathBuf> {
    // 1. Prefer the build directory that owns the running executable
    //    (e.g. `build/release/bin/mercury_editor` -> `build/release`, or
    //    `build/release/cargo-target/release/mercury_editor` -> `build/release`).
    if !exe_dir.as_os_str().is_empty() {
        let mut cur = Some(exe_dir);
        for _ in 0..4 {
            if let Some(dir) = cur {
                if is_dev_build_dir(dir) {
                    return Some(dir.to_path_buf());
                }
                cur = dir.parent();
            } else {
                break;
            }
        }
    }

    // 2. Fallback: pick the most recently built dev build dir under `engine_dir`
    //    (preferring `build/release` over stale `build/debug` on ties).
    if engine_dir.as_os_str().is_empty() {
        return None;
    }
    let mut best: Option<(PathBuf, std::time::SystemTime)> = None;
    for name in ["build/release", "build/debug", "build"] {
        let cand = engine_dir.join(name);
        if !is_dev_build_dir(&cand) {
            continue;
        }
        let stamp = dev_build_dir_freshness(&cand);
        if best.as_ref().is_none_or(|(_, best_stamp)| stamp > *best_stamp) {
            best = Some((cand, stamp));
        }
    }
    best.map(|(dir, _)| dir)
}

/// Detects the Mercury engine repository root and build directory when running in development.
fn detect_dev_engine_and_build_dirs() -> (PathBuf, PathBuf) {
    let env_engine = std::env::var_os("MERCURY_ENGINE_DIR").map(PathBuf::from);
    let env_build = std::env::var_os("MERCURY_BUILD_DIR").map(PathBuf::from);
    let exe_dir = executable_dir();

    let engine_dir = env_engine
        .or_else(|| option_env!("MERCURY_ENGINE_DIR").map(PathBuf::from))
        .or_else(|| {
            // Walk up from executable_dir or CARGO_MANIFEST_DIR looking for CMakeLists.txt + mercury/
            for start in [exe_dir.as_path(), Path::new(env!("CARGO_MANIFEST_DIR"))] {
                if start.as_os_str().is_empty() {
                    continue;
                }
                let mut cur = Some(start);
                while let Some(dir) = cur {
                    if dir.join("CMakeLists.txt").is_file() && dir.join("mercury").is_dir() {
                        return Some(dir.to_path_buf());
                    }
                    cur = dir.parent();
                }
            }
            None
        })
        .unwrap_or_default();

    let build_dir = env_build
        .or_else(|| {
            // Prefer the build directory owning the running binary (e.g. build/release/bin/mercury_editor).
            if !exe_dir.as_os_str().is_empty() {
                let mut cur = Some(exe_dir.as_path());
                for _ in 0..4 {
                    if let Some(dir) = cur {
                        if is_dev_build_dir(dir) {
                            return Some(dir.to_path_buf());
                        }
                        cur = dir.parent();
                    } else {
                        break;
                    }
                }
            }
            None
        })
        .or_else(|| {
            option_env!("MERCURY_BUILD_DIR")
                .map(PathBuf::from)
                .filter(|p| is_dev_build_dir(p))
        })
        .or_else(|| detect_dev_build_dir_from(&exe_dir, &engine_dir))
        .unwrap_or_default();

    (engine_dir, build_dir)
}

/// Resolves the SDK the running editor belongs to.
pub fn engine_sdk_dir() -> EngineSdkPaths {
    let exe = executable_dir();
    let bundle = bundle_resources_dir().unwrap_or_default();
    let (engine_dir, build_dir) = detect_dev_engine_and_build_dirs();
    make_engine_sdk_paths(&exe, &bundle, &engine_dir, &build_dir)
}

fn first_existing_dir(candidates: &[PathBuf]) -> PathBuf {
    for path in candidates {
        if !path.as_os_str().is_empty() && path.is_dir() {
            return path.clone();
        }
    }
    candidates.last().cloned().unwrap_or_default()
}

fn resource_candidates(folder: &str, compiled: PathBuf) -> Vec<PathBuf> {
    let mut candidates = Vec::new();
    if folder == "materials" {
        if let Ok(env) = std::env::var("MERCURY_MATERIAL_PATH")
            && !env.is_empty()
        {
            candidates.push(PathBuf::from(env));
        }
    } else if folder == "ui"
        && let Ok(env) = std::env::var("MERCURY_UI_RESOURCE_PATH")
        && !env.is_empty()
    {
        candidates.push(PathBuf::from(env));
    }
    if let Ok(sdk) = std::env::var("MERCURY_SDK")
        && !sdk.is_empty()
    {
        let p = PathBuf::from(sdk);
        candidates.push(p.join(folder));
        if let Some(parent) = p.parent() {
            candidates.push(parent.join(folder));
        }
    }
    if let Some(resources) = bundle_resources_dir() {
        candidates.push(resources.join(folder));
    }
    let exe = executable_dir();
    if !exe.as_os_str().is_empty() {
        candidates.push(exe.join(folder));
        candidates.push(exe.join("Resources").join(folder));
    }
    candidates.push(compiled);
    candidates
}

fn web_build_roots() -> Vec<PathBuf> {
    let mut roots = Vec::new();
    let (engine_dir, build_dir) = detect_dev_engine_and_build_dirs();
    if !build_dir.as_os_str().is_empty()
        && let Some(parent) = build_dir.parent()
    {
        roots.push(parent.join("web-release"));
        roots.push(parent.join("web-debug"));
    }
    if !engine_dir.as_os_str().is_empty() {
        roots.push(engine_dir.join("build").join("web-release"));
        roots.push(engine_dir.join("build").join("web-debug"));
    }
    roots
}

pub fn engine_ui_resource_dir() -> PathBuf {
    let (engine_dir, _) = detect_dev_engine_and_build_dirs();
    let compiled = if engine_dir.as_os_str().is_empty() {
        PathBuf::from("mercury/ui/resources")
    } else {
        engine_dir.join("mercury").join("ui").join("resources")
    };
    first_existing_dir(&resource_candidates("ui", compiled))
}

pub fn engine_material_dir() -> PathBuf {
    let (_, build_dir) = detect_dev_engine_and_build_dirs();
    let compiled = if build_dir.as_os_str().is_empty() {
        PathBuf::from("materials")
    } else {
        build_dir.join("materials")
    };
    first_existing_dir(&resource_candidates("materials", compiled))
}

pub fn engine_web_material_dir() -> PathBuf {
    let (_, build_dir) = detect_dev_engine_and_build_dirs();
    let compiled = if build_dir.as_os_str().is_empty() {
        PathBuf::from("materials_web")
    } else {
        build_dir.join("materials_web")
    };
    let mut candidates = resource_candidates("materials_web", compiled);
    for root in web_build_roots() {
        candidates.push(root.join("materials"));
    }
    first_existing_dir(&candidates)
}

pub fn engine_web_template_dir() -> PathBuf {
    let (engine_dir, _) = detect_dev_engine_and_build_dirs();
    let compiled = if engine_dir.as_os_str().is_empty() {
        PathBuf::from("mercury/web")
    } else {
        engine_dir.join("mercury").join("web")
    };
    first_existing_dir(&resource_candidates("web", compiled))
}

pub fn engine_web_player_dir() -> Option<PathBuf> {
    if let Some(resources) = bundle_resources_dir() {
        let dir = resources.join("web-player");
        if dir.join("mercury_player.wasm").is_file() {
            return Some(dir);
        }
    }
    let exe = executable_dir();
    if !exe.as_os_str().is_empty() {
        let dir = exe.join("web-player");
        if dir.join("mercury_player.wasm").is_file() {
            return Some(dir);
        }
    }
    for root in web_build_roots() {
        let bin = root.join("bin");
        if bin.join("mercury_player.js").is_file() && bin.join("mercury_player.wasm").is_file() {
            return Some(bin);
        }
    }
    None
}

pub fn engine_web_sdk_cmake_dir() -> Option<PathBuf> {
    if let Some(resources) = bundle_resources_dir() {
        let dir = resources.join("sdk-web").join("cmake");
        if dir.join("MercuryConfig.cmake").is_file() {
            return Some(dir);
        }
    }
    let exe = executable_dir();
    if !exe.as_os_str().is_empty() {
        let dir = exe.join("sdk-web").join("cmake");
        if dir.join("MercuryConfig.cmake").is_file() {
            return Some(dir);
        }
    }
    for root in web_build_roots() {
        let installed = root.join("sdk-install").join("sdk").join("cmake");
        if installed.join("MercuryConfig.cmake").is_file() {
            return Some(installed);
        }
        let dev_sdk = root.join("dev-sdk");
        if dev_sdk.join("MercuryConfig.cmake").is_file() {
            return Some(dev_sdk);
        }
    }
    None
}

/// Returns true if an executable named `program` exists on `PATH`.
pub fn is_on_path(program: &str) -> bool {
    if program.is_empty() {
        return false;
    }
    let Some(path_var) = std::env::var_os("PATH") else {
        return false;
    };
    #[cfg(windows)]
    let names: Vec<String> = if program.ends_with(".exe") {
        vec![program.to_string()]
    } else {
        vec![program.to_string(), format!("{program}.exe")]
    };
    #[cfg(not(windows))]
    let names = vec![program.to_string()];

    for dir in std::env::split_paths(&path_var) {
        for name in &names {
            let candidate = dir.join(name);
            if candidate.is_file() {
                #[cfg(unix)]
                {
                    use std::os::unix::fs::PermissionsExt;
                    if let Ok(meta) = fs::metadata(&candidate)
                        && (meta.permissions().mode() & 0o111) != 0
                    {
                        return true;
                    }
                }
                #[cfg(not(unix))]
                {
                    return true;
                }
            }
        }
    }
    false
}

/// Spawns a command detached from stdin/stdout/stderr so the editor never blocks on it.
pub fn launch_detached(args: &[String]) -> Result<(), String> {
    let Some((prog, rest)) = args.split_first() else {
        return Err("empty command".to_string());
    };
    Command::new(prog)
        .args(rest)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .map(|_| ())
        .map_err(|e| format!("could not launch {prog}: {e}"))
}

/// Returns true when two paths refer to the same underlying filesystem entry.
pub fn paths_equivalent(a: &Path, b: &Path) -> bool {
    if let (Ok(ca), Ok(cb)) = (fs::canonicalize(a), fs::canonicalize(b)) {
        return ca == cb;
    }
    false
}

/// Returns the sorted set of exact directory entry names in `dir` (as stored on disk).
pub fn exact_dir_entries(dir: &Path) -> BTreeSet<String> {
    let mut names = BTreeSet::new();
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten() {
            names.insert(entry.file_name().to_string_lossy().into_owned());
        }
    }
    names
}
