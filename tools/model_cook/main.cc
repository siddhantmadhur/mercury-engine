// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// mercury_model_cook: standalone headless 3D model cooker.
//
// Usage:
//   mercury_model_cook --input <source_model_path> --output <cooked_model.mbin>
//                      [--optimize] [--inspect-json <optional_meta.json>]
//                      [--unity] [--scale <f>] [--no-file-scale]
//                      [--max-texture-size <px>] [--source-ref <res://...>]
//                      [--allowed-root <dir>] [--cluster-triangles <n>]
//                      [--external-textures] [--no-mimport] [--verbose]

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "model_cook.h"

namespace {

void PrintUsage(const char* argv0) {
  std::fprintf(stderr,
               "Usage:\n"
               "  %s --input <source_model_path> --output <cooked_model.mbin>\n"
               "     [--optimize] [--inspect-json <optional_meta.json>]\n"
               "     [--unity | --native] [--scale <float>] [--no-file-scale]\n"
               "     [--max-texture-size <px>] [--source-ref <res://...>]\n"
               "     [--allowed-root <dir>] [--cluster-triangles <n>]\n"
               "     [--parallel-obj-min-bytes <bytes>] [--external-textures]\n"
               "     [--no-mimport] [--verbose] [-h|--help]\n",
               argv0);
}

bool RequireValue(int& i, int argc, char** argv, std::string_view flag,
                  std::string& out) {
  if (i + 1 >= argc) {
    std::fprintf(stderr, "error: missing value for %.*s\n",
                 static_cast<int>(flag.size()), flag.data());
    return false;
  }
  out = argv[++i];
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Mercury::ModelCook::CookOptions options;

  for (int i = 1; i < argc; i++) {
    const std::string_view arg = argv[i];
    std::string val;
    if (arg == "-h" || arg == "--help") {
      PrintUsage(argv[0]);
      return 0;
    } else if (arg == "--input" || arg == "-i") {
      if (!RequireValue(i, argc, argv, arg, options.input_path)) return 2;
    } else if (arg == "--output" || arg == "-o") {
      if (!RequireValue(i, argc, argv, arg, options.output_path)) return 2;
    } else if (arg == "--optimize") {
      options.optimize = true;
    } else if (arg == "--inspect-json") {
      if (!RequireValue(i, argc, argv, arg, options.inspect_json_path))
        return 2;
    } else if (arg == "--unity") {
      options.unity_convention = true;
      options.cli_set_convention = true;
    } else if (arg == "--native") {
      options.unity_convention = false;
      options.cli_set_convention = true;
    } else if (arg == "--scale") {
      if (!RequireValue(i, argc, argv, arg, val)) return 2;
      options.scale = std::strtof(val.c_str(), nullptr);
      options.cli_set_scale = true;
    } else if (arg == "--no-file-scale") {
      options.use_file_scale = false;
      options.cli_set_use_file_scale = true;
    } else if (arg == "--max-texture-size") {
      if (!RequireValue(i, argc, argv, arg, val)) return 2;
      options.max_texture_size = std::atoi(val.c_str());
      options.cli_set_max_texture_size = true;
    } else if (arg == "--source-ref") {
      if (!RequireValue(i, argc, argv, arg, options.source_ref)) return 2;
    } else if (arg == "--allowed-root") {
      if (!RequireValue(i, argc, argv, arg, val)) return 2;
      options.allowed_root = val;
    } else if (arg == "--cluster-triangles") {
      if (!RequireValue(i, argc, argv, arg, val)) return 2;
      options.cluster_triangles =
          static_cast<size_t>(std::strtoull(val.c_str(), nullptr, 10));
    } else if (arg == "--parallel-obj-min-bytes") {
      if (!RequireValue(i, argc, argv, arg, val)) return 2;
      options.parallel_obj_min_bytes =
          static_cast<size_t>(std::strtoull(val.c_str(), nullptr, 10));
    } else if (arg == "--external-textures") {
      options.embed_external_textures = false;
    } else if (arg == "--no-mimport") {
      options.read_mimport = false;
    } else if (arg == "--verbose" || arg == "-v") {
      options.verbose = true;
    } else {
      std::fprintf(stderr, "error: unknown argument: %.*s\n",
                   static_cast<int>(arg.size()), arg.data());
      PrintUsage(argv[0]);
      return 2;
    }
  }

  if (options.input_path.empty() || options.output_path.empty()) {
    std::fprintf(stderr, "error: --input and --output are required\n");
    PrintUsage(argv[0]);
    return 2;
  }

  Mercury::ModelCook::CookResult result;
  std::string error;
  if (!Mercury::ModelCook::CookModelToFile(options, &result, &error)) {
    std::fprintf(stderr, "error: %s\n", error.c_str());
    return 1;
  }

  if (options.verbose) {
    const auto& s = result.stats;
    std::fprintf(
        stderr,
        "[model_cook] cooked %s -> %s (%zu bytes, %zu nodes, %zu meshes, "
        "%zu materials, %zu clips, %zu embedded images, %zu verts, %zu tris, "
        "%zu clusters) in %.1f ms\n",
        options.input_path.c_str(), options.output_path.c_str(), s.output_bytes,
        s.node_count, s.mesh_count, s.material_count, s.clip_count,
        s.embedded_image_count, s.total_vertices, s.total_indices / 3,
        s.total_clusters, s.cook_time_ms);
  }

  return 0;
}
