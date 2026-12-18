// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * live_tuning.h
 *
 * Play-mode live property editing (Unity Inspector Play-mode tweaks) for both
 * humans and LLMs. Tracks original baseline values so edits can be cleanly
 * reverted ("Revert Changes") or committed back into a Map ("Keep Changes").
 */
#ifndef MERCURY_HOT_RELOAD_LIVE_TUNING_H
#define MERCURY_HOT_RELOAD_LIVE_TUNING_H

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "serialization/mtext.h"

namespace Mercury {

class Map;
class MapScene;

namespace hot_reload {

struct LiveOverrideEntry {
  // For entity components: node path (e.g. "Root/Player").
  // For material assets: res:// path (e.g. "res://materials/ball.masset").
  std::string target;
  // Component name (e.g. "Transform", "Ball") or "Material" for assets.
  std::string component;
  std::string field;
  bool is_material = false;
  mtext::Variant original;
  mtext::Variant current;
};

struct LiveEditResult {
  bool ok = false;
  std::string error;
  mtext::Variant previous;
  mtext::Variant applied;
};

class LivePropertyEditor {
 public:
  explicit LivePropertyEditor(MapScene& scene) : scene_(scene) {}

  // Reads a reflected field from a live entity's component or Behaviour.
  bool GetProperty(std::string_view node_path, std::string_view component,
                   std::string_view field, mtext::Variant* out,
                   std::string* error = nullptr) const;

  // Writes a reflected field on a live entity's component or Behaviour.
  // Trusted local edit: applies even to fields not marked runtime_writable
  // (e.g. Transform, DirectionalLight, Camera, MeshRenderer::material), while
  // still rejecting NaN/Inf floats and syncing renderer/physics/hierarchy state.
  // Records the first baseline value in `overrides_` for revert/commit.
  LiveEditResult SetProperty(std::string_view node_path,
                             std::string_view component,
                             std::string_view field,
                             const mtext::Variant& value);

  // Reads a property from a .masset material/data asset.
  bool GetMaterialProperty(std::string_view res_path, std::string_view field,
                           mtext::Variant* out,
                           std::string* error = nullptr) const;

  // Edits a property of a .masset material live across all entities referencing
  // it (without requiring a restart). When `persist` is true, atomically writes
  // the updated .masset file back to disk.
  LiveEditResult SetMaterialProperty(std::string_view res_path,
                                     std::string_view field,
                                     const mtext::Variant& value,
                                     bool persist = false);

  std::vector<LiveOverrideEntry> ListOverrides() const;
  size_t OverrideCount() const { return overrides_.size(); }

  bool RevertOverride(std::string_view node_path, std::string_view component,
                      std::string_view field, std::string* error = nullptr);
  bool RevertMaterialOverride(std::string_view res_path, std::string_view field,
                              std::string* error = nullptr);
  size_t RevertAll();

  // Applies all recorded live entity/component overrides to `map` ("Keep
  // Changes" semantics). Material overrides are persisted to their .masset
  // files when `persist_materials` is true. Returns count of applied edits.
  size_t ApplyOverridesToMap(Map& map, bool persist_materials = false);

  // Clears recorded baselines without reverting current runtime values.
  void ClearOverrides() { overrides_.clear(); }

 private:
  static std::string MakeKey(bool is_material, std::string_view target,
                             std::string_view component,
                             std::string_view field);
  static bool IsFiniteVariant(const mtext::Variant& value);
  void SyncAfterSet(uint32_t entity_id, std::string_view component,
                    std::string_view field);

  MapScene& scene_;
  std::map<std::string, LiveOverrideEntry, std::less<>> overrides_;
};

}  // namespace hot_reload
}  // namespace Mercury

#endif  // MERCURY_HOT_RELOAD_LIVE_TUNING_H
