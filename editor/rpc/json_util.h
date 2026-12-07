// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * json_util.h
 *
 * JSON helpers for the RPC host. nlohmann::json throws on malformed input;
 * these wrappers turn that into return values so the host's error paths stay
 * explicit, and provide atomic file writes (including 0600 private writes for
 * instance descriptors).
 */
#ifndef MERCURY_EDITOR_RPC_JSON_UTIL_H
#define MERCURY_EDITOR_RPC_JSON_UTIL_H

#include <filesystem>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace Mercury::rpc {

bool ParseJson(std::string_view text, nlohmann::json& out);

bool ReadJsonFile(const std::filesystem::path& path, nlohmann::json& out,
                  std::string* error = nullptr);

bool WriteJsonFile(const std::filesystem::path& path,
                   const nlohmann::json& value, std::string* error = nullptr);

// Like WriteJsonFile, but restricts file permissions to owner read/write
// (0600 on POSIX) before moving it into place.
bool WritePrivateJsonFile(const std::filesystem::path& path,
                          const nlohmann::json& value,
                          std::string* error = nullptr);

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_JSON_UTIL_H
