// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * introspection.h
 *
 * The engine's introspection API: what the engine knows about itself, in the
 * forms tools need. The RPC server (and the editor panels that share its
 * work) consumes this; it is also usable from any process that links mercury.
 *
 * Two questions, one namespace:
 *
 *   EngineSchemaJson()  "What components, scripts and asset types exist, and
 *                        what fields do they have?" (the same data
 *                        --dump-schema writes, as JSON instead of TOML)
 *
 *   InspectAsset()      "What is inside this file?" Bounds and clips for a
 *                        model, dimensions for a texture, duration for an
 *                        audio clip, the fields of a .masset.
 *
 * Project source validation now lives in Rust (`mercury-cook` / editor).
 * The JSON library is a private dependency of the engine's implementation
 * files, so the SDK surface of this module is plain std::string results.
 */
#ifndef MERCURY_INTROSPECTION_INTROSPECTION_H
#define MERCURY_INTROSPECTION_INTROSPECTION_H

#include <string>
#include <string_view>
#include <vector>

#include "project/project.h"

namespace Mercury::introspection {

/**
 * @brief Every component, script and asset type the registry knows about
 *
 * Covers all TypeRegistry entries (built-ins, native scripts, schema
 * scripts and data assets) with their fields. Each field entry carries:
 *
 *   name          the field name
 *   type          "bool", "int", "float", "string", "Vector2", "Vector3",
 *                 "Color", "NodePath", "Resource", "enum", "list", "event"
 *   default       the field's default value, in JSON form: bool, int,
 *                 float and string as themselves; Vector2, Vector3 and
 *                 Color as plain arrays ([x, y], [x, y, z], [r, g, b, a]);
 *                 { "path": "A/B" } for a NodePath, { "res": "res://..." }
 *                 for a Resource, an array for a list
 *   enum_values   the allowed strings for an "enum" field ([] otherwise)
 *   asset_type    the expected asset type for a "Resource" field ("" if any)
 *   tooltip       the editor tooltip, "" when there is none
 *   element       for a "list" field, the element's type name
 *   runtime_writable  whether scripts may write it at run time
 *
 * Components additionally carry category, description, is_script and
 * removable; asset types carry name, description and their fields. Built-in
 * types are registered on demand, so this works in any process.
 */
std::string EngineSchemaJson();

/**
 * @brief What is inside one asset file, as JSON
 *
 * The shape depends on the type:
 *
 *   Model       bounds (min/max), every node (name, parent index, position,
 *               rotation quaternion, scale), every animation clip (name,
 *               duration) and a note that pivots are flattened at import.
 *   Texture     width, height, pixel format and whether it is sRGB.
 *   AudioClip   duration (when the decoder reports it), channels, sample
 *               rate.
 *   .masset     the header's type, the file's property values, and — when
 *               the type is registered — the registry's field descriptions
 *               with which of them the file sets.
 *   other       the asset type from its extension.
 *
 * @return true and fills `json_out` on success; false and fills `error` when
 *         the path is not res://, escapes the project, or the file is
 *         missing or cannot be read.
 */
bool InspectAsset(const Project& project, std::string_view res_path,
                  std::string* json_out, std::string* error);

/**
 * @brief The closest candidates to a mistyped name (did you mean ...?)
 *
 * Case-insensitive Damerau-Levenshtein distance; returns up to `max`
 * candidates ordered by distance (ties alphabetical), empty when nothing is
 * within a small edit budget, so unrelated words never get a suggestion.
 */
std::vector<std::string> Suggest(std::string_view word,
                                 const std::vector<std::string>& candidates,
                                 int max = 3);

}  // namespace Mercury::introspection

#endif  // MERCURY_INTROSPECTION_INTROSPECTION_H
