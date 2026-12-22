// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Standalone verification suite for mercury_model_cook:
//  1. OBJ + MTL + TGA textures (albedo, bump->normal, opacity mask) + .mimport
//  2. Large static mesh (>4096 tris) spatial clustering & meshoptimizer
//  pipeline
//  3. glTF 2.0 skeleton (bones + inverse bind matrices) & animation clips
//  4. Parallel OBJ multi-object fast path equivalence
// Every cooked .mbin is verified via Mercury::Fbs::VerifyCookedModelBuffer and
// checked for 16-byte aligned vertex/index blobs and exact metadata/bounds.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "model_cook.h"
#include "model_generated.h"

namespace {

namespace fs = std::filesystem;
using namespace Mercury::ModelCook;

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
      return false;                                                          \
    }                                                                        \
  } while (0)

#define CHECK_NEAR(a, b, eps)                                             \
  do {                                                                    \
    const float _a = (a), _b = (b);                                       \
    if (std::fabs(_a - _b) > (eps)) {                                     \
      std::fprintf(stderr, "FAIL [%s:%d]: %s (%f) != %s (%f) [eps=%f]\n", \
                   __FILE__, __LINE__, #a, _a, #b, _b, (eps));            \
      return false;                                                       \
    }                                                                     \
  } while (0)

struct TempDir {
  fs::path path;
  explicit TempDir(const char* prefix) {
    std::random_device rd;
    path = fs::temp_directory_path() /
           (std::string(prefix) + "_" + std::to_string(rd()));
    fs::remove_all(path);
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// Writes an uncompressed 24-bit RGB TGA image (readable by stb_image).
void WriteSolidTga(const fs::path& file, uint16_t w, uint16_t h, uint8_t r,
                   uint8_t g, uint8_t b, bool gradient = false) {
  std::vector<uint8_t> data(18 + size_t(w) * size_t(h) * 3, 0);
  data[2] = 2;  // uncompressed true-color
  data[12] = static_cast<uint8_t>(w & 0xFF);
  data[13] = static_cast<uint8_t>((w >> 8) & 0xFF);
  data[14] = static_cast<uint8_t>(h & 0xFF);
  data[15] = static_cast<uint8_t>((h >> 8) & 0xFF);
  data[16] = 24;
  data[17] = 0x20;  // top-left origin
  for (uint16_t y = 0; y < h; y++) {
    for (uint16_t x = 0; x < w; x++) {
      const size_t idx = 18 + (size_t(y) * w + x) * 3;
      if (gradient) {
        const uint8_t v =
            static_cast<uint8_t>((x * 255) / std::max<int>(1, w - 1));
        data[idx + 0] = v;
        data[idx + 1] = v;
        data[idx + 2] = v;
      } else {
        data[idx + 0] = b;
        data[idx + 1] = g;
        data[idx + 2] = r;
      }
    }
  }
  std::ofstream out(file, std::ios::binary);
  out.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
}

// Writes a checkerboard grayscale opacity mask TGA (half 0, half 255).
void WriteCutoutMaskTga(const fs::path& file, uint16_t w, uint16_t h) {
  std::vector<uint8_t> data(18 + size_t(w) * size_t(h) * 3, 0);
  data[2] = 2;
  data[12] = static_cast<uint8_t>(w & 0xFF);
  data[13] = static_cast<uint8_t>((w >> 8) & 0xFF);
  data[14] = static_cast<uint8_t>(h & 0xFF);
  data[15] = static_cast<uint8_t>((h >> 8) & 0xFF);
  data[16] = 24;
  data[17] = 0x20;
  for (uint16_t y = 0; y < h; y++) {
    for (uint16_t x = 0; x < w; x++) {
      const uint8_t v = ((x + y) % 2 == 0) ? 255 : 0;
      const size_t idx = 18 + (size_t(y) * w + x) * 3;
      data[idx + 0] = v;
      data[idx + 1] = v;
      data[idx + 2] = v;
    }
  }
  std::ofstream out(file, std::ios::binary);
  out.write(reinterpret_cast<const char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
}

std::string Base64Encode(const uint8_t* data, size_t len) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
    const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kTable[(triple >> 18) & 0x3F]);
    out.push_back(kTable[(triple >> 12) & 0x3F]);
    out.push_back((i + 1 < len) ? kTable[(triple >> 6) & 0x3F] : '=');
    out.push_back((i + 2 < len) ? kTable[triple & 0x3F] : '=');
  }
  return out;
}

bool ReadFile(const fs::path& p, std::vector<uint8_t>& out) {
  std::ifstream in(p, std::ios::binary | std::ios::ate);
  if (!in) return false;
  const auto sz = in.tellg();
  if (sz < 0) return false;
  out.resize(static_cast<size_t>(sz));
  in.seekg(0, std::ios::beg);
  if (sz > 0) {
    in.read(reinterpret_cast<char*>(out.data()), sz);
  }
  return in.good();
}

bool VerifyBufferAndAlignment(const std::vector<uint8_t>& buf,
                              const Mercury::Fbs::CookedModel*& out_model) {
  CHECK(buf.size() >= 8);
  CHECK(Mercury::Fbs::CookedModelBufferHasIdentifier(buf.data()));
  flatbuffers::Verifier verifier(buf.data(), buf.size());
  CHECK(Mercury::Fbs::VerifyCookedModelBuffer(verifier));

  out_model = Mercury::Fbs::GetCookedModel(buf.data());
  CHECK(out_model != nullptr);
  CHECK(out_model->format_version() == 1);
  CHECK(out_model->source() != nullptr);
  CHECK(out_model->bounds_min() != nullptr);
  CHECK(out_model->bounds_max() != nullptr);
  CHECK(out_model->nodes() != nullptr);
  CHECK(out_model->bind_globals() != nullptr);
  CHECK(out_model->nodes()->size() == out_model->bind_globals()->size());
  CHECK(out_model->vertex_blob() != nullptr);
  CHECK(out_model->index_blob() != nullptr);

  // Check 16-byte alignment relative to buffer start for vertex_blob &
  // index_blob.
  const uintptr_t base = reinterpret_cast<uintptr_t>(buf.data());
  if (out_model->vertex_blob()->size() > 0) {
    const uintptr_t voff =
        reinterpret_cast<uintptr_t>(out_model->vertex_blob()->data()) - base;
    CHECK((voff % 16) == 0);
  }
  if (out_model->index_blob()->size() > 0) {
    const uintptr_t ioff =
        reinterpret_cast<uintptr_t>(out_model->index_blob()->data()) - base;
    CHECK((ioff % 16) == 0);
  }

  for (const auto* mesh : *out_model->meshes()) {
    CHECK(mesh->vertex_format() == Mercury::Fbs::VertexFormat::ModelVertex96);
    CHECK(mesh->vertex_stride() == sizeof(ModelVertex));
    CHECK(mesh->index_format() == Mercury::Fbs::IndexFormat::Uint32);
    CHECK((mesh->vertex_offset() % 16) == 0);
    CHECK((mesh->index_offset() % 16) == 0);
    CHECK(mesh->vertex_offset() +
              uint64_t(mesh->vertex_count()) * mesh->vertex_stride() <=
          out_model->vertex_blob()->size());
    CHECK(mesh->index_offset() + uint64_t(mesh->index_count()) * 4 <=
          out_model->index_blob()->size());
  }
  return true;
}

bool TestObjMtlTexturesAndMimport() {
  TempDir tmp("mercury_model_cook_obj");
  WriteSolidTga(tmp.path / "albedo.tga", 8, 8, 200, 100, 50);
  WriteSolidTga(tmp.path / "bump.tga", 8, 8, 128, 128, 128, /*gradient=*/true);
  WriteCutoutMaskTga(tmp.path / "mask.tga", 8, 8);

  {
    std::ofstream mtl(tmp.path / "scene.mtl");
    mtl << "newmtl Brick\n"
        << "Kd 0.8 0.4 0.2\n"
        << "Ks 0.2 0.2 0.2\n"
        << "Ns 64.0\n"
        << "illum 2\n"
        << "map_Kd albedo.tga\n"
        << "map_Bump bump.tga\n"
        << "\n"
        << "newmtl Foliage\n"
        << "Kd 0.2 0.7 0.2\n"
        << "illum 2\n"
        << "map_Kd albedo.tga\n"
        << "map_d mask.tga\n";
  }
  {
    std::ofstream obj(tmp.path / "scene.obj");
    obj << "mtllib scene.mtl\n"
        << "o Floor\n"
        << "usemtl Brick\n"
        << "v 0 0 0\n"
        << "v 2 0 0\n"
        << "v 2 0 2\n"
        << "v 0 0 2\n"
        << "vt 0 0\n"
        << "vt 1 0\n"
        << "vt 1 1\n"
        << "vt 0 1\n"
        << "vn 0 1 0\n"
        << "f 1/1/1 2/2/1 3/3/1\n"
        << "f 1/1/1 3/3/1 4/4/1\n"
        << "o Leaf\n"
        << "usemtl Foliage\n"
        << "v 0 1 0\n"
        << "v 1 1 0\n"
        << "v 1 2 0\n"
        << "vt 0 0\n"
        << "vt 1 0\n"
        << "vt 1 1\n"
        << "vn 0 0 1\n"
        << "f 5/5/2 6/6/2 7/7/2\n";
  }
  {
    std::ofstream mimport(tmp.path / "scene.obj.mimport");
    mimport << "[mimport]\n"
            << "convention = \"native\"\n"
            << "scale = 2.0\n"
            << "\n"
            << "[material name=\"Brick\"]\n"
            << "metallic = 0.25\n"
            << "smoothness = 0.75\n";
  }

  CookOptions opts;
  opts.input_path = (tmp.path / "scene.obj").string();
  opts.output_path = (tmp.path / "out/scene.mbin").string();
  opts.inspect_json_path = (tmp.path / "out/scene.meta.json").string();
  opts.source_ref = "res://Models/scene.obj";
  opts.optimize = true;

  CookResult res;
  std::string err;
  CHECK(CookModelToFile(opts, &res, &err));
  CHECK(fs::exists(opts.output_path));
  CHECK(fs::exists(opts.inspect_json_path));

  std::vector<uint8_t> disk_bytes;
  CHECK(ReadFile(opts.output_path, disk_bytes));
  const Mercury::Fbs::CookedModel* model = nullptr;
  CHECK(VerifyBufferAndAlignment(disk_bytes, model));

  CHECK(std::string(model->source()->debug_path()->c_str()) ==
        "res://Models/scene.obj");
  CHECK(model->source()->path_hash() ==
        HashPathFnv1a("res://Models/scene.obj"));
  CHECK(!model->root_on_object());

  // Scale=2.0 doubles [0..2, 0..2, 0..2] -> [0..4, 0..4, 0..4]
  CHECK_NEAR(model->bounds_min()->x(), 0.0f, 1e-4f);
  CHECK_NEAR(model->bounds_min()->y(), 0.0f, 1e-4f);
  CHECK_NEAR(model->bounds_min()->z(), 0.0f, 1e-4f);
  CHECK_NEAR(model->bounds_max()->x(), 4.0f, 1e-4f);
  CHECK_NEAR(model->bounds_max()->y(), 4.0f, 1e-4f);
  CHECK_NEAR(model->bounds_max()->z(), 4.0f, 1e-4f);

  CHECK(model->meshes()->size() == 2);
  CHECK(model->materials()->size() >= 2);
  CHECK(model->embedded_images()->size() >=
        3);  // albedo, bump->normal, composited foliage

  bool found_brick = false;
  bool found_foliage = false;
  for (const auto* mat : *model->materials()) {
    const std::string name = mat->name() ? mat->name()->str() : "";
    if (name == "Brick") {
      found_brick = true;
      CHECK_NEAR(mat->metallic(), 0.25f, 1e-4f);
      CHECK_NEAR(mat->smoothness(), 0.75f, 1e-4f);
      CHECK(mat->albedo_tex() != nullptr);
      CHECK(mat->albedo_tex()->embedded_image_idx() >= 0);
      CHECK(mat->normal_tex() != nullptr);
      CHECK(mat->normal_tex()->embedded_image_idx() >= 0);
      const auto* norm_img = model->embedded_images()->Get(
          mat->normal_tex()->embedded_image_idx());
      CHECK(norm_img->width() == 8 && norm_img->height() == 8);
      CHECK(!norm_img->srgb());
      CHECK(norm_img->pixels()->size() == 8 * 8 * 4);
    } else if (name == "Foliage") {
      found_foliage = true;
      CHECK(mat->alpha_masked());
      CHECK(mat->double_sided());
      CHECK(mat->layers() != nullptr);
      CHECK_NEAR(mat->layers()->translucency(), 0.4f, 1e-4f);
      CHECK(mat->albedo_tex() != nullptr);
      CHECK(mat->albedo_tex()->embedded_image_idx() >= 0);
      // Opacity mask was composited into albedo alpha channel (half alpha=0).
      const auto* comp_img = model->embedded_images()->Get(
          mat->albedo_tex()->embedded_image_idx());
      size_t zero_alpha = 0;
      for (size_t i = 0; i < comp_img->pixels()->size(); i += 4) {
        if (comp_img->pixels()->Get(i + 3) == 0) zero_alpha++;
      }
      CHECK(zero_alpha == 32);
    }
  }
  CHECK(found_brick);
  CHECK(found_foliage);

  // Verify --inspect-json file
  std::ifstream jf(opts.inspect_json_path);
  auto j = nlohmann::json::parse(jf);
  CHECK(j["file_identifier"] == "MMDL");
  CHECK(j["optimized"] == true);
  CHECK(j["stats"]["mesh_count"] == 2);
  CHECK(j["stats"]["total_triangles"] == 3);
  return true;
}

bool TestLargeMeshClusteringAndOptimization() {
  TempDir tmp("mercury_model_cook_cluster");
  const fs::path obj_path = tmp.path / "grid.obj";
  // 70x70 quads = 9,800 triangles (> 2 * 2048 -> produces 5 spatial clusters).
  constexpr int N = 70;
  {
    std::ofstream out(obj_path);
    out << "o Grid\n";
    for (int z = 0; z <= N; z++) {
      for (int x = 0; x <= N; x++) {
        out << "v " << x << " 0 " << z << "\n";
      }
    }
    for (int z = 0; z < N; z++) {
      for (int x = 0; x < N; x++) {
        const int v0 = z * (N + 1) + x + 1;
        const int v1 = v0 + 1;
        const int v2 = (z + 1) * (N + 1) + x + 1;
        const int v3 = v2 + 1;
        out << "f " << v0 << " " << v1 << " " << v3 << "\n";
        out << "f " << v0 << " " << v3 << " " << v2 << "\n";
      }
    }
  }

  CookOptions opts;
  opts.input_path = obj_path.string();
  opts.optimize = true;
  opts.unity_convention = true;
  opts.cli_set_convention = true;

  CookResult res;
  std::string err;
  CHECK(CookModelToBuffer(opts, &res, &err));

  const Mercury::Fbs::CookedModel* model = nullptr;
  CHECK(VerifyBufferAndAlignment(res.flatbuffer, model));
  CHECK(model->root_on_object());
  CHECK(model->meshes()->size() == 1);

  const auto* mesh = model->meshes()->Get(0);
  CHECK(mesh->index_count() == N * N * 2 * 3);
  CHECK(mesh->clusters() != nullptr);
  CHECK(mesh->clusters()->size() == 5);  // ceil(9800 / 2048) == 5

  uint32_t covered = 0;
  for (const auto* cluster : *mesh->clusters()) {
    CHECK(cluster->first_index() == covered);
    CHECK(cluster->index_count() > 0);
    CHECK((cluster->index_count() % 3) == 0);
    CHECK(cluster->bounds_min().x() <= cluster->bounds_max().x());
    CHECK(cluster->bounds_min().z() <= cluster->bounds_max().z());
    CHECK(cluster->bounds_min().x() >= mesh->bounds_min()->x() - 1e-4f);
    CHECK(cluster->bounds_max().x() <= mesh->bounds_max()->x() + 1e-4f);
    covered += cluster->index_count();
  }
  CHECK(covered == mesh->index_count());
  // Unity convention flips X and Z: [0..70] -> [-70..0]
  CHECK_NEAR(model->bounds_min()->x(), -70.0f, 1e-3f);
  CHECK_NEAR(model->bounds_max()->x(), 0.0f, 1e-3f);
  CHECK_NEAR(model->bounds_min()->z(), -70.0f, 1e-3f);
  CHECK_NEAR(model->bounds_max()->z(), 0.0f, 1e-3f);
  return true;
}

bool TestGltfSkinningAndAnimation() {
  TempDir tmp("mercury_model_cook_gltf");
  const fs::path gltf_path = tmp.path / "skinned.gltf";

  // Build binary buffer:
  // 0:   3x vec3 positions (36 bytes)
  // 36:  3x vec3 normals (36 bytes)
  // 72:  3x u16x4 joints (24 bytes)
  // 96:  3x vec4 weights (48 bytes)
  // 144: 3x uint16 indices (6 bytes + 2 pad = 8 bytes) -> offset 152
  // 152: 2x mat4 inverseBindMatrices (128 bytes) -> offset 280
  // 280: 2x float anim times (8 bytes) -> offset 288
  // 288: 2x vec3 anim translations (24 bytes) -> offset 312
  // 312: 2x vec4 anim rotations (32 bytes) -> offset 344
  // 344: 2x vec3 anim scales (24 bytes) -> total 368 bytes
  std::vector<uint8_t> bin;
  auto append_raw = [&](const void* ptr, size_t n) -> size_t {
    const size_t off = bin.size();
    bin.resize(off + n);
    std::memcpy(bin.data() + off, ptr, n);
    return off;
  };
  auto pad4 = [&] {
    while (bin.size() % 4 != 0) bin.push_back(0);
  };

  const float positions[9] = {0, 0, 0, 1, 0, 0, 0, 2, 0};
  const float normals[9] = {0, 0, 1, 0, 0, 1, 0, 0, 1};
  const uint16_t joints[12] = {0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0};
  const float weights[12] = {1, 0, 0, 0, 0.5f, 0.5f, 0, 0, 1, 0, 0, 0};
  const uint16_t indices[3] = {0, 1, 2};
  const float ibm[32] = {
      1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0,  0, 1,
      1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, -1, 0, 1,
  };
  const float times[2] = {0.0f, 1.5f};
  const float anim_t[6] = {0, 1, 0, 0, 2, 0};
  const float anim_r[8] = {0, 0, 0, 1, 0, 0, 0.70710678f, 0.70710678f};
  const float anim_s[6] = {1, 1, 1, 1.5f, 1.5f, 1.5f};

  const size_t off_pos = append_raw(positions, sizeof(positions));
  const size_t off_nrm = append_raw(normals, sizeof(normals));
  const size_t off_jnt = append_raw(joints, sizeof(joints));
  const size_t off_wgt = append_raw(weights, sizeof(weights));
  const size_t off_idx = append_raw(indices, sizeof(indices));
  pad4();
  const size_t off_ibm = append_raw(ibm, sizeof(ibm));
  const size_t off_tim = append_raw(times, sizeof(times));
  const size_t off_at = append_raw(anim_t, sizeof(anim_t));
  const size_t off_ar = append_raw(anim_r, sizeof(anim_r));
  const size_t off_as = append_raw(anim_s, sizeof(anim_s));

  nlohmann::json gltf = {
      {"asset", {{"version", "2.0"}}},
      {"scene", 0},
      {"scenes", nlohmann::json::array({{{"nodes", {0, 1}}}})},
      {"nodes", nlohmann::json::array({
                    {{"name", "SkinnedMeshNode"}, {"mesh", 0}, {"skin", 0}},
                    {{"name", "RootJoint"}, {"children", {2}}},
                    {{"name", "TipJoint"}, {"translation", {0.0, 1.0, 0.0}}},
                })},
      {"skins", nlohmann::json::array({{
                    {"inverseBindMatrices", 5},
                    {"joints", {1, 2}},
                }})},
      {"materials", nlohmann::json::array({{
                        {"name", "MetalPBR"},
                        {"pbrMetallicRoughness",
                         {{"baseColorFactor", {0.9, 0.2, 0.1, 1.0}},
                          {"metallicFactor", 0.8},
                          {"roughnessFactor", 0.25}}},
                        {"emissiveFactor", {0.1, 0.2, 0.3}},
                        {"doubleSided", true},
                    }})},
      {"meshes", nlohmann::json::array({{
                     {"name", "Arm"},
                     {"primitives", nlohmann::json::array({{
                                        {"attributes",
                                         {{"POSITION", 0},
                                          {"NORMAL", 1},
                                          {"JOINTS_0", 2},
                                          {"WEIGHTS_0", 3}}},
                                        {"indices", 4},
                                        {"material", 0},
                                    }})},
                 }})},
      {"animations",
       nlohmann::json::array({{
           {"name", "Wave"},
           {"samplers",
            nlohmann::json::array({
                {{"input", 6}, {"output", 7}, {"interpolation", "LINEAR"}},
                {{"input", 6}, {"output", 8}, {"interpolation", "LINEAR"}},
                {{"input", 6}, {"output", 9}, {"interpolation", "LINEAR"}},
            })},
           {"channels",
            nlohmann::json::array({
                {{"sampler", 0},
                 {"target", {{"node", 2}, {"path", "translation"}}}},
                {{"sampler", 1},
                 {"target", {{"node", 2}, {"path", "rotation"}}}},
                {{"sampler", 2}, {"target", {{"node", 2}, {"path", "scale"}}}},
            })},
       }})},
      {"buffers", nlohmann::json::array({{
                      {"byteLength", bin.size()},
                      {"uri", "data:application/octet-stream;base64," +
                                  Base64Encode(bin.data(), bin.size())},
                  }})},
      {"bufferViews", nlohmann::json::array({
                          {{"buffer", 0},
                           {"byteOffset", off_pos},
                           {"byteLength", sizeof(positions)}},
                          {{"buffer", 0},
                           {"byteOffset", off_nrm},
                           {"byteLength", sizeof(normals)}},
                          {{"buffer", 0},
                           {"byteOffset", off_jnt},
                           {"byteLength", sizeof(joints)}},
                          {{"buffer", 0},
                           {"byteOffset", off_wgt},
                           {"byteLength", sizeof(weights)}},
                          {{"buffer", 0},
                           {"byteOffset", off_idx},
                           {"byteLength", sizeof(indices)}},
                          {{"buffer", 0},
                           {"byteOffset", off_ibm},
                           {"byteLength", sizeof(ibm)}},
                          {{"buffer", 0},
                           {"byteOffset", off_tim},
                           {"byteLength", sizeof(times)}},
                          {{"buffer", 0},
                           {"byteOffset", off_at},
                           {"byteLength", sizeof(anim_t)}},
                          {{"buffer", 0},
                           {"byteOffset", off_ar},
                           {"byteLength", sizeof(anim_r)}},
                          {{"buffer", 0},
                           {"byteOffset", off_as},
                           {"byteLength", sizeof(anim_s)}},
                      })},
      {"accessors", nlohmann::json::array({
                        {{"bufferView", 0},
                         {"componentType", 5126},
                         {"count", 3},
                         {"type", "VEC3"},
                         {"min", {0, 0, 0}},
                         {"max", {1, 2, 0}}},
                        {{"bufferView", 1},
                         {"componentType", 5126},
                         {"count", 3},
                         {"type", "VEC3"}},
                        {{"bufferView", 2},
                         {"componentType", 5123},
                         {"count", 3},
                         {"type", "VEC4"}},
                        {{"bufferView", 3},
                         {"componentType", 5126},
                         {"count", 3},
                         {"type", "VEC4"}},
                        {{"bufferView", 4},
                         {"componentType", 5123},
                         {"count", 3},
                         {"type", "SCALAR"}},
                        {{"bufferView", 5},
                         {"componentType", 5126},
                         {"count", 2},
                         {"type", "MAT4"}},
                        {{"bufferView", 6},
                         {"componentType", 5126},
                         {"count", 2},
                         {"type", "SCALAR"},
                         {"min", {0.0}},
                         {"max", {1.5}}},
                        {{"bufferView", 7},
                         {"componentType", 5126},
                         {"count", 2},
                         {"type", "VEC3"}},
                        {{"bufferView", 8},
                         {"componentType", 5126},
                         {"count", 2},
                         {"type", "VEC4"}},
                        {{"bufferView", 9},
                         {"componentType", 5126},
                         {"count", 2},
                         {"type", "VEC3"}},
                    })},
  };

  {
    std::ofstream out(gltf_path);
    out << gltf.dump(2);
  }

  CookOptions opts;
  opts.input_path = gltf_path.string();
  opts.optimize = true;

  CookResult res;
  std::string err;
  CHECK(CookModelToBuffer(opts, &res, &err));

  const Mercury::Fbs::CookedModel* model = nullptr;
  CHECK(VerifyBufferAndAlignment(res.flatbuffer, model));

  CHECK(model->meshes()->size() == 1);
  const auto* mesh = model->meshes()->Get(0);
  CHECK(mesh->skinned());
  CHECK(mesh->bones() != nullptr);
  CHECK(mesh->bones()->size() == 2);
  // Check bone 1's inverse bind translation (m[13] == -1.0 in column-major).
  CHECK(mesh->bones()->Get(0)->node() >= 0);
  CHECK(mesh->bones()->Get(1)->node() >= 0);
  CHECK_NEAR(mesh->bones()->Get(1)->offset().m()->Get(13), -1.0f, 1e-4f);

  // Verify skinned vertex weights are normalized.
  const ModelVertex* verts = reinterpret_cast<const ModelVertex*>(
      model->vertex_blob()->data() + mesh->vertex_offset());
  for (uint32_t i = 0; i < mesh->vertex_count(); i++) {
    const float sum = verts[i].weights.x + verts[i].weights.y +
                      verts[i].weights.z + verts[i].weights.w;
    CHECK_NEAR(sum, 1.0f, 1e-4f);
  }

  // Verify PBR material
  bool found_pbr = false;
  for (const auto* mat : *model->materials()) {
    if (mat->name() && mat->name()->str() == "MetalPBR") {
      found_pbr = true;
      CHECK_NEAR(mat->metallic(), 0.8f, 1e-4f);
      CHECK_NEAR(mat->smoothness(), 0.75f, 1e-4f);
      CHECK(mat->double_sided());
      CHECK_NEAR(mat->emission()->x(), 0.1f, 1e-4f);
      CHECK_NEAR(mat->emission()->y(), 0.2f, 1e-4f);
      CHECK_NEAR(mat->emission()->z(), 0.3f, 1e-4f);
    }
  }
  CHECK(found_pbr);

  // Verify animation clip & channels
  CHECK(model->clips() != nullptr);
  CHECK(model->clips()->size() == 1);
  const auto* clip = model->clips()->Get(0);
  CHECK(clip->name()->str() == "Wave");
  CHECK_NEAR(clip->duration(), 1.5f, 1e-3f);
  CHECK(clip->channels()->size() == 1);
  const auto* ch = clip->channels()->Get(0);
  CHECK(ch->node() >= 0);
  CHECK(ch->positions()->size() == 2);
  CHECK(ch->rotations()->size() == 2);
  CHECK(ch->scales()->size() == 2);
  CHECK_NEAR(ch->positions()->Get(1)->y(), 2.0f, 1e-4f);
  CHECK_NEAR(ch->scales()->Get(1)->x(), 1.5f, 1e-4f);
  return true;
}

bool TestParallelObjFastPath() {
  TempDir tmp("mercury_model_cook_pobj");
  const fs::path obj_path = tmp.path / "multi.obj";
  {
    std::ofstream out(obj_path);
    int vbase = 1;
    for (int obj_i = 0; obj_i < 6; obj_i++) {
      out << "o Block_" << obj_i << "\n";
      const float x = static_cast<float>(obj_i * 2);
      out << "v " << x << " 0 0\n"
          << "v " << (x + 1) << " 0 0\n"
          << "v " << (x + 1) << " 1 0\n"
          << "v " << x << " 1 0\n";
      out << "f " << vbase << " " << (vbase + 1) << " " << (vbase + 2) << "\n";
      out << "f " << vbase << " " << (vbase + 2) << " " << (vbase + 3) << "\n";
      vbase += 4;
    }
  }

  CookOptions single_opts;
  single_opts.input_path = obj_path.string();
  single_opts.parallel_obj_min_bytes = 1024 * 1024 * 1024;  // force whole

  CookOptions parallel_opts = single_opts;
  parallel_opts.parallel_obj_min_bytes = 32;  // force parallel split
  parallel_opts.parallel_obj_pieces = 3;

  CookResult r1, r2;
  std::string e1, e2;
  CHECK(CookModelToBuffer(single_opts, &r1, &e1));
  CHECK(CookModelToBuffer(parallel_opts, &r2, &e2));

  const Mercury::Fbs::CookedModel* m1 = nullptr;
  const Mercury::Fbs::CookedModel* m2 = nullptr;
  CHECK(VerifyBufferAndAlignment(r1.flatbuffer, m1));
  CHECK(VerifyBufferAndAlignment(r2.flatbuffer, m2));

  CHECK(m1->nodes()->size() == m2->nodes()->size());
  CHECK(m1->meshes()->size() == m2->meshes()->size());
  CHECK_NEAR(m1->bounds_min()->x(), m2->bounds_min()->x(), 1e-4f);
  CHECK_NEAR(m1->bounds_max()->x(), m2->bounds_max()->x(), 1e-4f);
  CHECK(r1.stats.total_indices == r2.stats.total_indices);
  return true;
}

bool TestGltfSharedMeshDeduplication() {
  TempDir tmp("mercury_model_cook_shared_gltf");
  const fs::path gltf_path = tmp.path / "instanced.gltf";

  std::vector<uint8_t> bin;
  auto append_bytes = [&](const void* data, size_t n) -> size_t {
    while (bin.size() % 4 != 0) bin.push_back(0);
    const size_t off = bin.size();
    bin.resize(off + n);
    std::memcpy(bin.data() + off, data, n);
    return off;
  };

  // Single shared quad prototype (4 vertices, 6 indices).
  const float positions[] = {
      0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f,
  };
  const float normals[] = {
      0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f,
  };
  const uint16_t indices[] = {0, 1, 2, 0, 2, 3};

  const size_t pos_off = append_bytes(positions, sizeof(positions));
  const size_t norm_off = append_bytes(normals, sizeof(normals));
  const size_t idx_off = append_bytes(indices, sizeof(indices));

  constexpr int kInstances = 16;
  nlohmann::json nodes = nlohmann::json::array();
  nlohmann::json root_children = nlohmann::json::array();
  for (int i = 0; i < kInstances; ++i) {
    nodes.push_back({
        {"name", "Prop_" + std::to_string(i)},
        {"mesh", 0},
        {"translation", {static_cast<float>(i * 10), 0.0f, 0.0f}},
    });
    root_children.push_back(i);
  }
  nodes.push_back({
      {"name", "Root"},
      {"children", root_children},
  });

  nlohmann::json gltf = {
      {"asset", {{"version", "2.0"}}},
      {"scene", 0},
      {"scenes", nlohmann::json::array({{{"nodes", {kInstances}}}})},
      {"nodes", std::move(nodes)},
      {"materials", nlohmann::json::array({{{"name", "PropMat"}}})},
      {"meshes", nlohmann::json::array(
                     {{{"name", "SharedQuad"},
                       {"primitives",
                        nlohmann::json::array(
                            {{{"attributes", {{"POSITION", 0}, {"NORMAL", 1}}},
                              {"indices", 2},
                              {"material", 0}}})}}})},
      {"buffers", nlohmann::json::array(
                      {{{"uri", "data:application/octet-stream;base64," +
                                    Base64Encode(bin.data(), bin.size())},
                        {"byteLength", bin.size()}}})},
      {"bufferViews",
       nlohmann::json::array({{{"buffer", 0},
                               {"byteOffset", pos_off},
                               {"byteLength", sizeof(positions)}},
                              {{"buffer", 0},
                               {"byteOffset", norm_off},
                               {"byteLength", sizeof(normals)}},
                              {{"buffer", 0},
                               {"byteOffset", idx_off},
                               {"byteLength", sizeof(indices)}}})},
      {"accessors", nlohmann::json::array({{{"bufferView", 0},
                                            {"componentType", 5126},
                                            {"count", 4},
                                            {"type", "VEC3"},
                                            {"min", {0.0, 0.0, 0.0}},
                                            {"max", {1.0, 1.0, 0.0}}},
                                           {{"bufferView", 1},
                                            {"componentType", 5126},
                                            {"count", 4},
                                            {"type", "VEC3"}},
                                           {{"bufferView", 2},
                                            {"componentType", 5123},
                                            {"count", 6},
                                            {"type", "SCALAR"}}})},
  };

  {
    std::ofstream out(gltf_path);
    out << gltf.dump(2);
  }

  CookOptions opts;
  opts.input_path = gltf_path.string();
  opts.optimize = true;

  CookResult res;
  std::string err;
  CHECK(CookModelToBuffer(opts, &res, &err));

  const Mercury::Fbs::CookedModel* model = nullptr;
  CHECK(VerifyBufferAndAlignment(res.flatbuffer, model));

  // All 16 node mesh instances must exist, referencing one deduplicated slice.
  CHECK(model->meshes()->size() == kInstances);
  CHECK(res.stats.mesh_count == kInstances);
  CHECK(res.stats.total_vertices == 4);
  CHECK(res.stats.total_indices == 6);
  CHECK(res.stats.vertex_blob_bytes == 4 * sizeof(ModelVertex));
  CHECK(res.stats.index_blob_bytes == 6 * sizeof(uint32_t));

  const uint64_t expected_voff = model->meshes()->Get(0)->vertex_offset();
  const uint64_t expected_ioff = model->meshes()->Get(0)->index_offset();
  for (int i = 0; i < kInstances; ++i) {
    const auto* m = model->meshes()->Get(i);
    CHECK(m->vertex_offset() == expected_voff);
    CHECK(m->index_offset() == expected_ioff);
    CHECK(m->vertex_count() == 4);
    CHECK(m->index_count() == 6);
  }

  // Model bounds must span every transformed instance: [0, 151] along X.
  CHECK_NEAR(model->bounds_min()->x(), 0.0f, 1e-4f);
  CHECK_NEAR(model->bounds_max()->x(), 151.0f, 1e-4f);
  return true;
}

}  // namespace

int main() {
  struct Case {
    const char* name;
    bool (*fn)();
  };
  const Case cases[] = {
      {"ObjMtlTexturesAndMimport", TestObjMtlTexturesAndMimport},
      {"LargeMeshClusteringAndOptimization",
       TestLargeMeshClusteringAndOptimization},
      {"GltfSkinningAndAnimation", TestGltfSkinningAndAnimation},
      {"ParallelObjFastPath", TestParallelObjFastPath},
      {"GltfSharedMeshDeduplication", TestGltfSharedMeshDeduplication},
  };

  int passed = 0;
  int failed = 0;
  for (const auto& c : cases) {
    if (c.fn()) {
      std::printf("[PASS] %s\n", c.name);
      passed++;
    } else {
      std::printf("[FAIL] %s\n", c.name);
      failed++;
    }
  }
  std::printf("mercury_model_cook_test: %d passed, %d failed\n", passed,
              failed);
  return failed == 0 ? 0 : 1;
}
