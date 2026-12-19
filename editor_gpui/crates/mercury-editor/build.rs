// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=MERCURY_FFI_LIB_DIR");

    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    // crates/mercury-editor -> crates -> editor_gpui -> <repo_root>
    let repo_root = manifest_dir
        .ancestors()
        .nth(3)
        .map(PathBuf::from)
        .unwrap_or_else(|| manifest_dir.clone());

    // Locate the CMake build's `lib/` directory containing `libmercury_editor_ffi`.
    let lib_dir = env::var("MERCURY_FFI_LIB_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| {
            for preset in ["release", "debug", "relwithdebinfo"] {
                let candidate = repo_root.join("build").join(preset).join("lib");
                if candidate.exists() {
                    return candidate;
                }
            }
            repo_root.join("build/release/lib")
        });

    println!("cargo:rustc-link-search=native={}", lib_dir.display());
    println!("cargo:rustc-link-lib=dylib=mercury_editor_ffi");

    #[cfg(target_os = "macos")]
    {
        println!("cargo:rustc-link-arg=-Wl,-rpath,@executable_path/../lib");
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib_dir.display());
    }
    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("macos") {
        let helpers_mm = manifest_dir.join("src/platform/macos_helpers.mm");
        println!("cargo:rerun-if-changed={}", helpers_mm.display());

        let mut build = cc::Build::new();
        build
            .cpp(true)
            .std("c++20")
            .flag("-ObjC++")
            .flag("-fobjc-arc")
            .file(&helpers_mm);

        if let Some(build_dir) = lib_dir.parent() {
            let version_include = build_dir.join("generated/mercury");
            let version_h = version_include.join("version.h");
            if version_h.exists() {
                println!("cargo:rerun-if-changed={}", version_h.display());
                build.include(&version_include);
            }
        }

        build.compile("mercury_macos_helpers");

        println!("cargo:rustc-link-lib=framework=AppKit");
        println!("cargo:rustc-link-lib=framework=CoreGraphics");
        println!("cargo:rustc-link-lib=framework=Foundation");
        println!("cargo:rustc-link-lib=dylib=objc");
    }
    #[cfg(target_os = "linux")]
    {
        println!("cargo:rustc-link-arg=-Wl,-rpath,$ORIGIN");
        println!("cargo:rustc-link-arg=-Wl,-rpath,$ORIGIN/../lib");
        println!("cargo:rustc-link-arg=-Wl,-rpath,{}", lib_dir.display());
        ensure_linux_soname_shims(&[
            ("libxkbcommon-x11.so", "libxkbcommon-x11.so.0"),
            ("libxkbcommon.so", "libxkbcommon.so.0"),
            ("libxcb.so", "libxcb.so.1"),
        ]);
    }
}

/// Pure-Rust crates (`xkbcommon`, `x11rb`/GPUI) emit `#[link(name = "...")]`
/// without needing C headers. On distros where the runtime SONAME (e.g.
/// `libxkbcommon-x11.so.0`) is installed without the `-devel` unversioned
/// `.so` symlink, create a temporary symlink inside `OUT_DIR` so the linker
/// resolves the SONAME cleanly (`DT_NEEDED` still records the real SONAME).
#[cfg(target_os = "linux")]
fn ensure_linux_soname_shims(libs: &[(&str, &str)]) {
    use std::os::unix::fs::symlink;
    use std::path::Path;

    let search_dirs = [
        "/usr/lib64",
        "/usr/lib/x86_64-linux-gnu",
        "/usr/lib/aarch64-linux-gnu",
        "/usr/lib",
        "/usr/local/lib64",
        "/usr/local/lib",
    ];

    let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
    let shim_dir = out_dir.join("link-shims");
    let mut created_any = false;

    for &(unversioned, soname) in libs {
        if search_dirs.iter().any(|d| Path::new(d).join(unversioned).exists()) {
            continue;
        }
        let Some(target) = search_dirs
            .iter()
            .map(|d| Path::new(d).join(soname))
            .find(|p| p.exists())
        else {
            continue;
        };
        if std::fs::create_dir_all(&shim_dir).is_err() {
            continue;
        }
        let link_path = shim_dir.join(unversioned);
        let _ = std::fs::remove_file(&link_path);
        if symlink(&target, &link_path).is_ok() {
            created_any = true;
        }
    }

    if created_any {
        println!("cargo:rustc-link-search=native={}", shim_dir.display());
    }
}
