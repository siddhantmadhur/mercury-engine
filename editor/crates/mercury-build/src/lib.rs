// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust Mercury build, project scaffolding, templates, PlaySession, hot-reload,
//! release packaging, workspace trust, updater, editor version, and v1->v2 project migration.

pub mod cmake_build;
pub mod fs_util;
pub mod migration;
pub mod pack_dependencies;
pub mod play_session;
pub mod project;
pub mod release_build;
pub mod scaffold;
pub mod templates;
pub mod trust;
pub mod updater;
pub mod version;

pub use cmake_build::{
    ManagedProcess, build_arguments, build_augmented_tool_path, build_dir,
    cache_source_or_sdk_changed, clean_incomplete_configure, clean_stale_configure,
    configure_arguments, dump_script_schema, emscripten_toolchain_file, is_debug_build,
    is_project_build_busy, needs_configure, project_cmake_dir, project_executable,
    read_cmake_cache_value, release_project_build, run_command_streaming, run_extra_asset_copies,
    run_pre_build_commands, same_normalized_path, sdk_cmake_dir, try_acquire_project_build,
    web_configure_arguments, web_sdk_cmake_dir,
};
pub use fs_util::{
    EDITOR_BUILD_MARKER, EngineSdkPaths, copy_file_atomic, engine_sdk_dir,
    ensure_project_build_dir, ensure_project_cache_dir, ensure_project_cache_subdir,
    ensure_project_cmake_dir, ensure_project_content_dir, is_editor_project_build_dir,
    is_path_contained_in, make_engine_sdk_paths, weakly_canonical, write_file_atomic,
};
pub use migration::{
    FolderMoveRule, IncludeRewriteRule, LayoutMigrationStep, MigrationMoveSnapshot,
    MigrationPlanSnapshot, MigrationRewriteSnapshot, PathPrefixRule, PlannedFileRewrite,
    PlannedFolderMove, ProjectMigrationOptions, ProjectMigrationPlan, ProjectMigrationResult,
    apply_project_migration, get_layout_migration_steps, plan_project_migration,
    rewrite_res_path_for_migration,
};
pub use pack_dependencies::{PackDependencyResult, collect_referenced_project_files};
pub use play_session::{
    AssertionSpec, BuildStage, HotReloadScriptRequest, InspectRuntimeEntityRequest,
    LiveOverridesAction, LogEntry, LogLevel, LogPage, LogSource, PendingPlayIpc, PlayLogBuffer,
    PlayRecordRequest, PlaySession, PlayStartOptions, PlayState, PlayStepRequest,
    PreparedInspectRun, ProfileSimRequest, TestGameplayRequest, classify_build_failure_stage,
    evaluate_assertion, resolve_json_path, validate_live_input_line,
};
pub use project::{
    AssetCopySpec, LATEST_PROJECT_LAYOUT_VERSION, LAYOUT_V1, LAYOUT_V2,
    LEGACY_PROJECT_LAYOUT_VERSION, PRE_BUILD_COMMAND_KEYS, PROJECT_CACHE_DIR, PROJECT_EXTENSION,
    ProjectFile, ProjectLayout, RES_PREFIX, USER_PREFIX, is_res_path,
    is_supported_project_layout_version, is_user_path, project_layout_version_summary,
};
pub use release_build::{
    BuildConfigSnapshot, MacOSOptions, PackOutcome, PackageMetadata, ReleaseBuild,
    ReleaseBuildOptions, ReleaseBuildState, ReleaseTarget, build_config_snapshot,
    compression_from_name, default_output, pack_game_and_engine, render_web_package,
    resolve_metadata, sanitize_bundle_name, should_build_before_packing, slugify,
    stage_linux_bundle, validate_output_inside_project,
};
pub use scaffold::{
    clangd_text, cmake_lists_text, ensure_project_cmake_lists, has_legacy_project_cmake_lists,
    refresh_project_compile_commands, scaffold_project,
};
pub use templates::{
    ScriptKind, ScriptPaths, create_animator_controller, create_asset, create_input_actions,
    create_project, create_script, create_uss, create_uxml, find_script_file, get_script_paths,
    is_valid_identifier, new_map_text, to_snake_case, to_target_name, validate_script_name,
};
pub use trust::{
    MAX_CONSOLE_TEXT_SCALE, MIN_CONSOLE_TEXT_SCALE, ProjectTrust, ProjectTrustSnapshot,
    SetTrustOutcome, TrustLogLevel, TrustLogMessage, canonical_project_path, config_dir,
    set_project_trust,
};
pub use updater::{
    UpdaterSettings, UpdaterState, UpdaterStateSnapshot, default_state_path, find_mercury_cli,
    is_update_available, launch_editor_update_and_relaunch, launch_update_check, load_state,
    parse_iso8601_utc, should_auto_check, updater_state_snapshot,
};
pub use version::{
    AboutSnapshot, EditorVersionInfo, SemVer, ThirdPartyCredit, about_snapshot,
    compiled_build_type, compiled_git_commit, compiled_version_string, compiled_version_tag,
    format_editor_version_clipboard_text, format_editor_version_display, get_editor_version_info,
    get_third_party_credits,
};
