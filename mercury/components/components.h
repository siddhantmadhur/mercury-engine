// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * components.h
 *
 * Built-in components a map can use. Each one is plain data with a Reflect
 * method; MapScene turns it into engine properties (Transform, Mesh, Camera,
 * physics bodies) when the map is loaded.
 */
#ifndef MERCURY_COMPONENTS_COMPONENTS_H
#define MERCURY_COMPONENTS_COMPONENTS_H

#include <cstdint>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "globals.h"
#include "properties/model.h"
#include "properties/texture2d.h"
#include "scripting/reflection.h"

namespace Mercury {

class MapScene;

/**
 * @brief Added to every entity created from a map node
 */
struct NodeInfo {
  std::string name;
  std::string path;  // from the map root, e.g. "Walls/Left"
  kEntityId parent = entt::null;
  uint64_t uid = 0;  // MapNode::uid
  std::vector<kEntityId> children;
  std::string tag;
  int layer = 0;
  bool active = true;               // GameObject.activeSelf
  bool active_in_hierarchy = true;  // false if it or any parent is inactive
};

/**
 * @brief Added to entities that are inactive (or under an inactive parent),
 * so renderers can skip them cheaply
 */
struct InactiveTag {};

/**
 * @brief Position, rotation and scale. Every node has one.
 *
 * In the file, position is relative to the parent node. When the map is
 * loaded it is added to the parent's position; rotation and scale are not
 * inherited, and there is no live parenting at runtime yet.
 */
struct TransformComponent {
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 rotation = glm::vec3(0.0f);  // Euler angles in degrees
  glm::vec3 scale = glm::vec3(1.0f);

  void Reflect(Reflector& r) {
    r.Field("position", position);
    r.Field("rotation", rotation)
        .Tooltip("Euler angles in degrees, applied X, then Y, then Z");
    r.Field("scale", scale).Tooltip("Also the size of a sprite");
  }
};

// Per-sprite texture filtering override; kInherit defers to the material.
enum class TextureFilterOverride : uint8_t {
  kInherit = 0,
  kLinear = 1,
  kNearest = 2,
};

/**
 * @brief Draws a quad the size of the Transform's scale on the XY plane
 */
struct SpriteRenderer {
  glm::vec4 color = glm::vec4(1.0f);
  AssetRef material;
  bool visible = true;
  // Unity's SortingOrder: sprites with the same depth draw in this order.
  int sorting_order = 0;
  TextureFilterOverride texture_filter = TextureFilterOverride::kInherit;

  void Reflect(Reflector& r) {
    r.Field("color", color)
        .Tooltip("Multiplied with the material color")
        .RuntimeWritable();
    r.Field("material", material, "Material");
    r.Field("visible", visible).RuntimeWritable();
    r.Field("sorting_order", sorting_order)
        .Tooltip(
            "Draw order among sprites (-16384..16383); higher draws on top")
        .RuntimeWritable();
    r.Enum("texture_filter", texture_filter, {"inherit", "linear", "nearest"})
        .Tooltip(
            "Texture filtering override: inherit (use material), linear "
            "(smooth), or nearest (crisp pixel art)")
        .RuntimeWritable();
  }

  TextureFilterMode ResolveTextureFilter(
      TextureFilterMode material_filter) const {
    switch (texture_filter) {
      case TextureFilterOverride::kLinear:
        return TextureFilterMode::kLinear;
      case TextureFilterOverride::kNearest:
        return TextureFilterMode::kNearest;
      case TextureFilterOverride::kInherit:
      default:
        return material_filter;
    }
  }

  // Runtime setters that immediately sync changes into the renderer.
  void SetVisible(bool value);
  void SetColor(const glm::vec4& value);
  void SetSortingOrder(int order);
  void SetTextureFilter(TextureFilterOverride filter);
  void SetTextureFilter(TextureFilterMode filter);

  MapScene* scene_ = nullptr;
  std::weak_ptr<const bool> scene_alive_;
  kEntityId entity_ = entt::null;
  glm::vec4 synced_color_ = glm::vec4(1.0f);
  bool synced_visible_ = true;
  int synced_sorting_order_ = 0;
  TextureFilterOverride synced_texture_filter_ =
      TextureFilterOverride::kInherit;
};

enum class MeshShape {
  kCube,
  kSphere,
  kCapsule,
  kCylinder,
  kPlane,
  kQuad,
  kModel
};

/**
 * @brief Draws a lit 3D shape, or a model file, sized by the Transform's scale
 *
 * See properties/primitives.h for each shape's size at scale 1.
 */
struct MeshRenderer {
  MeshShape mesh = MeshShape::kCube;
  AssetRef model;
  // One node of the model (Unity's MeshFilter on a model's child object),
  // drawn without its children; "" draws the whole model.
  std::string node;
  glm::vec3 mesh_scale = glm::vec3(1.0f);
  glm::vec4 color = glm::vec4(1.0f);
  AssetRef material;
  // One material per mesh of the model, in order; replaces `material` and
  // the model's own materials (Unity's Materials list).
  std::vector<AssetRef> materials;
  bool visible = true;
  bool cast_shadows = true;
  // Unity's rendering layer mask; bit 8 draws an outline (see RenderSettings).
  int rendering_layers = 1;

  void Reflect(Reflector& r) {
    r.Enum("mesh", mesh,
           {"cube", "sphere", "capsule", "cylinder", "plane", "quad", "model"})
        .Tooltip("A built-in shape, or \"model\" to use the model file");
    r.Field("model", model, "Model")
        .Tooltip("A .obj, .gltf, .glb or .fbx file, used when mesh = model");
    r.Field("node", node)
        .Tooltip("Draw only this node of the model (empty: the whole model)");
    r.Field("mesh_scale", mesh_scale)
        .Tooltip("Scales the shape itself, not the node or its children");
    r.Field("color", color)
        .Tooltip("Multiplied with the material color")
        .RuntimeWritable();
    r.Field("material", material, "Material");
    r.Field("materials", materials, "Material")
        .Tooltip("One material per mesh of the model");
    r.Field("visible", visible).RuntimeWritable();
    r.Field("cast_shadows", cast_shadows);
    r.Field("rendering_layers", rendering_layers)
        .Tooltip("Bit mask; bit 8 (256) draws the outline");
  }

  // Runtime model swap (loads through the scene's model cache, like the
  // initial attach). Sets mesh = kModel and rebuilds the RenderMesh.
  void SetModel(std::string res_path);
  // Runtime setters that immediately sync changes into the renderer.
  void SetVisible(bool value);
  void SetColor(const glm::vec4& value);

  MapScene* scene_ = nullptr;
  std::weak_ptr<const bool> scene_alive_;
  kEntityId entity_ = entt::null;
  glm::vec4 synced_color_ = glm::vec4(1.0f);
  bool synced_visible_ = true;
};

// Rebuilds the RenderMesh of an entity from its MeshRenderer. Used by
// MeshRenderer::SetModel at run time.
void RebuildMeshRenderer(MapScene& scene, kEntityId entity,
                         const MeshRenderer& renderer);

// Propagates direct C++ mutations to runtime-writable MeshRenderer and
// SpriteRenderer fields into their RenderMesh properties.
void SyncRendererComponents(MapScene& scene);

/**
 * @brief Perspective camera looking along -Z of its Transform's rotation
 */
enum class CameraClear { kSkybox, kColor, kDepthOnly, kNothing };

struct CameraComponent {
  float fov = 60.0f;
  float fit_height = 0.0f;
  float near_clip = 0.1f;
  float far_clip = 1000.0f;
  glm::vec4 background = glm::vec4(0.1f, 0.1f, 0.1f, 1.0f);
  AssetRef skybox;
  // Illuminance of the skybox's image-based light, in lux. A bright
  // studio HDR needs far less than a daylight sky.
  float skybox_intensity = 30000.0f;
  bool current = true;
  // Camera.enabled: disabled cameras draw nothing.
  bool enabled = true;
  // Bit N set: draw nodes on layer N (Unity's culling mask).
  int culling_mask = -1;
  // Cameras draw in increasing depth; overlays go over the current camera.
  float depth = 0.0f;
  // skybox draws `skybox` (or Unity's default sky without one).
  CameraClear clear = CameraClear::kColor;
  // Draw on top of the current camera's image (a URP Overlay camera).
  bool overlay = false;
  // For an overlay: only draw over this camera (URP's camera stack); unset
  // draws over whichever camera is current.
  NodeRef base_camera;
  // Draw into this RenderTexture asset instead of the screen.
  AssetRef target_texture;
  bool post_processing = true;

  void Reflect(Reflector& r) {
    r.Field("fov", fov).Tooltip("Vertical field of view in degrees");
    r.Field("fit_height", fit_height)
        .Tooltip(
            "For 2D games: if above 0, the camera ignores its rotation and "
            "looks down -Z from far enough away that this many world units "
            "fit vertically on the z = 0 plane");
    r.Field("near_clip", near_clip).Tooltip("Closest distance drawn");
    r.Field("far_clip", far_clip).Tooltip("Farthest distance drawn");
    r.Field("background", background).Tooltip("Color behind everything");
    r.Field("skybox", skybox, "Texture")
        .Tooltip(
            "A 2:1 panorama (.png, .jpg or .hdr) drawn behind everything; "
            "replaces the background color and provides image-based light");
    r.Field("skybox_intensity", skybox_intensity)
        .Tooltip(
            "Brightness (lux) of the skybox's image-based light; lower it for "
            "a dim or studio environment");
    r.Field("current", current).Tooltip("Render the game from this camera");
    r.Field("enabled", enabled).Tooltip("Disabled cameras draw nothing");
    r.Field("culling_mask", culling_mask)
        .Tooltip("Bit N set: draw nodes on layer N; -1 draws every layer");
    r.Field("depth", depth).Tooltip("Cameras draw in increasing depth");
    r.Enum("clear", clear, {"skybox", "color", "depth_only", "nothing"})
        .Tooltip(
            "What the camera clears to before drawing; skybox without a "
            "skybox texture draws a default sky");
    r.Field("overlay", overlay)
        .Tooltip("Draw over the current camera's image (its depth is cleared)");
    r.Field("base_camera", base_camera)
        .Tooltip("Overlay only: the camera whose image it draws over");
    r.Field("target_texture", target_texture, "RenderTexture")
        .Tooltip("Draw into a RenderTexture asset instead of the screen");
    r.Field("post_processing", post_processing);
  }
};

/**
 * @brief Sunlight: parallel rays along -Z of the Transform's rotation
 *
 * Lights every MeshRenderer in the map; sprites are never lit. A map uses
 * its first DirectionalLight. Without one, a default light shines down from
 * the front.
 */
struct DirectionalLight {
  glm::vec4 color = glm::vec4(1.0f);
  float intensity = 1.0f;
  glm::vec4 ambient = glm::vec4(0.2f, 0.2f, 0.2f, 1.0f);
  // Ambient light from below (Unity's ground color); alpha 0: 35% of ambient.
  glm::vec4 ground_ambient = glm::vec4(0.0f);
  bool cast_shadows = true;
  float shadow_bias = 0.0015f;
  float shadow_normal_bias = 0.035f;
  float shadow_distance = 120.0f;
  // Half the angle the sun covers, in degrees: shadows blur with distance from
  // what casts them, more for a larger sun.
  float angular_radius = 0.6f;

  void Reflect(Reflector& r) {
    r.Field("color", color);
    r.Field("intensity", intensity);
    r.Field("ambient", ambient)
        .Tooltip("Light that reaches every surface, even facing away");
    r.Field("ground_ambient", ground_ambient)
        .Tooltip("Ambient light from below; alpha 0 uses 35% of ambient");
    r.Field("cast_shadows", cast_shadows).Tooltip("Enable shadow casting");
    r.Field("shadow_bias", shadow_bias)
        .Tooltip("Depth bias against shadow acne; PCF only (soft shadows off)");
    r.Field("shadow_normal_bias", shadow_normal_bias)
        .Tooltip(
            "Normal offset bias for sloped geometry; PCF only (soft shadows "
            "off)");
    r.Field("shadow_distance", shadow_distance)
        .Tooltip("Shadow coverage distance");
    r.Field("angular_radius", angular_radius)
        .Tooltip(
            "Sun angular radius in degrees; larger values give softer shadows "
            "away from what casts them (deferred renderer)");
  }
};

// How a point or area light casts shadows. With the project's soft shadows
// on (PCSS), soft gives a penumbra scaled by the light's size and hard gives
// a sharp PCSS edge; with soft shadows off (PCF) any non-none value casts the
// same crisp shadow.
enum class LightShadows { kNone, kHard, kSoft };

/**
 * @brief Light given off in every direction from the node's position
 *
 * Like Unity's point light: brightness falls off with the square of the
 * distance and reaches 0 at `range`. The renderer uses the first 16 active
 * point lights of a map; up to 4 point and area lights in all cast shadows.
 */
struct PointLight {
  glm::vec4 color = glm::vec4(1.0f);
  float intensity = 1.0f;
  float range = 10.0f;
  LightShadows shadows = LightShadows::kSoft;
  // Size of the bulb: soft shadows widen with it.
  float radius = 0.08f;
  float shadow_bias = 0.02f;
  // Brightness wavers like a torch's.
  float flicker_intensity = 0.0f;
  float flicker_speed = 6.0f;

  void Reflect(Reflector& r) {
    r.Field("color", color);
    r.Field("intensity", intensity);
    r.Field("range", range).Tooltip("Distance at which the light fades out");
    r.Enum("shadows", shadows, {"none", "hard", "soft"});
    r.Field("radius", radius)
        .Tooltip("Size of the light; soft shadows blur more for larger lights");
    r.Field("shadow_bias", shadow_bias)
        .Tooltip(
            "Distance bias against shadow acne; PCF only (soft shadows off). "
            "Under PCSS the radius sets the softness and shadows selects the "
            "edge");
    r.Field("flicker_intensity", flicker_intensity)
        .Tooltip("How much firelight wavers (0 = steady, 0.25 = torch)");
    r.Field("flicker_speed", flicker_speed)
        .Tooltip("How fast firelight wavers");
  }
};

/**
 * @brief An animated flame with rising embers, for braziers and torches
 *
 * Two crossed planes, or one facing the camera, that glow without lighting
 * anything: put a PointLight next to it for that.
 */
struct FlameEffect {
  glm::vec3 size = glm::vec3(0.65f, 1.1f, 0.65f);
  float intensity = 6.0f;
  glm::vec4 color_core = glm::vec4(1.0f, 0.92f, 0.62f, 1.0f);
  glm::vec4 color_edge = glm::vec4(1.0f, 0.28f, 0.04f, 1.0f);
  float speed = 1.0f;
  float ember_density = 0.6f;
  bool billboard = true;

  void Reflect(Reflector& r) {
    r.Field("size", size).Tooltip("Width, height, and depth of the flame");
    r.Field("intensity", intensity)
        .Tooltip("Brightness of the flame; bright flames bloom");
    r.Field("color_core", color_core).Tooltip("Hot inner flame color");
    r.Field("color_edge", color_edge).Tooltip("Outer flame tip & ember color");
    r.Field("speed", speed).Tooltip("Flame animation speed multiplier");
    r.Field("ember_density", ember_density)
        .Tooltip("Amount of rising glowing embers [0..1]");
    r.Field("billboard", billboard)
        .Tooltip("Face the camera instead of using two crossed planes");
  }
};

/**
 * @brief A glowing rectangle (Unity's Rectangle Area Light, drawn in real time)
 *
 * The rectangle lies in the node's XY plane, `size` across, and shines along
 * the node's -Z. `color` * `intensity` is the light's radiance, so matching an
 * emissive surface's emission makes it light the scene as brightly as it
 * looks. Highlights take the panel's shape; diffuse light comes from its
 * nearest point, an approximation of the exact polygon integral. Shadows fall
 * as if from its center.
 */
struct AreaLight {
  glm::vec4 color = glm::vec4(1.0f);
  float intensity = 1.0f;
  glm::vec2 size = glm::vec2(1.0f);
  float range = 10.0f;
  bool two_sided = false;
  LightShadows shadows = LightShadows::kSoft;
  float shadow_bias = 0.02f;

  void Reflect(Reflector& r) {
    r.Field("color", color);
    r.Field("intensity", intensity)
        .Tooltip("Radiance: an emission of 17 matches intensity 17");
    r.Field("size", size).Tooltip("Width (x) and height (y) of the rectangle");
    r.Field("range", range).Tooltip("Distance at which the light fades out");
    r.Field("two_sided", two_sided).Tooltip("Shine from both faces");
    r.Enum("shadows", shadows, {"none", "hard", "soft"});
    r.Field("shadow_bias", shadow_bias)
        .Tooltip(
            "Distance bias against shadow acne; PCF only (soft shadows off). "
            "Under PCSS the rectangle size sets the softness and shadows "
            "selects the edge");
  }
};

/**
 * @brief A room-capture light probe at the node's position
 *
 * The renderer draws the scene from the node into a cubemap, filters it
 * into image-based light (reflections plus irradiance) and lights the whole
 * scene with it, so mirrors reflect the room and walls bleed their color.
 * Each bounce captures again with the previous result as the light.
 * It replaces the camera skybox's light while it is in the scene; the
 * skybox can still be drawn as the background. `size`, `resolution`,
 * `fit_to_scene` and `probes_per_frame` come from the old probe grid; they
 * still parse and round-trip but do not change the capture.
 * With `include_emission` off the capture leaves out the emissive surfaces'
 * own glow. The capture sees every layer, whatever the camera's culling mask.
 * Solid glass in the scene refracts the captured cubemap while a probe is in
 * the map; thin panes and shells with an index of refraction near 1 keep
 * screen-space refraction.
 */
struct LightProbeVolume {
  bool fit_to_scene = false;
  glm::vec3 size = glm::vec3(10.0f);
  glm::vec3 resolution = glm::vec3(8.0f);  // probes along x, y and z
  float intensity = 1.0f;
  int bounces = 2;
  // Edge of each captured cubemap face, in pixels.
  int capture_size = 256;
  // Emissive surfaces light the scene through the probes; turn it off when
  // an AreaLight already stands for them, or their light counts twice.
  bool include_emission = true;
  // Probes per frame while updating (0: as many as the scene allows).
  int probes_per_frame = 0;

  void Reflect(Reflector& r) {
    r.Field("fit_to_scene", fit_to_scene)
        .Tooltip(
            "Fit the grid around the scene's still geometry; size and "
            "resolution are ignored");
    r.Field("size", size)
        .Tooltip("Extent of the probe grid, centered on the node");
    r.Field("resolution", resolution)
        .Tooltip("Probes along x, y and z (2 to 16 each)");
    r.Field("intensity", intensity).Tooltip("Multiplies the indirect light");
    r.Field("bounces", bounces)
        .Tooltip(
            "Captures of the room; each lights the next, adding a bounce of "
            "light (1 to 4)");
    r.Field("capture_size", capture_size)
        .Tooltip("Resolution of the captured cubemap faces (64 to 1024)");
    r.Field("include_emission", include_emission)
        .Tooltip(
            "Emissive surfaces add light; off when an AreaLight stands for "
            "them");
    r.Field("probes_per_frame", probes_per_frame)
        .Tooltip("Update budget; 0 picks one from the scene's size");
  }
};

enum class MotionType { kStatic, kKinematic, kDynamic };
enum class AllowedDofs {
  kAll,
  kTranslationXYZ,  // no rotation
  kTranslationXY,   // 2D without rotation
  kPlane2D,         // 2D with rotation around Z
  kTranslationX,
  kTranslationY,
};
enum class MotionQuality { kDiscrete, kLinearCast };

/**
 * @brief Makes a node with a collider move under physics
 *
 * Without a Rigidbody, a collider is a static body.
 */
struct Rigidbody {
  MotionType motion_type = MotionType::kDynamic;
  float mass = 1.0f;
  MotionQuality motion_quality = MotionQuality::kDiscrete;
  float gravity_factor = 1.0f;
  float linear_damping = 0.05f;
  float angular_damping = 0.05f;
  bool allow_sleeping = true;
  bool use_gravity = true;

  // Constraints: lock translation along world axes
  bool lock_translation_x = false;
  bool lock_translation_y = false;
  bool lock_translation_z = false;

  // Constraints: lock rotation around world axes
  bool lock_rotation_x = false;
  bool lock_rotation_y = false;
  bool lock_rotation_z = false;

  // Computes the bitmask of allowed DOFs (compatible with JPH::EAllowedDOFs)
  uint8_t ComputeAllowedDOFs() const {
    uint8_t allowed = 0b111111;
    if (lock_translation_x) allowed &= ~0b000001;
    if (lock_translation_y) allowed &= ~0b000010;
    if (lock_translation_z) allowed &= ~0b000100;
    if (lock_rotation_x) allowed &= ~0b001000;
    if (lock_rotation_y) allowed &= ~0b010000;
    if (lock_rotation_z) allowed &= ~0b100000;
    return allowed;
  }

  void Reflect(Reflector& r) {
    r.Enum("motion_type", motion_type, {"static", "kinematic", "dynamic"})
        .Tooltip(
            "kinematic bodies move only by the velocity you set and are not "
            "pushed by collisions");
    r.Field("mass", mass).Tooltip("In kilograms");
    r.Enum("motion_quality", motion_quality, {"discrete", "linear_cast"})
        .Tooltip("linear_cast stops fast bodies tunneling through others");
    r.Field("lock_translation_x", lock_translation_x)
        .Tooltip("Freeze movement along the world X axis");
    r.Field("lock_translation_y", lock_translation_y)
        .Tooltip("Freeze movement along the world Y axis");
    r.Field("lock_translation_z", lock_translation_z)
        .Tooltip("Freeze movement along the world Z axis");
    r.Field("lock_rotation_x", lock_rotation_x)
        .Tooltip("Freeze rotation around the world X axis");
    r.Field("lock_rotation_y", lock_rotation_y)
        .Tooltip("Freeze rotation around the world Y axis");
    r.Field("lock_rotation_z", lock_rotation_z)
        .Tooltip("Freeze rotation around the world Z axis");
    r.Field("gravity_factor", gravity_factor);
    r.Field("use_gravity", use_gravity);
    r.Field("linear_damping", linear_damping);
    r.Field("angular_damping", angular_damping);
    r.Field("allow_sleeping", allow_sleeping);

    if (r.GetMode() == Reflector::Mode::kRead) {
      // Also accept lock_transform_* and lock_position_* aliases if present
      r.Field("lock_transform_x", lock_translation_x);
      r.Field("lock_transform_y", lock_translation_y);
      r.Field("lock_transform_z", lock_translation_z);
      r.Field("lock_position_x", lock_translation_x);
      r.Field("lock_position_y", lock_translation_y);
      r.Field("lock_position_z", lock_translation_z);
    }
    // The legacy DOF alias is a real input key, so the schema and
    // validate_project must know it; it is never written back (the lock_*
    // fields carry the value).
    if (r.GetMode() == Reflector::Mode::kRead ||
        r.GetMode() == Reflector::Mode::kDescribe) {
      AllowedDofs legacy_dofs = AllowedDofs::kAll;
      r.Enum("allowed_dofs", legacy_dofs,
             {"all", "translation_xyz", "translation_xy", "plane_2d",
              "translation_x", "translation_y"})
          .Tooltip(
              "Legacy direction lock; prefer lock_translation_* and "
              "lock_rotation_*");
      if (r.GetMode() == Reflector::Mode::kRead &&
          legacy_dofs != AllowedDofs::kAll && !lock_translation_x &&
          !lock_translation_y && !lock_translation_z && !lock_rotation_x &&
          !lock_rotation_y && !lock_rotation_z) {
        switch (legacy_dofs) {
          case AllowedDofs::kTranslationXYZ:
            lock_rotation_x = lock_rotation_y = lock_rotation_z = true;
            break;
          case AllowedDofs::kTranslationXY:
            lock_translation_z = true;
            lock_rotation_x = lock_rotation_y = lock_rotation_z = true;
            break;
          case AllowedDofs::kPlane2D:
            lock_translation_z = true;
            lock_rotation_x = lock_rotation_y = true;
            break;
          case AllowedDofs::kTranslationX:
            lock_translation_y = lock_translation_z = true;
            lock_rotation_x = lock_rotation_y = lock_rotation_z = true;
            break;
          case AllowedDofs::kTranslationY:
            lock_translation_x = lock_translation_z = true;
            lock_rotation_x = lock_rotation_y = lock_rotation_z = true;
            break;
          default:
            break;
        }
      }
    }
  }
};

/**
 * @brief Box collision shape; its size is multiplied by the Transform's scale
 */
struct BoxCollider {
  glm::vec3 size = glm::vec3(1.0f);
  glm::vec3 center = glm::vec3(0.0f);
  AssetRef material;
  bool is_trigger = false;

  void Reflect(Reflector& r) {
    r.Field("size", size).Tooltip("Multiplied by the Transform's scale");
    r.Field("center", center).Tooltip("Offset from the node, before scaling");
    r.Field("material", material, "PhysicsMaterial");
    r.Field("is_trigger", is_trigger)
        .Tooltip("Reports collisions without pushing bodies apart");
  }
};

/**
 * @brief Sphere collision shape; the radius is multiplied by the largest of
 * the Transform's scale axes
 */
struct SphereCollider {
  float radius = 0.5f;
  glm::vec3 center = glm::vec3(0.0f);
  AssetRef material;
  bool is_trigger = false;

  void Reflect(Reflector& r) {
    r.Field("radius", radius);
    r.Field("center", center).Tooltip("Offset from the node, before scaling");
    r.Field("material", material, "PhysicsMaterial");
    r.Field("is_trigger", is_trigger)
        .Tooltip("Reports collisions without pushing bodies apart");
  }
};

/**
 * @brief Capsule along Y. The radius is scaled by the larger of the X and Z
 * scale, the height by the Y scale.
 */
struct CapsuleCollider {
  float radius = 0.5f;
  float height = 2.0f;
  glm::vec3 center = glm::vec3(0.0f);
  AssetRef material;
  bool is_trigger = false;

  void Reflect(Reflector& r) {
    r.Field("radius", radius);
    r.Field("height", height).Tooltip("Total height, including the round ends");
    r.Field("center", center).Tooltip("Offset from the node, before scaling");
    r.Field("material", material, "PhysicsMaterial");
    r.Field("is_trigger", is_trigger)
        .Tooltip("Reports collisions without pushing bodies apart");
  }
};

/**
 * @brief Cylinder along Y, scaled like a CapsuleCollider
 */
struct CylinderCollider {
  float radius = 0.5f;
  float height = 2.0f;
  glm::vec3 center = glm::vec3(0.0f);
  AssetRef material;
  bool is_trigger = false;

  void Reflect(Reflector& r) {
    r.Field("radius", radius);
    r.Field("height", height);
    r.Field("center", center).Tooltip("Offset from the node, before scaling");
    r.Field("material", material, "PhysicsMaterial");
    r.Field("is_trigger", is_trigger)
        .Tooltip("Reports collisions without pushing bodies apart");
  }
};

/**
 * @brief Infinite static plane through the node's position
 */
struct PlaneCollider {
  glm::vec3 normal = glm::vec3(0.0f, 1.0f, 0.0f);
  AssetRef material;
  bool is_trigger = false;

  void Reflect(Reflector& r) {
    r.Field("normal", normal).Tooltip("Points to the side bodies stay on");
    r.Field("material", material, "PhysicsMaterial");
    r.Field("is_trigger", is_trigger);
  }
};

/**
 * @brief Collision shape made of a mesh's triangles: a built-in shape or a
 * model file (Unity's MeshCollider)
 *
 * Moving bodies and triggers use the mesh's convex hull instead.
 */
struct MeshCollider {
  MeshShape mesh = MeshShape::kModel;
  AssetRef model;
  std::string submesh;  // one node of the model by name; "" = all of it
  glm::vec3 mesh_scale = glm::vec3(1.0f);
  bool convex = false;
  AssetRef material;
  bool is_trigger = false;

  void Reflect(Reflector& r) {
    r.Enum("mesh", mesh,
           {"cube", "sphere", "capsule", "cylinder", "plane", "quad", "model"});
    r.Field("model", model, "Model");
    r.Field("submesh", submesh).Tooltip("Name of one node in the model");
    r.Field("mesh_scale", mesh_scale);
    r.Field("convex", convex).Tooltip("Use the mesh's convex hull");
    r.Field("material", material, "PhysicsMaterial");
    r.Field("is_trigger", is_trigger);
  }
};

class PhysicsEngine;
class AudioSystem;

/**
 * @brief Plays sounds from the node's position (Unity's AudioSource)
 *
 * Clips are .wav, .ogg, .mp3 or .flac files.
 */
struct AudioSource {
  bool enabled = true;
  AssetRef clip;
  float volume = 1.0f;
  float pitch = 1.0f;
  bool loop = false;
  bool play_on_awake = true;
  bool mute = false;
  float spatial_blend = 0.0f;  // 0 = 2D, 1 = 3D (continuous)
  float min_distance = 1.0f;
  float max_distance = 500.0f;
  std::string attenuation_model =
      "inverse";  // none, inverse, linear, exponential
  float rolloff_factor = 1.0f;
  float min_gain = 0.0f;
  float max_gain = 1.0f;
  float pan = 0.0f;  // -1 left .. +1 right (2D)
  float cone_inner_angle = 360.0f;
  float cone_outer_angle = 360.0f;
  float cone_outer_gain = 1.0f;
  float doppler_factor = 1.0f;
  bool stream = false;
  std::string bus = "Master";

  void Reflect(Reflector& r) {
    r.Field("enabled", enabled);
    r.Field("clip", clip, "AudioClip")
        .Tooltip("A .wav, .ogg, .mp3 or .flac file");
    r.Field("volume", volume);
    r.Field("pitch", pitch).Tooltip("Playback speed; 1 is normal");
    r.Field("loop", loop);
    r.Field("play_on_awake", play_on_awake)
        .Tooltip("Play the clip when the scene starts");
    r.Field("mute", mute);
    r.Field("spatial_blend", spatial_blend)
        .Tooltip("0 = 2D, 1 = 3D (continuous blend)");
    r.Field("min_distance", min_distance)
        .Tooltip("3D: full volume within this distance");
    r.Field("max_distance", max_distance)
        .Tooltip("3D: no more fading beyond this distance");
    r.Field("attenuation_model", attenuation_model)
        .Tooltip(
            "3D distance attenuation curve (none, inverse, linear, "
            "exponential)");
    r.Field("rolloff_factor", rolloff_factor)
        .Tooltip("3D attenuation rolloff multiplier");
    r.Field("min_gain", min_gain).Tooltip("Minimum attenuation gain (0..1)");
    r.Field("max_gain", max_gain).Tooltip("Maximum attenuation gain (0..1)");
    r.Field("pan", pan).Tooltip("2D stereo pan (-1 left to +1 right)");
    r.Field("cone_inner_angle", cone_inner_angle)
        .Tooltip("Directional inner cone angle in degrees (360 = omni)");
    r.Field("cone_outer_angle", cone_outer_angle)
        .Tooltip("Directional outer cone angle in degrees");
    r.Field("cone_outer_gain", cone_outer_gain)
        .Tooltip("Gain outside the outer directional cone (0..1)");
    r.Field("doppler_factor", doppler_factor)
        .Tooltip("Doppler pitch shift strength (0 disables)");
    r.Field("stream", stream)
        .Tooltip(
            "Stream long tracks from disk/pack instead of decoding to RAM");
    r.Field("bus", bus)
        .Tooltip("Mix bus (Master, Music, SFX, Ambience, UI, Voice, ...)");
  }

  // Runtime (play mode).
  void Play();
  void Stop();
  void Pause();
  void UnPause();
  void PlayOneShot(const AssetRef& one_shot_clip, float volume_scale = 1.0f);
  bool IsPlaying() const;
  float GetTime() const;
  void SetTime(float seconds);
  void SetClip(const AssetRef& new_clip);
  void SetVolume(float new_volume);
  void FadeVolume(float target_volume, float duration_seconds);
  void SetPitch(float new_pitch);
  void SetLoop(bool new_loop);
  void SetMute(bool new_mute);
  void SetSpatialBlend(float blend);
  void SetMinMaxDistance(float min_dist, float max_dist);
  void SetAttenuationModel(const std::string& model);
  void SetCone(float inner_deg, float outer_deg, float outer_gain);
  void SetDopplerFactor(float factor);
  void SetPan(float new_pan);
  void SetBus(const std::string& bus_name);

  AudioSystem* audio_ = nullptr;
  std::weak_ptr<const bool> audio_alive_;
  uint32_t source_ = 0;
  glm::vec3 last_world_pos_ = glm::vec3(0.0f);
  bool has_last_pos_ = false;
};

class MapScene;

enum class TextAlignment {
  kTopLeft,
  kTopCenter,
  kTopRight,
  kMiddleLeft,
  kMiddleCenter,
  kMiddleRight,
  kBottomLeft,
  kBottomCenter,
  kBottomRight,
};

/**
 * @brief Text drawn in the world, facing +Z (TextMesh Pro's 3D text)
 *
 * font_size works like TextMesh Pro's: an em is font_size / 10 units. The
 * text is laid out in a size.x by size.y box centered on the node.
 */
struct TextMesh {
  std::string text;
  AssetRef font;
  float font_size = 36.0f;
  glm::vec4 color = glm::vec4(1.0f);
  TextAlignment alignment = TextAlignment::kTopLeft;
  glm::vec2 size = glm::vec2(20.0f, 5.0f);
  bool word_wrap = true;
  bool rich_text = true;
  bool visible = true;

  void Reflect(Reflector& r) {
    r.Field("text", text);
    r.Field("font", font, "Font")
        .Tooltip("A .ttf or .otf file; empty: Liberation Sans");
    r.Field("font_size", font_size).Tooltip("An em is font_size / 10 units");
    r.Field("color", color);
    r.Enum(
        "alignment", alignment,
        {"top_left", "top_center", "top_right", "middle_left", "middle_center",
         "middle_right", "bottom_left", "bottom_center", "bottom_right"});
    r.Field("size", size).Tooltip("The box the text is laid out in");
    r.Field("word_wrap", word_wrap);
    r.Field("rich_text", rich_text)
        .Tooltip("Understand <b>, <i>, <color=...> tags");
    r.Field("visible", visible);
  }

  // Runtime: change the text (rebuilds the mesh).
  void SetText(std::string new_text);
  void SetColor(glm::vec4 new_color);

  MapScene* scene_ = nullptr;
  std::weak_ptr<const bool> scene_alive_;
  kEntityId entity_ = entt::null;
};

class AnimatorRuntime;

/**
 * @brief Plays a model's animation clips through an AnimatorController
 * (.manim) driven by parameters (Unity's Animator)
 *
 * Animates the model drawn by `target`, or by this node or the nearest
 * descendant with a model MeshRenderer.
 */
struct BoneAttachment {
  // The node with the Animator/ModelPose (empty: nearest ancestor).
  NodeRef animator;
  std::string bone;
  glm::vec3 position = glm::vec3(0.0f);
  glm::vec3 rotation = glm::vec3(0.0f);  // Euler degrees
  glm::vec3 scale = glm::vec3(1.0f);

  void Reflect(Reflector& r) {
    r.Field("animator", animator)
        .Tooltip("Node with the Animator (empty: nearest ancestor)");
    r.Field("bone", bone).Tooltip("Model node/bone name to follow");
    r.Field("position", position).Tooltip("Offset in bone space");
    r.Field("rotation", rotation).Tooltip("Offset Euler degrees");
    r.Field("scale", scale).Tooltip("Offset scale");
  }
};

struct Animator {
  bool enabled = true;
  AssetRef controller;
  bool apply_root_motion = false;
  float speed = 1.0f;
  NodeRef target;

  void Reflect(Reflector& r) {
    r.Field("enabled", enabled);
    r.Field("controller", controller, "AnimatorController")
        .Tooltip("A .manim file");
    r.Field("apply_root_motion", apply_root_motion)
        .Tooltip(
            "Off: the root bone stays in place (the object moves by script)");
    r.Field("speed", speed);
    r.Field("target", target)
        .Tooltip("The node whose model is animated (optional)");
  }

  // Runtime (play mode).
  void SetFloat(std::string_view name, float value);
  void SetFloat(std::string_view name, float value, float damp_time,
                float delta_time);
  void SetInteger(std::string_view name, int value);
  void SetBool(std::string_view name, bool value);
  void SetTrigger(std::string_view name);
  void ResetTrigger(std::string_view name);
  float GetFloat(std::string_view name) const;
  bool GetBool(std::string_view name) const;
  int GetInteger(std::string_view name) const;
  void Play(std::string_view state, int layer = -1,
            float normalized_time = 0.0f);
  std::string GetCurrentState(int layer = 0) const;

  std::shared_ptr<AnimatorRuntime> runtime_;
};

/**
 * @brief Where sounds are heard from (Unity's AudioListener); one per scene
 */
struct AudioListener {
  bool enabled = true;
  float volume = 1.0f;
  bool paused = false;
  float doppler_scale = 1.0f;

  void Reflect(Reflector& r) {
    r.Field("enabled", enabled);
    r.Field("volume", volume).Tooltip("Master listener volume multiplier");
    r.Field("paused", paused).Tooltip("Pause all audio playback");
    r.Field("doppler_scale", doppler_scale)
        .Tooltip("Global Doppler velocity multiplier");
  }
};

/**
 * @brief A capsule moved by script with Move(), sliding along walls and
 * climbing steps (Unity's CharacterController). Not pushed by physics.
 */
struct CharacterController {
  float height = 2.0f;
  float radius = 0.5f;
  glm::vec3 center = glm::vec3(0.0f);
  float slope_limit = 45.0f;
  float step_offset = 0.3f;
  float skin_width = 0.08f;
  float min_move_distance = 0.001f;
  // Off: this character neither blocks nor is blocked by other
  // CharacterControllers (world colliders still apply). Useful for enemies
  // that must not trap a respawned player.
  bool collide_with_characters = true;

  void Reflect(Reflector& r) {
    r.Field("height", height);
    r.Field("radius", radius);
    r.Field("center", center).Tooltip("Capsule center, relative to the node");
    r.Field("slope_limit", slope_limit)
        .Tooltip("Steepest walkable slope, degrees");
    r.Field("step_offset", step_offset).Tooltip("Tallest step climbed");
    r.Field("skin_width", skin_width);
    r.Field("min_move_distance", min_move_distance);
    r.Field("collide_with_characters", collide_with_characters)
        .Tooltip("Off: other CharacterControllers do not block this one");
  }

  // Runtime (play mode). Move returns CharacterCollisionFlags bits.
  uint32_t Move(glm::vec3 motion);
  bool IsGrounded() const;
  glm::vec3 GetVelocity() const;
  void SetHeight(float new_height);
  void SetCenter(glm::vec3 new_center);
  void SetRadius(float new_radius);
  void SetCollideWithCharacters(bool collide);

  PhysicsEngine* physics_ = nullptr;
  std::weak_ptr<const bool> physics_alive_;
  kEntityId entity_ = entt::null;
};

// ------------------------------------------------------------ Asset types ---

enum class SurfaceType { kOpaque, kTransparent, kTransmissive };
enum class CullMode { kBack, kFront, kOff };

struct MaterialAsset {
  glm::vec4 color = glm::vec4(1.0f);
  AssetRef texture;
  glm::vec2 tiling = glm::vec2(1.0f);
  glm::vec2 offset = glm::vec2(0.0f);
  float roughness = 0.5f;
  float metallic = 0.0f;
  glm::vec4 emission = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
  AssetRef emission_map;
  AssetRef normal_map;
  float normal_scale = 1.0f;
  // Packed PBR map: R = ambient occlusion, G = roughness, B = metallic.
  AssetRef orm_map;
  float ao_strength = 1.0f;
  SurfaceType surface = SurfaceType::kOpaque;
  // Transmissive surfaces (glass, liquids): see SurfaceType::kTransmissive.
  float transmission = 1.0f;
  float ior = 1.5f;
  glm::vec4 transmission_color = glm::vec4(1.0f);  // linear
  float thickness = 0.0f;
  // One layer on top of the surface; the first that is set wins.
  float clear_coat = 0.0f;
  float clear_coat_roughness = 0.1f;
  float anisotropy = 0.0f;
  float anisotropy_rotation = 0.0f;
  glm::vec4 sheen = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
  float translucency = 0.0f;
  CullMode cull = CullMode::kBack;
  bool unlit = false;
  TextureFilterMode texture_filter = TextureFilterMode::kLinear;
  // Show a camera's RenderTexture (a mirror or a screen) instead of texture.
  AssetRef render_texture;

  void Reflect(Reflector& r) {
    r.Field("color", color);
    r.Field("texture", texture, "Texture").Tooltip("A .png or .jpg file");
    r.Field("tiling", tiling)
        .Tooltip(
            "How many times the texture repeats across each face: x = "
            "columns, y = rows");
    r.Field("roughness", roughness)
        .Tooltip("PBR surface roughness [0.0 = mirror, 1.0 = matte]");
    r.Field("metallic", metallic)
        .Tooltip("PBR metalness [0.0 = dielectric, 1.0 = pure metal]");
    r.Field("offset", offset).Tooltip("Texture offset, in tiles");
    r.Field("emission", emission).Tooltip("Light the surface gives off (rgb)");
    r.Field("emission_map", emission_map, "Texture")
        .Tooltip("Multiplies emission (a .png or .jpg file)");
    r.Field("normal_map", normal_map, "Texture")
        .Tooltip("Tangent-space normal map (OpenGL convention, green up)");
    r.Field("normal_scale", normal_scale).Tooltip("Strength of the normal map");
    r.Field("orm_map", orm_map, "Texture")
        .Tooltip("Packed PBR map: R = occlusion, G = roughness, B = metallic");
    r.Field("ao_strength", ao_strength)
        .Tooltip("Strength of the occlusion channel (R) in orm_map [0..1]");
    r.Enum("surface", surface, {"opaque", "transparent", "transmissive"})
        .Tooltip(
            "transparent blends with what is behind by the color's alpha; "
            "transmissive refracts it, like glass");
    r.Field("transmission", transmission)
        .Tooltip(
            "Transmissive: share of light passing through [0 = opaque, 1 = "
            "clear]");
    r.Field("ior", ior)
        .Tooltip("Transmissive: index of refraction (water 1.33, glass 1.5)");
    r.Field("transmission_color", transmission_color)
        .Tooltip("Transmissive: tint of the light passing through (linear)");
    r.Field("thickness", thickness)
        .Tooltip(
            "Transmissive: distance at which the tint is reached, in world "
            "units "
            "(0 = thin walled)");
    r.Field("clear_coat", clear_coat)
        .Tooltip(
            "(Deferred only) Clear varnish over the surface, as on car paint "
            "[0..1]");
    r.Field("clear_coat_roughness", clear_coat_roughness)
        .Tooltip("Roughness of the varnish [0 = mirror, 1 = matte]");
    r.Field("anisotropy", anisotropy)
        .Tooltip(
            "(Deferred only) Stretches highlights as brushed metal does "
            "[0..1]");
    r.Field("anisotropy_rotation", anisotropy_rotation)
        .Tooltip("Direction of the brushing, in degrees from the texture's u");
    r.Field("sheen", sheen)
        .Tooltip("(Deferred only) Color (rgb) of the fuzz on velvet or felt");
    r.Field("translucency", translucency)
        .Tooltip(
            "(Deferred only) Light that passes through leaves, paper or thin "
            "cloth [0..1]");
    r.Enum("cull", cull, {"back", "front", "off"})
        .Tooltip("Which faces are hidden; off draws both sides");
    r.Field("unlit", unlit).Tooltip("Ignore lights; show the color as is");
    r.Enum("texture_filter", texture_filter, {"linear", "nearest"})
        .Tooltip(
            "Texture filtering mode: linear (smooth/anisotropic) or nearest "
            "(crisp pixel art)");
    r.Field("render_texture", render_texture, "RenderTexture");
  }
};

struct PhysicsMaterialAsset {
  float friction = 0.2f;
  float restitution = 0.0f;

  void Reflect(Reflector& r) {
    r.Field("friction", friction);
    r.Field("restitution", restitution).Tooltip("Bounciness, 0 to 1");
  }
};

enum class TonemapMode { kNone, kNeutral, kAces, kAgx, kAgxPunchy };

/**
 * @brief Post-processing values (a URP Volume Profile's overrides)
 */
struct PostProcessProfile {
  TonemapMode tonemap = TonemapMode::kNone;
  float exposure = 1.0f;
  // Adapts to how bright the view is, as eyes and cameras do.
  bool auto_exposure = true;
  float auto_exposure_strength = 0.75f;
  float auto_exposure_min_ev = -2.0f;
  float auto_exposure_max_ev = 4.0f;
  float auto_exposure_speed_up = 1.6f;
  float auto_exposure_speed_down = 2.8f;
  float color_contrast = 1.0f;
  float color_saturation = 1.0f;
  float color_temperature = 0.0f;
  float bloom_intensity = 0.0f;
  float bloom_threshold = 1.0f;
  float bloom_highlight = 1000.0f;
  float bloom_scatter = 0.7f;
  float vignette_intensity = 0.0f;
  float vignette_smoothness = 0.2f;
  glm::vec2 vignette_center = glm::vec2(0.5f);
  glm::vec4 color_shadows = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
  glm::vec4 color_midtones = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
  glm::vec4 color_highlights = glm::vec4(1.0f, 1.0f, 1.0f, 0.0f);
  AssetRef color_lut;
  float color_lut_strength = 1.0f;
  float chromatic_aberration = 0.0f;
  float film_grain = 0.0f;
  float lens_flare = 0.0f;
  float motion_blur = 0.0f;
  bool depth_of_field = false;
  float focus_distance = 10.0f;
  float aperture = 5.6f;
  // Screen-space ambient occlusion, darkening only indirect light.
  float ambient_occlusion = 0.8f;
  float ao_radius = 0.5f;
  bool ao_bent_normals = false;
  // Native-only lighting upgrades (opt-in; skipped automatically on WebGL2).
  bool contact_shadows = true;
  bool ssct_enabled = false;
  float ssct_intensity = 0.7f;
  bool high_quality_ao = false;
  // Light that bounces between things on screen, finer than the baked light and
  // also off what moves.
  bool screen_space_gi = true;
  float screen_space_gi_intensity = 1.0f;
  // Atmospheric height fog (works on Metal, Vulkan, and WebGL2).
  bool fog_enabled = false;
  float fog_distance = 25.0f;
  float fog_density = 0.015f;
  float fog_height = 0.0f;
  float fog_height_falloff = 0.25f;
  glm::vec4 fog_color = glm::vec4(0.72f, 0.78f, 0.88f, 1.0f);
  bool fog_color_from_ibl = true;
  float fog_in_scattering_start = 12.0f;
  float fog_in_scattering_size = 24.0f;
  float fog_max_opacity = 0.65f;
  // Baked light bounces and sky visibility.
  bool gi_enabled = true;
  float gi_intensity = 1.0f;
  float gi_sky_occlusion = 1.0f;
  // Procedural physical sky (opt-in) & skybox IBL yaw alignment (degrees around
  // Y).
  bool procedural_sky = false;
  float skybox_rotation = 0.0f;
  // Mirror and glossy surfaces reflect the rendered scene by marching
  // the depth buffer; whatever is off screen comes from the IBL.
  bool screen_space_reflections = true;
  float reflection_distance = 14.0f;
  float reflection_thickness = 0.18f;
  // Filters shadow edges over a few texels instead of leaving them crisp.
  bool soft_shadows = true;

  void Reflect(Reflector& r) {
    r.Enum("tonemap", tonemap,
           {"none", "neutral", "aces", "agx", "agx_punchy"});
    r.Field("exposure", exposure)
        .Tooltip("Multiplies the scene before tonemapping");
    r.Field("auto_exposure", auto_exposure)
        .Tooltip(
            "Brighten dark views and darken bright ones, on top of exposure");
    r.Field("auto_exposure_strength", auto_exposure_strength)
        .Tooltip(
            "How fully auto exposure evens out brightness (0 to 1); below 1, "
            "dark places still look dark");
    r.Field("auto_exposure_min_ev", auto_exposure_min_ev)
        .Tooltip("The most auto exposure darkens, in stops (negative)");
    r.Field("auto_exposure_max_ev", auto_exposure_max_ev)
        .Tooltip("The most auto exposure brightens, in stops");
    r.Field("auto_exposure_speed_up", auto_exposure_speed_up)
        .Tooltip("Stops per second when brightening into the dark");
    r.Field("auto_exposure_speed_down", auto_exposure_speed_down)
        .Tooltip("Stops per second when darkening into the light");
    r.Field("color_contrast", color_contrast)
        .Tooltip("Filmic contrast multiplier (1.0 = neutral)");
    r.Field("color_saturation", color_saturation)
        .Tooltip("Color saturation multiplier (1.0 = neutral)");
    r.Field("color_temperature", color_temperature)
        .Tooltip("White-balance shift [-1 = cool, 0 = neutral, +1 = warm]");
    r.Field("bloom_intensity", bloom_intensity).Tooltip("0 turns bloom off");
    r.Field("bloom_threshold", bloom_threshold)
        .Tooltip(
            "Only colors brighter than this glow, easing in around it; 0 lets "
            "everything glow a little");
    r.Field("bloom_highlight", bloom_highlight)
        .Tooltip(
            "Brightest value fed to bloom (clamped to 10 or more); "
            "lower values compress highlights and reduce bloom");
    r.Field("bloom_scatter", bloom_scatter)
        .Tooltip("How far the glow spreads, 0 to 1");
    r.Field("vignette_intensity", vignette_intensity)
        .Tooltip("0 turns the vignette off");
    r.Field("vignette_smoothness", vignette_smoothness);
    r.Field("vignette_center", vignette_center);
    r.Field("color_shadows", color_shadows)
        .Tooltip("Tint of dark tones (.rgb) and how much brighter (.a)");
    r.Field("color_midtones", color_midtones)
        .Tooltip("Tint of middle tones (.rgb) and how much brighter (.a)");
    r.Field("color_highlights", color_highlights)
        .Tooltip("Tint of bright tones (.rgb) and how much brighter (.a)");
    r.Field("color_lut", color_lut, "LUT")
        .Tooltip("Adobe .cube 3D look-up table applied to the final colors");
    r.Field("color_lut_strength", color_lut_strength)
        .Tooltip("How much of the look-up table to apply (0 to 1)");
    r.Field("chromatic_aberration", chromatic_aberration)
        .Tooltip("Color fringes toward the edges of the view (0 to 1)");
    r.Field("film_grain", film_grain).Tooltip("Grain of film stock (0 to 1)");
    r.Field("lens_flare", lens_flare)
        .Tooltip("Ghosts and a halo of whatever blooms; needs bloom");
    r.Field("motion_blur", motion_blur)
        .Tooltip(
            "(Deferred only) Share of the frame the shutter is open; 0 turns "
            "it "
            "off. Needs TAA");
    r.Field("depth_of_field", depth_of_field)
        .Tooltip("(Deferred only) Blur what is out of focus, as a camera does");
    r.Field("focus_distance", focus_distance)
        .Tooltip("Meters from the camera to what is in focus");
    r.Field("aperture", aperture).Tooltip("F-stop: 1.4 blurs a lot, 16 hardly");
    r.Field("ambient_occlusion", ambient_occlusion)
        .Tooltip(
            "Darkens indirect light in creases and contact areas; 0 turns it "
            "off");
    r.Field("ao_radius", ao_radius)
        .Tooltip("World-space reach of the occlusion");
    r.Field("ao_bent_normals", ao_bent_normals)
        .Tooltip(
            "Computes GTAO bent normals for directional indirect lighting "
            "and specular occlusion");
    r.Field("contact_shadows", contact_shadows)
        .Tooltip(
            "(Native only; skipped on Web) Screen-space contact shadows for "
            "fine detail like cobblestones, bollards, and foliage");
    r.Field("ssct_enabled", ssct_enabled)
        .Tooltip(
            "(Native only; skipped on Web) Screen-space cone-traced "
            "directional micro-shadows aligned to the sun");
    r.Field("ssct_intensity", ssct_intensity)
        .Tooltip("(Native only) Strength of SSCT directional micro-shadows");
    r.Field("screen_space_gi", screen_space_gi)
        .Tooltip(
            "(Deferred renderer) Light bounces between things on screen, on "
            "top "
            "of the baked light");
    r.Field("screen_space_gi_intensity", screen_space_gi_intensity)
        .Tooltip("Strength of the light bouncing between things on screen");
    r.Field("high_quality_ao", high_quality_ao)
        .Tooltip(
            "(Native only; skipped on Web) Higher-quality GTAO sampling and "
            "bilateral upsampling");
    r.Field("fog_enabled", fog_enabled)
        .Tooltip("Enable atmospheric height/distance fog");
    r.Field("fog_distance", fog_distance)
        .Tooltip("Distance from camera (meters) where fog starts");
    r.Field("fog_density", fog_density)
        .Tooltip("Fog extinction density (higher = thicker fog)");
    r.Field("fog_height", fog_height)
        .Tooltip("World-space altitude of the fog floor (meters)");
    r.Field("fog_height_falloff", fog_height_falloff)
        .Tooltip("How quickly fog thins with altitude (0 = uniform)");
    r.Field("fog_color", fog_color)
        .Tooltip(
            "Fog in-scattering tint (multiplies IBL when color from IBL "
            "is enabled)");
    r.Field("fog_color_from_ibl", fog_color_from_ibl)
        .Tooltip("Sample skybox/IBL color for physically consistent fog");
    r.Field("fog_in_scattering_start", fog_in_scattering_start)
        .Tooltip(
            "Distance (meters) where directional sun in-scattering begins");
    r.Field("fog_in_scattering_size", fog_in_scattering_size)
        .Tooltip(
            "Size of directional sun haze in fog (0 = off, ~10-40 = natural "
            "aerial glow)");
    r.Field("fog_max_opacity", fog_max_opacity)
        .Tooltip("The most the fog hides of distant views and the sky [0..1]");
    r.Field("gi_enabled", gi_enabled)
        .Tooltip(
            "Enable 3D multi-bounce SH indirect lighting & raytraced sky "
            "occlusion");
    r.Field("gi_intensity", gi_intensity)
        .Tooltip("Strength multiplier for indirect multi-bounce GI");
    r.Field("gi_sky_occlusion", gi_sky_occlusion)
        .Tooltip(
            "How strongly overhangs and interiors block global sky ambient "
            "[0..1]");
    r.Field("procedural_sky", procedural_sky)
        .Tooltip(
            "Generate a sun-aligned physical Rayleigh+Mie sky when no skybox "
            "texture is set");
    r.Field("skybox_rotation", skybox_rotation)
        .Tooltip("Rotate skybox image-based light around Y (degrees)");
    r.Field("screen_space_reflections", screen_space_reflections)
        .Tooltip(
            "Mirror and glossy surfaces reflect the rendered scene; what is "
            "off screen comes from the skybox IBL");
    r.Field("reflection_distance", reflection_distance)
        .Tooltip("World-space reach of the reflection rays");
    r.Field("reflection_thickness", reflection_thickness)
        .Tooltip("Ray thickness; raise it for thicker geometry");
    r.Field("soft_shadows", soft_shadows)
        .Tooltip("Smooths shadow edges; off leaves them crisp");
  }
};

/**
 * @brief Applies a PostProcessProfile to the cameras (a global URP Volume)
 */
struct PostProcessVolume {
  AssetRef profile;
  float weight = 1.0f;

  void Reflect(Reflector& r) {
    r.Field("profile", profile, "PostProcessProfile");
    r.Field("weight", weight)
        .Tooltip("0 to 1; below 0.5 the volume is ignored");
  }
};

/**
 * @brief A texture a camera draws into (Unity's RenderTexture asset)
 */
struct RenderTextureAsset {
  int width = 1024;
  int height = 1024;

  void Reflect(Reflector& r) {
    r.Field("width", width);
    r.Field("height", height);
  }
};

/**
 * @brief Points the renderer at a texture owned by the scene, so entities can
 * share one image without each holding a Texture2D copy
 */
struct TextureRef {
  Texture2D* texture = nullptr;
};

}  // namespace Mercury

#endif  // MERCURY_COMPONENTS_COMPONENTS_H
