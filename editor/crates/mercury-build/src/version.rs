// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Editor version info, semver parsing/comparison, formatting, and third-party license credits.
//!
//! Mirrors C++ `editor/editor_version.{h,cc}` and `me_get_about_json`.

use std::cmp::Ordering;
use std::fmt;

use serde::{Deserialize, Serialize};

/// Compiled version metadata for Mercury Editor.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct EditorVersionInfo {
    pub version: String,
    pub tag: String,
    pub commit: String,
    pub build_type: String,
}

/// Third-party open-source attribution entry shown in About Mercury Editor.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct ThirdPartyCredit {
    pub name: String,
    pub license: String,
    pub notice: String,
}

/// Full About dialog payload matching `me_get_about_json` / `AboutData`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct AboutSnapshot {
    pub version: String,
    pub tag: String,
    pub commit: String,
    pub build_type: String,
    pub display: String,
    pub clipboard: String,
    pub license: String,
    pub credits: Vec<ThirdPartyCredit>,
}

/// Compiled version string (`MERCURY_VERSION_STRING` env at build time or crate version).
pub fn compiled_version_string() -> &'static str {
    option_env!("MERCURY_VERSION_STRING").unwrap_or(env!("CARGO_PKG_VERSION"))
}

/// Compiled release tag (`MERCURY_VERSION_TAG` env at build time, empty for dev builds).
pub fn compiled_version_tag() -> &'static str {
    option_env!("MERCURY_VERSION_TAG").unwrap_or("")
}

/// Compiled git commit hash (`MERCURY_GIT_COMMIT` env at build time).
pub fn compiled_git_commit() -> &'static str {
    option_env!("MERCURY_GIT_COMMIT").unwrap_or("unknown")
}

/// Compiled build profile (`Debug` or `Release`).
pub fn compiled_build_type() -> &'static str {
    if let Some(bt) = option_env!("MERCURY_BUILD_TYPE")
        && !bt.is_empty()
    {
        return bt;
    }
    if cfg!(debug_assertions) {
        "Debug"
    } else {
        "Release"
    }
}

/// Returns the compiled version metadata for this editor binary.
pub fn get_editor_version_info() -> EditorVersionInfo {
    EditorVersionInfo {
        version: compiled_version_string().to_string(),
        tag: compiled_version_tag().to_string(),
        commit: compiled_git_commit().to_string(),
        build_type: compiled_build_type().to_string(),
    }
}

/// Formats the single-line version banner shown in the About dialog.
pub fn format_editor_version_display(info: &EditorVersionInfo) -> String {
    let mut text = format!("Version {}", info.version);
    if !info.tag.is_empty() && info.tag != info.version {
        text.push_str(&format!(" ({})", info.tag));
    }
    text
}

/// Formats multi-line version metadata for clipboard copy.
pub fn format_editor_version_clipboard_text(info: &EditorVersionInfo) -> String {
    let mut out = format!("Mercury Editor {}", info.version);
    if !info.tag.is_empty() {
        out.push_str(&format!("\nRelease Tag: {}", info.tag));
    }
    if !info.build_type.is_empty() {
        out.push_str(&format!("\nBuild: {}", info.build_type));
    }
    if !info.commit.is_empty() {
        out.push_str(&format!("\nCommit: {}", info.commit));
    }
    out
}

/// Returns the full list of third-party open-source credits.
pub fn get_third_party_credits() -> &'static [ThirdPartyCredit] {
    use std::sync::OnceLock;
    static CREDITS: OnceLock<Vec<ThirdPartyCredit>> = OnceLock::new();
    CREDITS.get_or_init(|| {
        vec![
            ThirdPartyCredit {
                name: "BGFX / bx / bimg".into(),
                license: "BSD 2-Clause License".into(),
                notice: "Cross-platform bring-your-own-engine rendering library.\nCopyright (c) 2010-2026 Branimir Karadzic.\nLicensed under the BSD 2-Clause License.".into(),
            },
            ThirdPartyCredit {
                name: "EnTT".into(),
                license: "MIT License".into(),
                notice: "Entity-Component-System (ECS) library.\nCopyright (c) 2017-2021 Michele Caini, author of EnTT.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "Jolt Physics".into(),
                license: "MIT License".into(),
                notice: "Multi-core friendly rigid body physics and collision detection.\nCopyright 2021 Jorrit Rouwe.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "Yoga".into(),
                license: "MIT License".into(),
                notice: "Cross-platform Flexbox layout engine for Mercury UI.\nCopyright (c) Facebook, Inc. and its affiliates.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "Assimp".into(),
                license: "BSD 3-Clause License".into(),
                notice: "Open Asset Import Library for 3D model loading.\nCopyright (c) 2006-2026, assimp team. All rights reserved.\nLicensed under the 3-Clause BSD License.".into(),
            },
            ThirdPartyCredit {
                name: "GLFW".into(),
                license: "zlib/libpng License".into(),
                notice: "Multi-platform windowing, OpenGL/Vulkan context, and input.\nCopyright (c) 2002-2006 Marcus Geelnard; 2006-2019 Camilla Lowy.\nLicensed under the zlib/libpng License.".into(),
            },
            ThirdPartyCredit {
                name: "GLM".into(),
                license: "Happy Bunny / MIT License".into(),
                notice: "OpenGL Mathematics header-only math library.\nLicensed under The Happy Bunny License or MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "meshoptimizer".into(),
                license: "MIT License".into(),
                notice: "Mesh indexing, vertex cache optimization, and simplification.\nCopyright (c) 2016-2026 Arseny Kapoulkine.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "miniaudio".into(),
                license: "Unlicense / MIT-0".into(),
                notice: "Audio playback and device abstraction library.\nCopyright 2026 David Reid.\nDual-licensed under Public Domain (Unlicense) and MIT-0.".into(),
            },
            ThirdPartyCredit {
                name: "NanoSVG".into(),
                license: "zlib License".into(),
                notice: "Simple stupid SVG parser and rasterizer.\nCopyright (c) 2013-14 Mikko Mononen.\nLicensed under the zlib License.".into(),
            },
            ThirdPartyCredit {
                name: "stb".into(),
                license: "Public Domain / MIT License".into(),
                notice: "Single-file public domain libraries (stb_image, stb_truetype, etc.).\nCopyright (c) 2017 Sean Barrett.\nDual-licensed under Public Domain (Unlicense) and MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "TinyXML-2".into(),
                license: "zlib License".into(),
                notice: "Lightweight C++ XML parser.\nLicensed under the zlib License.".into(),
            },
            ThirdPartyCredit {
                name: "toml++".into(),
                license: "MIT License".into(),
                notice: "Header-only TOML parser and serializer for Mercury text formats.\nCopyright (c) Mark Gillard.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "nlohmann/json".into(),
                license: "MIT License".into(),
                notice: "JSON for Modern C++.\nCopyright (c) 2013-2025 Niels Lohmann.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "GPUI & gpui-component".into(),
                license: "Apache License 2.0".into(),
                notice: "GPU-accelerated Rust UI framework and component library powering Mercury Editor.\nCopyright (c) Zed Industries, Inc. and Longbridge.\nLicensed under the Apache License, Version 2.0.".into(),
            },
            ThirdPartyCredit {
                name: "Lucide Icons".into(),
                license: "ISC License".into(),
                notice: "Open-source SVG icon set used in Mercury Editor.\nCopyright (c) Lucide Contributors.\nLicensed under the ISC License.".into(),
            },
            ThirdPartyCredit {
                name: "Sentry Native SDK".into(),
                license: "MIT License".into(),
                notice: "Native crash and error reporting SDK.\nCopyright (c) 2019 Sentry (https://sentry.io) and individual contributors.\nLicensed under the MIT License.".into(),
            },
            ThirdPartyCredit {
                name: "zlib".into(),
                license: "zlib License".into(),
                notice: "General-purpose lossless data compression library.".into(),
            },
            ThirdPartyCredit {
                name: "Zstandard (zstd)".into(),
                license: "BSD 3-Clause / GPLv2".into(),
                notice: "Fast real-time compression algorithm.".into(),
            },
        ]
    })
}

/// Builds the full About dialog JSON snapshot matching `me_get_about_json`.
pub fn about_snapshot() -> AboutSnapshot {
    let info = get_editor_version_info();
    let display = format_editor_version_display(&info);
    let clipboard = format_editor_version_clipboard_text(&info);
    AboutSnapshot {
        version: info.version,
        tag: info.tag,
        commit: info.commit,
        build_type: info.build_type,
        display,
        clipboard,
        license: "Mozilla Public License 2.0".to_string(),
        credits: get_third_party_credits().to_vec(),
    }
}

/// Semantic version (`major.minor[.patch][-prerelease][+build]`) with SemVer 2.0 precedence.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SemVer {
    pub major: u64,
    pub minor: u64,
    pub patch: u64,
    pub prerelease: Vec<String>,
    pub build: Option<String>,
}

impl SemVer {
    /// Parses a version string such as `"1.2.3"`, `"v1.0-rc.1"`, `"1.0.0-dev+abc123"`, or `"1.0"`.
    pub fn parse(raw: &str) -> Option<Self> {
        let trimmed = raw.trim();
        let trimmed = trimmed
            .strip_prefix('v')
            .or_else(|| trimmed.strip_prefix('V'))
            .unwrap_or(trimmed);
        if trimmed.is_empty() {
            return None;
        }
        let (main_and_pre, build) = match trimmed.split_once('+') {
            Some((left, b)) => {
                if b.is_empty() {
                    return None;
                }
                (left, Some(b.to_string()))
            }
            None => (trimmed, None),
        };
        let (core, prerelease) = match main_and_pre.split_once('-') {
            Some((left, pre)) => {
                if pre.is_empty() {
                    return None;
                }
                let parts: Vec<String> = pre.split('.').map(str::to_string).collect();
                if parts.iter().any(|p| p.is_empty()) {
                    return None;
                }
                (left, parts)
            }
            None => (main_and_pre, Vec::new()),
        };

        let mut nums = core.split('.');
        let major = nums.next()?.parse::<u64>().ok()?;
        let minor = nums.next()?.parse::<u64>().ok()?;
        let patch = match nums.next() {
            Some(p) => p.parse::<u64>().ok()?,
            None => 0,
        };
        if nums.next().is_some() {
            return None;
        }

        Some(Self {
            major,
            minor,
            patch,
            prerelease,
            build,
        })
    }

    pub fn is_prerelease(&self) -> bool {
        !self.prerelease.is_empty()
    }

    pub fn is_newer_than(&self, other: &Self) -> bool {
        self > other
    }
}

impl Ord for SemVer {
    fn cmp(&self, other: &Self) -> Ordering {
        self.major
            .cmp(&other.major)
            .then_with(|| self.minor.cmp(&other.minor))
            .then_with(|| self.patch.cmp(&other.patch))
            .then_with(|| match (self.prerelease.is_empty(), other.prerelease.is_empty()) {
                (true, true) => Ordering::Equal,
                (true, false) => Ordering::Greater,
                (false, true) => Ordering::Less,
                (false, false) => {
                    for (a, b) in self.prerelease.iter().zip(other.prerelease.iter()) {
                        let ord = match (a.parse::<u64>(), b.parse::<u64>()) {
                            (Ok(na), Ok(nb)) => na.cmp(&nb),
                            (Ok(_), Err(_)) => Ordering::Less,
                            (Err(_), Ok(_)) => Ordering::Greater,
                            (Err(_), Err(_)) => a.cmp(b),
                        };
                        if ord != Ordering::Equal {
                            return ord;
                        }
                    }
                    self.prerelease.len().cmp(&other.prerelease.len())
                }
            })
    }
}

impl PartialOrd for SemVer {
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}

impl fmt::Display for SemVer {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}.{}.{}", self.major, self.minor, self.patch)?;
        if !self.prerelease.is_empty() {
            write!(f, "-{}", self.prerelease.join("."))?;
        }
        if let Some(build) = &self.build {
            write!(f, "+{build}")?;
        }
        Ok(())
    }
}
