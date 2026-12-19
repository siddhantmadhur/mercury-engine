// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * cooked_asset.h
 *
 * Shared helpers for loading cooked FlatBuffers binary assets (.mbin / .ktx2)
 * alongside source text assets during the strangler-fig migration:
 *
 *   - Cooked-first lookup: checks `<project>/.mercury/cooked/<profile>/<rel>.mbin`,
 *     `<path>.mbin`, or an already-cooked binary at `<path>` itself (e.g. inside
 *     a mounted `.mpk` archive).
 *   - Zero-copy FlatBuffers VariantValue / PropertyEntry / CookedSection /
 *     ResourceRef conversion helpers.
 */
#ifndef MERCURY_PROJECT_COOKED_ASSET_H
#define MERCURY_PROJECT_COOKED_ASSET_H

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common_generated.h"
#include "serialization/mtext.h"

namespace Mercury::cooked {

// 64-bit FNV-1a hash used by ResourceRef::path_hash.
uint64_t Fnv1a64(std::string_view text);

// Active cook profile ("desktop" or "web", overridable via
// MERCURY_COOKED_PROFILE).
std::string DefaultCookedProfile();

// True if `bytes` has at least 8 bytes and bytes [4..8) match `ident` (the
// standard FlatBuffers 4-byte file_identifier).
bool HasFlatBufferIdentifier(std::span<const uint8_t> bytes,
                             const char ident[4]);

// Resolves a cooked binary path for `source_path` if one exists on disk or in
// a mounted pack:
//   1. `<project_root>/.mercury/cooked/<profile>/<rel>.mbin` (if `project_root`
//      is non-empty and `source_path` is inside it)
//   2. `<source_path>.mbin`
//   3. `source_path` itself if it already ends with `.mbin` or `.ktx2`
// Returns an empty path if no cooked sidecar/cache file exists.
std::filesystem::path ResolveCookedPath(
    const std::filesystem::path& source_path,
    const std::filesystem::path& project_root = {},
    std::string_view profile = {});

// Attempts to read cooked FlatBuffers bytes for `source_path`, checking:
//   1. `<project_root>/.mercury/cooked/<profile>/<rel>.mbin`
//   2. `<source_path>.mbin`
//   3. `<source_path>` directly (only when its header carries `expected_ident`,
//      e.g. cooked binaries stored under logical res:// paths in `.mpk`)
// Returns std::nullopt if no cooked binary matching `expected_ident` is found.
std::optional<std::vector<uint8_t>> TryReadCookedBytes(
    const std::filesystem::path& source_path, const char expected_ident[4],
    const std::filesystem::path& project_root = {},
    std::string_view profile = {});

// Attempts to read a cooked KTX2 texture for `source_path`, checking:
//   1. `<project_root>/.mercury/cooked/<profile>/<rel>.ktx2`
//   2. `<source_path>.ktx2`
//   3. `<source_path>` directly when its bytes start with the KTX2 magic
std::optional<std::vector<uint8_t>> TryReadCookedKtx2Bytes(
    const std::filesystem::path& source_path,
    const std::filesystem::path& project_root = {},
    std::string_view profile = {});

// Convenience helper: reads cooked bytes matching `expected_ident` and invokes
// `loader(std::span<const uint8_t>)` when present.
template <typename LoaderFn>
auto TryLoadCooked(const std::filesystem::path& source_path,
                   const char expected_ident[4], LoaderFn&& loader,
                   const std::filesystem::path& project_root = {},
                   std::string_view profile = {})
    -> decltype(loader(std::span<const uint8_t>{})) {
  auto bytes =
      TryReadCookedBytes(source_path, expected_ident, project_root, profile);
  if (!bytes) {
    return {};
  }
  return loader(std::span<const uint8_t>(bytes->data(), bytes->size()));
}

// --- FlatBuffers <-> mtext conversion helpers -------------------------------

std::string FbsResourcePath(const Mercury::Fbs::ResourceRef* ref);

mtext::Variant FbsToVariant(Mercury::Fbs::VariantValue type, const void* value,
                            int depth = 0);

mtext::PropertyList FbsToPropertyList(
    const flatbuffers::Vector<flatbuffers::Offset<Mercury::Fbs::PropertyEntry>>*
        entries);

mtext::Section FbsToSection(const Mercury::Fbs::CookedSection* section);

std::pair<Mercury::Fbs::VariantValue, flatbuffers::Offset<void>> VariantToFbs(
    flatbuffers::FlatBufferBuilder& fbb, const mtext::Variant& v,
    int depth = 0);

flatbuffers::Offset<
    flatbuffers::Vector<flatbuffers::Offset<Mercury::Fbs::PropertyEntry>>>
PropertyListToFbs(flatbuffers::FlatBufferBuilder& fbb,
                  const mtext::PropertyList& props);

flatbuffers::Offset<Mercury::Fbs::CookedSection> SectionToFbs(
    flatbuffers::FlatBufferBuilder& fbb, const mtext::Section& section);

}  // namespace Mercury::cooked

#endif  // MERCURY_PROJECT_COOKED_ASSET_H
