// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include "editor_version.h"
#include "version.h"

namespace Mercury::EditorUI {
namespace {

TEST(EditorVersionTest, ReadsCompiledVersionInfo) {
  const EditorVersionInfo info = GetEditorVersionInfo();
  EXPECT_EQ(info.version, MERCURY_VERSION_STRING);
  EXPECT_EQ(info.tag, MERCURY_VERSION_TAG);
  EXPECT_EQ(info.commit, MERCURY_GIT_COMMIT);
  EXPECT_EQ(info.build_type, MERCURY_BUILD_TYPE);
  EXPECT_FALSE(info.version.empty());
  EXPECT_FALSE(info.build_type.empty());
}

TEST(EditorVersionTest, FormatsTaggedAndDevVersions) {
  EditorVersionInfo release_tag{"1.0", "release/1.0", "abc1234", "Release"};
  EXPECT_EQ(FormatEditorVersionDisplay(release_tag),
            "Version 1.0 (release/1.0)");
  const std::string clip = FormatEditorVersionClipboardText(release_tag);
  EXPECT_NE(clip.find("Mercury Editor 1.0"), std::string::npos);
  EXPECT_NE(clip.find("Release Tag: release/1.0"), std::string::npos);
  EXPECT_NE(clip.find("Build: Release"), std::string::npos);
  EXPECT_NE(clip.find("Commit: abc1234"), std::string::npos);

  EditorVersionInfo rc_tag{"1.0-rc.1", "1.0-rc.1", "def5678", "Release"};
  EXPECT_EQ(FormatEditorVersionDisplay(rc_tag), "Version 1.0-rc.1");

  EditorVersionInfo dev_build{"1.0.0-dev", "", "1234567", "Debug"};
  EXPECT_EQ(FormatEditorVersionDisplay(dev_build), "Version 1.0.0-dev");
  EXPECT_EQ(FormatEditorVersionClipboardText(dev_build).find("Release Tag:"),
            std::string::npos);
}

TEST(EditorVersionTest, IncludesRequiredThirdPartyCredits) {
  const auto& credits = GetThirdPartyCredits();
  ASSERT_FALSE(credits.empty());
  auto has_library = [&](std::string_view name) {
    for (const auto& c : credits) {
      if (c.name == name) {
        EXPECT_FALSE(c.license.empty());
        EXPECT_FALSE(c.notice.empty());
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_library("BGFX / bx / bimg"));
  EXPECT_TRUE(has_library("EnTT"));
  EXPECT_TRUE(has_library("Jolt Physics"));
  EXPECT_TRUE(has_library("Assimp"));
  EXPECT_TRUE(has_library("GPUI & gpui-component"));
}

}  // namespace
}  // namespace Mercury::EditorUI
