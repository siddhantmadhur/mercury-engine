// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_EDITOR_VERSION_H
#define MERCURY_EDITOR_VERSION_H

#include <string>
#include <vector>

namespace Mercury::EditorUI {

struct EditorVersionInfo {
  std::string version;
  std::string tag;
  std::string commit;
  std::string build_type;
};

struct ThirdPartyCredit {
  std::string name;
  std::string license;
  std::string notice;
};

EditorVersionInfo GetEditorVersionInfo();
std::string FormatEditorVersionDisplay(const EditorVersionInfo& info);
std::string FormatEditorVersionClipboardText(const EditorVersionInfo& info);
const std::vector<ThirdPartyCredit>& GetThirdPartyCredits();

}  // namespace Mercury::EditorUI

#endif  // MERCURY_EDITOR_VERSION_H
