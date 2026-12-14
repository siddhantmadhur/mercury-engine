// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "editor_version.h"

#include "version.h"

namespace Mercury::EditorUI {

EditorVersionInfo GetEditorVersionInfo() {
  EditorVersionInfo info;
  info.version = MERCURY_VERSION_STRING;
  info.tag = MERCURY_VERSION_TAG;
  info.commit = MERCURY_GIT_COMMIT;
  info.build_type = MERCURY_BUILD_TYPE;
  return info;
}

std::string FormatEditorVersionDisplay(const EditorVersionInfo& info) {
  std::string text = "Version " + info.version;
  if (!info.tag.empty() && info.tag != info.version) {
    text += " (" + info.tag + ")";
  }
  return text;
}

std::string FormatEditorVersionClipboardText(const EditorVersionInfo& info) {
  std::string out = "Mercury Editor " + info.version;
  if (!info.tag.empty()) out += "\nRelease Tag: " + info.tag;
  if (!info.build_type.empty()) out += "\nBuild: " + info.build_type;
  if (!info.commit.empty()) out += "\nCommit: " + info.commit;
  return out;
}

const std::vector<ThirdPartyCredit>& GetThirdPartyCredits() {
  static const std::vector<ThirdPartyCredit> kCredits = {
      {"Filament", "Apache License 2.0",
       "Real-time physically based rendering engine.\n"
       "Copyright (c) Google LLC / Filament Authors.\n"
       "Licensed under the Apache License, Version 2.0."},
      {"EnTT", "MIT License",
       "Entity-Component-System (ECS) library.\n"
       "Copyright (c) 2017-2021 Michele Caini, author of EnTT.\n"
       "Licensed under the MIT License."},
      {"Jolt Physics", "MIT License",
       "Multi-core friendly rigid body physics and collision detection.\n"
       "Copyright 2021 Jorrit Rouwe.\n"
       "Licensed under the MIT License."},
      {"Yoga", "MIT License",
       "Cross-platform Flexbox layout engine for Mercury UI.\n"
       "Copyright (c) Facebook, Inc. and its affiliates.\n"
       "Licensed under the MIT License."},
      {"Assimp", "BSD 3-Clause License",
       "Open Asset Import Library for 3D model loading.\n"
       "Copyright (c) 2006-2026, assimp team. All rights reserved.\n"
       "Licensed under the 3-Clause BSD License."},
      {"GLFW", "zlib/libpng License",
       "Multi-platform windowing, OpenGL/Vulkan context, and input.\n"
       "Copyright (c) 2002-2006 Marcus Geelnard; 2006-2019 Camilla Lowy.\n"
       "Licensed under the zlib/libpng License."},
      {"GLM", "Happy Bunny / MIT License",
       "OpenGL Mathematics header-only math library.\n"
       "Licensed under The Happy Bunny License or MIT License."},
      {"meshoptimizer", "MIT License",
       "Mesh indexing, vertex cache optimization, and simplification.\n"
       "Copyright (c) 2016-2026 Arseny Kapoulkine.\n"
       "Licensed under the MIT License."},
      {"miniaudio", "Unlicense / MIT-0",
       "Audio playback and device abstraction library.\n"
       "Copyright 2026 David Reid.\n"
       "Dual-licensed under Public Domain (Unlicense) and MIT-0."},
      {"NanoSVG", "zlib License",
       "Simple stupid SVG parser and rasterizer.\n"
       "Copyright (c) 2013-14 Mikko Mononen.\n"
       "Licensed under the zlib License."},
      {"stb", "Public Domain / MIT License",
       "Single-file public domain libraries (stb_image, stb_truetype, etc.).\n"
       "Copyright (c) 2017 Sean Barrett.\n"
       "Dual-licensed under Public Domain (Unlicense) and MIT License."},
      {"TinyXML-2", "zlib License",
       "Lightweight C++ XML parser.\n"
       "Licensed under the zlib License."},
      {"toml++", "MIT License",
       "Header-only TOML parser and serializer for Mercury text formats.\n"
       "Copyright (c) Mark Gillard.\n"
       "Licensed under the MIT License."},
      {"nlohmann/json", "MIT License",
       "JSON for Modern C++.\n"
       "Copyright (c) 2013-2025 Niels Lohmann.\n"
       "Licensed under the MIT License."},
      {"GPUI & gpui-component", "Apache License 2.0",
       "GPU-accelerated Rust UI framework and component library powering "
       "Mercury Editor.\n"
       "Copyright (c) Zed Industries, Inc. and Longbridge.\n"
       "Licensed under the Apache License, Version 2.0."},
      {"Lucide Icons", "ISC License",
       "Open-source SVG icon set used in Mercury Editor.\n"
       "Copyright (c) Lucide Contributors.\n"
       "Licensed under the ISC License."},
      {"Sentry Native SDK", "MIT License",
       "Native crash and error reporting SDK.\n"
       "Copyright (c) 2019 Sentry (https://sentry.io) and individual "
       "contributors.\n"
       "Licensed under the MIT License."},
      {"zlib", "zlib License",
       "General-purpose lossless data compression library."},
      {"Zstandard (zstd)", "BSD 3-Clause / GPLv2",
       "Fast real-time compression algorithm (bundled via Filament)."},
      {"MoltenVK", "Apache License 2.0",
       "Vulkan portability layer over Apple Metal on macOS."},
  };
  return kCredits;
}

}  // namespace Mercury::EditorUI
