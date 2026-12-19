// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "project.h"

#include <algorithm>
#include <cctype>
#include <system_error>

#include "debugger/debugger.h"
#include "debugger/sentry_reporting.h"
#include "os/filesystem.h"
#include "project/cooked_asset.h"
#include "project_generated.h"
#include "version.h"

namespace Mercury {

bool IsResPath(std::string_view path) { return path.starts_with(kResPrefix); }
bool IsUserPath(std::string_view path) { return path.starts_with(kUserPrefix); }

namespace {

// Every key the project loaders below read, in the table format 2 puts it.
// The table drives both the runtime warning and validate_project's errors.
const mtext::KeySpec kProjectKeys{
    "project",
    {"format", "editor_version"},
    {"name", "version", "main_map", "engine_version", "layout_version"}};
const mtext::KeySpec kWindowKeys{"window", {}, {"title", "width", "height"}};
const mtext::KeySpec kBuildKeys{"build",
                                {},
                                {"output", "target", "systems_target",
                                 "defines", "include_dirs", "libraries"}};
const mtext::KeySpec kPackageKeys{
    "package",
    {},
    {"title", "publisher", "version", "bundle_id", "description", "icon"}};
const mtext::KeySpec kRenderKeys{"render",
                                 {},
                                 {"renderer",
                                  "anti_aliasing",
                                  "fxaa",
                                  "fsr",
                                  "fsr_quality",
                                  "render_scale",
                                  "fsr_sharpness",
                                  "post_processing",
                                  "ssao_intensity",
                                  "ssao_radius",
                                  "ssao_samples",
                                  "ao_bent_normals",
                                  "contact_shadows",
                                  "ssct_enabled",
                                  "ssct_intensity",
                                  "high_quality_ao",
                                  "gi_enabled",
                                  "gi_auto_bake",
                                  "gi_follow_lights",
                                  "gi_intensity",
                                  "gi_sky_occlusion",
                                  "procedural_sky",
                                  "skybox_rotation",
                                  "fog_enabled",
                                  "volumetric_fog",
                                  "fog_distance",
                                  "fog_density",
                                  "fog_height",
                                  "fog_height_falloff",
                                  "fog_color",
                                  "fog_color_from_ibl",
                                  "fog_in_scattering_start",
                                  "fog_in_scattering_size",
                                  "screen_space_reflections",
                                  "reflection_distance",
                                  "reflection_thickness",
                                  "gpu_occlusion_culling",
                                  "soft_shadows",
                                  "outline_layers",
                                  "outline_width",
                                  "outline_color",
                                  "profile"}};
const mtext::KeySpec kPhysicsKeys{
    "physics", {}, {"gravity", "tick_rate", "queries_hit_triggers"}};
const mtext::KeySpec kLayersKeys{"layers", {}, {"names"}};
const mtext::KeySpec kTagsKeys{"tags", {}, {"names"}};
const mtext::KeySpec kInputKeys{"input", {}, {"actions"}};
const mtext::KeySpec kImportKeys{"import", {}, {"model_convention"}};
const mtext::KeySpec kCrashReportingKeys{
    "crash_reporting", {}, {"enabled", "sentry_dsn"}};

}  // namespace

const mtext::KeySpec* Project::SectionKeySpec(std::string_view tag) {
  if (tag == "project") return &kProjectKeys;
  if (tag == "window") return &kWindowKeys;
  if (tag == "build") return &kBuildKeys;
  if (tag == "package") return &kPackageKeys;
  if (tag == "render") return &kRenderKeys;
  if (tag == "physics") return &kPhysicsKeys;
  if (tag == "layers") return &kLayersKeys;
  if (tag == "tags") return &kTagsKeys;
  if (tag == "input") return &kInputKeys;
  if (tag == "import") return &kImportKeys;
  if (tag == "crash_reporting") return &kCrashReportingKeys;
  return nullptr;
}

std::shared_ptr<Project> Project::Load(const fs::path& mproj_file,
                                       std::string* error) {
  std::error_code ec;
  fs::path file = fs::weakly_canonical(fs::absolute(mproj_file, ec), ec);
  const fs::path root = file.parent_path();

  if (auto cooked = cooked::TryReadCookedBytes(file, "MPRJ", root)) {
    auto project = LoadCooked(*cooked, root, error);
    if (project) {
      project->file_ = file;
      return project;
    }
    return nullptr;
  }

  auto project = std::shared_ptr<Project>(new Project());
  mtext::ParseError parse_error;
  if (!mtext::LoadFile(file, project->document_, &parse_error)) {
    if (error) *error = file.string() + ":" + parse_error.ToString();
    return nullptr;
  }
  if (!project->document_.Find("project")) {
    if (error) *error = file.string() + ": missing [project] section";
    return nullptr;
  }
  for (auto& section : project->document_.sections) {
    const mtext::KeySpec* spec = SectionKeySpec(section.tag);
    if (!spec) continue;
    for (const mtext::KeyIssue& issue : mtext::CheckKeys(section, *spec)) {
      PDebug::warn("{}: {}", file.string(), issue.Message());
    }
    mtext::AcceptMisplacedKeys(section, *spec);
  }
  project->file_ = file;
  project->root_ = file.parent_path();
  {
    std::error_code root_ec;
    fs::path real_root = fs::weakly_canonical(project->root_, root_ec);
    project->canonical_root_ = root_ec ? project->root_ : std::move(real_root);
  }
  if (auto section = project->document_.Find("project")) {
    if (const mtext::Variant* lv = section->properties.Get("layout_version")) {
      const auto* parsed = lv->Get<int64_t>();
      if (!parsed || *parsed < kLegacyProjectLayoutVersion) {
        if (error) {
          *error = file.string() + ": invalid [project] layout_version";
        }
        return nullptr;
      }
      if (*parsed > kLatestProjectLayoutVersion) {
        if (error) {
          *error = file.string() + ": project layout_version " +
                   std::to_string(*parsed) +
                   " is newer than this engine supports (" +
                   std::to_string(kLatestProjectLayoutVersion) +
                   "); please upgrade Mercury Editor";
        }
        return nullptr;
      }
    }
  }
  if (auto build = project->document_.Find("build")) {
    for (const char* key : {"target", "systems_target"}) {
      const std::string value = build->properties.GetString(key);
      if (!value.empty() && !IsValidTargetName(value)) {
        if (error) {
          *error = file.string() + ": invalid [build] " + key + " \"" + value +
                   "\" (allowed: letters, digits, '_', '.', '+', '-'; cannot "
                   "start with '-')";
        }
        return nullptr;
      }
    }
    auto validate_list = [&](const char* key,
                             bool (*validator)(std::string_view),
                             const char* hint) -> bool {
      const mtext::Variant* value = build->properties.Get(key);
      if (!value) return true;
      const auto* arr = value->Get<mtext::Array>();
      if (!arr) {
        if (error) {
          *error = file.string() + ": [build] " + key +
                   " must be an array of strings";
        }
        return false;
      }
      for (const auto& item : *arr) {
        const auto str = item.ToString();
        if (!str || !validator(*str)) {
          if (error) {
            *error = file.string() + ": invalid [build] " + key + " entry \"" +
                     str.value_or("") + "\" (" + hint + ")";
          }
          return false;
        }
      }
      return true;
    };
    if (!validate_list("defines", &IsValidBuildDefine,
                       "expected NAME or NAME=VALUE without whitespace or "
                       "shell/CMake metacharacters") ||
        !validate_list("include_dirs", &IsValidBuildIncludeDir,
                       "expected a project-relative path without '..' or "
                       "CMake metacharacters") ||
        !validate_list("libraries", &IsValidBuildLibrary,
                       "expected a library or CMake target name without "
                       "leading '-' or CMake metacharacters")) {
      return nullptr;
    }
  }
  return project;
}

std::shared_ptr<Project> Project::LoadCooked(std::span<const uint8_t> data,
                                             const fs::path& project_root,
                                             std::string* error) {
  if (data.size() < 8 ||
      !Mercury::Fbs::CookedProjectBufferHasIdentifier(data.data())) {
    if (error) *error = "invalid cooked project buffer identifier";
    return nullptr;
  }
  flatbuffers::Verifier verifier(data.data(), data.size());
  if (!Mercury::Fbs::VerifyCookedProjectBuffer(verifier)) {
    if (error) *error = "corrupted cooked project FlatBuffers payload";
    return nullptr;
  }
  const auto* fbs = Mercury::Fbs::GetCookedProject(data.data());
  if (!fbs) {
    if (error) *error = "empty cooked project root table";
    return nullptr;
  }

  const int layout_version = fbs->layout_version();
  if (layout_version < kLegacyProjectLayoutVersion) {
    if (error) *error = "invalid cooked project layout_version";
    return nullptr;
  }
  if (layout_version > kLatestProjectLayoutVersion) {
    if (error) {
      *error = "cooked project layout_version " +
               std::to_string(layout_version) +
               " is newer than this engine supports (" +
               std::to_string(kLatestProjectLayoutVersion) + ")";
    }
    return nullptr;
  }

  auto project = std::shared_ptr<Project>(new Project());
  if (!project_root.empty()) {
    std::error_code ec;
    project->root_ = fs::weakly_canonical(fs::absolute(project_root, ec), ec);
    project->canonical_root_ = project->root_;
  }

  auto& proj_sec = project->GetOrAddSection("project");
  proj_sec.attributes.Set("format", static_cast<int64_t>(fbs->format_version()));
  if (fbs->editor_version() && !fbs->editor_version()->empty()) {
    proj_sec.attributes.Set("editor_version", fbs->editor_version()->str());
  }
  if (fbs->name() && !fbs->name()->empty()) {
    proj_sec.properties.Set("name", fbs->name()->str());
  }
  if (fbs->version() && !fbs->version()->empty()) {
    proj_sec.properties.Set("version", fbs->version()->str());
  }
  if (fbs->engine_version() && !fbs->engine_version()->empty()) {
    proj_sec.properties.Set("engine_version", fbs->engine_version()->str());
  }
  proj_sec.properties.Set("layout_version",
                          static_cast<int64_t>(layout_version));
  if (const std::string main_map = cooked::FbsResourcePath(fbs->main_map());
      !main_map.empty()) {
    proj_sec.properties.Set("main_map", main_map);
  }

  if (const auto* w = fbs->window()) {
    auto& sec = project->GetOrAddSection("window");
    if (w->title() && !w->title()->empty()) {
      sec.properties.Set("title", w->title()->str());
    }
    sec.properties.Set("width", static_cast<int64_t>(w->width()));
    sec.properties.Set("height", static_cast<int64_t>(w->height()));
  }

  if (const auto* pkg = fbs->package()) {
    auto& sec = project->GetOrAddSection("package");
    if (pkg->title() && !pkg->title()->empty())
      sec.properties.Set("title", pkg->title()->str());
    if (pkg->publisher() && !pkg->publisher()->empty())
      sec.properties.Set("publisher", pkg->publisher()->str());
    if (pkg->version() && !pkg->version()->empty())
      sec.properties.Set("version", pkg->version()->str());
    if (pkg->bundle_id() && !pkg->bundle_id()->empty())
      sec.properties.Set("bundle_id", pkg->bundle_id()->str());
    if (pkg->description() && !pkg->description()->empty())
      sec.properties.Set("description", pkg->description()->str());
    if (const std::string icon = cooked::FbsResourcePath(pkg->icon());
        !icon.empty()) {
      sec.properties.Set("icon", icon);
    }
  }

  if (const auto* cr = fbs->crash_reporting()) {
    auto& sec = project->GetOrAddSection("crash_reporting");
    sec.properties.Set("enabled", cr->enabled());
    if (cr->sentry_dsn() && !cr->sentry_dsn()->empty()) {
      sec.properties.Set("sentry_dsn", cr->sentry_dsn()->str());
    }
  }

  if (const auto* b = fbs->build()) {
    auto& sec = project->GetOrAddSection("build");
    if (b->output() && !b->output()->empty()) {
      sec.properties.Set("output", b->output()->str());
    }
    if (b->target() && !b->target()->empty()) {
      const std::string target = b->target()->str();
      if (!IsValidTargetName(target)) {
        if (error) *error = "invalid cooked [build] target \"" + target + "\"";
        return nullptr;
      }
      sec.properties.Set("target", target);
    }
    if (b->systems_target() && !b->systems_target()->empty()) {
      const std::string st = b->systems_target()->str();
      if (!IsValidTargetName(st)) {
        if (error)
          *error = "invalid cooked [build] systems_target \"" + st + "\"";
        return nullptr;
      }
      sec.properties.Set("systems_target", st);
    }
    auto copy_validated_list =
        [&](const flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>*
                vec,
            const char* key, bool (*validator)(std::string_view)) -> bool {
      if (!vec || vec->empty()) return true;
      mtext::Array arr;
      arr.reserve(vec->size());
      for (const auto* s : *vec) {
        const std::string str = s ? s->str() : std::string{};
        if (!validator(str)) {
          if (error) {
            *error = std::string("invalid cooked [build] ") + key +
                     " entry \"" + str + "\"";
          }
          return false;
        }
        arr.emplace_back(str);
      }
      sec.properties.Set(key, std::move(arr));
      return true;
    };
    if (!copy_validated_list(b->defines(), "defines", &IsValidBuildDefine) ||
        !copy_validated_list(b->include_dirs(), "include_dirs",
                             &IsValidBuildIncludeDir) ||
        !copy_validated_list(b->libraries(), "libraries",
                             &IsValidBuildLibrary)) {
      return nullptr;
    }
  }

  if (const auto* r = fbs->render()) {
    auto& sec = project->GetOrAddSection("render");
    sec.properties.Set(
        "renderer",
        r->pipeline() == Mercury::Fbs::RenderPipeline::ForwardPlus
            ? std::string("forward_plus")
            : std::string("deferred"));
    switch (r->anti_aliasing()) {
      case Mercury::Fbs::AntiAliasingMode::None:
        sec.properties.Set("anti_aliasing", std::string("none"));
        break;
      case Mercury::Fbs::AntiAliasingMode::Fxaa:
        sec.properties.Set("anti_aliasing", std::string("fxaa"));
        break;
      case Mercury::Fbs::AntiAliasingMode::Taa:
      default:
        sec.properties.Set("anti_aliasing", std::string("taa"));
        break;
    }
    sec.properties.Set("fsr", r->fsr());
    sec.properties.Set("fsr_quality",
                       r->fsr_quality() == Mercury::Fbs::FsrQuality::High
                           ? std::string("high")
                           : std::string("ultra"));
    sec.properties.Set("render_scale", static_cast<double>(r->render_scale()));
    sec.properties.Set("fsr_sharpness",
                       static_cast<double>(r->fsr_sharpness()));
    sec.properties.Set("post_processing", r->post_processing());
    sec.properties.Set("ssao_intensity",
                       static_cast<double>(r->ssao_intensity()));
    sec.properties.Set("ssao_radius", static_cast<double>(r->ssao_radius()));
    sec.properties.Set("ssao_samples", static_cast<int64_t>(r->ssao_samples()));
    sec.properties.Set("ao_bent_normals", r->ao_bent_normals());
    sec.properties.Set("contact_shadows", r->contact_shadows());
    sec.properties.Set("ssct_enabled", r->ssct_enabled());
    sec.properties.Set("ssct_intensity",
                       static_cast<double>(r->ssct_intensity()));
    sec.properties.Set("high_quality_ao", r->high_quality_ao());
    sec.properties.Set("gi_enabled", r->gi_enabled());
    sec.properties.Set("gi_auto_bake", r->gi_auto_bake());
    sec.properties.Set("gi_follow_lights", r->gi_follow_lights());
    sec.properties.Set("gi_intensity", static_cast<double>(r->gi_intensity()));
    sec.properties.Set("gi_sky_occlusion",
                       static_cast<double>(r->gi_sky_occlusion()));
    sec.properties.Set("procedural_sky", r->procedural_sky());
    sec.properties.Set("skybox_rotation",
                       static_cast<double>(r->skybox_rotation()));
    sec.properties.Set("fog_enabled", r->fog_enabled());
    sec.properties.Set("volumetric_fog", r->volumetric_fog());
    sec.properties.Set("fog_distance", static_cast<double>(r->fog_distance()));
    sec.properties.Set("fog_density", static_cast<double>(r->fog_density()));
    sec.properties.Set("fog_height", static_cast<double>(r->fog_height()));
    sec.properties.Set("fog_height_falloff",
                       static_cast<double>(r->fog_height_falloff()));
    if (const auto* fc = r->fog_color()) {
      sec.properties.Set(
          "fog_color", mtext::Color{glm::vec4(fc->r(), fc->g(), fc->b(), fc->a())});
    }
    sec.properties.Set("fog_color_from_ibl", r->fog_color_from_ibl());
    sec.properties.Set("fog_in_scattering_start",
                       static_cast<double>(r->fog_in_scattering_start()));
    sec.properties.Set("fog_in_scattering_size",
                       static_cast<double>(r->fog_in_scattering_size()));
    sec.properties.Set("screen_space_reflections",
                       r->screen_space_reflections());
    sec.properties.Set("reflection_distance",
                       static_cast<double>(r->reflection_distance()));
    sec.properties.Set("reflection_thickness",
                       static_cast<double>(r->reflection_thickness()));
    sec.properties.Set("gpu_occlusion_culling", r->gpu_occlusion_culling());
    sec.properties.Set("soft_shadows", r->soft_shadows());
    sec.properties.Set("outline_layers",
                       static_cast<int64_t>(r->outline_layers()));
    sec.properties.Set("outline_width",
                       static_cast<double>(r->outline_width()));
    if (const auto* oc = r->outline_color()) {
      sec.properties.Set(
          "outline_color",
          mtext::Color{glm::vec4(oc->r(), oc->g(), oc->b(), oc->a())});
    }
    if (const std::string profile = cooked::FbsResourcePath(r->profile());
        !profile.empty()) {
      sec.properties.Set("profile", profile);
    }
  }

  if (const auto* p = fbs->physics()) {
    auto& sec = project->GetOrAddSection("physics");
    if (const auto* g = p->gravity()) {
      sec.properties.Set("gravity", glm::vec3(g->x(), g->y(), g->z()));
    }
    sec.properties.Set("tick_rate", static_cast<int64_t>(p->tick_rate()));
    sec.properties.Set("queries_hit_triggers", p->queries_hit_triggers());
  }

  if (const auto* imp = fbs->import_settings()) {
    auto& sec = project->GetOrAddSection("import");
    if (imp->model_convention() && !imp->model_convention()->empty()) {
      sec.properties.Set("model_convention", imp->model_convention()->str());
    }
  }

  if (const std::string input_path =
          cooked::FbsResourcePath(fbs->input_actions());
      !input_path.empty()) {
    project->GetOrAddSection("input").properties.Set("actions", input_path);
  }

  if (const auto* layers = fbs->layers(); layers && !layers->empty()) {
    mtext::Array arr;
    arr.reserve(layers->size());
    for (const auto* s : *layers) arr.emplace_back(s ? s->str() : std::string{});
    project->GetOrAddSection("layers").properties.Set("names", std::move(arr));
  }

  if (const auto* tags = fbs->tags(); tags && !tags->empty()) {
    mtext::Array arr;
    arr.reserve(tags->size());
    for (const auto* s : *tags) arr.emplace_back(s ? s->str() : std::string{});
    project->GetOrAddSection("tags").properties.Set("names", std::move(arr));
  }

  if (const auto* extras = fbs->extra_sections()) {
    for (const auto* extra : *extras) {
      if (!extra) continue;
      project->document_.sections.push_back(cooked::FbsToSection(extra));
    }
  }

  return project;
}

std::shared_ptr<Project> Project::Create(const fs::path& mproj_file,
                                         std::string name, int layout_version) {
  if (!IsSupportedProjectLayoutVersion(layout_version)) {
    layout_version = kLatestProjectLayoutVersion;
  }
  const ProjectLayout& layout = ProjectLayoutForVersion(layout_version);
  std::error_code ec;
  auto project = std::shared_ptr<Project>(new Project());
  project->file_ = fs::weakly_canonical(fs::absolute(mproj_file, ec), ec);
  project->root_ = project->file_.parent_path();
  {
    std::error_code root_ec;
    fs::path real_root = fs::weakly_canonical(project->root_, root_ec);
    project->canonical_root_ = root_ec ? project->root_ : std::move(real_root);
  }
  auto& section = project->GetOrAddSection("project");
  section.properties.Set("name", name);
  section.properties.Set("main_map", std::string(layout.default_main_map));
  section.properties.Set("engine_version", MERCURY_VERSION_STRING);
  if (layout_version > kLegacyProjectLayoutVersion) {
    section.properties.Set("layout_version",
                           static_cast<int64_t>(layout_version));
  }
  auto& window = project->GetOrAddSection("window");
  window.properties.Set("title", name);
  window.properties.Set("width", 1280);
  window.properties.Set("height", 720);
  return project;
}

bool Project::Save() const { return mtext::SaveFile(file_, document_); }

fs::path Project::EnsureCacheDir(std::string* error) const {
  return os::EnsureProjectCacheDir(root_, error);
}

mtext::Section& Project::GetOrAddSection(std::string_view tag) {
  if (auto section = document_.Find(tag)) return *section;
  return document_.Add(std::string(tag));
}

int Project::GetLayoutVersion() const {
  auto section = document_.Find("project");
  if (!section) return kLegacyProjectLayoutVersion;
  const int64_t raw =
      section->properties.GetInt("layout_version", kLegacyProjectLayoutVersion);
  if (raw < kLegacyProjectLayoutVersion) return kLegacyProjectLayoutVersion;
  if (raw > kLatestProjectLayoutVersion) return kLatestProjectLayoutVersion;
  return static_cast<int>(raw);
}

bool Project::SetLayoutVersion(int version) {
  if (!IsSupportedProjectLayoutVersion(version)) return false;
  GetOrAddSection("project").properties.Set("layout_version",
                                            static_cast<int64_t>(version));
  return true;
}

const ProjectLayout& Project::GetLayout() const {
  return ProjectLayoutForVersion(GetLayoutVersion());
}

bool Project::NeedsLayoutMigration() const {
  return GetLayoutVersion() < kLatestProjectLayoutVersion;
}

std::string Project::GetName() const {
  auto section = document_.Find("project");
  return section ? section->properties.GetString("name", "Untitled")
                 : "Untitled";
}

void Project::SetName(std::string name) {
  GetOrAddSection("project").properties.Set("name", std::move(name));
}

std::string Project::GetVersion() const {
  auto section = document_.Find("project");
  return section ? section->properties.GetString("version", "dev") : "dev";
}

std::string Project::GetMainMap() const {
  auto section = document_.Find("project");
  return section ? section->properties.GetString("main_map") : "";
}

void Project::SetMainMap(std::string res_path) {
  GetOrAddSection("project").properties.Set("main_map", std::move(res_path));
}

std::string Project::GetWindowTitle() const {
  auto section = document_.Find("window");
  return section ? section->properties.GetString("title", GetName())
                 : GetName();
}

int Project::GetWindowWidth() const {
  auto section = document_.Find("window");
  return section ? static_cast<int>(section->properties.GetInt("width", 1280))
                 : 1280;
}

int Project::GetWindowHeight() const {
  auto section = document_.Find("window");
  return section ? static_cast<int>(section->properties.GetInt("height", 720))
                 : 720;
}

namespace {

std::string SlugifyIdentifierPart(std::string_view text,
                                  std::string_view fallback) {
  std::string out;
  bool prev_dash = false;
  for (unsigned char c : text) {
    if (std::isalnum(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
      prev_dash = false;
    } else if (!out.empty() && !prev_dash) {
      out.push_back('-');
      prev_dash = true;
    }
  }
  while (!out.empty() && out.back() == '-') out.pop_back();
  return out.empty() ? std::string(fallback) : out;
}

}  // namespace

std::string Project::GetPackageTitle() const {
  if (auto section = document_.Find("package")) {
    const std::string title = section->properties.GetString("title");
    if (!title.empty()) return title;
  }
  return GetWindowTitle();
}

void Project::SetPackageTitle(std::string title) {
  GetOrAddSection("package").properties.Set("title", std::move(title));
}

std::string Project::GetPackagePublisher() const {
  auto section = document_.Find("package");
  return section ? section->properties.GetString("publisher") : "";
}

void Project::SetPackagePublisher(std::string publisher) {
  GetOrAddSection("package").properties.Set("publisher", std::move(publisher));
}

std::string Project::GetPackageVersion() const {
  if (auto section = document_.Find("package")) {
    const std::string version = section->properties.GetString("version");
    if (!version.empty()) return version;
  }
  const std::string proj_version = GetVersion();
  return (!proj_version.empty() && proj_version != "dev") ? proj_version
                                                          : "1.0.0";
}

void Project::SetPackageVersion(std::string version) {
  GetOrAddSection("package").properties.Set("version", std::move(version));
}

std::string Project::GetPackageBundleId() const {
  if (auto section = document_.Find("package")) {
    const std::string id = section->properties.GetString("bundle_id");
    if (!id.empty()) return id;
  }
  const std::string pub =
      SlugifyIdentifierPart(GetPackagePublisher(), "mercury");
  const std::string app = SlugifyIdentifierPart(GetPackageTitle(), "game");
  return "com." + pub + "." + app;
}

void Project::SetPackageBundleId(std::string bundle_id) {
  GetOrAddSection("package").properties.Set("bundle_id", std::move(bundle_id));
}

std::string Project::GetPackageDescription() const {
  auto section = document_.Find("package");
  return section ? section->properties.GetString("description") : "";
}

void Project::SetPackageDescription(std::string description) {
  GetOrAddSection("package").properties.Set("description",
                                            std::move(description));
}

std::string Project::GetPackageIcon() const {
  auto section = document_.Find("package");
  return section ? section->properties.GetString("icon") : "";
}

void Project::SetPackageIcon(std::string res_path) {
  GetOrAddSection("package").properties.Set("icon", std::move(res_path));
}

bool Project::GetCrashReportingEnabled() const {
  auto section = document_.Find("crash_reporting");
  return section ? section->properties.GetBool("enabled", false) : false;
}

void Project::SetCrashReportingEnabled(bool enabled) {
  GetOrAddSection("crash_reporting").properties.Set("enabled", enabled);
}

std::string Project::GetCrashReportingSentryDsn() const {
  auto section = document_.Find("crash_reporting");
  return section ? section->properties.GetString("sentry_dsn") : "";
}

bool Project::SetCrashReportingSentryDsn(std::string dsn) {
  while (!dsn.empty() &&
         std::isspace(static_cast<unsigned char>(dsn.front()))) {
    dsn.erase(dsn.begin());
  }
  while (!dsn.empty() && std::isspace(static_cast<unsigned char>(dsn.back()))) {
    dsn.pop_back();
  }
  if (!Sentry::IsValidDsn(dsn)) return false;
  GetOrAddSection("crash_reporting")
      .properties.Set("sentry_dsn", std::move(dsn));
  return true;
}

std::string Project::GetBuildOutput() const {
  auto section = document_.Find("build");
  return section ? section->properties.GetString("output") : "";
}

void Project::SetBuildOutput(std::string path) {
  GetOrAddSection("build").properties.Set("output", std::move(path));
}

std::string Project::GetBuildTarget() const {
  auto section = document_.Find("build");
  if (!section) return "";
  const std::string target = section->properties.GetString("target");
  return IsValidTargetName(target) ? target : "";
}

bool Project::SetBuildTarget(std::string target) {
  if (!target.empty() && !IsValidTargetName(target)) return false;
  GetOrAddSection("build").properties.Set("target", std::move(target));
  return true;
}

bool Project::IsValidTargetName(std::string_view name) {
  if (name.empty() || name.size() > 128 || name == "." || name == ".." ||
      name.front() == '-') {
    return false;
  }
  for (char c : name) {
    const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                         c == '+' || c == '-';
    if (!allowed) return false;
  }
  return true;
}

std::string Project::GetBuildSystemsTarget() const {
  auto section = document_.Find("build");
  if (section) {
    const std::string explicit_target =
        section->properties.GetString("systems_target");
    if (!explicit_target.empty()) {
      // Reject rather than fall back: a malformed explicit target must not
      // silently turn into the default one.
      return IsValidTargetName(explicit_target) ? explicit_target : "";
    }
  }
  const std::string target = GetBuildTarget();
  return target.empty() ? "" : target + "_systems";
}

bool Project::IsValidBuildDefine(std::string_view define) {
  if (define.empty() || define.size() > 256) return false;
  const size_t eq = define.find('=');
  const std::string_view name =
      (eq == std::string_view::npos) ? define : define.substr(0, eq);
  if (name.empty()) return false;
  auto is_ident_start = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  auto is_ident_char = [&](char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
  };
  if (!is_ident_start(name.front())) return false;
  for (char c : name) {
    if (!is_ident_char(c)) return false;
  }
  if (eq == std::string_view::npos) return true;
  const std::string_view val = define.substr(eq + 1);
  if (val.empty()) return false;
  for (char c : val) {
    const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                         c == '+' || c == '-' || c == '/';
    if (!allowed) return false;
  }
  return true;
}

bool Project::IsValidBuildIncludeDir(std::string_view dir) {
  if (dir.empty() || dir.size() > 256) return false;
  if (dir.front() == '/' || dir.front() == '\\' || dir.front() == '-') {
    return false;
  }
  for (char c : dir) {
    const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                         c == '-' || c == '/' || c == '+';
    if (!allowed) return false;
  }
  // Reject any '..' component so include_dirs never escapes the project root.
  size_t pos = 0;
  while (pos <= dir.size()) {
    const size_t next = dir.find('/', pos);
    const std::string_view part = (next == std::string_view::npos)
                                      ? dir.substr(pos)
                                      : dir.substr(pos, next - pos);
    if (part == "..") return false;
    if (next == std::string_view::npos) break;
    pos = next + 1;
  }
  return true;
}

bool Project::IsValidBuildLibrary(std::string_view lib) {
  if (lib.empty() || lib.size() > 256 || lib == "." || lib == "..") {
    return false;
  }
  if (lib.front() == '-' || lib.front() == ':' || lib.front() == '/' ||
      lib.front() == '\\') {
    return false;
  }
  if (lib.find("..") != std::string_view::npos) return false;
  bool has_colon = false;
  bool has_slash = false;
  for (size_t i = 0; i < lib.size(); ++i) {
    const char c = lib[i];
    const bool allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                         c == '+' || c == '-' || c == ':' || c == '/';
    if (!allowed) return false;
    if (c == '/') has_slash = true;
    if (c == ':') {
      // Allow only CMake imported target separators ('::'), never a single ':'
      // such as a Windows drive-letter path ("C:/outside/foo.lib") or ":::".
      if (i == 0 || i + 2 >= lib.size() || lib[i + 1] != ':' ||
          lib[i + 2] == ':') {
        return false;
      }
      has_colon = true;
      ++i;
    }
  }
  if (has_colon && has_slash) return false;
  return true;
}

namespace {

std::vector<std::string> ReadValidatedBuildList(
    const mtext::Document& doc, const char* key,
    bool (*validator)(std::string_view)) {
  std::vector<std::string> out;
  const mtext::Section* section = doc.Find("build");
  if (!section) return out;
  const mtext::Variant* value = section->properties.Get(key);
  if (!value) return out;
  const auto* arr = value->Get<mtext::Array>();
  if (!arr) return out;
  for (const auto& item : *arr) {
    const auto str = item.ToString();
    if (str && validator(*str)) out.push_back(*str);
  }
  return out;
}

bool WriteValidatedBuildList(mtext::Section& section, const char* key,
                             const std::vector<std::string>& items,
                             bool (*validator)(std::string_view)) {
  for (const std::string& item : items) {
    if (!validator(item)) return false;
  }
  if (items.empty()) {
    section.properties.Remove(key);
    return true;
  }
  mtext::Array values;
  values.reserve(items.size());
  for (const std::string& item : items) values.emplace_back(item);
  section.properties.Set(key, std::move(values));
  return true;
}

}  // namespace

std::vector<std::string> Project::GetBuildDefines() const {
  return ReadValidatedBuildList(document_, "defines", &IsValidBuildDefine);
}

bool Project::SetBuildDefines(const std::vector<std::string>& defines) {
  return WriteValidatedBuildList(GetOrAddSection("build"), "defines", defines,
                                 &IsValidBuildDefine);
}

std::vector<std::string> Project::GetBuildIncludeDirs() const {
  return ReadValidatedBuildList(document_, "include_dirs",
                                &IsValidBuildIncludeDir);
}

bool Project::SetBuildIncludeDirs(const std::vector<std::string>& dirs) {
  return WriteValidatedBuildList(GetOrAddSection("build"), "include_dirs", dirs,
                                 &IsValidBuildIncludeDir);
}

std::vector<std::string> Project::GetBuildLibraries() const {
  return ReadValidatedBuildList(document_, "libraries", &IsValidBuildLibrary);
}

bool Project::SetBuildLibraries(const std::vector<std::string>& libs) {
  return WriteValidatedBuildList(GetOrAddSection("build"), "libraries", libs,
                                 &IsValidBuildLibrary);
}

std::string Project::GetRenderPipeline() const {
  auto section = document_.Find("render");
  if (!section) return "deferred";
  std::string pipeline = section->properties.GetString("renderer");
  std::transform(
      pipeline.begin(), pipeline.end(), pipeline.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (pipeline == "forward_plus" || pipeline == "forward+") {
    return "forward_plus";
  }
  return "deferred";
}

void Project::SetRenderPipeline(std::string pipeline) {
  std::transform(
      pipeline.begin(), pipeline.end(), pipeline.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const std::string normalized =
      (pipeline == "forward_plus" || pipeline == "forward+") ? "forward_plus"
                                                             : "deferred";
  GetOrAddSection("render").properties.Set("renderer", normalized);
}

bool Project::IsWebExportSupported() const {
  return GetRenderPipeline() == "forward_plus";
}

std::string Project::GetRenderAntiAliasing() const {
  auto section = document_.Find("render");
  if (!section) return "taa";
  const auto& p = section->properties;
  if (p.Get("anti_aliasing")) {
    std::string mode = p.GetString("anti_aliasing");
    std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    if (mode == "none" || mode == "fxaa" || mode == "taa") return mode;
    return "taa";
  }
  // Older projects only had the FXAA switch.
  if (p.Get("fxaa")) return p.GetBool("fxaa", true) ? "fxaa" : "none";
  return "taa";
}

void Project::SetRenderAntiAliasing(std::string mode) {
  auto& properties = GetOrAddSection("render").properties;
  properties.Set("anti_aliasing", std::move(mode));
  // The legacy `fxaa` bool is superseded; leaving it would be stale data.
  properties.Remove("fxaa");
}

bool Project::GetRenderFsr() const {
  auto section = document_.Find("render");
  return section && section->properties.GetBool("fsr", false);
}

void Project::SetRenderFsr(bool enabled) {
  GetOrAddSection("render").properties.Set("fsr", enabled);
}

std::string Project::GetRenderFsrQuality() const {
  auto section = document_.Find("render");
  if (!section) return "ultra";
  std::string quality = section->properties.GetString("fsr_quality");
  std::transform(
      quality.begin(), quality.end(), quality.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return quality == "high" ? "high" : "ultra";
}

void Project::SetRenderFsrQuality(std::string quality) {
  GetOrAddSection("render").properties.Set("fsr_quality", std::move(quality));
}

float Project::GetRenderScale() const {
  auto section = document_.Find("render");
  const double scale =
      section ? section->properties.GetFloat("render_scale", 0.75) : 0.75;
  return std::clamp(static_cast<float>(scale), 0.5f, 1.0f);
}

void Project::SetRenderScale(float scale) {
  GetOrAddSection("render").properties.Set("render_scale",
                                           std::clamp(scale, 0.5f, 1.0f));
}

float Project::GetRenderFsrSharpness() const {
  auto section = document_.Find("render");
  const double sharpness =
      section ? section->properties.GetFloat("fsr_sharpness", 0.9) : 0.9;
  return std::clamp(static_cast<float>(sharpness), 0.0f, 1.0f);
}

void Project::SetRenderFsrSharpness(float sharpness) {
  GetOrAddSection("render").properties.Set("fsr_sharpness",
                                           std::clamp(sharpness, 0.0f, 1.0f));
}

bool Project::GetRenderAoBentNormals() const {
  auto section = document_.Find("render");
  return section && section->properties.GetBool("ao_bent_normals", false);
}

void Project::SetRenderAoBentNormals(bool enabled) {
  GetOrAddSection("render").properties.Set("ao_bent_normals", enabled);
}

bool Project::GetRenderContactShadows() const {
  auto section = document_.Find("render");
  return section && section->properties.GetBool("contact_shadows", false);
}

void Project::SetRenderContactShadows(bool enabled) {
  GetOrAddSection("render").properties.Set("contact_shadows", enabled);
}

bool Project::GetRenderSsct() const {
  auto section = document_.Find("render");
  return section && section->properties.GetBool("ssct_enabled", false);
}

void Project::SetRenderSsct(bool enabled) {
  GetOrAddSection("render").properties.Set("ssct_enabled", enabled);
}

bool Project::GetRenderHighQualityAo() const {
  auto section = document_.Find("render");
  return section && section->properties.GetBool("high_quality_ao", false);
}

void Project::SetRenderHighQualityAo(bool enabled) {
  GetOrAddSection("render").properties.Set("high_quality_ao", enabled);
}

bool Project::GetRenderGiEnabled() const {
  auto section = document_.Find("render");
  return !section || section->properties.GetBool("gi_enabled", true);
}

void Project::SetRenderGiEnabled(bool enabled) {
  GetOrAddSection("render").properties.Set("gi_enabled", enabled);
}

bool Project::GetRenderProceduralSky() const {
  auto section = document_.Find("render");
  return section && section->properties.GetBool("procedural_sky", false);
}

void Project::SetRenderProceduralSky(bool enabled) {
  GetOrAddSection("render").properties.Set("procedural_sky", enabled);
}

glm::vec3 Project::GetGravity() const {
  constexpr glm::vec3 kDefault(0.0f, -9.81f, 0.0f);
  auto section = document_.Find("physics");
  if (!section) return kDefault;
  auto value = section->properties.Get("gravity");
  if (!value) return kDefault;
  auto gravity = value->Get<glm::vec3>();
  return gravity ? *gravity : kDefault;
}

int Project::GetTickRate() const {
  auto section = document_.Find("physics");
  if (!section) return 60;
  const int64_t rate = section->properties.GetInt("tick_rate", 60);
  return rate > 0 && rate <= 1000 ? static_cast<int>(rate) : 60;
}

bool Project::GetQueriesHitTriggers() const {
  auto section = document_.Find("physics");
  return section ? section->properties.GetBool("queries_hit_triggers", true)
                 : true;
}

void Project::SetGravity(glm::vec3 gravity) {
  GetOrAddSection("physics").properties.Set("gravity", gravity);
}

void Project::SetTickRate(int ticks_per_second) {
  GetOrAddSection("physics").properties.Set(
      "tick_rate", static_cast<int64_t>(std::clamp(ticks_per_second, 1, 1000)));
}

void Project::SetQueriesHitTriggers(bool hit_triggers) {
  GetOrAddSection("physics").properties.Set("queries_hit_triggers",
                                            hit_triggers);
}

std::string Project::GetModelConvention() const {
  auto section = document_.Find("import");
  return section ? section->properties.GetString("model_convention", "native")
                 : "native";
}

std::string Project::GetInputActionsPath() const {
  auto section = document_.Find("input");
  return section ? section->properties.GetString("actions") : "";
}

void Project::SetInputActionsPath(std::string res_path) {
  GetOrAddSection("input").properties.Set("actions", std::move(res_path));
}

namespace {
std::vector<std::string> ReadNames(const mtext::Section* section) {
  std::vector<std::string> names;
  if (!section) return names;
  auto value = section->properties.Get("names");
  if (!value) return names;
  if (auto array = value->Get<mtext::Array>()) {
    for (const auto& item : *array)
      names.push_back(item.ToString().value_or(""));
  }
  return names;
}
}  // namespace

std::vector<std::string> Project::GetLayerNames() const {
  std::vector<std::string> names = ReadNames(document_.Find("layers"));
  if (names.empty()) {
    names = {"Default", "TransparentFX", "Ignore Raycast", "", "Water", "UI"};
  }
  names.resize(32);
  return names;
}

std::string Project::LayerName(int layer) const {
  if (layer < 0 || layer >= 32) return "";
  return GetLayerNames()[layer];
}

int Project::LayerFromName(std::string_view name) const {
  const auto names = GetLayerNames();
  for (size_t i = 0; i < names.size(); i++) {
    if (!names[i].empty() && names[i] == name) return static_cast<int>(i);
  }
  return -1;
}

std::vector<std::string> Project::GetTags() const {
  std::vector<std::string> tags = {"Untagged",      "Respawn",    "Finish",
                                   "EditorOnly",    "MainCamera", "Player",
                                   "GameController"};
  for (auto& tag : ReadNames(document_.Find("tags"))) {
    if (std::find(tags.begin(), tags.end(), tag) == tags.end())
      tags.push_back(tag);
  }
  return tags;
}

bool Project::SetLayerNames(const std::vector<std::string>& names) {
  if (names.size() > 32) return false;
  mtext::Array values;
  values.reserve(names.size());
  for (const std::string& name : names) values.emplace_back(name);
  GetOrAddSection("layers").properties.Set("names", std::move(values));
  return true;
}

bool Project::SetTags(const std::vector<std::string>& names) {
  mtext::Array values;
  values.reserve(names.size());
  for (const std::string& name : names) {
    if (name.empty()) return false;
    values.emplace_back(name);
  }
  GetOrAddSection("tags").properties.Set("names", std::move(values));
  return true;
}

fs::path Project::Resolve(std::string_view path) const {
  if (path.empty() || path.find('\0') != std::string_view::npos) return {};
  fs::path candidate;
  if (IsResPath(path)) {
    path.remove_prefix(kResPrefix.size());
    candidate = fs::path(path);
  } else {
    candidate = fs::path(path);
  }
  if (!candidate.is_absolute()) candidate = root_ / candidate;
  candidate = candidate.lexically_normal();

  // Compare real locations so a symlink inside the project cannot lead out of
  // it. The target may not exist yet (a file about to be saved).
  std::error_code ec;
  const fs::path& real_root = canonical_root_.empty() ? root_ : canonical_root_;
  const fs::path real = fs::weakly_canonical(candidate, ec);
  if (ec) return {};
  const fs::path relative = real.lexically_relative(real_root);
  if (relative.empty() || *relative.begin() == "..") return {};

  // Also reject any symlink (including a dangling symlink) along the
  // project-relative path so an unresolved symlink target cannot bypass
  // weakly_canonical().
  fs::path rel_from_root = candidate.lexically_relative(root_);
  if (rel_from_root.empty() || *rel_from_root.begin() == "..") {
    rel_from_root = candidate.lexically_relative(real_root);
  }
  if (rel_from_root.empty() || *rel_from_root.begin() == "..") return {};

  fs::path cur = real_root;
  for (const fs::path& part : rel_from_root) {
    if (part.empty() || part == ".") continue;
    cur /= part;
    const fs::file_status st = fs::symlink_status(cur, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return {};
    if (st.type() != fs::file_type::not_found && fs::is_symlink(st)) {
      return {};
    }
  }
  return candidate;
}

std::string Project::ToResPath(const fs::path& path) const {
  std::error_code ec;
  const fs::path& real_root = canonical_root_.empty() ? root_ : canonical_root_;
  const fs::path abs_path = fs::absolute(path, ec);
  if (ec) return "";
  const fs::path absolute = fs::weakly_canonical(abs_path, ec);
  if (ec) return "";
  const fs::path relative = absolute.lexically_relative(real_root);
  if (relative.empty() || *relative.begin() == "..") return "";
  return std::string(kResPrefix) + relative.generic_string();
}

}  // namespace Mercury
