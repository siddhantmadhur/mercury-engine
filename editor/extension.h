// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * extension.h
 *
 * Toolkit-independent editor extension interface. A project's `Extensions/`
 * (or legacy `system/`) folder is built into a MODULE library whose entry
 * point derives from EditorExtension and registers menu items, project actions,
 * and asset importers through EditorContext.
 */
#ifndef MERCURY_EDITOR_EXTENSION_H
#define MERCURY_EDITOR_EXTENSION_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "globals.h"
#include "project/asset_importer.h"

namespace Mercury {

class Console;
class EditorSettings;
class EditorScene;

}  // namespace Mercury

namespace Mercury::EditorUI {

class EditorContext;

inline constexpr uint32_t kEditorExtensionAbiVersion = 2;

struct EditorMenuItemInfo {
  std::string menu = "Extensions";
  std::string label;
  std::string accelerator;
  std::function<void()> callback;
};

struct EditorProjectMenuItemInfo {
  std::string label;
  std::function<void(const std::string& res_path, bool is_directory)> callback;
};

class EditorExtension {
 public:
  virtual ~EditorExtension() = default;
  virtual void OnLoad(EditorContext& context) = 0;
  virtual void OnUnload() {}
  virtual void OnMapLoaded(EditorScene& /*scene*/) {}
  virtual void OnFrame(EditorScene& /*scene*/, float /*dt*/) {}
};

class EditorContext {
 public:
  virtual ~EditorContext() = default;

  virtual Console& GetConsole() = 0;
  virtual EditorScene& GetScene() = 0;
  virtual EditorSettings& GetSettings() = 0;

  virtual void AddMenuItem(EditorMenuItemInfo item) = 0;
  virtual void AddProjectMenuItem(EditorProjectMenuItemInfo item) = 0;
  virtual void AddAssetImporter(AssetImporterInfo importer) = 0;
};

struct EditorExtensionEntry {
  uint32_t abi_version = kEditorExtensionAbiVersion;
  const char* engine_version = MERCURY_ENGINE_VERSION;
  EditorExtension* (*create)() = nullptr;
  void (*destroy)(EditorExtension*) = nullptr;
};

}  // namespace Mercury::EditorUI

#define MERCURY_EDITOR_EXTENSION(Type)                                        \
  extern "C" const ::Mercury::EditorUI::EditorExtensionEntry*                 \
  mercury_editor_extension_v1() {                                             \
    static_assert(                                                            \
        std::is_base_of_v<::Mercury::EditorUI::EditorExtension, Type>,        \
        "MERCURY_EDITOR_EXTENSION types must derive from EditorExtension");   \
    static const ::Mercury::EditorUI::EditorExtensionEntry entry{             \
        ::Mercury::EditorUI::kEditorExtensionAbiVersion,                      \
        MERCURY_ENGINE_VERSION,                                               \
        []() -> ::Mercury::EditorUI::EditorExtension* { return new Type(); }, \
        [](::Mercury::EditorUI::EditorExtension* extension) {                 \
          delete extension;                                                   \
        }};                                                                   \
    return &entry;                                                            \
  }

#endif  // MERCURY_EDITOR_EXTENSION_H
