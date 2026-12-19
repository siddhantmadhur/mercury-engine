// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::path::PathBuf;
use std::process::ExitCode;
use std::str::FromStr;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;
use std::time::Duration;

use mercury_cook::{
    CookOptions, PackCookedOptions, TargetProfile, cook_project_dir, pack_cooked_dir,
    parse_encrypt_key_hex, watch_project_dir,
};

struct CliArgs {
    project: PathBuf,
    profile: TargetProfile,
    watch: bool,
    pack_out: Option<PathBuf>,
    strip_paths: bool,
    encrypt_key: Option<[u8; 32]>,
    model_cook: Option<PathBuf>,
    force: bool,
    quiet: bool,
}

fn print_usage() {
    eprintln!(
        "Usage: mercury-cook --project <dir> [--profile desktop|web] [--watch] \\\n\
         \x20                   [--pack <out_dir>] [--strip-paths] [--encrypt-key <hex64>] \\\n\
         \x20                   [--model-cook <path>] [--force] [--quiet]"
    );
}

fn parse_args<I: IntoIterator<Item = String>>(iter: I) -> std::result::Result<Option<CliArgs>, String> {
    let mut args = iter.into_iter();
    let _bin = args.next();

    let mut project: Option<PathBuf> = None;
    let mut profile = TargetProfile::Desktop;
    let mut watch = false;
    let mut pack_out: Option<PathBuf> = None;
    let mut strip_paths = false;
    let mut encrypt_key: Option<[u8; 32]> = None;
    let mut model_cook: Option<PathBuf> = None;
    let mut force = false;
    let mut quiet = false;

    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-h" | "--help" => {
                print_usage();
                return Ok(None);
            }
            "--project" => {
                let val = args
                    .next()
                    .ok_or_else(|| "--project requires a directory path".to_owned())?;
                project = Some(PathBuf::from(val));
            }
            "--profile" => {
                let val = args
                    .next()
                    .ok_or_else(|| "--profile requires 'desktop' or 'web'".to_owned())?;
                profile = TargetProfile::from_str(&val).map_err(|e| e.to_string())?;
            }
            "--watch" => watch = true,
            "--pack" => {
                let val = args
                    .next()
                    .ok_or_else(|| "--pack requires an output directory".to_owned())?;
                pack_out = Some(PathBuf::from(val));
            }
            "--strip-paths" => strip_paths = true,
            "--encrypt-key" => {
                let val = args
                    .next()
                    .ok_or_else(|| "--encrypt-key requires a 64-char hex key".to_owned())?;
                encrypt_key = Some(parse_encrypt_key_hex(&val).map_err(|e| e.to_string())?);
            }
            "--model-cook" => {
                let val = args
                    .next()
                    .ok_or_else(|| "--model-cook requires a binary path".to_owned())?;
                model_cook = Some(PathBuf::from(val));
            }
            "--force" => force = true,
            "--quiet" | "-q" => quiet = true,
            other => {
                return Err(format!("unknown argument: {other}"));
            }
        }
    }

    let project = project.ok_or_else(|| "missing required --project <dir>".to_owned())?;
    Ok(Some(CliArgs {
        project,
        profile,
        watch,
        pack_out,
        strip_paths,
        encrypt_key,
        model_cook,
        force,
        quiet,
    }))
}

fn main() -> ExitCode {
    let cli = match parse_args(std::env::args()) {
        Ok(Some(c)) => c,
        Ok(None) => return ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("mercury-cook: {msg}");
            print_usage();
            return ExitCode::from(2);
        }
    };

    let options = CookOptions {
        project_dir: cli.project,
        profile: cli.profile,
        cache_dir: None,
        model_cook_bin: cli.model_cook,
        force_recook: cli.force,
        quiet: cli.quiet,
    };

    if cli.watch {
        let stop = Arc::new(AtomicBool::new(false));
        let quiet = cli.quiet;
        if let Err(err) = watch_project_dir(&options, Duration::from_millis(250), stop, |res| {
            match res {
                Ok(report) => {
                    if !quiet {
                        println!(
                            "mercury-cook [{}]: cooked {}, skipped {}, removed {} ({:.2} ms)",
                            report.profile,
                            report.cooked,
                            report.skipped,
                            report.removed,
                            report.elapsed_ms
                        );
                    }
                }
                Err(err) => {
                    eprintln!("mercury-cook error: {err}");
                }
            }
        }) {
            eprintln!("mercury-cook watch error: {err}");
            return ExitCode::FAILURE;
        }
        return ExitCode::SUCCESS;
    }

    let report = match cook_project_dir(&options) {
        Ok(r) => r,
        Err(err) => {
            eprintln!("mercury-cook error: {err}");
            return ExitCode::FAILURE;
        }
    };

    if !cli.quiet {
        println!(
            "mercury-cook [{}]: cooked {}, skipped {}, removed {} ({:.2} ms) -> {}",
            report.profile,
            report.cooked,
            report.skipped,
            report.removed,
            report.elapsed_ms,
            report.cache_dir.display()
        );
    }

    if let Some(pack_dir) = cli.pack_out {
        let pack_opts = PackCookedOptions {
            strip_paths: cli.strip_paths,
            encrypt_key: cli.encrypt_key,
            ..Default::default()
        };
        match pack_cooked_dir(&report.cache_dir, &pack_dir, &pack_opts) {
            Ok(pack_report) => {
                if !cli.quiet {
                    println!(
                        "mercury-cook pack: {} entries, {} archive(s), {} solid block(s) -> {}",
                        pack_report.entry_count,
                        pack_report.archive_count,
                        pack_report.solid_block_count,
                        pack_report.index_path.display()
                    );
                }
            }
            Err(err) => {
                eprintln!("mercury-cook pack error: {err}");
                return ExitCode::FAILURE;
            }
        }
    }

    ExitCode::SUCCESS
}
