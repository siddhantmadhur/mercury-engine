// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Editor-managed build and LSP scaffolding (`.mercury/cmake/CMakeLists.txt`, `.clangd`,
//! and guarded `compile_commands.json` link).
//!
//! Mirrors C++ `editor/project_scaffold.{h,cc}`.

use std::fs;
use std::path::{Path, PathBuf};

use crate::fs_util::{
    engine_sdk_dir, ensure_project_cmake_dir, is_editor_project_build_dir, lexically_relative,
    to_generic_string, write_file_atomic,
};
use crate::project::ProjectFile;
use crate::templates::to_target_name;

fn game_target(project: &ProjectFile) -> String {
    let target = project.build_target();
    if target.is_empty() {
        to_target_name(&project.name())
    } else {
        target
    }
}

fn systems_target(project: &ProjectFile) -> String {
    let target = project.build_systems_target();
    if target.is_empty() {
        format!("{}_systems", game_target(project))
    } else {
        target
    }
}

fn cmake_escape_string(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        if matches!(ch, '\\' | '"' | '$' | ';') {
            out.push('\\');
        }
        out.push(ch);
    }
    out
}

fn validate_project_build_config(project: &ProjectFile) -> Result<(), String> {
    if let Some(build) = project.document().find("build") {
        for key in ["target", "systems_target"] {
            let value = build.properties.get_string(key, "");
            if !value.is_empty() && !ProjectFile::is_valid_target_name(&value) {
                return Err(format!("invalid [build] {key} \"{value}\""));
            }
        }
        let check_list = |key: &str, validator: fn(&str) -> bool| -> Result<(), String> {
            let Some(val) = build.properties.get(key) else {
                return Ok(());
            };
            let Some(arr) = val.as_array() else {
                return Err(format!("[build] {key} must be an array"));
            };
            for item in arr {
                let Some(s) = item.as_str() else {
                    return Err(format!("invalid [build] {key} entry"));
                };
                if !validator(s) {
                    return Err(format!("invalid [build] {key} entry"));
                }
            }
            Ok(())
        };
        check_list("defines", ProjectFile::is_valid_build_define)?;
        check_list("include_dirs", ProjectFile::is_valid_build_include_dir)?;
        check_list("libraries", ProjectFile::is_valid_build_library)?;
        for key in crate::project::PRE_BUILD_COMMAND_KEYS {
            if let Some(val) = build.properties.get(key) {
                let Some(arr) = val.as_array() else {
                    return Err(format!("[build] {key} must be an array of argv arrays"));
                };
                for entry in arr {
                    let Some(argv_vals) = entry.as_array() else {
                        return Err(format!("invalid [build] {key} entry"));
                    };
                    let argv: Option<Vec<String>> = argv_vals
                        .iter()
                        .map(|v| v.as_str().map(String::from))
                        .collect();
                    if !argv.is_some_and(|a| ProjectFile::is_valid_pre_build_argv(&a)) {
                        return Err(format!("invalid [build] {key} entry"));
                    }
                }
            }
        }
        if let Some(val) = build.properties.get("extra_asset_copies") {
            let Some(arr) = val.as_array() else {
                return Err("[build] extra_asset_copies must be an array".to_string());
            };
            for item in arr {
                ProjectFile::parse_asset_copy_value(item)
                    .map_err(|e| format!("invalid [build] extra_asset_copies entry: {e}"))?;
            }
        }
    }

    let project_name = to_target_name(&project.name());
    if !ProjectFile::is_valid_target_name(&project_name)
        || !ProjectFile::is_valid_target_name(&game_target(project))
        || !ProjectFile::is_valid_target_name(&systems_target(project))
    {
        return Err("invalid project or build target name".to_string());
    }
    Ok(())
}

fn is_project_relative_library_path(lib: &str) -> bool {
    if lib.contains("::") {
        return false;
    }
    if lib.contains('/') || lib.contains('\\') {
        return true;
    }
    let lower = lib.to_ascii_lowercase();
    (lower.len() > 2 && lower.ends_with(".a"))
        || (lower.len() > 4 && lower.ends_with(".lib"))
        || (lower.len() > 3 && lower.ends_with(".so"))
        || (lower.len() > 6 && lower.ends_with(".dylib"))
}

/// Generates the contents of `.mercury/cmake/CMakeLists.txt` for `project`.
pub fn cmake_lists_text(project: &ProjectFile) -> String {
    let project_name = to_target_name(&project.name());
    let target = game_target(project);
    let abs_root = std::path::absolute(project.root()).unwrap_or_else(|_| project.root().to_path_buf());
    let escaped_root = cmake_escape_string(&to_generic_string(&abs_root));
    let layout = project.layout();

    let mut out = format!(
        "# Generated by the Mercury Editor. Do not edit; this file is managed by\n\
         # the editor inside .mercury/cmake/ and regenerated automatically when the\n\
         # editor or project [build] settings change.\n\
         cmake_minimum_required(VERSION 3.25)\n\
         project({project_name} CXX)\n\
         \n\
         find_package(Mercury CONFIG REQUIRED)\n\
         \n\
         set(MERCURY_PROJECT_DIR \"{escaped_root}\")\n\
         \n\
         # Game code in {source_dir}/ is linked into the game executable.\n\
         mercury_add_game({target} PROJECT \"${{MERCURY_PROJECT_DIR}}\")\n",
        source_dir = layout.source_dir,
    );

    let defines = project.build_defines();
    if !defines.is_empty() {
        out.push_str(&format!("\ntarget_compile_definitions({target} PRIVATE"));
        for def in &defines {
            out.push_str(&format!("\n    \"{}\"", cmake_escape_string(def)));
        }
        out.push_str("\n)\n");
    }

    let include_dirs = project.build_include_dirs();
    if !include_dirs.is_empty() {
        out.push_str(&format!("\ntarget_include_directories({target} PRIVATE"));
        for dir in &include_dirs {
            out.push_str(&format!(
                "\n    \"${{MERCURY_PROJECT_DIR}}/{}\"",
                cmake_escape_string(dir)
            ));
        }
        out.push_str("\n)\n");
    }

    let libraries = project.build_libraries();
    if !libraries.is_empty() {
        out.push_str(&format!("\ntarget_link_libraries({target} PRIVATE"));
        for lib in &libraries {
            if is_project_relative_library_path(lib) {
                out.push_str(&format!(
                    "\n    \"${{MERCURY_PROJECT_DIR}}/{}\"",
                    cmake_escape_string(lib)
                ));
            } else {
                out.push_str(&format!("\n    \"{}\"", cmake_escape_string(lib)));
            }
        }
        out.push_str("\n)\n");
    }

    out
}

fn write_if_changed(file: &Path, text: &str) -> Result<(), String> {
    if let Ok(meta) = fs::symlink_metadata(file)
        && meta.file_type().is_file()
        && !meta.file_type().is_symlink()
        && let Ok(existing) = fs::read_to_string(file)
        && existing == text
    {
        return Ok(());
    }
    write_file_atomic(file, text.as_bytes())
        .map_err(|e| format!("could not write {}: {e}", file.display()))
}

/// Generates the contents of `.clangd` for `project`.
pub fn clangd_text(project: &ProjectFile) -> String {
    let sdk = engine_sdk_dir();
    let root = std::path::absolute(project.root()).unwrap_or_else(|_| project.root().to_path_buf());
    let flag = |value: &str| {
        let mut out = String::from("    - '");
        for ch in value.chars() {
            if ch == '\'' {
                out.push_str("''");
            } else {
                out.push(ch);
            }
        }
        out.push_str("'\n");
        out
    };

    let mut out = String::from(
        "# Generated by the Mercury Editor. Do not edit; it is rewritten every\n\
         # time the project opens and tracks the editor it is running in.\n\
         CompileFlags:\n\
           CompilationDatabase: .mercury/build/debug\n\
           Add:\n\
             - '-std=c++20'\n",
    );

    let layout = project.layout();
    for dir in &sdk.include_dirs {
        out.push_str(&flag(&format!("-I{}", dir.display())));
    }
    out.push_str(&flag(&format!("-I{}", root.join(layout.source_dir).display())));
    out.push_str(&flag(&format!(
        "-I{}",
        root.join(layout.extensions_dir).display()
    )));
    for dir in project.build_include_dirs() {
        out.push_str(&flag(&format!("-I{}", root.join(dir).display())));
    }
    #[cfg(target_os = "macos")]
    out.push_str(&flag("-DMERCURY_GRAPHICS_METAL=1"));
    #[cfg(not(target_os = "macos"))]
    out.push_str(&flag("-DMERCURY_GRAPHICS_VULKAN=1"));
    out.push_str(&flag("-DGLFW_INCLUDE_NONE=1"));
    out.push_str(&flag("-DGLM_FORCE_DEPTH_ZERO_TO_ONE=1"));
    for def in project.build_defines() {
        out.push_str(&flag(&format!("-D{def}")));
    }
    out
}

/// Writes or refreshes `<project>/.mercury/cmake/CMakeLists.txt` when missing or changed.
/// Returns the `.mercury/cmake` directory on success.
pub fn ensure_project_cmake_lists(project: &ProjectFile) -> Result<PathBuf, String> {
    validate_project_build_config(project)?;
    let cmake_dir = ensure_project_cmake_dir(project.root())?;
    let cmake_file = cmake_dir.join("CMakeLists.txt");
    write_if_changed(&cmake_file, &cmake_lists_text(project))?;
    Ok(cmake_dir)
}

/// True when a legacy user-owned `CMakeLists.txt` exists in `root`.
pub fn has_legacy_project_cmake_lists(root: &Path) -> bool {
    fs::symlink_metadata(root.join("CMakeLists.txt")).is_ok()
}

fn is_real_directory(dir: &Path) -> bool {
    fs::symlink_metadata(dir)
        .map(|m| m.file_type().is_dir() && !m.file_type().is_symlink())
        .unwrap_or(false)
}

/// Points `<root>/compile_commands.json` at `.mercury/build/debug/compile_commands.json`
/// ONLY when that build directory carries the editor's `.mercury-build` marker.
pub fn refresh_project_compile_commands(root: &Path) {
    let cache = root.join(".mercury");
    let build = cache.join("build");
    let config = build.join("debug");
    let db = config.join("compile_commands.json");
    let link = root.join("compile_commands.json");

    let editor_database = fs::symlink_metadata(&db)
        .map(|m| m.file_type().is_file() && !m.file_type().is_symlink())
        .unwrap_or(false)
        && is_real_directory(&cache)
        && is_real_directory(&build)
        && is_real_directory(&config)
        && is_editor_project_build_dir(&config);

    if !editor_database {
        if let Ok(meta) = fs::symlink_metadata(&link)
            && meta.file_type().is_symlink()
        {
            let _ = fs::remove_file(&link);
        }
        return;
    }

    if let Ok(meta) = fs::symlink_metadata(&link) {
        if !meta.file_type().is_symlink() {
            // Never overwrite a user-owned regular file or directory.
            return;
        }
        let _ = fs::remove_file(&link);
    }

    #[cfg(windows)]
    {
        let _ = fs::copy(&db, &link);
    }
    #[cfg(unix)]
    {
        let target = lexically_relative(&db, root).unwrap_or_else(|| db.clone());
        if std::os::unix::fs::symlink(&target, &link).is_err() {
            let _ = fs::copy(&db, &link);
        }
    }
}

/// Refreshes `.mercury/cmake/CMakeLists.txt`, `.clangd`, and `compile_commands.json`.
pub fn scaffold_project(project: &ProjectFile) {
    let root = project.root();
    let _ = fs::create_dir_all(root);
    let _ = ensure_project_cmake_lists(project);
    let _ = write_if_changed(&root.join(".clangd"), &clangd_text(project));
    refresh_project_compile_commands(root);
}
