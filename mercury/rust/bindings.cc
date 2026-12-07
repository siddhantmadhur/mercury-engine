// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "bindings.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>

#include "debugger/debugger.h"
#include "os/filesystem.h"
#include "version.h"

#ifndef MERCURY_ENGINE_VERSION
#define MERCURY_ENGINE_VERSION MERCURY_VERSION_STRING
#endif

namespace Mercury::rust {

namespace {

std::string_view ToStringView(::rust::Str s) {
  return std::string_view(s.data(), s.size());
}

std::optional<std::filesystem::path> TryToPath(::rust::Str s) {
  const std::string_view sv = ToStringView(s);
  if (sv.find('\0') != std::string_view::npos) return std::nullopt;
  return std::filesystem::path(sv);
}

}  // namespace

void LogDebug(::rust::Str message) {
  try {
    PDebug::log("{}", ToStringView(message));
  } catch (...) {
  }
}

void LogInfo(::rust::Str message) {
  try {
    PDebug::info("{}", ToStringView(message));
  } catch (...) {
  }
}

void LogWarn(::rust::Str message) {
  try {
    PDebug::warn("{}", ToStringView(message));
  } catch (...) {
  }
}

void LogError(::rust::Str message) {
  try {
    PDebug::error("{}", ToStringView(message));
  } catch (...) {
  }
}

bool OsExists(::rust::Str path) {
  try {
    const auto p = TryToPath(path);
    return p && Mercury::os::Exists(*p);
  } catch (...) {
    return false;
  }
}

bool OsIsPacked(::rust::Str path) {
  try {
    const auto p = TryToPath(path);
    return p && Mercury::os::IsPacked(*p);
  } catch (...) {
    return false;
  }
}

bool OsHasMounts() {
  try {
    return Mercury::os::HasMounts();
  } catch (...) {
    return false;
  }
}

bool OsReadBytes(::rust::Str path, ::rust::Vec<uint8_t>& out) {
  // Nothing may throw into Rust: a failed allocation anywhere on the way
  // (the path, a pack entry, the copy) is just a failed read.
  try {
    const auto p = TryToPath(path);
    if (!p) {
      out.clear();
      return false;
    }
    auto bytes = Mercury::os::ReadBytes(*p);
    if (!bytes) return false;
    out.clear();
    out.reserve(bytes->size());
    std::copy(bytes->begin(), bytes->end(), std::back_inserter(out));
    return true;
  } catch (...) {
    out.clear();
    return false;
  }
}

::rust::String OsCacheDir() {
  // lossy(): a path that is not valid UTF-8 must not throw into Rust.
  try {
    return ::rust::String::lossy(Mercury::os::CacheDir().generic_string());
  } catch (...) {
    return {};
  }
}

::rust::String OsExecutableDir() {
  try {
    return ::rust::String::lossy(Mercury::os::ExecutableDir().generic_string());
  } catch (...) {
    return {};
  }
}

::rust::Str EngineVersion() { return ::rust::Str(MERCURY_ENGINE_VERSION); }

}  // namespace Mercury::rust
