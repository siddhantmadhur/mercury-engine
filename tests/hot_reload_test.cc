// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <stb/stb_image_write.h>

#include "animation/animator.h"
#include "components/components.h"
#include "hot_reload/file_watcher.h"
#include "hot_reload/hot_reload_manager.h"
#include "hot_reload/live_tuning.h"
#include "hot_reload/script_hot_reload.h"
#include "input/input_actions.h"
#include "os/filesystem.h"
#include "project/asset_database.h"
#include "project/map.h"
#include "project/project.h"
#include "scene/map_scene.h"
#include "scripting/behaviour.h"
#include "scripting/type_registry.h"
#include "test_cook_helper.h"
#include "ui/controls.h"
#include "ui/query.h"
#include "ui/ui_document.h"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace Mercury::hot_reload::testing {

namespace {

class TempDir {
 public:
  TempDir() {
    std::random_device rd;
    path_ = fs::temp_directory_path() /
            ("mercury_hot_reload_test_" + std::to_string(rd()));
    fs::create_directories(path_);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  const fs::path& Path() const { return path_; }

 private:
  fs::path path_;
};

bool WriteSolidPng(const fs::path& path, int w, int h, uint8_t r, uint8_t g,
                   uint8_t b, uint8_t a = 255) {
  std::vector<uint8_t> pixels(static_cast<size_t>(w * h * 4));
  for (int i = 0; i < w * h; ++i) {
    pixels[i * 4 + 0] = r;
    pixels[i * 4 + 1] = g;
    pixels[i * 4 + 2] = b;
    pixels[i * 4 + 3] = a;
  }
  fs::create_directories(path.parent_path());
  return stbi_write_png(path.string().c_str(), w, h, 4, pixels.data(), w * 4) !=
         0;
}

std::shared_ptr<Project> MakeTestProject(const fs::path& root,
                                         const std::string& extra_mproj = "") {
  const std::string mproj_text =
      "[project]\n"
      "format = 2\n"
      "[project.props]\n"
      "name = \"HotReloadTest\"\n"
      "main_map = \"res://main.mmap\"\n" +
      extra_mproj;
  const fs::path mproj = root / "test.mproj";
  EXPECT_TRUE(os::WriteFileAtomic(mproj, mproj_text));
  std::string err;
  EXPECT_TRUE(Mercury::test::CookProject(root, &err, true)) << err;
  auto proj = Project::Load(mproj, &err);
  EXPECT_NE(proj, nullptr) << err;
  return proj;
}

void WriteTextFile(const fs::path& path, const std::string& content) {
  fs::create_directories(path.parent_path());
  ASSERT_TRUE(os::WriteFileAtomic(path, content));
}

class TunableTestBehaviour : public Behaviour {
 public:
  void Reflect(Reflector& r) override {
    r.Field("speed", speed);
    r.Field("title", title);
  }
  float speed = 5.0f;
  std::string title = "alpha";
};

}  // namespace

// ------------------------------------------------------------ FileWatcher ---

TEST(HotReloadFileWatcherTest, DetectsCreateModifyAtomicRenameRemove) {
  TempDir tmp;
  FileWatcherOptions opts;
  opts.debounce = std::chrono::milliseconds(0);
  FileWatcher watcher(opts);
  watcher.AddRoot(tmp.Path(), "res://", true);
  watcher.SnapshotBaseline();

  const fs::path file = tmp.Path() / "mat.masset";
  WriteTextFile(file, "v1");
  auto events = watcher.PollNow(true);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].kind, FileChangeKind::kCreated);
  EXPECT_EQ(events[0].relative_path, "mat.masset");
  EXPECT_EQ(events[0].tag, "res://");

  // Atomic rename-over-file with same size but different content!
  WriteTextFile(file, "v2");
  events = watcher.PollNow(true);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].kind, FileChangeKind::kModified);

  // Unchanged scan produces zero events.
  events = watcher.PollNow(true);
  EXPECT_TRUE(events.empty());

  // Remove event.
  fs::remove(file);
  events = watcher.PollNow(true);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].kind, FileChangeKind::kRemoved);
}

TEST(HotReloadFileWatcherTest, IgnoresMetadataDirsAndTempFiles) {
  TempDir tmp;
  FileWatcherOptions opts;
  opts.debounce = std::chrono::milliseconds(0);
  FileWatcher watcher(opts);
  watcher.AddRoot(tmp.Path(), "res://", true);
  watcher.SnapshotBaseline();

  WriteTextFile(tmp.Path() / ".mercury" / "tmp" / "foo.masset", "ignored");
  WriteTextFile(tmp.Path() / ".git" / "index", "ignored");
  WriteTextFile(tmp.Path() / "draft.masset.tmp", "ignored");
  WriteTextFile(tmp.Path() / "swap.swp", "ignored");
  WriteTextFile(tmp.Path() / "backup~", "ignored");
  WriteTextFile(tmp.Path() / "real.masset", "kept");

  auto events = watcher.PollNow(true);
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].relative_path, "real.masset");
}

TEST(HotReloadFileWatcherTest, DebouncesRapidBurstEdits) {
  TempDir tmp;
  FileWatcherOptions opts;
  opts.debounce = std::chrono::milliseconds(60);
  opts.poll_interval = std::chrono::milliseconds(15);
  FileWatcher watcher(opts);
  watcher.AddRoot(tmp.Path(), "res://", true);
  watcher.SnapshotBaseline();

  const fs::path file = tmp.Path() / "burst.masset";
  WriteTextFile(file, "1");
  // Within debounce window -> zero flushed events yet.
  auto early = watcher.PollNow(false);
  EXPECT_TRUE(early.empty());

  WriteTextFile(file, "22");
  WriteTextFile(file, "333");
  // Detects "333" and resets the debounce window.
  EXPECT_TRUE(watcher.PollNow(false).empty());
  std::this_thread::sleep_for(std::chrono::milliseconds(90));
  auto flushed = watcher.PollNow(false);
  ASSERT_EQ(flushed.size(), 1u);
  EXPECT_EQ(flushed[0].relative_path, "burst.masset");
}

TEST(HotReloadFileWatcherTest, BackgroundThreadStopsCleanly) {
  TempDir tmp;
  std::atomic<int> count{0};
  FileWatcherOptions opts;
  opts.debounce = std::chrono::milliseconds(20);
  opts.poll_interval = std::chrono::milliseconds(15);
  FileWatcher watcher(opts);
  watcher.AddRoot(tmp.Path(), "res://", true);
  watcher.SetCallback([&](const std::vector<FileChangeEvent>& evs) {
    count.fetch_add(static_cast<int>(evs.size()));
  });
  ASSERT_TRUE(watcher.Start());
  EXPECT_TRUE(watcher.IsRunning());

  WriteTextFile(tmp.Path() / "live.masset", "hello");
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (count.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  watcher.Stop();
  EXPECT_FALSE(watcher.IsRunning());
  EXPECT_GE(count.load(), 1);
}

// -------------------------------------------------- Asset Hot-Reloading ---

TEST(HotReloadAssetTest, MaterialReloadsAndMalformedRollsBack) {
  TempDir tmp;
  const std::string mat_v1 =
      "[masset]\n"
      "format = 2\n"
      "type = \"Material\"\n"
      "[masset.props]\n"
      "color = { color = [1.0, 0.0, 0.0, 1.0] }\n"
      "metallic = 0.2\n"
      "roughness = 0.8\n";
  WriteTextFile(tmp.Path() / "mat.masset", mat_v1);
  auto project = MakeTestProject(tmp.Path());
  MapScene scene(project, MapScene::Mode::kPlay);
  Map map;
  auto* cube_node = map.AddNode(map.GetRoot(), "Cube");
  ComponentData mr_comp;
  mr_comp.type = "MeshRenderer";
  mr_comp.properties.Set("mesh", std::string("cube"));
  mr_comp.properties.Set("material", mtext::Resource{"res://mat.masset"});
  cube_node->components.push_back(mr_comp);
  scene.Instantiate(map);

  GameObject cube = scene.Find("Cube");
  ASSERT_TRUE(cube.IsValid());
  auto* mesh = cube.GetComponent<RenderMesh>();
  ASSERT_NE(mesh, nullptr);
  ASSERT_FALSE(mesh->materials.empty());
  EXPECT_FLOAT_EQ(mesh->materials[0].color.r, 1.0f);
  EXPECT_FLOAT_EQ(mesh->materials[0].color.g, 0.0f);
  const uint32_t rev_before = mesh->revision;

  scene.HotReload().Enable(/*start_watcher=*/false);

  // Edit material on disk -> flush reloads live RenderMaterial!
  const std::string mat_v2 =
      "[masset]\n"
      "format = 2\n"
      "type = \"Material\"\n"
      "[masset.props]\n"
      "color = { color = [0.0, 1.0, 0.5, 1.0] }\n"
      "metallic = 0.9\n"
      "roughness = 0.1\n";
  WriteTextFile(tmp.Path() / "mat.masset", mat_v2);
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  ASSERT_EQ(scene.HotReload().PollAndFlush(true), 1u);
  EXPECT_FLOAT_EQ(mesh->materials[0].color.r, 0.0f);
  EXPECT_FLOAT_EQ(mesh->materials[0].color.g, 1.0f);
  EXPECT_FLOAT_EQ(mesh->materials[0].metallic, 0.9f);
  EXPECT_GT(mesh->revision, rev_before);

  // Corrupt cooked .masset.mbin on disk -> graceful failure, previous good
  // material kept!
  WriteTextFile(tmp.Path() / "mat.masset", "<<<not valid toml!!!");
  WriteTextFile(tmp.Path() / ".mercury/cooked/desktop/mat.masset.mbin",
                "not-a-valid-flatbuffer");
  ASSERT_EQ(scene.HotReload().PollAndFlush(true), 1u);
  EXPECT_FLOAT_EQ(mesh->materials[0].color.g, 1.0f);
  EXPECT_FLOAT_EQ(mesh->materials[0].metallic, 0.9f);
  const auto stats = scene.HotReload().GetStats();
  EXPECT_EQ(stats.total_reloads, 1u);
  EXPECT_EQ(stats.total_failures, 1u);
}

TEST(HotReloadAssetTest, TextureReloadsAndCorruptPreservesPrevious) {
  TempDir tmp;
  ASSERT_TRUE(WriteSolidPng(tmp.Path() / "tex.png", 2, 2, 255, 0, 0));
  WriteTextFile(tmp.Path() / "mat.masset",
                "[masset]\n"
                "format = 2\n"
                "type = \"Material\"\n"
                "[masset.props]\n"
                "texture = { res = \"res://tex.png\" }\n");
  auto project = MakeTestProject(tmp.Path());
  MapScene scene(project, MapScene::Mode::kPlay);
  Map map;
  auto* node = map.AddNode(map.GetRoot(), "Quad");
  ComponentData mr;
  mr.type = "MeshRenderer";
  mr.properties.Set("mesh", std::string("quad"));
  mr.properties.Set("material", mtext::Resource{"res://mat.masset"});
  node->components.push_back(mr);
  scene.Instantiate(map);

  auto* mesh = scene.Find("Quad").GetComponent<RenderMesh>();
  ASSERT_NE(mesh, nullptr);
  ASSERT_NE(mesh->materials[0].texture, nullptr);
  EXPECT_EQ(mesh->materials[0].texture->pixels[0], 255);
  EXPECT_EQ(mesh->materials[0].texture->pixels[1], 0);
  const uint32_t rev_before = mesh->revision;

  scene.HotReload().Enable(false);
  ASSERT_TRUE(WriteSolidPng(tmp.Path() / "tex.png", 2, 2, 0, 200, 50));
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  ASSERT_EQ(scene.HotReload().PollAndFlush(true), 1u);
  ASSERT_NE(mesh->materials[0].texture, nullptr);
  EXPECT_EQ(mesh->materials[0].texture->pixels[0], 0);
  EXPECT_EQ(mesh->materials[0].texture->pixels[1], 200);
  EXPECT_GT(mesh->revision, rev_before);

  // Corrupt cooked KTX2 bytes -> previous good texture stays bound!
  WriteTextFile(tmp.Path() / "tex.png", "not-a-png");
  WriteTextFile(tmp.Path() / ".mercury/cooked/desktop/tex.png.ktx2",
                "not-a-ktx2");
  ASSERT_EQ(scene.HotReload().PollAndFlush(true), 1u);
  EXPECT_EQ(mesh->materials[0].texture->pixels[1], 200);
}

TEST(HotReloadAssetTest, UxmlAndUssReloadWithParseRollback) {
  TempDir tmp;
  WriteTextFile(tmp.Path() / "hud.uss", ".lbl { color: #ff0000; }\n");
  WriteTextFile(tmp.Path() / "hud.uxml",
                "<ui:UXML xmlns:ui=\"UnityEngine.UIElements\">"
                "<ui:Style src=\"res://hud.uss\" />"
                "<ui:Label name=\"title\" class=\"lbl\" text=\"Hello\" />"
                "</ui:UXML>\n");
  auto project = MakeTestProject(tmp.Path());
  MapScene scene(project, MapScene::Mode::kPlay);
  Map map;
  auto* ui_node = map.AddNode(map.GetRoot(), "HUD");
  ComponentData doc_comp;
  doc_comp.type = "UIDocument";
  doc_comp.properties.Set("source_asset", mtext::Resource{"res://hud.uxml"});
  ui_node->components.push_back(doc_comp);
  scene.Instantiate(map);

  auto* doc = scene.Find("HUD").GetComponent<UIDocument>();
  ASSERT_NE(doc, nullptr);
  ASSERT_NE(doc->root, nullptr);
  const uint64_t ui_ver_before = scene.GetUI().resources().version();

  scene.HotReload().Enable(false);

  // Valid USS update bumps UI version.
  WriteTextFile(tmp.Path() / "hud.uss", ".lbl { color: #00ff00; }\n");
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  ASSERT_EQ(scene.HotReload().PollAndFlush(true), 1u);
  EXPECT_GT(scene.GetUI().resources().version(), ui_ver_before);

  // Corrupt cooked USS fails cleanly without bumping version.
  const uint64_t ui_ver_after_good = scene.GetUI().resources().version();
  WriteTextFile(tmp.Path() / ".mercury/cooked/desktop/hud.uss.mbin",
                "corrupt-uss-flatbuffer");
  auto bad_uss = scene.HotReload().ReloadAsset("res://hud.uss");
  EXPECT_FALSE(bad_uss.success);
  EXPECT_EQ(scene.GetUI().resources().version(), ui_ver_after_good);

  // Valid UXML update rebuilds UIDocument root with new Label text.
  WriteTextFile(tmp.Path() / "hud.uxml",
                "<ui:UXML xmlns:ui=\"UnityEngine.UIElements\">"
                "<ui:Label name=\"title\" text=\"Updated\" />"
                "</ui:UXML>\n");
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  auto ok_uxml = scene.HotReload().ReloadAsset("res://hud.uxml");
  EXPECT_TRUE(ok_uxml.success) << ok_uxml.message;
  ASSERT_NE(doc->root, nullptr);
  auto* updated_label = dynamic_cast<UI::Label*>(doc->root->Q("title"));
  ASSERT_NE(updated_label, nullptr);
  EXPECT_EQ(updated_label->text(), "Updated");

  // Corrupt cooked UXML preserves live root!
  UI::VisualElement* good_root = doc->root;
  WriteTextFile(tmp.Path() / ".mercury/cooked/desktop/hud.uxml.mbin",
                "corrupt-uxml-flatbuffer");
  auto bad_uxml = scene.HotReload().ReloadAsset("res://hud.uxml");
  EXPECT_FALSE(bad_uxml.success);
  EXPECT_EQ(doc->root, good_root);
}

TEST(HotReloadAssetTest, InputActionsPrefabAndModelReload) {
  TempDir tmp;
  WriteTextFile(tmp.Path() / "input.minput",
                "[minput]\n"
                "format = 2\n"
                "[[map]]\n"
                "name = \"Player\"\n"
                "[[action]]\n"
                "name = \"Player/Jump\"\n"
                "type = \"button\"\n"
                "[action.props]\n"
                "bindings = [\"<Keyboard>/space\"]\n");
  WriteTextFile(tmp.Path() / "crate.mprefab",
                "[mprefab]\n"
                "format = 2\n"
                "[[node]]\n"
                "name = \"Crate\"\n"
                "[[component]]\n"
                "node = \".\"\n"
                "type = \"Transform\"\n"
                "[component.props]\n"
                "scale = { vec3 = [1.0, 1.0, 1.0] }\n");
  WriteTextFile(tmp.Path() / "tri.obj",
                "v 0 0 0\n"
                "v 1 0 0\n"
                "v 0 1 0\n"
                "f 1 2 3\n");

  auto project = MakeTestProject(
      tmp.Path(),
      "\n[[input]]\n[input.props]\nactions = \"res://input.minput\"\n");
  MapScene scene(project, MapScene::Mode::kPlay);
  ASSERT_NE(scene.GetInputActions(), nullptr);
  ASSERT_NE(scene.GetInputActions()->Find("Player/Jump"), nullptr);

  // Load prefab into cache.
  ASSERT_NE(scene.GetPrefab("res://crate.mprefab"), nullptr);

  // Instantiate entity referencing tri.obj.
  Map map;
  auto* model_node = map.AddNode(map.GetRoot(), "Tri");
  ComponentData mr;
  mr.type = "MeshRenderer";
  mr.properties.Set("mesh", std::string("model"));
  mr.properties.Set("model", mtext::Resource{"res://tri.obj"});
  model_node->components.push_back(mr);
  scene.Instantiate(map);
  auto* render_mesh = scene.Find("Tri").GetComponent<RenderMesh>();
  ASSERT_NE(render_mesh, nullptr);
  const uint32_t struct_rev_before = render_mesh->structure_revision;

  // Reload input actions with new Fire action.
  WriteTextFile(tmp.Path() / "input.minput",
                "[minput]\n"
                "format = 2\n"
                "[[map]]\n"
                "name = \"Player\"\n"
                "[[action]]\n"
                "name = \"Player/Fire\"\n"
                "type = \"button\"\n"
                "[action.props]\n"
                "bindings = [\"<Keyboard>/f\"]\n");
  std::string cook_err;
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  auto ia_ok = scene.HotReload().ReloadAsset("res://input.minput");
  EXPECT_TRUE(ia_ok.success) << ia_ok.message;
  EXPECT_NE(scene.GetInputActions()->Find("Player/Fire"), nullptr);
  EXPECT_EQ(scene.GetInputActions()->Find("Player/Jump"), nullptr);

  // Corrupt cooked input actions -> keeps Fire!
  WriteTextFile(tmp.Path() / ".mercury/cooked/desktop/input.minput.mbin",
                "corrupt-minput-flatbuffer");
  auto ia_bad = scene.HotReload().ReloadAsset("res://input.minput");
  EXPECT_FALSE(ia_bad.success);
  EXPECT_NE(scene.GetInputActions()->Find("Player/Fire"), nullptr);

  // Reload prefab -> next InstantiatePrefab gets new scale!
  WriteTextFile(tmp.Path() / "crate.mprefab",
                "[mprefab]\n"
                "format = 2\n"
                "[[node]]\n"
                "name = \"Crate\"\n"
                "[[component]]\n"
                "node = \".\"\n"
                "type = \"Transform\"\n"
                "[component.props]\n"
                "scale = { vec3 = [3.0, 3.0, 3.0] }\n");
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  auto pf_ok = scene.HotReload().ReloadAsset("res://crate.mprefab");
  EXPECT_TRUE(pf_ok.success) << pf_ok.message;
  GameObject spawned =
      scene.InstantiatePrefab("res://crate.mprefab", glm::vec3(0.0f),
                              glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
  ASSERT_TRUE(spawned.IsValid());
  EXPECT_FLOAT_EQ(spawned.GetTransform()->GetScale().x, 3.0f);

  // Reload model OBJ -> structure_revision bumps!
  WriteTextFile(tmp.Path() / "tri.obj",
                "v 0 0 0\n"
                "v 2 0 0\n"
                "v 0 2 0\n"
                "f 1 2 3\n");
  ASSERT_TRUE(Mercury::test::CookProject(tmp.Path(), &cook_err, true))
      << cook_err;
  auto m_ok = scene.HotReload().ReloadAsset("res://tri.obj");
  EXPECT_TRUE(m_ok.success) << m_ok.message;
  EXPECT_GT(render_mesh->structure_revision, struct_rev_before);
}

// ------------------------------------------------------------ Live Tuning ---

TEST(HotReloadLiveTuningTest, EditRevertAndCommitOverrides) {
  TempDir tmp;
  WriteTextFile(tmp.Path() / "ball.masset",
                "[masset]\n"
                "format = 2\n"
                "type = \"Material\"\n"
                "[masset.props]\n"
                "color = { color = [1.0, 1.0, 1.0, 1.0] }\n"
                "metallic = 0.0\n");
  auto project = MakeTestProject(tmp.Path());
  RegisterScript<TunableTestBehaviour>("TunableTestBehaviour");
  MapScene scene(project, MapScene::Mode::kPlay);

  Map map;
  auto* player = map.AddNode(map.GetRoot(), "Player");
  ComponentData tc;
  tc.type = "Transform";
  tc.properties.Set("position", glm::vec3(1.0f, 2.0f, 3.0f));
  player->components.push_back(tc);

  ComponentData mr;
  mr.type = "MeshRenderer";
  mr.properties.Set("mesh", std::string("sphere"));
  mr.properties.Set("material", mtext::Resource{"res://ball.masset"});
  player->components.push_back(mr);

  ComponentData sc;
  sc.type = "TunableTestBehaviour";
  sc.properties.Set("speed", 5.0f);
  player->components.push_back(sc);

  scene.Instantiate(map);
  auto& tune = scene.HotReload().LiveTuning();

  // Reject NaN / Inf.
  const auto nan_res = tune.SetProperty(
      "Player", "TunableTestBehaviour", "speed",
      mtext::Variant(std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(nan_res.ok);

  // Edit Transform, Behaviour, and Material live.
  const auto tr_res =
      tune.SetProperty("Player", "Transform", "position",
                       mtext::Variant(mtext::Array{10.0, 20.0, 30.0}));
  ASSERT_TRUE(tr_res.ok) << tr_res.error;
  EXPECT_FLOAT_EQ(scene.Find("Player").GetTransform()->GetPosition().x, 10.0f);

  const auto b_res = tune.SetProperty("Player", "TunableTestBehaviour", "speed",
                                      mtext::Variant(42.5));
  ASSERT_TRUE(b_res.ok) << b_res.error;
  auto* behaviour = scene.Find("Player").GetBehaviour<TunableTestBehaviour>();
  ASSERT_NE(behaviour, nullptr);
  EXPECT_FLOAT_EQ(behaviour->speed, 42.5f);

  const auto m_res = tune.SetMaterialProperty(
      "res://ball.masset", "metallic", mtext::Variant(0.85), /*persist=*/false);
  ASSERT_TRUE(m_res.ok) << m_res.error;
  auto* mesh = scene.Find("Player").GetComponent<RenderMesh>();
  ASSERT_NE(mesh, nullptr);
  EXPECT_FLOAT_EQ(mesh->materials[0].metallic, 0.85f);

  EXPECT_EQ(tune.OverrideCount(), 3u);

  // Keep Changes: apply overrides to map & persist materials.
  Map copy_map = map;
  const size_t applied = tune.ApplyOverridesToMap(copy_map, true);
  EXPECT_EQ(applied, 3u);
  auto* saved_player = copy_map.FindNode("Player");
  ASSERT_NE(saved_player, nullptr);
  auto* saved_sc = saved_player->FindComponent("TunableTestBehaviour");
  ASSERT_NE(saved_sc, nullptr);
  EXPECT_DOUBLE_EQ(saved_sc->properties.GetFloat("speed"), 42.5);

  // RevertAll restores original values cleanly.
  // First reset material disk override back to test revert of transform/script.
  WriteTextFile(tmp.Path() / "ball.masset",
                "[masset]\n"
                "format = 2\n"
                "type = \"Material\"\n"
                "[masset.props]\n"
                "color = { color = [1.0, 1.0, 1.0, 1.0] }\n"
                "metallic = 0.0\n");
  scene.HotReload().ReloadAsset("res://ball.masset");
  EXPECT_EQ(tune.RevertAll(), 3u);
  EXPECT_EQ(tune.OverrideCount(), 0u);
  EXPECT_FLOAT_EQ(scene.Find("Player").GetTransform()->GetPosition().x, 1.0f);
  EXPECT_FLOAT_EQ(behaviour->speed, 5.0f);
  EXPECT_FLOAT_EQ(mesh->materials[0].metallic, 0.0f);

  // Clean up test type registration.
  TypeRegistry::Instance().UnregisterComponent("TunableTestBehaviour");
}

TEST(HotReloadLiveTuningTest, HandleRequestJsonProtocolWorks) {
  TempDir tmp;
  auto project = MakeTestProject(tmp.Path());
  MapScene scene(project, MapScene::Mode::kPlay);
  Map map;
  auto* node = map.AddNode(map.GetRoot(), "Box");
  ComponentData tc;
  tc.type = "Transform";
  tc.properties.Set("position", glm::vec3(0.0f, 0.0f, 0.0f));
  node->components.push_back(tc);
  scene.Instantiate(map);

  const json set_resp = json::parse(scene.HotReload().HandleRequestJson(json{
      {"action", "set_property"},
      {"node", "Box"},
      {"component", "Transform"},
      {"field", "position"},
      {"value", {4.0, 5.0, 6.0}}}.dump()));
  ASSERT_TRUE(set_resp.value("ok", false)) << set_resp.dump();

  const json get_resp = json::parse(
      scene.HotReload().HandleRequestJson(json{{"action", "get_property"},
                                               {"node", "Box"},
                                               {"component", "Transform"},
                                               {"field", "position"}}
                                              .dump()));
  ASSERT_TRUE(get_resp.value("ok", false));
  EXPECT_FLOAT_EQ(get_resp["value"][0].get<float>(), 4.0f);
  EXPECT_FLOAT_EQ(get_resp["value"][1].get<float>(), 5.0f);
  EXPECT_FLOAT_EQ(get_resp["value"][2].get<float>(), 6.0f);

  const json status_resp = json::parse(
      scene.HotReload().HandleRequestJson(R"({"action":"status"})"));
  ASSERT_TRUE(status_resp.value("ok", false));
  EXPECT_EQ(status_resp.value("active_overrides", size_t{0}), 1u);
}

// ---------------------------------------------- C++ Script Module Reload ---

#if defined(MERCURY_HOT_RELOAD_TEST_MOD_V1) && \
    defined(MERCURY_HOT_RELOAD_TEST_MOD_V2) && \
    defined(MERCURY_HOT_RELOAD_TEST_MOD_BAD_ABI)

TEST(HotReloadScriptModuleTest,
     ReloadsDylibPreservingStateAndRollsBackOnError) {
  TempDir tmp;
  auto project = MakeTestProject(tmp.Path());
  MapScene scene(project, MapScene::Mode::kPlay);
  Map map;
  map.AddNode(map.GetRoot(), "Hero");
  scene.Instantiate(map);
  scene.HotReload().Scripts().SetStagingDir(tmp.Path() / "staging");

  // 1. Load v1 module.
  const auto r1 =
      scene.HotReload().Scripts().LoadOrReload(MERCURY_HOT_RELOAD_TEST_MOD_V1);
  ASSERT_TRUE(r1.ok) << r1.error;
  EXPECT_EQ(r1.generation, 1u);

  // Attach HotReloadCounter to Hero and advance 3 frames (v1 adds +1/frame).
  GameObject hero = scene.Find("Hero");
  ASSERT_TRUE(scene.AddComponent(hero, "HotReloadCounter"));
  scene.OnStart();
  scene.OnFrame(16.0);
  scene.OnFrame(16.0);
  scene.OnFrame(16.0);

  // Set custom state before reload.
  ASSERT_TRUE(scene.HotReload()
                  .LiveTuning()
                  .SetProperty("Hero", "HotReloadCounter", "speed",
                               mtext::Variant(12.5))
                  .ok);
  ASSERT_TRUE(scene.HotReload()
                  .LiveTuning()
                  .SetProperty("Hero", "HotReloadCounter", "label",
                               mtext::Variant(std::string("knight")))
                  .ok);
  mtext::Variant score_v1;
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "score", &score_v1));
  EXPECT_EQ(score_v1.ToInt().value_or(-1), 3);

  // Grab a UI data source token from the v1 behaviour; reload MUST expire it!
  auto* b_v1 = scene.GetBehaviours(hero.GetEntity()).front();
  auto data_source = b_v1->AsDataSource();
  ASSERT_TRUE(data_source->GetValue("score").has_value());
  EXPECT_EQ(data_source->GetValue("score")->ToInt().value_or(-1), 3);

  // 2. Hot-reload v2 into the SAME running scene (bypasses macOS dlopen cache).
  const auto r2 =
      scene.HotReload().Scripts().LoadOrReload(MERCURY_HOT_RELOAD_TEST_MOD_V2);
  ASSERT_TRUE(r2.ok) << r2.error;
  EXPECT_EQ(r2.generation, 2u);
  EXPECT_EQ(r2.behaviours_restored, 1u);
  EXPECT_FALSE(data_source->GetValue("score").has_value());

  // Verify old state preserved AND new v2 field `bonus` has default 5!
  mtext::Variant score_after, speed_after, label_after, bonus_after;
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "score", &score_after));
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "speed", &speed_after));
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "label", &label_after));
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "bonus", &bonus_after));
  EXPECT_EQ(score_after.ToInt().value_or(-1), 3);
  EXPECT_DOUBLE_EQ(speed_after.ToFloat().value_or(0.0), 12.5);
  EXPECT_EQ(label_after.ToString().value_or(""), "knight");
  EXPECT_EQ(bonus_after.ToInt().value_or(-1), 5);

  // Verify NEW v2 code executes: OnFrame adds 10 + bonus (15).
  scene.OnFrame(16.0);
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "score", &score_after));
  EXPECT_EQ(score_after.ToInt().value_or(-1), 18);

  // 3. ABI version mismatch fails cleanly and leaves v2 running with zero loss!
  const auto bad = scene.HotReload().Scripts().LoadOrReload(
      MERCURY_HOT_RELOAD_TEST_MOD_BAD_ABI);
  EXPECT_FALSE(bad.ok);
  EXPECT_NE(bad.error.find("ABI"), std::string::npos);
  EXPECT_EQ(scene.HotReload().Scripts().Generation(), 2u);
  scene.OnFrame(16.0);
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "score", &score_after));
  EXPECT_EQ(score_after.ToInt().value_or(-1), 33);

  // 4. Failed rebuild command keeps v2 running cleanly!
  const auto bad_build = scene.HotReload().Scripts().RebuildAndReload(
      {"/usr/bin/false"}, tmp.Path(), MERCURY_HOT_RELOAD_TEST_MOD_V1);
  EXPECT_FALSE(bad_build.ok);
  EXPECT_EQ(scene.HotReload().Scripts().Generation(), 2u);

  // 5. Corrupt non-dylib file fails cleanly without disturbing v2!
  const fs::path corrupt = tmp.Path() / "corrupt.dylib";
  WriteTextFile(corrupt, "not a shared library");
  const auto bad_dl = scene.HotReload().Scripts().LoadOrReload(corrupt);
  EXPECT_FALSE(bad_dl.ok);
  EXPECT_EQ(scene.HotReload().Scripts().Generation(), 2u);

  // 6. Reload back to v1 works cleanly (multiple consecutive reloads).
  const auto r3 =
      scene.HotReload().Scripts().LoadOrReload(MERCURY_HOT_RELOAD_TEST_MOD_V1);
  ASSERT_TRUE(r3.ok) << r3.error;
  EXPECT_EQ(r3.generation, 3u);
  EXPECT_EQ(r3.behaviours_restored, 1u);
  scene.OnFrame(16.0);
  ASSERT_TRUE(scene.HotReload().LiveTuning().GetProperty(
      "Hero", "HotReloadCounter", "score", &score_after));
  EXPECT_EQ(score_after.ToInt().value_or(-1), 34);
}

#endif

}  // namespace Mercury::hot_reload::testing
