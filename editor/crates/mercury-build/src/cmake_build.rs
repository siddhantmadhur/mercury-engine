// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! CMake discovery, configure/build arguments, staleness checks, serialized build lock,
//! async child-process management (`ManagedProcess`), and `<target> --dump-schema`.
//!
//! Mirrors C++ `editor/cmake_build.h` and `mercury/os/process.{h,cc}`.

use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use crate::fs_util::{
    copy_file_atomic, engine_sdk_dir, engine_web_sdk_cmake_dir, is_path_contained_in,
    lexically_normal, weakly_canonical,
};
use crate::project::{AssetCopySpec, ProjectFile};
use crate::trust::ProjectTrust;

/// Returns the engine checkout's build directory in development builds (empty in packaged editors).
pub fn build_dir() -> PathBuf {
    engine_sdk_dir().build_dir
}

/// True for debug builds.
pub const fn is_debug_build() -> bool {
    cfg!(debug_assertions)
}

/// Returns the CMake package directory exposed by the running editor's SDK (containing `MercuryConfig.cmake`).
pub fn sdk_cmake_dir() -> Option<PathBuf> {
    let sdk = engine_sdk_dir();
    if sdk.cmake_dir.as_os_str().is_empty() {
        return None;
    }
    sdk.cmake_dir
        .join("MercuryConfig.cmake")
        .exists()
        .then_some(sdk.cmake_dir)
}

/// Returns the WebAssembly SDK CMake directory if installed or built.
pub fn web_sdk_cmake_dir() -> Option<PathBuf> {
    engine_web_sdk_cmake_dir()
}

/// Locates `Emscripten.cmake` (checked in `EMSDK`, Homebrew, `/usr/share`, or SDK wrapper).
pub fn emscripten_toolchain_file() -> Option<PathBuf> {
    if let Ok(emsdk) = std::env::var("EMSDK")
        && !emsdk.is_empty()
    {
        let tc = PathBuf::from(emsdk)
            .join("upstream")
            .join("emscripten")
            .join("cmake")
            .join("Modules")
            .join("Platform")
            .join("Emscripten.cmake");
        if tc.is_file() {
            return Some(tc);
        }
    }
    for candidate in [
        "/opt/homebrew/opt/emscripten/libexec/cmake/Modules/Platform/Emscripten.cmake",
        "/usr/local/opt/emscripten/libexec/cmake/Modules/Platform/Emscripten.cmake",
        "/usr/share/emscripten/cmake/Modules/Platform/Emscripten.cmake",
    ] {
        let p = PathBuf::from(candidate);
        if p.is_file() {
            return Some(p);
        }
    }
    let sdk = engine_sdk_dir();
    if !sdk.root.as_os_str().is_empty() {
        let wrapper = sdk.root.join("cmake").join("EmscriptenToolchain.cmake");
        if wrapper.is_file() {
            return Some(wrapper);
        }
    }
    None
}

/// Returns `<build_dir>/bin/<target>[.exe]`.
pub fn project_executable(build_dir: &Path, target: &str) -> PathBuf {
    if build_dir.as_os_str().is_empty() {
        return PathBuf::new();
    }
    #[cfg(windows)]
    {
        build_dir.join("bin").join(format!("{target}.exe"))
    }
    #[cfg(not(windows))]
    {
        build_dir.join("bin").join(target)
    }
}

/// Returns `<project_root>/.mercury/cmake`.
pub fn project_cmake_dir(project_root: &Path) -> PathBuf {
    project_root.join(".mercury").join("cmake")
}

/// Builds CMake configure arguments for a native desktop project tree.
pub fn configure_arguments(
    source_dir: &Path,
    build_dir: &Path,
    sdk_cmake_dir: &Path,
    build_type: &str,
) -> Vec<String> {
    let mut args = vec![
        "cmake".to_string(),
        "-S".to_string(),
        source_dir.to_string_lossy().into_owned(),
        "-B".to_string(),
        build_dir.to_string_lossy().into_owned(),
        "-G".to_string(),
        "Ninja".to_string(),
        format!("-DCMAKE_BUILD_TYPE={build_type}"),
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON".to_string(),
        format!("-DMercury_DIR={}", sdk_cmake_dir.display()),
    ];
    #[cfg(target_os = "macos")]
    args.push("-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0".to_string());

    if let Ok(c_launcher) = std::env::var("CMAKE_C_COMPILER_LAUNCHER")
        && !c_launcher.is_empty()
    {
        args.push(format!("-DCMAKE_C_COMPILER_LAUNCHER={c_launcher}"));
    }
    if let Ok(cxx_launcher) = std::env::var("CMAKE_CXX_COMPILER_LAUNCHER")
        && !cxx_launcher.is_empty()
    {
        args.push(format!("-DCMAKE_CXX_COMPILER_LAUNCHER={cxx_launcher}"));
    }
    args
}

/// Builds CMake configure arguments for an Emscripten WebAssembly project tree.
pub fn web_configure_arguments(
    source_dir: &Path,
    build_dir: &Path,
    web_sdk_cmake_dir: &Path,
    build_type: &str,
) -> Vec<String> {
    let mut args = vec![
        "cmake".to_string(),
        "-S".to_string(),
        source_dir.to_string_lossy().into_owned(),
        "-B".to_string(),
        build_dir.to_string_lossy().into_owned(),
        "-G".to_string(),
        "Ninja".to_string(),
        format!("-DCMAKE_BUILD_TYPE={build_type}"),
        format!("-DMercury_DIR={}", web_sdk_cmake_dir.display()),
    ];
    if let Some(toolchain) = emscripten_toolchain_file() {
        args.push(format!("-DCMAKE_TOOLCHAIN_FILE={}", toolchain.display()));
    }
    args
}

/// Builds `cmake --build <build_dir> --target <target>`.
pub fn build_arguments(build_dir: &Path, target: &str) -> Vec<String> {
    vec![
        "cmake".to_string(),
        "--build".to_string(),
        build_dir.to_string_lossy().into_owned(),
        "--target".to_string(),
        target.to_string(),
    ]
}

/// Reads a single key value from `CMakeCache.txt` (`KEY:TYPE=VALUE`).
pub fn read_cmake_cache_value(cache_file: &Path, key: &str) -> Option<String> {
    let text = fs::read_to_string(cache_file).ok()?;
    for line in text.lines() {
        if line.is_empty() || line.starts_with('#') || line.starts_with('/') {
            continue;
        }
        let Some(colon) = line.find(':') else {
            continue;
        };
        let Some(eq) = line.find('=') else {
            continue;
        };
        if eq < colon {
            continue;
        }
        if &line[..colon] == key {
            return Some(line[eq + 1..].trim_end_matches(['\r', '\n']).to_string());
        }
    }
    None
}

/// Compares two paths after weak canonicalization (falling back to lexical normalization).
pub fn same_normalized_path(a: &Path, b: &Path) -> bool {
    if let (Ok(ca), Ok(cb)) = (weakly_canonical(a), weakly_canonical(b)) {
        return ca == cb;
    }
    lexically_normal(a) == lexically_normal(b)
}

/// True when `CMakeCache.txt` points at a different source dir or `Mercury_DIR`.
pub fn cache_source_or_sdk_changed(
    source_dir: &Path,
    build_dir: &Path,
    sdk_cmake_dir: Option<&Path>,
) -> bool {
    let cache = build_dir.join("CMakeCache.txt");
    if let Some(cached_home) = read_cmake_cache_value(&cache, "CMAKE_HOME_DIRECTORY")
        && !cached_home.is_empty()
        && !same_normalized_path(Path::new(&cached_home), source_dir)
    {
        return true;
    }
    if let Some(sdk) = sdk_cmake_dir
        && !sdk.as_os_str().is_empty()
        && let Some(cached_sdk) = read_cmake_cache_value(&cache, "Mercury_DIR")
        && !cached_sdk.is_empty()
        && !same_normalized_path(Path::new(&cached_sdk), sdk)
    {
        return true;
    }
    false
}

/// True when there is no completed Ninja cache yet, `CMakeLists.txt`/SDK files changed
/// since the last configure, or the source/SDK paths moved.
pub fn needs_configure(
    source_dir: &Path,
    build_dir: &Path,
    sdk_cmake_dir: Option<&Path>,
) -> bool {
    let cache = build_dir.join("CMakeCache.txt");
    let ninja = build_dir.join("build.ninja");
    if !cache.exists() || !ninja.exists() {
        return true;
    }
    if cache_source_or_sdk_changed(source_dir, build_dir, sdk_cmake_dir) {
        return true;
    }
    let Ok(stamp_time) = fs::metadata(&ninja).and_then(|m| m.modified()) else {
        return true;
    };
    for name in ["CMakeLists.txt", "CMakePresets.json"] {
        let file = source_dir.join(name);
        if let Ok(file_time) = fs::metadata(&file).and_then(|m| m.modified())
            && file_time > stamp_time
        {
            return true;
        }
    }
    if let Some(sdk) = sdk_cmake_dir
        && !sdk.as_os_str().is_empty()
    {
        for name in ["MercuryConfig.cmake", "MercuryGame.cmake", "MercuryGameSdk.cmake"] {
            let file = sdk.join(name);
            if let Ok(file_time) = fs::metadata(&file).and_then(|m| m.modified())
                && file_time > stamp_time
            {
                return true;
            }
        }
    }
    false
}

/// Removes a partial `CMakeCache.txt` and `CMakeFiles` left by an interrupted/failed configure
/// when `build.ninja` was never generated.
pub fn clean_incomplete_configure(build_dir: &Path) {
    if build_dir.join("build.ninja").exists() {
        return;
    }
    let _ = fs::remove_file(build_dir.join("CMakeCache.txt"));
    let _ = fs::remove_dir_all(build_dir.join("CMakeFiles"));
}

/// Removes an incomplete configure OR a cache whose source dir / SDK dir no longer matches.
pub fn clean_stale_configure(
    source_dir: &Path,
    build_dir: &Path,
    sdk_cmake_dir: Option<&Path>,
) {
    clean_incomplete_configure(build_dir);
    if cache_source_or_sdk_changed(source_dir, build_dir, sdk_cmake_dir) {
        let _ = fs::remove_file(build_dir.join("CMakeCache.txt"));
        let _ = fs::remove_file(build_dir.join("build.ninja"));
        let _ = fs::remove_dir_all(build_dir.join("CMakeFiles"));
    }
}

// ---------------------------------------------------------------------------
// Global project build lock (serializes concurrent CMake runs)
// ---------------------------------------------------------------------------

fn active_project_build() -> &'static Mutex<Option<PathBuf>> {
    static ACTIVE: OnceLock<Mutex<Option<PathBuf>>> = OnceLock::new();
    ACTIVE.get_or_init(|| Mutex::new(None))
}

pub fn try_acquire_project_build(root: &Path) -> bool {
    let mut guard = active_project_build()
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    if guard.is_some() {
        return false;
    }
    *guard = Some(root.to_path_buf());
    true
}

pub fn release_project_build(root: &Path) {
    let mut guard = active_project_build()
        .lock()
        .unwrap_or_else(|e| e.into_inner());
    if guard.as_deref() == Some(root) {
        *guard = None;
    }
}

pub fn is_project_build_busy() -> bool {
    active_project_build()
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .is_some()
}

// ---------------------------------------------------------------------------
// PATH augmentation for macOS Finder / LaunchServices GUI launches
// ---------------------------------------------------------------------------

/// Inserts missing existing directories from `extra_dirs` ahead of standard Unix system
/// directories (`/usr/bin`, `/bin`, `/usr/sbin`, `/sbin`) while preserving order and
/// deduplicating entries.
pub fn build_augmented_tool_path(current_path: &str, extra_dirs: &[PathBuf]) -> String {
    #[cfg(windows)]
    const SEP: char = ';';
    #[cfg(not(windows))]
    const SEP: char = ':';

    let mut entries: Vec<String> = Vec::new();
    for token in current_path.split(SEP) {
        if !token.is_empty() && !entries.iter().any(|e| e == token) {
            entries.push(token.to_string());
        }
    }

    let mut to_insert: Vec<String> = Vec::new();
    for dir in extra_dirs {
        if dir.as_os_str().is_empty() {
            continue;
        }
        let dir_str = dir.to_string_lossy().into_owned();
        if entries.iter().any(|e| e == &dir_str) || to_insert.iter().any(|e| e == &dir_str) {
            continue;
        }
        if dir.is_dir() {
            to_insert.push(dir_str);
        }
    }

    #[cfg(not(windows))]
    let insert_idx = entries
        .iter()
        .position(|e| matches!(e.as_str(), "/usr/bin" | "/bin" | "/usr/sbin" | "/sbin"))
        .unwrap_or(entries.len());
    #[cfg(windows)]
    let insert_idx = entries.len();

    entries.splice(insert_idx..insert_idx, to_insert);
    entries.join(&SEP.to_string())
}

/// Computes the macOS GUI-augmented `PATH` string (without mutating global env in Rust 2024).
pub fn macos_gui_augmented_path() -> String {
    let raw = std::env::var("PATH").unwrap_or_default();
    #[cfg(target_os = "macos")]
    {
        let mut extra = Vec::new();
        if let Ok(home) = std::env::var("HOME")
            && !home.is_empty()
        {
            extra.push(PathBuf::from(home).join(".local").join("bin"));
        }
        extra.push(PathBuf::from("/opt/homebrew/bin"));
        extra.push(PathBuf::from("/opt/homebrew/sbin"));
        extra.push(PathBuf::from("/usr/local/bin"));
        extra.push(PathBuf::from("/usr/local/go/bin"));
        extra.push(PathBuf::from("/Applications/CMake.app/Contents/bin"));
        build_augmented_tool_path(&raw, &extra)
    }
    #[cfg(not(target_os = "macos"))]
    {
        raw
    }
}

// ---------------------------------------------------------------------------
// ManagedProcess: async child process with piped stdin, merged output queue & kill
// ---------------------------------------------------------------------------

/// Asynchronous child process with non-blocking output streaming, stdin writes, and cancellation.
pub struct ManagedProcess {
    child: Child,
    stdin: Option<ChildStdin>,
    output: Arc<Mutex<Vec<String>>>,
    stdout_thread: Option<JoinHandle<()>>,
    stderr_thread: Option<JoinHandle<()>>,
    exit_code: Option<i32>,
    exit_signal: Option<i32>,
}

impl ManagedProcess {
    /// Spawns `args` in `working_dir` with optional `environment` entries (`KEY=VALUE` to set,
    /// `KEY` without `=` to unset).
    pub fn start(
        args: &[String],
        working_dir: Option<&Path>,
        environment: &[String],
    ) -> Result<Self, String> {
        let Some((program, rest)) = args.split_first() else {
            return Err("empty command".to_string());
        };
        let mut cmd = Command::new(program);
        cmd.args(rest)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());

        let augmented_path = macos_gui_augmented_path();
        if !augmented_path.is_empty() {
            cmd.env("PATH", augmented_path);
        }

        if let Some(dir) = working_dir
            && !dir.as_os_str().is_empty()
        {
            cmd.current_dir(dir);
        }

        for kv in environment {
            if let Some((key, val)) = kv.split_once('=') {
                if !key.is_empty() {
                    cmd.env(key, val);
                }
            } else if !kv.is_empty() {
                cmd.env_remove(kv);
            }
        }

        let mut child = cmd
            .spawn()
            .map_err(|e| format!("could not start {program}: {e}"))?;

        let stdin = child.stdin.take();
        let output = Arc::new(Mutex::new(Vec::<String>::new()));

        let stdout_thread = child.stdout.take().map(|out| {
            let buf = Arc::clone(&output);
            thread::spawn(move || {
                let reader = BufReader::new(out);
                for line in reader.lines().map_while(Result::ok) {
                    let clean = line.trim_end_matches('\r').to_string();
                    if let Ok(mut guard) = buf.lock() {
                        guard.push(clean);
                    }
                }
            })
        });

        let stderr_thread = child.stderr.take().map(|err| {
            let buf = Arc::clone(&output);
            thread::spawn(move || {
                let reader = BufReader::new(err);
                for line in reader.lines().map_while(Result::ok) {
                    let clean = line.trim_end_matches('\r').to_string();
                    if let Ok(mut guard) = buf.lock() {
                        guard.push(clean);
                    }
                }
            })
        });

        Ok(Self {
            child,
            stdin,
            output,
            stdout_thread,
            stderr_thread,
            exit_code: None,
            exit_signal: None,
        })
    }

    pub fn pid(&self) -> u32 {
        self.child.id()
    }

    /// Writes `data` to the child's stdin and flushes.
    pub fn write_stdin(&mut self, data: &str) -> bool {
        let Some(stdin) = self.stdin.as_mut() else {
            return false;
        };
        stdin.write_all(data.as_bytes()).is_ok() && stdin.flush().is_ok()
    }

    /// Drains all buffered stdout/stderr lines collected since the last call.
    pub fn take_output(&self) -> Vec<String> {
        let mut guard = self.output.lock().unwrap_or_else(|e| e.into_inner());
        std::mem::take(&mut *guard)
    }

    /// Non-blocking check of whether the child is still running.
    pub fn is_running(&mut self) -> bool {
        if self.exit_code.is_some() {
            return false;
        }
        match self.child.try_wait() {
            Ok(Some(status)) => {
                self.exit_code = Some(status.code().unwrap_or(-1));
                #[cfg(unix)]
                {
                    use std::os::unix::process::ExitStatusExt;
                    self.exit_signal = status.signal();
                }
                self.join_readers();
                false
            }
            Ok(None) => true,
            Err(_) => {
                self.exit_code = Some(-1);
                self.join_readers();
                false
            }
        }
    }

    /// Returns the exit code if the process has finished.
    pub fn exit_code(&mut self) -> Option<i32> {
        let _ = self.is_running();
        self.exit_code
    }

    /// Returns a human-readable termination description (`exit code N` or `signal N`).
    pub fn exit_description(&mut self) -> String {
        let code = self.exit_code().unwrap_or(-1);
        if let Some(sig) = self.exit_signal {
            format!("signal {sig}")
        } else {
            format!("exit code {code}")
        }
    }

    /// Terminates the process and collects any final output.
    pub fn kill(&mut self) {
        self.stdin.take();
        let _ = self.child.kill();
        if let Ok(status) = self.child.wait()
            && self.exit_code.is_none()
        {
            self.exit_code = Some(status.code().unwrap_or(-1));
        }
        self.join_readers();
    }

    fn join_readers(&mut self) {
        if let Some(t) = self.stdout_thread.take() {
            let _ = t.join();
        }
        if let Some(t) = self.stderr_thread.take() {
            let _ = t.join();
        }
    }
}

impl Drop for ManagedProcess {
    fn drop(&mut self) {
        if self.is_running() {
            self.kill();
        }
    }
}

/// Runs a command synchronously while streaming output lines to `on_line` and honoring `cancel`
/// and `timeout`. Returns the exit code on completion.
pub fn run_command_streaming<F>(
    args: &[String],
    working_dir: Option<&Path>,
    environment: &[String],
    cancel: Option<&AtomicBool>,
    timeout: Option<Duration>,
    mut on_line: F,
) -> Result<i32, String>
where
    F: FnMut(String),
{
    let mut proc = ManagedProcess::start(args, working_dir, environment)?;
    let started = Instant::now();
    while proc.is_running() {
        for line in proc.take_output() {
            on_line(line);
        }
        if cancel.is_some_and(|c| c.load(Ordering::Relaxed)) {
            proc.kill();
            for line in proc.take_output() {
                on_line(line);
            }
            return Err("cancelled".to_string());
        }
        if let Some(limit) = timeout
            && started.elapsed() >= limit
        {
            proc.kill();
            for line in proc.take_output() {
                on_line(line);
            }
            return Err("timed out".to_string());
        }
        thread::sleep(Duration::from_millis(10));
    }
    for line in proc.take_output() {
        on_line(line);
    }
    Ok(proc.exit_code().unwrap_or(-1))
}

/// Runs `<executable> <project_file> --dump-schema <schema_path>` with a timeout.
pub fn dump_script_schema<F>(
    executable: &Path,
    project_file: &Path,
    schema_path: &Path,
    working_dir: &Path,
    timeout: Duration,
    cancel: Option<&AtomicBool>,
    on_line: F,
) -> Result<(), String>
where
    F: FnMut(String),
{
    let args = vec![
        executable.to_string_lossy().into_owned(),
        project_file.to_string_lossy().into_owned(),
        "--dump-schema".to_string(),
        schema_path.to_string_lossy().into_owned(),
    ];
    let code = run_command_streaming(&args, Some(working_dir), &[], cancel, Some(timeout), on_line)?;
    if code != 0 {
        return Err(format!("schema dump exited with code {code}"));
    }
    Ok(())
}

/// Executes `[build.props] pre_build_commands` directly via `Command::new(&argv[0]).args(&argv[1..])`
/// (never via a shell) in `project_root`.
///
/// Strictly gated on [`ProjectTrust::is_project_trusted`] unless `skip_pre_build` is `true`
/// or `commands` is empty.
pub fn run_pre_build_commands<F>(
    project_root: &Path,
    commands: &[Vec<String>],
    trust: &ProjectTrust,
    skip_pre_build: bool,
    cancel: Option<&AtomicBool>,
    timeout_per_cmd: Option<Duration>,
    mut on_line: F,
) -> Result<(), String>
where
    F: FnMut(String),
{
    if skip_pre_build || commands.is_empty() {
        return Ok(());
    }
    if !trust.is_project_trusted(project_root) {
        return Err(
            "This project is not trusted, so its [build.props] pre_build_commands were not run. Use Project > Trust Project… and accept the prompt first (or pass --no-pre-build / skip_pre_build: true to skip)."
                .to_string(),
        );
    }
    for (idx, argv) in commands.iter().enumerate() {
        if !ProjectFile::is_valid_pre_build_argv(argv) {
            return Err(format!(
                "invalid pre_build_commands[{idx}]: expected a non-empty argv array with a valid executable name"
            ));
        }
        on_line(format!("> {}", argv.join(" ")));
        let code = run_command_streaming(
            argv,
            Some(project_root),
            &[],
            cancel,
            timeout_per_cmd,
            &mut on_line,
        )?;
        if code != 0 {
            return Err(format!(
                "pre-build command '{}' exited with code {code}",
                argv.join(" ")
            ));
        }
    }
    Ok(())
}

/// Executes `[build.props] extra_asset_copies` before cooking/building.
///
/// Both `src` and `dst` must be strictly contained inside `project_root` (rejecting
/// absolute paths, `..` traversal, and any symlink traversal or symlink source/dest).
/// Returns the number of files copied.
pub fn run_extra_asset_copies(
    project_root: &Path,
    copies: &[AssetCopySpec],
) -> Result<usize, String> {
    if copies.is_empty() {
        return Ok(0);
    }
    let mut copied = 0usize;
    for (idx, spec) in copies.iter().enumerate() {
        if !ProjectFile::is_valid_asset_copy_rel_path(&spec.src) {
            return Err(format!(
                "extra_asset_copies[{idx}]: invalid src path '{}' (must stay inside project root)",
                spec.src
            ));
        }
        if !ProjectFile::is_valid_asset_copy_rel_path(&spec.dst) {
            return Err(format!(
                "extra_asset_copies[{idx}]: invalid dst path '{}' (must stay inside project root)",
                spec.dst
            ));
        }
        let src_abs = project_root.join(&spec.src);
        let dst_abs = project_root.join(&spec.dst);
        if !is_path_contained_in(&src_abs, project_root) {
            return Err(format!(
                "extra_asset_copies[{idx}]: src '{}' escapes project root or traverses a symlink",
                spec.src
            ));
        }
        if !is_path_contained_in(&dst_abs, project_root) {
            return Err(format!(
                "extra_asset_copies[{idx}]: dst '{}' escapes project root or traverses a symlink",
                spec.dst
            ));
        }

        let src_meta = fs::symlink_metadata(&src_abs).map_err(|e| {
            format!(
                "extra_asset_copies[{idx}]: could not inspect src '{}': {e}",
                spec.src
            )
        })?;
        if src_meta.file_type().is_symlink() {
            return Err(format!(
                "extra_asset_copies[{idx}]: src '{}' must not be a symlink",
                spec.src
            ));
        }

        if src_meta.file_type().is_file() {
            if let Ok(dst_meta) = fs::symlink_metadata(&dst_abs) {
                if dst_meta.file_type().is_symlink() {
                    return Err(format!(
                        "extra_asset_copies[{idx}]: dst '{}' must not be a symlink",
                        spec.dst
                    ));
                }
                if dst_meta.file_type().is_dir() {
                    return Err(format!(
                        "extra_asset_copies[{idx}]: dst '{}' is a directory, expected a file path",
                        spec.dst
                    ));
                }
            }
            copy_file_atomic(&src_abs, &dst_abs).map_err(|e| {
                format!(
                    "extra_asset_copies[{idx}]: failed to copy '{}' -> '{}': {e}",
                    spec.src, spec.dst
                )
            })?;
            copied += 1;
        } else if src_meta.file_type().is_dir() {
            let canon_src = weakly_canonical(&src_abs).unwrap_or_else(|_| src_abs.clone());
            let canon_dst = weakly_canonical(&dst_abs).unwrap_or_else(|_| dst_abs.clone());
            if canon_dst == canon_src || canon_dst.starts_with(&canon_src) {
                return Err(format!(
                    "extra_asset_copies[{idx}]: dst '{}' cannot be inside src directory '{}'",
                    spec.dst, spec.src
                ));
            }
            copied += copy_dir_contained(project_root, &src_abs, &dst_abs, idx)?;
        } else {
            return Err(format!(
                "extra_asset_copies[{idx}]: src '{}' must be a regular file or directory",
                spec.src
            ));
        }
    }
    Ok(copied)
}

fn copy_dir_contained(
    project_root: &Path,
    src_dir: &Path,
    dst_dir: &Path,
    idx: usize,
) -> Result<usize, String> {
    if !is_path_contained_in(src_dir, project_root) || !is_path_contained_in(dst_dir, project_root) {
        return Err(format!(
            "extra_asset_copies[{idx}]: directory copy path escapes project root or traverses a symlink"
        ));
    }
    fs::create_dir_all(dst_dir).map_err(|e| {
        format!(
            "extra_asset_copies[{idx}]: could not create directory '{}': {e}",
            dst_dir.display()
        )
    })?;
    let mut copied = 0usize;
    let entries = fs::read_dir(src_dir).map_err(|e| {
        format!(
            "extra_asset_copies[{idx}]: could not read directory '{}': {e}",
            src_dir.display()
        )
    })?;
    for entry in entries {
        let entry = entry.map_err(|e| {
            format!("extra_asset_copies[{idx}]: directory iteration error: {e}")
        })?;
        let ft = entry.file_type().map_err(|e| {
            format!("extra_asset_copies[{idx}]: could not inspect entry: {e}")
        })?;
        let child_src = entry.path();
        let child_dst = dst_dir.join(entry.file_name());
        if ft.is_symlink() {
            return Err(format!(
                "extra_asset_copies[{idx}]: symlink '{}' inside source directory is not allowed",
                child_src.display()
            ));
        }
        if !is_path_contained_in(&child_src, project_root)
            || !is_path_contained_in(&child_dst, project_root)
        {
            return Err(format!(
                "extra_asset_copies[{idx}]: path '{}' escapes project root or traverses a symlink",
                child_src.display()
            ));
        }
        if ft.is_dir() {
            copied += copy_dir_contained(project_root, &child_src, &child_dst, idx)?;
        } else if ft.is_file() {
            copy_file_atomic(&child_src, &child_dst).map_err(|e| {
                format!(
                    "extra_asset_copies[{idx}]: failed to copy '{}' -> '{}': {e}",
                    child_src.display(),
                    child_dst.display()
                )
            })?;
            copied += 1;
        }
    }
    Ok(copied)
}
