// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Pure-Rust Scene Viewport math, camera controller, transform gizmos, scene
//! picking, and GPU-ready 2D overlay batch builder using `glam`.
//!
//! Direct port of `editor/scene_view.cc`, `editor/editor_scene.h` (view/gizmo
//! state), `editor/overlay_canvas.h`, `editor/ffi/mercury_editor_ffi.cc`
//! (`FfiOverlayCanvas`), and `editor/rpc/tools/spatial_capture.cc` (presets).
//!
//! Coordinate & clip-space conventions (matching Mercury Engine + GLM with
//! `GLM_FORCE_DEPTH_ZERO_TO_ONE=1`):
//! - Right-handed world space: `+X` right, `+Y` up, `-Z` forward.
//! - Projection NDC depth is `[0, 1]` (`Mat4::perspective_rh` /
//!   `Mat4::orthographic_rh`).
//! - Screen coordinates have origin `(0, 0)` at top-left, `+X` right, `+Y` down.
//! - Euler angles are stored in degrees `(pitch_x, yaw_y, roll_z)` matching
//!   `Transform::EulerToQuat` / `Transform::QuatToEuler` (GLM intrinsic `ZYX`).

use std::f32::consts::{PI, TAU};

use glam::camera::rh::{proj::directx as proj_rh_zo, view as view_rh};
use glam::{IVec3, Mat4, Quat, Vec2, Vec3, Vec4};
use serde::{Deserialize, Serialize};

// ---------------------------------------------------------------- Constants ---

/// Default vertical field of view in degrees for the 3D editor camera.
pub const EDITOR_FOV_DEG: f32 = 60.0;
/// Screen-space pick threshold in pixels for markers/planes/camera frames.
pub const PICK_RADIUS_PIXELS: f32 = 7.0;
/// Screen-space length in pixels of Move and Scale axis handles.
pub const HANDLE_PIXELS: f32 = 85.0;
/// Screen-space radius in pixels of Rotate gizmo rings.
pub const RING_PIXELS: f32 = 70.0;
/// Screen-space hit-test threshold in pixels for axis lines and rotation rings.
pub const HANDLE_HIT_PIXELS: f32 = 7.0;
/// Half-extent in pixels of the center handle hit square.
pub const CENTER_HANDLE_HALF_EXTENT_PX: f32 = 10.0;
/// Inner fractional offset along axes for Move plane-drag quads.
pub const PLANE_INNER: f32 = 0.2;
/// Outer fractional offset along axes for Move plane-drag quads.
pub const PLANE_OUTER: f32 = 0.45;
/// Default fallback aspect ratio when viewport height is zero.
pub const DEFAULT_GAME_ASPECT: f32 = 16.0 / 9.0;

/// Raw handle id for the center handle (matches C++ `kCenterHandle`).
pub const RAW_CENTER_HANDLE: i32 = 3;
/// Base raw handle id for plane handles (matches C++ `kPlaneHandle`).
pub const RAW_PLANE_HANDLE: i32 = 4;

/// Navigation bitmask: fly forward (`W`, active while RMB held).
pub const FLY_W: i32 = 1 << 0;
/// Navigation bitmask: fly backward (`S`, active while RMB held).
pub const FLY_S: i32 = 1 << 1;
/// Navigation bitmask: strafe right (`D`, active while RMB held).
pub const FLY_D: i32 = 1 << 2;
/// Navigation bitmask: strafe left (`A`, active while RMB held).
pub const FLY_A: i32 = 1 << 3;
/// Navigation bitmask: fly up (`E`, active while RMB held).
pub const FLY_E: i32 = 1 << 4;
/// Navigation bitmask: fly down (`Q`, active while RMB held).
pub const FLY_Q: i32 = 1 << 5;
/// Combined bitmask for all RMB-gated WASD/QE fly keys.
pub const FLY_MASK: i32 = FLY_W | FLY_S | FLY_D | FLY_A | FLY_E | FLY_Q;
/// Navigation bitmask: Up arrow key.
pub const NAV_UP: i32 = 1 << 6;
/// Navigation bitmask: Down arrow key.
pub const NAV_DOWN: i32 = 1 << 7;
/// Navigation bitmask: Left arrow key.
pub const NAV_LEFT: i32 = 1 << 8;
/// Navigation bitmask: Right arrow key.
pub const NAV_RIGHT: i32 = 1 << 9;

/// Overlay command kind constants matching `MeOverlayCmd` (`ME_OVERLAY_*`).
pub const OVERLAY_LINE: u32 = 0;
pub const OVERLAY_CIRCLE: u32 = 1;
pub const OVERLAY_CIRCLE_FILLED: u32 = 2;
pub const OVERLAY_RECT: u32 = 3;
pub const OVERLAY_RECT_FILLED: u32 = 4;
pub const OVERLAY_QUAD: u32 = 5;
pub const OVERLAY_QUAD_FILLED: u32 = 6;
pub const OVERLAY_TRIANGLE_FILLED: u32 = 7;
pub const OVERLAY_TEXT: u32 = 8;

/// World unit basis axes `[X, Y, Z]`.
pub const WORLD_AXES: [Vec3; 3] = [Vec3::X, Vec3::Y, Vec3::Z];

// ------------------------------------------------------------- Math helpers ---

/// Convert Euler angles in degrees `(pitch_x, yaw_y, roll_z)` into a unit
/// quaternion matching `Mercury::Transform::EulerToQuat` (`glm::quat(radians)`).
#[inline]
pub fn euler_deg_to_quat(degrees: Vec3) -> Quat {
    let half = degrees * (PI / 360.0);
    let (sx, cx) = half.x.sin_cos();
    let (sy, cy) = half.y.sin_cos();
    let (sz, cz) = half.z.sin_cos();

    let w = cx * cy * cz + sx * sy * sz;
    let x = sx * cy * cz - cx * sy * sz;
    let y = cx * sy * cz + sx * cy * sz;
    let z = cx * cy * sz - sx * sy * cz;
    Quat::from_xyzw(x, y, z, w).normalize()
}

/// Convert a quaternion into Euler angles in degrees `(pitch_x, yaw_y, roll_z)`
/// matching `Mercury::Transform::QuatToEuler` (`glm::degrees(glm::eulerAngles)`).
#[inline]
pub fn quat_to_euler_deg(rotation: Quat) -> Vec3 {
    let q = rotation.normalize();
    let eps = f32::EPSILON;

    // pitch (about X)
    let py = 2.0 * (q.y * q.z + q.w * q.x);
    let px = q.w * q.w - q.x * q.x - q.y * q.y + q.z * q.z;
    let pitch = if px.abs() <= eps && py.abs() <= eps {
        2.0 * q.x.atan2(q.w)
    } else {
        py.atan2(px)
    };

    // yaw (about Y)
    let yaw = (-2.0 * (q.x * q.z - q.w * q.y)).clamp(-1.0, 1.0).asin();

    // roll (about Z)
    let ry = 2.0 * (q.x * q.y + q.w * q.z);
    let rx = q.w * q.w + q.x * q.x - q.y * q.y - q.z * q.z;
    let roll = if rx.abs() <= eps && ry.abs() <= eps {
        0.0
    } else {
        ry.atan2(rx)
    };

    let mut deg = Vec3::new(pitch.to_degrees(), yaw.to_degrees(), roll.to_degrees());
    if deg.x.abs() < 1e-4 {
        deg.x = 0.0;
    }
    if deg.y.abs() < 1e-4 {
        deg.y = 0.0;
    }
    if deg.z.abs() < 1e-4 {
        deg.z = 0.0;
    }
    deg
}

/// Euclidean distance from 2D point `p` to line segment `[a, b]`.
#[inline]
pub fn distance_to_segment_2d(p: Vec2, a: Vec2, b: Vec2) -> f32 {
    let ab = b - a;
    let denom = ab.length_squared().max(1e-6);
    let t = ((p - a).dot(ab) / denom).clamp(0.0, 1.0);
    (p - (a + ab * t)).length()
}

/// Slab test for ray vs axis-aligned bounding box `[min, max]`.
/// Returns the nearest non-negative ray parameter `t` on hit.
pub fn ray_box_intersect(origin: Vec3, direction: Vec3, min: Vec3, max: Vec3) -> Option<f32> {
    let mut t_min = 0.0f32;
    let mut t_max = f32::MAX;
    for i in 0..3 {
        let dir = direction[i];
        let orig = origin[i];
        if dir.abs() < 1e-9 {
            if orig < min[i] || orig > max[i] {
                return None;
            }
            continue;
        }
        let mut t1 = (min[i] - orig) / dir;
        let mut t2 = (max[i] - orig) / dir;
        if t1 > t2 {
            std::mem::swap(&mut t1, &mut t2);
        }
        t_min = t_min.max(t1);
        t_max = t_max.min(t2);
        if t_min > t_max {
            return None;
        }
    }
    Some(t_min)
}

/// Signed parameter along line `(origin, direction)` closest to `(ray_origin, ray_direction)`.
pub fn closest_on_line(
    origin: Vec3,
    direction: Vec3,
    ray_origin: Vec3,
    ray_direction: Vec3,
) -> f32 {
    let w = origin - ray_origin;
    let a = direction.dot(direction);
    let b = direction.dot(ray_direction);
    let c = ray_direction.dot(ray_direction);
    let d = direction.dot(w);
    let e = ray_direction.dot(w);
    let denom = a * c - b * b;
    if denom.abs() < 1e-9 {
        return 0.0;
    }
    (b * e - c * d) / denom
}

/// Intersect ray `(ray_origin, ray_direction)` with plane `(point, normal)`.
/// Returns `None` if parallel or behind the ray origin (`t < 0`).
pub fn ray_plane_intersect(
    ray_origin: Vec3,
    ray_direction: Vec3,
    point: Vec3,
    normal: Vec3,
) -> Option<Vec3> {
    let denom = normal.dot(ray_direction);
    if denom.abs() < 1e-6 {
        return None;
    }
    let t = (point - ray_origin).dot(normal) / denom;
    if t < 0.0 {
        return None;
    }
    Some(ray_origin + ray_direction * t)
}

/// Construct an orthonormal basis `(u, v)` perpendicular to `axis`.
pub fn orthonormal_basis(axis: Vec3) -> (Vec3, Vec3) {
    let axis = axis.normalize_or(Vec3::Z);
    let helper = if axis.y.abs() < 0.9 { Vec3::Y } else { Vec3::X };
    let u = helper.cross(axis).normalize();
    let v = axis.cross(u);
    (u, v)
}

/// Convex-quad point-in-polygon test in 2D (order-agnostic winding).
pub fn inside_quad_2d(p: Vec2, quad: [Vec2; 4]) -> bool {
    let mut sign = 0.0f32;
    for i in 0..4 {
        let a = quad[i];
        let b = quad[(i + 1) % 4];
        let cross = (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
        if cross == 0.0 {
            continue;
        }
        if sign != 0.0 && (cross > 0.0) != (sign > 0.0) {
            return false;
        }
        sign = cross;
    }
    sign != 0.0
}

/// Wrap an angle in radians into `[-PI, PI]`.
#[inline]
pub fn wrap_angle(mut radians: f32) -> f32 {
    while radians > PI {
        radians -= TAU;
    }
    while radians < -PI {
        radians += TAU;
    }
    radians
}

/// Wrap an angle in degrees into `[-180, 180]`.
#[inline]
pub fn wrap_angle_deg(mut degrees: f32) -> f32 {
    while degrees > 180.0 {
        degrees -= 360.0;
    }
    while degrees < -180.0 {
        degrees += 360.0;
    }
    degrees
}

/// Round each component of `value` to the nearest multiple of `step`, avoiding
/// `-0.0` and decimal representation drift for fractional steps (`step < 1.0`).
#[inline]
pub fn round_step_vec3(value: Vec3, step: f32) -> Vec3 {
    if step <= 0.0 {
        return value;
    }
    let r = if step < 1.0 {
        let per_unit = (1.0 / step).round();
        (value * per_unit).round() / per_unit
    } else {
        (value / step).round() * step
    };
    // Eliminate -0.0
    Vec3::new(
        if r.x == 0.0 { 0.0 } else { r.x },
        if r.y == 0.0 { 0.0 } else { r.y },
        if r.z == 0.0 { 0.0 } else { r.z },
    )
}

/// Round scalar `value` to the nearest multiple of `step`.
#[inline]
pub fn round_step(value: f32, step: f32) -> f32 {
    round_step_vec3(Vec3::splat(value), step).x
}

// ------------------------------------------------------------- Ray & Bounds ---

/// 3D ray with world-space origin and normalized direction.
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct Ray {
    pub origin: Vec3,
    pub direction: Vec3,
}

impl Ray {
    #[inline]
    pub fn new(origin: Vec3, direction: Vec3) -> Self {
        Self {
            origin,
            direction: direction.normalize_or(Vec3::NEG_Z),
        }
    }

    /// Evaluate a point `t` units along the ray.
    #[inline]
    pub fn at(&self, t: f32) -> Vec3 {
        self.origin + self.direction * t
    }
}

/// Axis-aligned bounding box in 3D space.
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct Aabb {
    pub min: Vec3,
    pub max: Vec3,
}

impl Aabb {
    /// Create an empty/inverted AABB suitable for incremental expansion.
    pub const EMPTY: Self = Self {
        min: Vec3::splat(f32::MAX),
        max: Vec3::splat(f32::MIN),
    };

    #[inline]
    pub fn new(min: Vec3, max: Vec3) -> Self {
        Self { min, max }
    }

    #[inline]
    pub fn from_center_half_extents(center: Vec3, half_extents: Vec3) -> Self {
        let h = half_extents.abs();
        Self {
            min: center - h,
            max: center + h,
        }
    }

    #[inline]
    pub fn is_valid(&self) -> bool {
        self.min.x <= self.max.x && self.min.y <= self.max.y && self.min.z <= self.max.z
    }

    #[inline]
    pub fn center(&self) -> Vec3 {
        (self.min + self.max) * 0.5
    }

    #[inline]
    pub fn size(&self) -> Vec3 {
        (self.max - self.min).max(Vec3::ZERO)
    }

    #[inline]
    pub fn half_extents(&self) -> Vec3 {
        self.size() * 0.5
    }

    /// Bounding sphere radius from the box center to any corner.
    #[inline]
    pub fn radius(&self) -> f32 {
        (self.max - self.min).length() * 0.5
    }

    #[inline]
    pub fn expand_point(&mut self, p: Vec3) {
        self.min = self.min.min(p);
        self.max = self.max.max(p);
    }

    #[inline]
    pub fn union(&self, other: Self) -> Self {
        if !self.is_valid() {
            return other;
        }
        if !other.is_valid() {
            return *self;
        }
        Self {
            min: self.min.min(other.min),
            max: self.max.max(other.max),
        }
    }

    /// Transform all 8 corners by `model` and wrap them in a world-space AABB.
    pub fn transformed(&self, model: Mat4) -> Self {
        let mut out = Self::EMPTY;
        for i in 0..8 {
            let corner = Vec3::new(
                if i & 1 != 0 { self.max.x } else { self.min.x },
                if i & 2 != 0 { self.max.y } else { self.min.y },
                if i & 4 != 0 { self.max.z } else { self.min.z },
            );
            out.expand_point(model.transform_point3(corner));
        }
        out
    }
}

/// Oriented local bounds plus its world-space axis-aligned bounding box
/// (mirrors `EditorScene::NodeWorldBounds`).
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct NodeWorldBounds {
    pub model: Mat4,
    pub local_min: Vec3,
    pub local_max: Vec3,
    pub world_min: Vec3,
    pub world_max: Vec3,
}

impl NodeWorldBounds {
    pub fn from_model_and_local(model: Mat4, local_min: Vec3, local_max: Vec3) -> Self {
        let world = Aabb::new(local_min, local_max).transformed(model);
        Self {
            model,
            local_min,
            local_max,
            world_min: world.min,
            world_max: world.max,
        }
    }

    #[inline]
    pub fn world_aabb(&self) -> Aabb {
        Aabb::new(self.world_min, self.world_max)
    }
}

// -------------------------------------------------- ViewState & CameraPreset ---

/// Standard editor viewport camera presets (mirrors `spatial_capture.cc` and
/// common 3D axis views).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum CameraPreset {
    Perspective,
    Isometric,
    Top,
    TopDown,
    Bottom,
    Front,
    Back,
    Right,
    Left,
    View2D,
}

impl CameraPreset {
    /// Parse a preset name (case-insensitive) such as `"perspective"`,
    /// `"isometric"`, `"top"`, `"top_down"`, `"bottom"`, `"front"`, `"back"`,
    /// `"right"`, `"left"`, or `"2d"`.
    pub fn from_name(name: &str) -> Option<Self> {
        match name.trim().to_ascii_lowercase().as_str() {
            "perspective" | "persp" => Some(Self::Perspective),
            "isometric" | "iso" => Some(Self::Isometric),
            "top" => Some(Self::Top),
            "top_down" | "topdown" => Some(Self::TopDown),
            "bottom" => Some(Self::Bottom),
            "front" => Some(Self::Front),
            "back" => Some(Self::Back),
            "right" => Some(Self::Right),
            "left" => Some(Self::Left),
            "2d" | "view_2d" => Some(Self::View2D),
            _ => None,
        }
    }
}

/// Complete Scene-viewport camera state (mirrors `EditorScene::ViewState` with
/// explicit projection parameters and derived eye position).
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct ViewState {
    pub view_2d: bool,
    pub orthographic: bool,
    pub position: Vec3,
    pub yaw: f32,
    pub pitch: f32,
    pub target: Vec3,
    pub distance: f32,
    pub fov_y_deg: f32,
    pub near: f32,
    pub far: f32,
    pub ortho_size: f32,
    pub viewport_size: Vec2,
}

impl Default for ViewState {
    fn default() -> Self {
        Self::new_3d(Vec2::new(1280.0, 720.0))
    }
}

impl ViewState {
    /// Create a default 3D perspective camera (yaw 35°, pitch -25°, distance 12).
    pub fn new_3d(viewport_size: Vec2) -> Self {
        let mut state = Self {
            view_2d: false,
            orthographic: false,
            position: Vec3::ZERO,
            yaw: 35.0,
            pitch: -25.0,
            target: Vec3::ZERO,
            distance: 12.0,
            fov_y_deg: EDITOR_FOV_DEG,
            near: 0.024,
            far: 2000.0,
            ortho_size: 10.0,
            viewport_size: viewport_size.max(Vec2::ONE),
        };
        state.sync_clip_planes();
        state.sync_position();
        state
    }

    /// Create a default 2D editor camera (looking down `-Z`, distance 120).
    pub fn new_2d(viewport_size: Vec2) -> Self {
        let mut state = Self {
            view_2d: true,
            orthographic: false,
            position: Vec3::new(0.0, 0.0, 120.0),
            yaw: 35.0,
            pitch: -25.0,
            target: Vec3::ZERO,
            distance: 120.0,
            fov_y_deg: EDITOR_FOV_DEG,
            near: 0.24,
            far: 2400.0,
            ortho_size: 10.0,
            viewport_size: viewport_size.max(Vec2::ONE),
        };
        state.sync_clip_planes();
        state.sync_position();
        state
    }

    /// Update viewport dimensions (clamped to at least 1×1).
    pub fn set_viewport_size(&mut self, size: Vec2) {
        self.viewport_size = size.max(Vec2::ONE);
    }

    /// Switch between 2D and 3D camera modes (matches `EditorScene::SetView2D`).
    pub fn set_view_2d(&mut self, view_2d: bool) {
        if self.view_2d == view_2d {
            return;
        }
        self.view_2d = view_2d;
        if self.view_2d {
            self.target.z = 0.0;
        } else {
            self.yaw = 35.0;
            self.pitch = -25.0;
        }
        self.sync_clip_planes();
        self.sync_position();
    }

    /// Recompute `near` and `far` clip planes from `distance` using the C++
    /// `UpdateEditorCamera` heuristic.
    pub fn sync_clip_planes(&mut self) {
        self.distance = self.distance.max(0.01);
        self.ortho_size = self.ortho_size.max(0.01);
        self.near = (self.distance * 0.002).clamp(0.01, 1.0);
        self.far = (self.distance * 20.0).max(2000.0);
    }

    /// Recompute cached `position` from `target`, `yaw`, `pitch`, and `distance`.
    #[inline]
    pub fn sync_position(&mut self) {
        self.position = self.camera_position();
    }

    /// Set the camera eye position directly while preserving view orientation
    /// and orbit `distance` (updates `target` accordingly).
    pub fn set_position(&mut self, position: Vec3) {
        self.position = position;
        self.target = position + self.forward() * self.distance.max(0.01);
    }

    /// Camera orientation quaternion in world space.
    #[inline]
    pub fn orientation(&self) -> Quat {
        if self.view_2d {
            Quat::IDENTITY
        } else {
            euler_deg_to_quat(Vec3::new(self.pitch, self.yaw, 0.0))
        }
    }

    /// Unit forward vector the camera is looking along.
    #[inline]
    pub fn forward(&self) -> Vec3 {
        if self.view_2d {
            Vec3::NEG_Z
        } else {
            self.orientation() * Vec3::NEG_Z
        }
    }

    /// Unit right vector of the camera basis.
    #[inline]
    pub fn right(&self) -> Vec3 {
        self.orientation() * Vec3::X
    }

    /// Unit up vector of the camera basis (`use_object_rotation_ = true`).
    #[inline]
    pub fn up(&self) -> Vec3 {
        self.orientation() * Vec3::Y
    }

    /// World-space eye position computed from `target - forward * distance`.
    #[inline]
    pub fn camera_position(&self) -> Vec3 {
        self.target - self.forward() * self.distance
    }

    /// Viewport aspect ratio (`width / height`, falling back to `16/9`).
    #[inline]
    pub fn aspect(&self) -> f32 {
        if self.viewport_size.y > 0.0 {
            self.viewport_size.x.max(1.0) / self.viewport_size.y.max(1.0)
        } else {
            DEFAULT_GAME_ASPECT
        }
    }

    /// Right-handed view matrix matching `Mercury::Camera::GetView`.
    pub fn view_matrix(&self) -> Mat4 {
        let eye = self.camera_position();
        let fwd = self.forward();
        let up = self.up();
        view_rh::look_at_mat4(eye, eye + fwd, up)
    }

    /// Right-handed projection matrix with `[0, 1]` NDC depth matching
    /// `Mercury::Camera::GetProjection` (`GLM_FORCE_DEPTH_ZERO_TO_ONE=1`).
    pub fn projection_matrix(&self) -> Mat4 {
        let aspect = self.aspect();
        let near = self.near.max(1e-4);
        let far = self.far.max(near * 2.0);
        if self.orthographic {
            let half_h = self.ortho_size.max(0.01);
            let half_w = half_h * aspect;
            proj_rh_zo::orthographic(-half_w, half_w, -half_h, half_h, near, far)
        } else {
            let fov = self.fov_y_deg.clamp(1.0, 175.0).to_radians();
            proj_rh_zo::perspective(fov, aspect, near, far)
        }
    }

    /// Combined view-projection matrix (`projection * view`).
    #[inline]
    pub fn view_projection_matrix(&self) -> Mat4 {
        self.projection_matrix() * self.view_matrix()
    }

    /// Unproject a viewport pixel coordinate (top-left origin) into a world-space
    /// ray starting on the near plane (matches `EditorScene::ScreenRay`).
    pub fn screen_point_to_ray(&self, pixel: Vec2) -> Ray {
        let w = self.viewport_size.x.max(1.0);
        let h = self.viewport_size.y.max(1.0);
        let ndc_x = (pixel.x / w) * 2.0 - 1.0;
        let ndc_y = 1.0 - (pixel.y / h) * 2.0;

        let inv_vp = self.view_projection_matrix().inverse();
        let mut near_pt = inv_vp * Vec4::new(ndc_x, ndc_y, 0.0, 1.0);
        let mut far_pt = inv_vp * Vec4::new(ndc_x, ndc_y, 1.0, 1.0);
        if near_pt.w.abs() > 1e-7 {
            near_pt /= near_pt.w;
        }
        if far_pt.w.abs() > 1e-7 {
            far_pt /= far_pt.w;
        }
        let origin = near_pt.truncate();
        let direction = (far_pt.truncate() - origin).normalize_or(self.forward());
        Ray { origin, direction }
    }

    /// Project a world-space point into viewport pixel coordinates (top-left
    /// origin). Returns `None` if behind the camera (`clip.w <= 1e-6`).
    /// Matches `EditorScene::WorldToScreen`.
    pub fn project_world_to_screen(&self, world: Vec3) -> Option<Vec2> {
        let vp = self.view_projection_matrix();
        self.project_world_to_screen_with_vp(vp, world)
    }

    /// Project a world-space point using a precomputed view-projection matrix.
    #[inline]
    pub fn project_world_to_screen_with_vp(&self, vp: Mat4, world: Vec3) -> Option<Vec2> {
        let clip = vp * world.extend(1.0);
        if clip.w <= 1e-6 {
            return None;
        }
        let ndc = clip.truncate() / clip.w;
        let w = self.viewport_size.x.max(1.0);
        let h = self.viewport_size.y.max(1.0);
        Some(Vec2::new((ndc.x + 1.0) * 0.5 * w, (1.0 - ndc.y) * 0.5 * h))
    }

    /// World-space size corresponding to one vertical screen pixel at `point`.
    /// Matches `EditorScene::WorldPerPixel` in perspective and scales by
    /// `ortho_size` in orthographic mode.
    #[inline]
    pub fn world_per_pixel(&self, point: Vec3) -> f32 {
        let h = self.viewport_size.y.max(1.0);
        if self.orthographic {
            return 2.0 * self.ortho_size.max(0.01) / h;
        }
        let depth = (point - self.camera_position()).dot(self.forward()).max(1e-3);
        2.0 * depth * (self.fov_y_deg.to_radians() * 0.5).tan() / h
    }

    /// Frame the given world-space bounding box while keeping current camera
    /// orientation (mirrors `EditorScene::FrameSelected` and `spatial_capture.cc`).
    pub fn focus_bounds(&mut self, bounds: Aabb) {
        if !bounds.is_valid() {
            return;
        }
        let center = bounds.center();
        let radius = bounds.radius().max(0.05);

        if self.view_2d {
            self.target = Vec3::new(center.x, center.y, 0.0);
        } else if self.orthographic {
            self.target = center;
            self.ortho_size = (radius * 1.3).max(0.5);
            self.distance = (radius * 4.0).max(10.0);
        } else {
            self.target = center;
            let half_fov_sin = (self.fov_y_deg.to_radians() * 0.5).sin().max(1e-4);
            self.distance = (radius / half_fov_sin * 1.3).clamp(0.05, 100_000.0);
        }
        self.sync_clip_planes();
        self.sync_position();
    }

    /// Frame a 3D map given its optional aggregated non-helper bounds
    /// (matches `EditorScene::FrameMap` 3D branch).
    pub fn frame_map_3d(&mut self, bounds: Option<Aabb>) {
        self.view_2d = false;
        self.orthographic = false;
        self.yaw = 35.0;
        self.pitch = -25.0;
        match bounds {
            Some(b) if b.is_valid() => {
                self.target = b.center();
                self.distance = ((b.max - b.min).length() * 0.8).clamp(6.0, 10_000.0);
            }
            _ => {
                self.target = Vec3::ZERO;
                self.distance = 12.0;
            }
        }
        self.sync_clip_planes();
        self.sync_position();
    }

    /// Frame a 2D map given an optional camera center and `fit_height`
    /// (matches `EditorScene::FrameMap` 2D branch).
    pub fn frame_map_2d(&mut self, camera_center: Vec2, fit_height: f32) {
        self.view_2d = true;
        self.target = Vec3::new(camera_center.x, camera_center.y, 0.0);
        self.distance = if fit_height > 0.0 {
            fit_height * 1.15 * 0.5 / (self.fov_y_deg.to_radians() * 0.5).tan()
        } else {
            120.0
        };
        self.sync_clip_planes();
        self.sync_position();
    }

    /// Apply a standard camera preset, optionally framing `scene_bounds`.
    pub fn apply_preset(&mut self, preset: CameraPreset, scene_bounds: Option<Aabb>) {
        self.orthographic = false;
        match preset {
            CameraPreset::Perspective => {
                self.view_2d = false;
                self.yaw = 35.0;
                self.pitch = -25.0;
            }
            CameraPreset::Isometric => {
                self.view_2d = false;
                self.yaw = 35.0;
                self.pitch = -25.0;
            }
            CameraPreset::Top => {
                self.view_2d = false;
                self.orthographic = true;
                self.yaw = 0.0;
                self.pitch = -89.9;
                if let Some(b) = scene_bounds.filter(|b| b.is_valid()) {
                    self.target = b.center();
                    let ext = b.half_extents();
                    let half_span = ext.x.max(ext.z).max(1.0);
                    self.ortho_size = half_span * 1.25;
                    self.distance = (ext.y + half_span * 2.0).max(20.0);
                    self.sync_clip_planes();
                    self.sync_position();
                    return;
                } else {
                    self.ortho_size =
                        (self.distance * (self.fov_y_deg.to_radians() * 0.5).tan()).max(5.0);
                }
            }
            CameraPreset::TopDown => {
                self.view_2d = false;
                self.yaw = 0.0;
                self.pitch = -89.9;
            }
            CameraPreset::Bottom => {
                self.view_2d = false;
                self.orthographic = true;
                self.yaw = 0.0;
                self.pitch = 89.9;
            }
            CameraPreset::Front => {
                self.view_2d = false;
                self.yaw = 0.0;
                self.pitch = 0.0;
            }
            CameraPreset::Back => {
                self.view_2d = false;
                self.yaw = 180.0;
                self.pitch = 0.0;
            }
            CameraPreset::Right => {
                self.view_2d = false;
                self.yaw = 90.0;
                self.pitch = 0.0;
            }
            CameraPreset::Left => {
                self.view_2d = false;
                self.yaw = -90.0;
                self.pitch = 0.0;
            }
            CameraPreset::View2D => {
                self.view_2d = true;
                self.target.z = 0.0;
            }
        }
        if let Some(bounds) = scene_bounds.filter(|b| b.is_valid()) {
            self.focus_bounds(bounds);
        } else {
            self.sync_clip_planes();
            self.sync_position();
        }
    }

    /// Context-sensitive viewport control hint text (matches `EditorScene::GetHintText`).
    pub fn hint_text(&self) -> &'static str {
        if self.view_2d {
            "Drag handles: move   Ctrl: snap   Arrows/Right-drag: pan   Scroll: zoom   F: focus   W/E/R: move/rotate/scale"
        } else {
            "Right-drag (+WASDQE)/Arrows: move/look   Alt+drag: orbit   Middle-drag: pan   Scroll: zoom   F: focus   W/E/R: tools   X: local/global   Ctrl: snap"
        }
    }
}

// --------------------------------------------------------- CameraController ---

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
struct SmoothGoal {
    target: Vec3,
    distance: f32,
    yaw: f32,
    pitch: f32,
    ortho_size: f32,
    speed: f32,
}

/// Interactive editor camera controller supporting 3D orbit/pan/zoom/fly-WASDQE,
/// 2D pan/cursor-centered zoom, and exponential smooth camera transitions.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct CameraController {
    pub view: ViewState,
    pub is_orbiting: bool,
    pub orbit_sensitivity: f32,
    pub look_sensitivity: f32,
    pub zoom_factor_3d: f32,
    pub zoom_factor_2d: f32,
    pub fly_boost_multiplier: f32,
    pub pan_2d_boost_multiplier: f32,
    pub pitch_min_deg: f32,
    pub pitch_max_deg: f32,
    smooth_goal: Option<SmoothGoal>,
}

impl Default for CameraController {
    fn default() -> Self {
        Self::new(ViewState::default())
    }
}

impl CameraController {
    pub fn new(view: ViewState) -> Self {
        Self {
            view,
            is_orbiting: false,
            orbit_sensitivity: 0.3,
            look_sensitivity: 0.25,
            zoom_factor_3d: 0.85,
            zoom_factor_2d: 0.88,
            fly_boost_multiplier: 3.0,
            pan_2d_boost_multiplier: 2.5,
            pitch_min_deg: -89.0,
            pitch_max_deg: 89.0,
            smooth_goal: None,
        }
    }

    /// Cancel any in-flight smooth transition.
    pub fn cancel_transition(&mut self) {
        self.smooth_goal = None;
    }

    /// True if a smooth transition is currently running.
    #[inline]
    pub fn is_transitioning(&self) -> bool {
        self.smooth_goal.is_some()
    }

    /// Start orbiting (Alt+Left-drag in 3D).
    pub fn begin_orbit(&mut self) {
        if !self.view.view_2d {
            self.is_orbiting = true;
            self.cancel_transition();
        }
    }

    /// Stop orbiting.
    pub fn end_orbit(&mut self) {
        self.is_orbiting = false;
    }

    /// 3D orbit around `view.target` by pixel delta `(dx, dy)`.
    pub fn orbit(&mut self, mouse_delta: Vec2) -> bool {
        if self.view.view_2d || mouse_delta == Vec2::ZERO {
            return false;
        }
        self.cancel_transition();
        self.view.yaw -= mouse_delta.x * self.orbit_sensitivity;
        self.view.pitch = (self.view.pitch - mouse_delta.y * self.orbit_sensitivity)
            .clamp(self.pitch_min_deg, self.pitch_max_deg);
        self.view.sync_position();
        true
    }

    /// Pan camera target parallel to the view plane by pixel delta `(dx, dy)`.
    pub fn pan(&mut self, mouse_delta: Vec2) -> bool {
        if mouse_delta == Vec2::ZERO {
            return false;
        }
        self.cancel_transition();
        let right = self.view.right();
        let up = self.view.up();
        let wpp = self.view.world_per_pixel(self.view.target);
        self.view.target -= right * mouse_delta.x * wpp;
        self.view.target += up * mouse_delta.y * wpp;
        self.view.sync_position();
        true
    }

    /// Zoom camera by scroll wheel steps, keeping the cursor world point fixed
    /// on the `z = 0` plane in 2D mode (matches `EditorScene::OnViewportWheel`).
    pub fn zoom(&mut self, wheel_steps: f32, cursor_pixel: Vec2) -> bool {
        if wheel_steps == 0.0 {
            return false;
        }
        self.cancel_transition();
        if self.view.view_2d {
            let before = self.view.screen_point_to_ray(cursor_pixel);
            self.view.distance =
                (self.view.distance * self.zoom_factor_2d.powf(wheel_steps)).clamp(0.5, 20_000.0);
            self.view.sync_clip_planes();
            self.view.sync_position();
            let after = self.view.screen_point_to_ray(cursor_pixel);
            let a = ray_plane_intersect(before.origin, before.direction, Vec3::ZERO, Vec3::Z);
            let b = ray_plane_intersect(after.origin, after.direction, Vec3::ZERO, Vec3::Z);
            if let (Some(a), Some(b)) = (a, b) {
                self.view.target += a - b;
                self.view.target.z = 0.0;
            }
        } else if self.view.orthographic {
            self.view.ortho_size = (self.view.ortho_size * self.zoom_factor_3d.powf(wheel_steps))
                .clamp(0.05, 100_000.0);
        } else {
            self.view.distance =
                (self.view.distance * self.zoom_factor_3d.powf(wheel_steps)).clamp(0.05, 100_000.0);
        }
        self.view.sync_clip_planes();
        self.view.sync_position();
        true
    }

    /// Right-click mouse look in 3D: rotates in place around the eye position.
    pub fn fly_look(&mut self, mouse_delta: Vec2) -> bool {
        if self.view.view_2d || mouse_delta == Vec2::ZERO {
            return false;
        }
        self.cancel_transition();
        let eye = self.view.camera_position();
        self.view.yaw -= mouse_delta.x * self.look_sensitivity;
        self.view.pitch = (self.view.pitch - mouse_delta.y * self.look_sensitivity)
            .clamp(self.pitch_min_deg, self.pitch_max_deg);
        self.view.target = eye + self.view.forward() * self.view.distance;
        self.view.sync_position();
        true
    }

    /// Keyboard navigation step (arrows always active; WASD/QE active while
    /// `right_down`, Shift boosts speed). Matches `UpdateViewportNavigation`.
    pub fn fly_move(&mut self, nav_mask: i32, right_down: bool, shift_down: bool, dt: f32) -> bool {
        if nav_mask == 0 || dt <= 0.0 {
            return false;
        }
        let right = self.view.right();
        let up = self.view.up();

        if self.view.view_2d {
            let mut key_pan = Vec2::ZERO;
            if nav_mask & NAV_RIGHT != 0 {
                key_pan.x += 1.0;
            }
            if nav_mask & NAV_LEFT != 0 {
                key_pan.x -= 1.0;
            }
            if nav_mask & NAV_UP != 0 {
                key_pan.y += 1.0;
            }
            if nav_mask & NAV_DOWN != 0 {
                key_pan.y -= 1.0;
            }
            if right_down {
                if nav_mask & FLY_D != 0 {
                    key_pan.x += 1.0;
                }
                if nav_mask & FLY_A != 0 {
                    key_pan.x -= 1.0;
                }
                if nav_mask & FLY_W != 0 {
                    key_pan.y += 1.0;
                }
                if nav_mask & FLY_S != 0 {
                    key_pan.y -= 1.0;
                }
            }
            if key_pan == Vec2::ZERO {
                return false;
            }
            self.cancel_transition();
            let boost = if shift_down {
                self.pan_2d_boost_multiplier
            } else {
                1.0
            };
            let pan_speed = (self.view.distance * 0.85).max(12.0) * boost;
            let dir = key_pan.normalize();
            self.view.target += (right * dir.x + up * dir.y) * pan_speed * dt;
            self.view.sync_position();
            return true;
        }

        let fwd = self.view.forward();
        let mut mv = Vec3::ZERO;
        if nav_mask & NAV_UP != 0 {
            mv += fwd;
        }
        if nav_mask & NAV_DOWN != 0 {
            mv -= fwd;
        }
        if nav_mask & NAV_RIGHT != 0 {
            mv += right;
        }
        if nav_mask & NAV_LEFT != 0 {
            mv -= right;
        }
        if right_down {
            if nav_mask & FLY_W != 0 {
                mv += fwd;
            }
            if nav_mask & FLY_S != 0 {
                mv -= fwd;
            }
            if nav_mask & FLY_D != 0 {
                mv += right;
            }
            if nav_mask & FLY_A != 0 {
                mv -= right;
            }
            if nav_mask & FLY_E != 0 {
                mv += Vec3::Y;
            }
            if nav_mask & FLY_Q != 0 {
                mv -= Vec3::Y;
            }
        }
        if mv == Vec3::ZERO {
            return false;
        }
        self.cancel_transition();
        let boost = if shift_down {
            self.fly_boost_multiplier
        } else {
            1.0
        };
        let speed = self.view.distance.max(2.0) * boost;
        self.view.target += mv.normalize() * speed * dt;
        self.view.sync_position();
        true
    }

    /// Unified per-frame/per-event navigation entry point matching
    /// `EditorScene::UpdateViewportNavigation`.
    #[allow(clippy::too_many_arguments)]
    pub fn update_navigation(
        &mut self,
        mouse_delta: Vec2,
        left_down: bool,
        right_down: bool,
        middle_down: bool,
        wasdqe_mask: i32,
        shift_down: bool,
        dt: f32,
    ) -> bool {
        let mut changed = false;
        let do_pan = middle_down || (self.view.view_2d && right_down);
        if do_pan && mouse_delta != Vec2::ZERO {
            changed |= self.pan(mouse_delta);
        }
        if self.view.view_2d {
            changed |= self.fly_move(wasdqe_mask, right_down, shift_down, dt);
            return changed;
        }
        if right_down && mouse_delta != Vec2::ZERO {
            changed |= self.fly_look(mouse_delta);
        }
        changed |= self.fly_move(wasdqe_mask, right_down, shift_down, dt);
        if self.is_orbiting && left_down && mouse_delta != Vec2::ZERO {
            changed |= self.orbit(mouse_delta);
        }
        changed
    }

    /// Begin smoothly interpolating the camera toward `goal` with exponential
    /// decay rate `speed` (in 1/s, e.g. `10.0`).
    pub fn begin_smooth_transition(&mut self, goal: ViewState, speed: f32) {
        self.view.view_2d = goal.view_2d;
        self.view.orthographic = goal.orthographic;
        self.smooth_goal = Some(SmoothGoal {
            target: goal.target,
            distance: goal.distance.max(0.01),
            yaw: goal.yaw,
            pitch: goal.pitch.clamp(-89.9, 89.9),
            ortho_size: goal.ortho_size.max(0.01),
            speed: speed.max(0.1),
        });
    }

    /// Smoothly frame `bounds` over time.
    pub fn smooth_focus_bounds(&mut self, bounds: Aabb, speed: f32) {
        let mut goal = self.view;
        goal.focus_bounds(bounds);
        self.begin_smooth_transition(goal, speed);
    }

    /// Smoothly transition to a camera preset (optionally framing `bounds`).
    pub fn smooth_apply_preset(&mut self, preset: CameraPreset, bounds: Option<Aabb>, speed: f32) {
        let mut goal = self.view;
        goal.apply_preset(preset, bounds);
        self.begin_smooth_transition(goal, speed);
    }

    /// Advance active smooth interpolation by `dt` seconds. Returns `true` if
    /// the camera pose changed.
    pub fn tick_smooth(&mut self, dt: f32) -> bool {
        let Some(goal) = self.smooth_goal else {
            return false;
        };
        if dt <= 0.0 {
            return false;
        }
        let alpha = (1.0 - (-goal.speed * dt).exp()).clamp(0.0, 1.0);
        self.view.target = self.view.target.lerp(goal.target, alpha);
        self.view.distance = self.view.distance + (goal.distance - self.view.distance) * alpha;
        self.view.ortho_size =
            self.view.ortho_size + (goal.ortho_size - self.view.ortho_size) * alpha;
        let yaw_delta = wrap_angle_deg(goal.yaw - self.view.yaw);
        self.view.yaw += yaw_delta * alpha;
        self.view.pitch += (goal.pitch - self.view.pitch) * alpha;

        let done = (self.view.target - goal.target).length() < 1e-4
            && (self.view.distance - goal.distance).abs() < 1e-4
            && (self.view.ortho_size - goal.ortho_size).abs() < 1e-4
            && wrap_angle_deg(goal.yaw - self.view.yaw).abs() < 1e-3
            && (self.view.pitch - goal.pitch).abs() < 1e-3;
        if done {
            self.view.target = goal.target;
            self.view.distance = goal.distance;
            self.view.ortho_size = goal.ortho_size;
            self.view.yaw = goal.yaw;
            self.view.pitch = goal.pitch;
            self.smooth_goal = None;
        }
        self.view.sync_clip_planes();
        self.view.sync_position();
        true
    }
}

// --------------------------------------------------------- GizmoController ---

/// Active transform tool in the Scene viewport.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum GizmoTool {
    Select,
    #[default]
    Move,
    Rotate,
    Scale,
}

impl GizmoTool {
    /// Convert from legacy FFI tool index (`0=Move, 1=Rotate, 2=Scale`).
    pub fn from_ffi_index(idx: i32) -> Self {
        match idx {
            0 => Self::Move,
            1 => Self::Rotate,
            2 => Self::Scale,
            _ => Self::Select,
        }
    }
}

/// Coordinate space for Move and Rotate handles (Scale handles are always Local).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum GizmoSpace {
    #[default]
    Local,
    World,
}

impl GizmoSpace {
    #[inline]
    pub fn toggled(self) -> Self {
        match self {
            Self::Local => Self::World,
            Self::World => Self::Local,
        }
    }
}

/// Principal coordinate axis.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum GizmoAxis {
    X,
    Y,
    Z,
}

impl GizmoAxis {
    pub const ALL: [Self; 3] = [Self::X, Self::Y, Self::Z];

    #[inline]
    pub const fn index(self) -> usize {
        match self {
            Self::X => 0,
            Self::Y => 1,
            Self::Z => 2,
        }
    }

    #[inline]
    pub const fn from_index(idx: usize) -> Option<Self> {
        match idx {
            0 => Some(Self::X),
            1 => Some(Self::Y),
            2 => Some(Self::Z),
            _ => None,
        }
    }

    #[inline]
    pub const fn unit_vec(self) -> Vec3 {
        match self {
            Self::X => Vec3::X,
            Self::Y => Vec3::Y,
            Self::Z => Vec3::Z,
        }
    }
}

/// Dual-axis translation plane handle (identified by its fixed normal axis).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum GizmoPlane {
    /// Plane perpendicular to X (moves along Y and Z; C++ `kPlaneHandle + 0`).
    YZ,
    /// Plane perpendicular to Y (moves along X and Z; C++ `kPlaneHandle + 1`).
    XZ,
    /// Plane perpendicular to Z (moves along X and Y; C++ `kPlaneHandle + 2`).
    XY,
}

impl GizmoPlane {
    pub const ALL: [Self; 3] = [Self::YZ, Self::XZ, Self::XY];

    /// The axis perpendicular (fixed) to this plane.
    #[inline]
    pub const fn fixed_axis(self) -> GizmoAxis {
        match self {
            Self::YZ => GizmoAxis::X,
            Self::XZ => GizmoAxis::Y,
            Self::XY => GizmoAxis::Z,
        }
    }

    #[inline]
    pub const fn from_fixed_axis(axis: GizmoAxis) -> Self {
        match axis {
            GizmoAxis::X => Self::YZ,
            GizmoAxis::Y => Self::XZ,
            GizmoAxis::Z => Self::XY,
        }
    }

    /// The two axes spanning this plane (`(fixed + 1) % 3`, `(fixed + 2) % 3`).
    #[inline]
    pub const fn spanning_axes(self) -> (GizmoAxis, GizmoAxis) {
        match self {
            Self::YZ => (GizmoAxis::Y, GizmoAxis::Z),
            Self::XZ => (GizmoAxis::Z, GizmoAxis::X),
            Self::XY => (GizmoAxis::X, GizmoAxis::Y),
        }
    }
}

/// Interactive handle on a Move, Rotate, or Scale gizmo.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum GizmoHandle {
    Axis(GizmoAxis),
    Plane(GizmoPlane),
    /// Free screen-plane move (in Move tool) or uniform scale (in Scale tool).
    Center,
}

impl GizmoHandle {
    /// Convert to legacy C++ integer handle ID (`0..=2` axes, `3` center, `4..=6` planes).
    #[inline]
    pub const fn to_raw_id(self) -> i32 {
        match self {
            Self::Axis(a) => a.index() as i32,
            Self::Center => RAW_CENTER_HANDLE,
            Self::Plane(p) => RAW_PLANE_HANDLE + p.fixed_axis().index() as i32,
        }
    }

    /// Convert from legacy C++ integer handle ID.
    #[inline]
    pub const fn from_raw_id(id: i32) -> Option<Self> {
        match id {
            0 => Some(Self::Axis(GizmoAxis::X)),
            1 => Some(Self::Axis(GizmoAxis::Y)),
            2 => Some(Self::Axis(GizmoAxis::Z)),
            3 => Some(Self::Center),
            4 => Some(Self::Plane(GizmoPlane::YZ)),
            5 => Some(Self::Plane(GizmoPlane::XZ)),
            6 => Some(Self::Plane(GizmoPlane::XY)),
            _ => None,
        }
    }

    /// Returns which `[X, Y, Z]` axes should visually highlight when this handle
    /// is active or hovered (supports multi-axis highlight for plane & center handles).
    #[inline]
    pub const fn highlighted_axes(self) -> [bool; 3] {
        match self {
            Self::Axis(GizmoAxis::X) => [true, false, false],
            Self::Axis(GizmoAxis::Y) => [false, true, false],
            Self::Axis(GizmoAxis::Z) => [false, false, true],
            Self::Plane(GizmoPlane::YZ) => [false, true, true],
            Self::Plane(GizmoPlane::XZ) => [true, false, true],
            Self::Plane(GizmoPlane::XY) => [true, true, false],
            Self::Center => [true, true, true],
        }
    }
}

/// Grid, rotation-angle, and scale snapping increments (triggered by Ctrl or
/// `enabled = true`).
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct GizmoSnap {
    pub enabled: bool,
    pub move_step_3d: f32,
    pub move_step_2d: f32,
    pub rotate_step_deg: f32,
    pub scale_step: f32,
}

impl Default for GizmoSnap {
    fn default() -> Self {
        Self {
            enabled: false,
            move_step_3d: 0.5,
            move_step_2d: 1.0,
            rotate_step_deg: 15.0,
            scale_step: 0.1,
        }
    }
}

/// Transform snapshot of the target node being manipulated by a gizmo.
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct GizmoTargetTransform {
    pub local_position: Vec3,
    pub local_rotation_deg: Vec3,
    pub local_scale: Vec3,
    pub world_position: Vec3,
    pub world_rotation: Quat,
    pub parent_world_rotation: Quat,
    pub parent_world_scale: Vec3,
}

impl Default for GizmoTargetTransform {
    fn default() -> Self {
        Self::from_local(Vec3::ZERO, Vec3::ZERO, Vec3::ONE)
    }
}

impl GizmoTargetTransform {
    /// Construct target transform for a root/unparented node.
    pub fn from_local(position: Vec3, rotation_deg: Vec3, scale: Vec3) -> Self {
        let world_rotation = euler_deg_to_quat(rotation_deg);
        Self {
            local_position: position,
            local_rotation_deg: rotation_deg,
            local_scale: scale,
            world_position: position,
            world_rotation,
            parent_world_rotation: Quat::IDENTITY,
            parent_world_scale: Vec3::ONE,
        }
    }

    /// Construct target transform for a child node given its parent's world
    /// rotation and scale (matches `BeginHandleDrag` parent decomposition).
    pub fn with_parent(
        local_position: Vec3,
        local_rotation_deg: Vec3,
        local_scale: Vec3,
        world_position: Vec3,
        parent_world_rotation: Quat,
        parent_world_scale: Vec3,
    ) -> Self {
        let parent_rot = parent_world_rotation.normalize();
        let safe_parent_scale = Vec3::new(
            if parent_world_scale.x.abs() < 1e-6 {
                1.0
            } else {
                parent_world_scale.x
            },
            if parent_world_scale.y.abs() < 1e-6 {
                1.0
            } else {
                parent_world_scale.y
            },
            if parent_world_scale.z.abs() < 1e-6 {
                1.0
            } else {
                parent_world_scale.z
            },
        );
        let world_rotation = (parent_rot * euler_deg_to_quat(local_rotation_deg)).normalize();
        Self {
            local_position,
            local_rotation_deg,
            local_scale,
            world_position,
            world_rotation,
            parent_world_rotation: parent_rot,
            parent_world_scale: safe_parent_scale,
        }
    }
}

/// Exact local transform produced by `GizmoController::update_drag` with zero
/// IPC round-trip.
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct TransformResult {
    pub position: Vec3,
    pub rotation_deg: Vec3,
    pub rotation_quat: Quat,
    pub scale: Vec3,
}

impl TransformResult {
    #[inline]
    pub fn from_parts(position: Vec3, rotation_deg: Vec3, scale: Vec3) -> Self {
        Self {
            position,
            rotation_deg,
            rotation_quat: euler_deg_to_quat(rotation_deg),
            scale,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
enum ActiveDragKind {
    Axis,
    Plane,
    Rotate,
    Scale,
    UniformScale,
}

#[derive(Clone, Copy, Debug, PartialEq)]
struct DragSession {
    kind: ActiveDragKind,
    handle: GizmoHandle,
    origin: Vec3,
    axis_dir: Vec3,
    plane_normal: Vec3,
    start_world: Vec3,
    start_local_pos: Vec3,
    start_local_rot_deg: Vec3,
    start_local_scale: Vec3,
    parent_rotation: Quat,
    parent_scale: Vec3,
    handle_rotation: Quat,
    start_param: f32,
    drag_length: f32,
    accum_rad: f32,
    start_mouse: Vec2,
    last_result: TransformResult,
}

/// Pure-Rust interactive Move / Rotate / Scale gizmo controller.
#[derive(Clone, Debug, PartialEq)]
pub struct GizmoController {
    pub tool: GizmoTool,
    pub space: GizmoSpace,
    pub snap: GizmoSnap,
    hovered_handle: Option<GizmoHandle>,
    drag: Option<DragSession>,
}

impl Default for GizmoController {
    fn default() -> Self {
        Self::new()
    }
}

impl GizmoController {
    pub fn new() -> Self {
        Self {
            tool: GizmoTool::Move,
            space: GizmoSpace::Local,
            snap: GizmoSnap::default(),
            hovered_handle: None,
            drag: None,
        }
    }

    /// Toggle between `GizmoSpace::Local` and `GizmoSpace::World`.
    pub fn toggle_space(&mut self) {
        self.space = self.space.toggled();
    }

    #[inline]
    pub fn is_dragging(&self) -> bool {
        self.drag.is_some()
    }

    #[inline]
    pub fn hovered_handle(&self) -> Option<GizmoHandle> {
        self.hovered_handle
    }

    #[inline]
    pub fn set_hovered_handle(&mut self, handle: Option<GizmoHandle>) {
        self.hovered_handle = handle;
    }

    /// The currently highlighted handle: active drag handle while dragging, or
    /// hovered handle otherwise.
    #[inline]
    pub fn active_handle(&self) -> Option<GizmoHandle> {
        if let Some(d) = &self.drag {
            Some(d.handle)
        } else {
            self.hovered_handle
        }
    }

    /// Per-axis `[X, Y, Z]` highlight flags accounting for multi-axis handles
    /// (plane quads and center handle).
    #[inline]
    pub fn highlighted_axes(&self) -> [bool; 3] {
        self.active_handle()
            .map(GizmoHandle::highlighted_axes)
            .unwrap_or([false, false, false])
    }

    /// Orientation quaternion of Move/Rotate handles for `target`.
    #[inline]
    pub fn handle_rotation(&self, target: &GizmoTargetTransform) -> Quat {
        match self.space {
            GizmoSpace::World => Quat::IDENTITY,
            GizmoSpace::Local => target.world_rotation.normalize(),
        }
    }

    /// Orientation quaternion of the current tool's handles (Scale is always Local).
    #[inline]
    pub fn tool_handle_rotation(&self, target: &GizmoTargetTransform) -> Quat {
        if self.tool == GizmoTool::Scale {
            target.world_rotation.normalize()
        } else {
            self.handle_rotation(target)
        }
    }

    /// Project a world-space ray to the viewport pixel where it passes nearest
    /// to `reference_point`. For any ray produced by `view.screen_point_to_ray(px)`,
    /// this recovers `px` exactly.
    fn ray_to_screen_pixel(ray: Ray, reference_point: Vec3, view: &ViewState) -> Option<Vec2> {
        let t = (reference_point - ray.origin).dot(ray.direction);
        let sample_t = if t > 1e-3 { t } else { 1.0 };
        view.project_world_to_screen(ray.at(sample_t))
    }

    /// Hit-test a world-space ray against the current tool's gizmo handles on
    /// `target` (matches `EditorScene::UpdateHoveredHandle`).
    pub fn hit_test(
        &self,
        ray: Ray,
        target: &GizmoTargetTransform,
        view: &ViewState,
    ) -> Option<GizmoHandle> {
        if self.tool == GizmoTool::Select {
            return None;
        }
        let pixel = Self::ray_to_screen_pixel(ray, target.world_position, view)?;
        self.hit_test_screen(pixel, target, view)
    }

    /// Hit-test a viewport screen-space pixel against the current tool's gizmo
    /// handles on `target`.
    pub fn hit_test_screen(
        &self,
        local_mouse: Vec2,
        target: &GizmoTargetTransform,
        view: &ViewState,
    ) -> Option<GizmoHandle> {
        if self.tool == GizmoTool::Select {
            return None;
        }
        let origin = target.world_position;
        let vp = view.view_projection_matrix();
        let center = view.project_world_to_screen_with_vp(vp, origin)?;
        let wpp = view.world_per_pixel(origin);
        let handle_rot = self.handle_rotation(target);

        if self.tool == GizmoTool::Rotate {
            let radius = RING_PIXELS * wpp;
            let mut best = HANDLE_HIT_PIXELS;
            let mut hit = None;
            for axis in GizmoAxis::ALL {
                if view.view_2d && axis != GizmoAxis::Z {
                    continue;
                }
                let (u, v) = orthonormal_basis(handle_rot * axis.unit_vec());
                let mut prev = Vec2::ZERO;
                let mut have_prev = false;
                for i in 0..=48 {
                    let angle = (i as f32 / 48.0) * TAU;
                    let world_pt = origin + (u * angle.cos() + v * angle.sin()) * radius;
                    if let Some(pt) = view.project_world_to_screen_with_vp(vp, world_pt) {
                        if have_prev {
                            let d = distance_to_segment_2d(local_mouse, prev, pt);
                            if d < best {
                                best = d;
                                hit = Some(GizmoHandle::Axis(axis));
                            }
                        }
                        prev = pt;
                        have_prev = true;
                    } else {
                        have_prev = false;
                    }
                }
            }
            return hit;
        }

        let length = HANDLE_PIXELS * wpp;
        let rot = self.tool_handle_rotation(target);
        let dirs = [rot * Vec3::X, rot * Vec3::Y, rot * Vec3::Z];

        // Center handle has top priority (matches C++ lines 735-737).
        if (local_mouse.x - center.x).abs() < CENTER_HANDLE_HALF_EXTENT_PX
            && (local_mouse.y - center.y).abs() < CENTER_HANDLE_HALF_EXTENT_PX
        {
            return Some(GizmoHandle::Center);
        }

        // Plane handles in 3D Move mode.
        let mut hit = None;
        if self.tool == GizmoTool::Move && !view.view_2d {
            let to_cam = view.camera_position() - origin;
            let cam_fwd = view.forward();
            for plane in GizmoPlane::ALL {
                let fixed = plane.fixed_axis().index();
                if dirs[fixed].dot(cam_fwd).abs() < 0.15 {
                    continue;
                }
                let mut a = dirs[(fixed + 1) % 3];
                let mut b = dirs[(fixed + 2) % 3];
                if a.dot(to_cam) < 0.0 {
                    a = -a;
                }
                if b.dot(to_cam) < 0.0 {
                    b = -b;
                }
                let inner = PLANE_INNER * length;
                let outer = PLANE_OUTER * length;
                let corners = [
                    origin + a * inner + b * inner,
                    origin + a * outer + b * inner,
                    origin + a * outer + b * outer,
                    origin + a * inner + b * outer,
                ];
                let mut quad = [Vec2::ZERO; 4];
                let mut shown = true;
                for i in 0..4 {
                    if let Some(p) = view.project_world_to_screen_with_vp(vp, corners[i]) {
                        quad[i] = p;
                    } else {
                        shown = false;
                        break;
                    }
                }
                if shown && inside_quad_2d(local_mouse, quad) {
                    hit = Some(GizmoHandle::Plane(plane));
                }
            }
        }

        if hit.is_some() {
            return hit;
        }

        // Axis shaft handles.
        let mut best = HANDLE_HIT_PIXELS;
        for axis in GizmoAxis::ALL {
            if view.view_2d && axis == GizmoAxis::Z {
                continue;
            }
            let Some(tip) =
                view.project_world_to_screen_with_vp(vp, origin + dirs[axis.index()] * length)
            else {
                continue;
            };
            let d = distance_to_segment_2d(local_mouse, center, tip);
            if d < best {
                best = d;
                hit = Some(GizmoHandle::Axis(axis));
            }
        }
        hit
    }

    /// Update hovered handle state (no-op while actively dragging). Returns
    /// `true` if `hovered_handle` changed.
    pub fn update_hover(
        &mut self,
        local_mouse: Vec2,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
        target: Option<&GizmoTargetTransform>,
        view: &ViewState,
    ) -> bool {
        if self.is_dragging() {
            return false;
        }
        let prev = self.hovered_handle;
        self.hovered_handle = if !hovered || alt_down || right_down {
            None
        } else {
            target.and_then(|t| self.hit_test_screen(local_mouse, t, view))
        };
        self.hovered_handle != prev
    }

    /// Begin dragging `handle` from viewport pixel `local_mouse`.
    /// Matches `EditorScene::BeginHandleDrag`.
    pub fn begin_drag(
        &mut self,
        handle: GizmoHandle,
        local_mouse: Vec2,
        target: GizmoTargetTransform,
        view: &ViewState,
    ) -> bool {
        if self.tool == GizmoTool::Select {
            return false;
        }
        let origin = target.world_position;
        let handle_rotation = self.handle_rotation(&target);
        let ray = view.screen_point_to_ray(local_mouse);
        let start_result = TransformResult::from_parts(
            target.local_position,
            target.local_rotation_deg,
            target.local_scale,
        );

        let mut session = DragSession {
            kind: ActiveDragKind::Axis,
            handle,
            origin,
            axis_dir: Vec3::X,
            plane_normal: Vec3::Z,
            start_world: origin,
            start_local_pos: target.local_position,
            start_local_rot_deg: target.local_rotation_deg,
            start_local_scale: target.local_scale,
            parent_rotation: target.parent_world_rotation.normalize(),
            parent_scale: Vec3::new(
                if target.parent_world_scale.x.abs() < 1e-6 {
                    1.0
                } else {
                    target.parent_world_scale.x
                },
                if target.parent_world_scale.y.abs() < 1e-6 {
                    1.0
                } else {
                    target.parent_world_scale.y
                },
                if target.parent_world_scale.z.abs() < 1e-6 {
                    1.0
                } else {
                    target.parent_world_scale.z
                },
            ),
            handle_rotation,
            start_param: 0.0,
            drag_length: 1.0,
            accum_rad: 0.0,
            start_mouse: local_mouse,
            last_result: start_result,
        };

        match self.tool {
            GizmoTool::Select => return false,
            GizmoTool::Move => match handle {
                GizmoHandle::Center => {
                    session.kind = ActiveDragKind::Plane;
                    session.plane_normal = if view.view_2d {
                        Vec3::Z
                    } else {
                        -view.forward()
                    };
                    session.start_world =
                        ray_plane_intersect(ray.origin, ray.direction, origin, session.plane_normal)
                            .unwrap_or(origin);
                }
                GizmoHandle::Plane(plane) => {
                    session.kind = ActiveDragKind::Plane;
                    session.plane_normal = handle_rotation * plane.fixed_axis().unit_vec();
                    session.start_world =
                        ray_plane_intersect(ray.origin, ray.direction, origin, session.plane_normal)
                            .unwrap_or(origin);
                }
                GizmoHandle::Axis(axis) => {
                    session.kind = ActiveDragKind::Axis;
                    session.axis_dir = handle_rotation * axis.unit_vec();
                    session.start_param =
                        closest_on_line(origin, session.axis_dir, ray.origin, ray.direction);
                }
            },
            GizmoTool::Rotate => {
                let GizmoHandle::Axis(axis) = handle else {
                    return false;
                };
                session.kind = ActiveDragKind::Rotate;
                session.axis_dir = handle_rotation * axis.unit_vec();
                let center = view.project_world_to_screen(origin).unwrap_or(local_mouse);
                session.start_param = (local_mouse.y - center.y).atan2(local_mouse.x - center.x);
                session.accum_rad = 0.0;
            }
            GizmoTool::Scale => match handle {
                GizmoHandle::Center => {
                    session.kind = ActiveDragKind::UniformScale;
                }
                GizmoHandle::Axis(axis) => {
                    session.kind = ActiveDragKind::Scale;
                    session.axis_dir = target.world_rotation.normalize() * axis.unit_vec();
                    session.drag_length = (HANDLE_PIXELS * view.world_per_pixel(origin)).max(1e-6);
                    session.start_param =
                        closest_on_line(origin, session.axis_dir, ray.origin, ray.direction);
                }
                GizmoHandle::Plane(_) => return false,
            },
        }

        self.hovered_handle = Some(handle);
        self.drag = Some(session);
        true
    }

    /// Begin dragging using a world-space ray instead of a screen pixel.
    pub fn begin_drag_from_ray(
        &mut self,
        handle: GizmoHandle,
        ray: Ray,
        target: GizmoTargetTransform,
        view: &ViewState,
    ) -> bool {
        let Some(pixel) = Self::ray_to_screen_pixel(ray, target.world_position, view) else {
            return false;
        };
        self.begin_drag(handle, pixel, target, view)
    }

    /// Update the active drag with a new viewport pixel coordinate and Ctrl
    /// snapping flag. Returns the exact new local `(position, rotation, scale)`
    /// synchronously with zero IPC round-trip (matches `EditorScene::UpdateDrag`).
    pub fn update_drag(
        &mut self,
        local_mouse: Vec2,
        ctrl_snap: bool,
        view: &ViewState,
    ) -> Option<TransformResult> {
        let snap = ctrl_snap || self.snap.enabled;
        let move_snap = if view.view_2d {
            self.snap.move_step_2d
        } else {
            self.snap.move_step_3d
        };
        let rotate_snap = self.snap.rotate_step_deg;
        let scale_snap = self.snap.scale_step;
        let snap_distance = snap && self.space == GizmoSpace::Local;
        let ray = view.screen_point_to_ray(local_mouse);

        let session = self.drag.as_mut()?;
        let world_delta_to_local = |delta: Vec3| -> Vec3 {
            (session.parent_rotation.inverse() * delta) / session.parent_scale
        };

        let result = match session.kind {
            ActiveDragKind::Plane => {
                let hit = ray_plane_intersect(
                    ray.origin,
                    ray.direction,
                    session.origin,
                    session.plane_normal,
                )?;
                let mut delta = hit - session.start_world;
                let fixed = match session.handle {
                    GizmoHandle::Plane(p) => Some(p.fixed_axis().index()),
                    _ => None,
                };
                if snap_distance
                    && let Some(fixed_idx) = fixed
                {
                    let mut snapped = Vec3::ZERO;
                    for (axis, &world_axis) in WORLD_AXES.iter().enumerate() {
                        if axis == fixed_idx {
                            continue;
                        }
                        let dir = session.handle_rotation * world_axis;
                        snapped += dir * round_step(delta.dot(dir), move_snap);
                    }
                    delta = snapped;
                }
                let mut position = session.start_local_pos + world_delta_to_local(delta);
                if snap && !(snap_distance && fixed.is_some()) {
                    let rounded = round_step_vec3(position, move_snap);
                    for axis in 0..3 {
                        if Some(axis) != fixed {
                            position[axis] = rounded[axis];
                        }
                    }
                }
                if view.view_2d {
                    position.z = session.start_local_pos.z;
                }
                TransformResult::from_parts(
                    round_step_vec3(position, 1e-3),
                    session.start_local_rot_deg,
                    session.start_local_scale,
                )
            }
            ActiveDragKind::Axis => {
                let mut delta = closest_on_line(
                    session.origin,
                    session.axis_dir,
                    ray.origin,
                    ray.direction,
                ) - session.start_param;
                if snap_distance {
                    delta = round_step(delta, move_snap);
                }
                let mut position =
                    session.start_local_pos + world_delta_to_local(session.axis_dir * delta);
                if snap && !snap_distance
                    && let GizmoHandle::Axis(a) = session.handle
                {
                    let idx = a.index();
                    position[idx] = round_step(position[idx], move_snap);
                }
                TransformResult::from_parts(
                    round_step_vec3(position, 1e-3),
                    session.start_local_rot_deg,
                    session.start_local_scale,
                )
            }
            ActiveDragKind::Rotate => {
                let center = view.project_world_to_screen(session.origin)?;
                let angle = (local_mouse.y - center.y).atan2(local_mouse.x - center.x);
                session.accum_rad += wrap_angle(angle - session.start_param);
                session.start_param = angle;
                let tip_faces_camera = session.axis_dir.dot(view.forward()) < 0.0;
                let mut degrees =
                    (-session.accum_rad).to_degrees() * if tip_faces_camera { 1.0 } else { -1.0 };
                if snap && rotate_snap > 0.0 {
                    degrees = (degrees / rotate_snap).round() * rotate_snap;
                }
                let parent_z = session.parent_rotation * Vec3::Z;
                let euler = if session.handle == GizmoHandle::Axis(GizmoAxis::Z)
                    && session.start_local_rot_deg.x == 0.0
                    && session.start_local_rot_deg.y == 0.0
                    && session.axis_dir.dot(parent_z) > 0.9999
                {
                    Vec3::new(0.0, 0.0, session.start_local_rot_deg.z + degrees)
                } else {
                    let world_q = Quat::from_axis_angle(
                        session.axis_dir.normalize_or(Vec3::Z),
                        degrees.to_radians(),
                    ) * session.parent_rotation
                        * euler_deg_to_quat(session.start_local_rot_deg);
                    quat_to_euler_deg(session.parent_rotation.inverse() * world_q)
                };
                TransformResult::from_parts(
                    session.start_local_pos,
                    round_step_vec3(euler, 0.01),
                    session.start_local_scale,
                )
            }
            ActiveDragKind::Scale => {
                let delta = closest_on_line(
                    session.origin,
                    session.axis_dir,
                    ray.origin,
                    ray.direction,
                ) - session.start_param;
                let mut scale = session.start_local_scale;
                if let GizmoHandle::Axis(a) = session.handle {
                    let idx = a.index();
                    scale[idx] *= (1.0 + delta / session.drag_length).max(0.01);
                    if snap {
                        scale[idx] = round_step(scale[idx], scale_snap);
                    }
                }
                TransformResult::from_parts(
                    session.start_local_pos,
                    session.start_local_rot_deg,
                    round_step_vec3(scale, 1e-3),
                )
            }
            ActiveDragKind::UniformScale => {
                let factor = (1.0 + (local_mouse.x - session.start_mouse.x) / 100.0).max(0.01);
                let mut scale = session.start_local_scale * factor;
                if snap {
                    scale = round_step_vec3(scale, scale_snap);
                }
                TransformResult::from_parts(
                    session.start_local_pos,
                    session.start_local_rot_deg,
                    round_step_vec3(scale, 1e-3),
                )
            }
        };

        session.last_result = result;
        Some(result)
    }

    /// End the active drag session and return its final transform.
    pub fn end_drag(&mut self) -> Option<TransformResult> {
        self.drag.take().map(|s| s.last_result)
    }

    /// Cancel the active drag session and return the original transform before
    /// the drag started.
    pub fn cancel_drag(&mut self) -> Option<TransformResult> {
        self.drag.take().map(|s| {
            TransformResult::from_parts(
                s.start_local_pos,
                s.start_local_rot_deg,
                s.start_local_scale,
            )
        })
    }
}

// ------------------------------------------------------------ OverlayBatch ---

/// RGBA8 overlay color (matches `Mercury::OverlayColor` and `theme::unpack_rgba`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub struct OverlayColor {
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
}

impl OverlayColor {
    pub const WHITE: Self = Self {
        r: 255,
        g: 255,
        b: 255,
        a: 255,
    };

    #[inline]
    pub const fn new(r: u8, g: u8, b: u8, a: u8) -> Self {
        Self { r, g, b, a }
    }

    /// Construct from normalized `[0.0, 1.0]` float channels (matches
    /// `OverlayColor::FromFloat`).
    #[inline]
    pub fn from_rgba_f32(r: f32, g: f32, b: f32, a: f32) -> Self {
        let to_u8 = |v: f32| -> u8 {
            if v <= 0.0 {
                0
            } else if v >= 1.0 {
                255
            } else {
                (v * 255.0 + 0.5) as u8
            }
        };
        Self {
            r: to_u8(r),
            g: to_u8(g),
            b: to_u8(b),
            a: to_u8(a),
        }
    }

    /// Pack into `u32` matching `MeOverlayCmd::rgba` and `theme::unpack_rgba`:
    /// `r | (g << 8) | (b << 16) | (a << 24)`.
    #[inline]
    pub const fn pack_rgba_u32(self) -> u32 {
        (self.r as u32)
            | ((self.g as u32) << 8)
            | ((self.b as u32) << 16)
            | ((self.a as u32) << 24)
    }

    /// Unpack from `MeOverlayCmd::rgba`.
    #[inline]
    pub const fn unpack_rgba_u32(packed: u32) -> Self {
        Self {
            r: (packed & 0xff) as u8,
            g: ((packed >> 8) & 0xff) as u8,
            b: ((packed >> 16) & 0xff) as u8,
            a: ((packed >> 24) & 0xff) as u8,
        }
    }

    /// Standard Mercury axis color (Red X, Green Y, Blue Z, Yellow highlighted).
    #[inline]
    pub fn axis_color(axis: GizmoAxis, highlighted: bool, alpha: f32) -> Self {
        if highlighted {
            return Self::from_rgba_f32(1.0, 0.85, 0.2, 1.0);
        }
        match axis {
            GizmoAxis::X => Self::from_rgba_f32(0.95, 0.3, 0.3, alpha),
            GizmoAxis::Y => Self::from_rgba_f32(0.4, 0.9, 0.3, alpha),
            GizmoAxis::Z => Self::from_rgba_f32(0.3, 0.55, 1.0, alpha),
        }
    }
}

/// Wire-compatible overlay draw command matching `MeOverlayCmd` consumed by
/// `mercury-editor/src/panels/viewport.rs::paint_overlays`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct OverlayCmd {
    pub kind: u32,
    pub rgba: u32,
    pub p: [f32; 8],
    pub thickness: f32,
    pub rounding: f32,
    pub text_offset: u32,
    pub text_len: u32,
}

/// Serializable batch of 2D overlay draw commands directly consumable by GPUI's
/// `SceneViewportPanel::paint_overlays`.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct OverlayBatch {
    pub cmds: Vec<OverlayCmd>,
    pub text: String,
}

impl OverlayBatch {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn clear(&mut self) {
        self.cmds.clear();
        self.text.clear();
    }

    #[inline]
    pub fn is_empty(&self) -> bool {
        self.cmds.is_empty()
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.cmds.len()
    }

    /// Retrieve the UTF-8 string slice referenced by an `OVERLAY_TEXT` command.
    #[inline]
    pub fn text_for(&self, cmd: &OverlayCmd) -> &str {
        let start = cmd.text_offset as usize;
        let end = start.saturating_add(cmd.text_len as usize);
        self.text.get(start..end).unwrap_or("")
    }

    /// Approximate screen-space text metrics matching `FfiOverlayCanvas::MeasureText`.
    #[inline]
    pub fn measure_text(text: &str) -> Vec2 {
        Vec2::new(text.len() as f32 * 6.8, 14.0)
    }

    // -- 2D primitives --

    pub fn add_line(&mut self, a: Vec2, b: Vec2, color: OverlayColor, thickness: f32) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_LINE,
            rgba: color.pack_rgba_u32(),
            p: [a.x, a.y, b.x, b.y, 0.0, 0.0, 0.0, 0.0],
            thickness,
            rounding: 0.0,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_circle(&mut self, center: Vec2, radius: f32, color: OverlayColor, thickness: f32) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_CIRCLE,
            rgba: color.pack_rgba_u32(),
            p: [center.x, center.y, radius, 0.0, 0.0, 0.0, 0.0, 0.0],
            thickness,
            rounding: 0.0,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_circle_filled(&mut self, center: Vec2, radius: f32, color: OverlayColor) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_CIRCLE_FILLED,
            rgba: color.pack_rgba_u32(),
            p: [center.x, center.y, radius, 0.0, 0.0, 0.0, 0.0, 0.0],
            thickness: 0.0,
            rounding: 0.0,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_rect(
        &mut self,
        min: Vec2,
        max: Vec2,
        color: OverlayColor,
        rounding: f32,
        thickness: f32,
    ) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_RECT,
            rgba: color.pack_rgba_u32(),
            p: [min.x, min.y, max.x, max.y, 0.0, 0.0, 0.0, 0.0],
            thickness,
            rounding,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_rect_filled(&mut self, min: Vec2, max: Vec2, color: OverlayColor, rounding: f32) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_RECT_FILLED,
            rgba: color.pack_rgba_u32(),
            p: [min.x, min.y, max.x, max.y, 0.0, 0.0, 0.0, 0.0],
            thickness: 0.0,
            rounding,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_quad(
        &mut self,
        p0: Vec2,
        p1: Vec2,
        p2: Vec2,
        p3: Vec2,
        color: OverlayColor,
        thickness: f32,
    ) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_QUAD,
            rgba: color.pack_rgba_u32(),
            p: [p0.x, p0.y, p1.x, p1.y, p2.x, p2.y, p3.x, p3.y],
            thickness,
            rounding: 0.0,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_quad_filled(
        &mut self,
        p0: Vec2,
        p1: Vec2,
        p2: Vec2,
        p3: Vec2,
        color: OverlayColor,
    ) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_QUAD_FILLED,
            rgba: color.pack_rgba_u32(),
            p: [p0.x, p0.y, p1.x, p1.y, p2.x, p2.y, p3.x, p3.y],
            thickness: 0.0,
            rounding: 0.0,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_triangle_filled(&mut self, p0: Vec2, p1: Vec2, p2: Vec2, color: OverlayColor) {
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_TRIANGLE_FILLED,
            rgba: color.pack_rgba_u32(),
            p: [p0.x, p0.y, p1.x, p1.y, p2.x, p2.y, 0.0, 0.0],
            thickness: 0.0,
            rounding: 0.0,
            text_offset: 0,
            text_len: 0,
        });
    }

    pub fn add_text(&mut self, pos: Vec2, color: OverlayColor, text: &str) {
        let offset = self.text.len() as u32;
        let len = text.len() as u32;
        self.text.push_str(text);
        self.cmds.push(OverlayCmd {
            kind: OVERLAY_TEXT,
            rgba: color.pack_rgba_u32(),
            p: [pos.x, pos.y, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0],
            thickness: 0.0,
            rounding: 0.0,
            text_offset: offset,
            text_len: len,
        });
    }

    // -- 3D projected primitives --

    /// Project a 3D line segment through `vp` with exact 5-plane clip-space
    /// clipping (`near`, `left`, `right`, `bottom`, `top`), matching
    /// `EditorScene::DrawLine3D`.
    pub fn draw_line_3d(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        a: Vec3,
        b: Vec3,
        color: OverlayColor,
        thickness: f32,
    ) {
        let mut ca = vp * a.extend(1.0);
        let mut cb = vp * b.extend(1.0);
        let plane_dist = |c: Vec4, plane: u8| -> f32 {
            match plane {
                0 => c.z,
                1 => c.w + c.x,
                2 => c.w - c.x,
                3 => c.w + c.y,
                _ => c.w - c.y,
            }
        };
        for plane in 0..5u8 {
            let da = plane_dist(ca, plane);
            let db = plane_dist(cb, plane);
            if da < 0.0 && db < 0.0 {
                return;
            }
            if da < 0.0 {
                ca = ca.lerp(cb, da / (da - db));
            } else if db < 0.0 {
                cb = cb.lerp(ca, db / (db - da));
            }
        }
        if ca.w <= 1e-6 || cb.w <= 1e-6 {
            return;
        }
        let w = view.viewport_size.x.max(1.0);
        let h = view.viewport_size.y.max(1.0);
        let to_pixel = |c: Vec4| -> Vec2 {
            Vec2::new((c.x / c.w + 1.0) * 0.5 * w, (1.0 - c.y / c.w) * 0.5 * h)
        };
        self.add_line(to_pixel(ca), to_pixel(cb), color, thickness);
    }

    /// Project a 48-segment 3D circle around `axis` (matches `EditorScene::DrawCircle3D`).
    #[allow(clippy::too_many_arguments)]
    pub fn draw_circle_3d(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        center: Vec3,
        axis: Vec3,
        radius: f32,
        color: OverlayColor,
        thickness: f32,
    ) {
        let (u, v) = orthonormal_basis(axis);
        const SEGMENTS: usize = 48;
        let mut prev = center + u * radius;
        for i in 1..=SEGMENTS {
            let angle = (i as f32 / SEGMENTS as f32) * TAU;
            let pt = center + (u * angle.cos() + v * angle.sin()) * radius;
            self.draw_line_3d(view, vp, prev, pt, color, thickness);
            prev = pt;
        }
    }

    /// Project a 3D circular arc around `axis` starting along `start_dir` for
    /// `sweep_rad` radians (e.g. rotation gizmo angle feedback).
    #[allow(clippy::too_many_arguments)]
    pub fn draw_arc_3d(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        center: Vec3,
        axis: Vec3,
        start_dir: Vec3,
        sweep_rad: f32,
        radius: f32,
        segments: usize,
        color: OverlayColor,
        thickness: f32,
    ) {
        if segments == 0 || sweep_rad.abs() < 1e-6 || radius <= 0.0 {
            return;
        }
        let axis_n = axis.normalize_or(Vec3::Z);
        let proj = start_dir - axis_n * start_dir.dot(axis_n);
        let u = if proj.length_squared() > 1e-12 {
            proj.normalize()
        } else {
            orthonormal_basis(axis_n).0
        };
        let v = axis_n.cross(u);
        let mut prev = center + u * radius;
        for i in 1..=segments {
            let angle = (i as f32 / segments as f32) * sweep_rad;
            let pt = center + (u * angle.cos() + v * angle.sin()) * radius;
            self.draw_line_3d(view, vp, prev, pt, color, thickness);
            prev = pt;
        }
    }

    /// Project an oriented 3D wireframe box (12 edges, matches `EditorScene::DrawBox3D`).
    #[allow(clippy::too_many_arguments)]
    pub fn draw_box_3d(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        model: Mat4,
        min: Vec3,
        max: Vec3,
        color: OverlayColor,
        thickness: f32,
    ) {
        let mut corners = [Vec3::ZERO; 8];
        for (i, corner) in corners.iter_mut().enumerate() {
            let local = Vec3::new(
                if i & 1 != 0 { max.x } else { min.x },
                if i & 2 != 0 { max.y } else { min.y },
                if i & 4 != 0 { max.z } else { min.z },
            );
            *corner = model.transform_point3(local);
        }
        const EDGES: [[usize; 2]; 12] = [
            [0, 1],
            [2, 3],
            [4, 5],
            [6, 7],
            [0, 2],
            [1, 3],
            [4, 6],
            [5, 7],
            [0, 4],
            [1, 5],
            [2, 6],
            [3, 7],
        ];
        for [a, b] in EDGES {
            self.draw_line_3d(view, vp, corners[a], corners[b], color, thickness);
        }
    }

    /// Project a world-space selection AABB wireframe.
    pub fn draw_aabb(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        aabb: Aabb,
        color: OverlayColor,
        thickness: f32,
    ) {
        if !aabb.is_valid() {
            return;
        }
        self.draw_box_3d(view, vp, Mat4::IDENTITY, aabb.min, aabb.max, color, thickness);
    }

    // -- Scene viewport overlays --

    /// Draw the 2D XY grid or 3D XZ ground grid with batched minor/major passes
    /// and colored world axes (matches `EditorScene::DrawGrid`).
    pub fn draw_grid(&mut self, view: &ViewState) {
        let vp = view.view_projection_matrix();
        if view.view_2d {
            let center = Vec3::new(view.target.x, view.target.y, 0.0);
            let wpp = view.world_per_pixel(center);
            let spacing = 10.0f32.powf((40.0 * wpp).max(1e-6).log10().ceil());
            let half = view.viewport_size.max(Vec2::ONE) * 0.5 * wpp;
            let min = center.truncate() - half;
            let max = center.truncate() + half;
            let minor = OverlayColor::from_rgba_f32(1.0, 1.0, 1.0, 0.05);

            let mut x = (min.x / spacing).floor() * spacing;
            while x <= max.x {
                self.draw_line_3d(view, vp, Vec3::new(x, min.y, 0.0), Vec3::new(x, max.y, 0.0), minor, 1.0);
                x += spacing;
            }
            let mut y = (min.y / spacing).floor() * spacing;
            while y <= max.y {
                self.draw_line_3d(view, vp, Vec3::new(min.x, y, 0.0), Vec3::new(max.x, y, 0.0), minor, 1.0);
                y += spacing;
            }
            self.draw_line_3d(
                view,
                vp,
                Vec3::new(min.x, 0.0, 0.0),
                Vec3::new(max.x, 0.0, 0.0),
                OverlayColor::axis_color(GizmoAxis::X, false, 0.35),
                1.0,
            );
            self.draw_line_3d(
                view,
                vp,
                Vec3::new(0.0, min.y, 0.0),
                Vec3::new(0.0, max.y, 0.0),
                OverlayColor::axis_color(GizmoAxis::Y, false, 0.35),
                1.0,
            );
            return;
        }

        let eye = view.camera_position();
        let height = eye.y.abs().max(view.distance * 0.25);
        let spacing = 10.0f32.powf((height.max(1e-3) / 2.0).log10().floor());
        const LINES: i32 = 30;
        let extent = spacing * LINES as f32;
        let major_step = spacing * 10.0;
        let center = Vec2::new(
            (view.target.x / major_step).round() * major_step,
            (view.target.z / major_step).round() * major_step,
        );
        let minor = OverlayColor::from_rgba_f32(1.0, 1.0, 1.0, 0.06);
        let major = OverlayColor::from_rgba_f32(1.0, 1.0, 1.0, 0.14);

        // Emit minor lines first, major lines second for GPUI PathBuilder batching.
        for pass in 0..2 {
            let want_major = pass == 1;
            let color = if want_major { major } else { minor };
            for i in -LINES..=LINES {
                let x = center.x + i as f32 * spacing;
                let z = center.y + i as f32 * spacing;
                let idx_x = (x / spacing).round() as i64;
                let idx_z = (z / spacing).round() as i64;
                if idx_x != 0 && (idx_x % 10 == 0) == want_major {
                    self.draw_line_3d(
                        view,
                        vp,
                        Vec3::new(x, 0.0, center.y - extent),
                        Vec3::new(x, 0.0, center.y + extent),
                        color,
                        1.0,
                    );
                }
                if idx_z != 0 && (idx_z % 10 == 0) == want_major {
                    self.draw_line_3d(
                        view,
                        vp,
                        Vec3::new(center.x - extent, 0.0, z),
                        Vec3::new(center.x + extent, 0.0, z),
                        color,
                        1.0,
                    );
                }
            }
        }
        self.draw_line_3d(
            view,
            vp,
            Vec3::new(center.x - extent, 0.0, 0.0),
            Vec3::new(center.x + extent, 0.0, 0.0),
            OverlayColor::axis_color(GizmoAxis::X, false, 0.55),
            1.0,
        );
        self.draw_line_3d(
            view,
            vp,
            Vec3::new(0.0, 0.0, center.y - extent),
            Vec3::new(0.0, 0.0, center.y + extent),
            OverlayColor::axis_color(GizmoAxis::Z, false, 0.55),
            1.0,
        );
    }

    /// Draw Move / Rotate / Scale transform handles for the selected node
    /// (matches `EditorScene::DrawToolHandles`).
    pub fn draw_tool_handles(
        &mut self,
        view: &ViewState,
        gizmo: &GizmoController,
        target: &GizmoTargetTransform,
    ) {
        if gizmo.tool == GizmoTool::Select {
            return;
        }
        let origin = target.world_position;
        let vp = view.view_projection_matrix();
        let Some(center) = view.project_world_to_screen_with_vp(vp, origin) else {
            return;
        };
        let wpp = view.world_per_pixel(origin);
        let active_handle = gizmo.active_handle();
        let is_active = |h: GizmoHandle| active_handle == Some(h);
        let handle_rot = gizmo.handle_rotation(target);

        if gizmo.tool == GizmoTool::Rotate {
            let radius = RING_PIXELS * wpp;
            for axis in GizmoAxis::ALL {
                if view.view_2d && axis != GizmoAxis::Z {
                    continue;
                }
                let on = is_active(GizmoHandle::Axis(axis));
                self.draw_circle_3d(
                    view,
                    vp,
                    origin,
                    handle_rot * axis.unit_vec(),
                    radius,
                    OverlayColor::axis_color(axis, on, 1.0),
                    if on { 3.0 } else { 2.0 },
                );
            }
            self.add_circle(center, 3.0, OverlayColor::from_rgba_f32(1.0, 1.0, 1.0, 0.8), 1.0);
            return;
        }

        let length = HANDLE_PIXELS * wpp;
        let rot = gizmo.tool_handle_rotation(target);
        let dirs = [rot * Vec3::X, rot * Vec3::Y, rot * Vec3::Z];

        // Plane quads (3D Move only).
        if gizmo.tool == GizmoTool::Move && !view.view_2d {
            let to_cam = view.camera_position() - origin;
            let cam_fwd = view.forward();
            for plane in GizmoPlane::ALL {
                let fixed = plane.fixed_axis();
                let fi = fixed.index();
                if dirs[fi].dot(cam_fwd).abs() < 0.15 {
                    continue;
                }
                let mut a = dirs[(fi + 1) % 3];
                let mut b = dirs[(fi + 2) % 3];
                if a.dot(to_cam) < 0.0 {
                    a = -a;
                }
                if b.dot(to_cam) < 0.0 {
                    b = -b;
                }
                let inner = PLANE_INNER * length;
                let outer = PLANE_OUTER * length;
                let corners = [
                    origin + a * inner + b * inner,
                    origin + a * outer + b * inner,
                    origin + a * outer + b * outer,
                    origin + a * inner + b * outer,
                ];
                let mut q = [Vec2::ZERO; 4];
                let mut shown = true;
                for i in 0..4 {
                    if let Some(p) = view.project_world_to_screen_with_vp(vp, corners[i]) {
                        q[i] = p;
                    } else {
                        shown = false;
                        break;
                    }
                }
                if shown {
                    let on = is_active(GizmoHandle::Plane(plane));
                    self.add_quad_filled(
                        q[0],
                        q[1],
                        q[2],
                        q[3],
                        OverlayColor::axis_color(fixed, on, if on { 0.6 } else { 0.3 }),
                    );
                    self.add_quad(
                        q[0],
                        q[1],
                        q[2],
                        q[3],
                        OverlayColor::axis_color(fixed, on, 1.0),
                        1.5,
                    );
                }
            }
        }

        // Axis shafts + arrowheads (Move) or square caps (Scale).
        let highlighted_axes = gizmo.highlighted_axes();
        for axis in GizmoAxis::ALL {
            if view.view_2d && axis == GizmoAxis::Z {
                continue;
            }
            let Some(tip) =
                view.project_world_to_screen_with_vp(vp, origin + dirs[axis.index()] * length)
            else {
                continue;
            };
            let on = is_active(GizmoHandle::Axis(axis)) || highlighted_axes[axis.index()];
            let color = OverlayColor::axis_color(axis, on, 1.0);
            self.add_line(center, tip, color, if on { 3.5 } else { 2.5 });
            if gizmo.tool == GizmoTool::Scale {
                self.add_rect_filled(tip - Vec2::splat(5.0), tip + Vec2::splat(5.0), color, 0.0);
                continue;
            }
            let dir = tip - center;
            let pixels = dir.length();
            if pixels < 1.0 {
                continue;
            }
            let dir = dir / pixels;
            let side = Vec2::new(-dir.y, dir.x);
            let point = tip + dir * 11.0;
            let left = tip + side * 5.0;
            let right = tip - side * 5.0;
            self.add_triangle_filled(point, left, right, color);
        }

        // Center square handle.
        let sq_min = center - Vec2::splat(6.0);
        let sq_max = center + Vec2::splat(6.0);
        let center_on = is_active(GizmoHandle::Center);
        if center_on {
            self.add_rect_filled(
                sq_min,
                sq_max,
                OverlayColor::from_rgba_f32(1.0, 0.85, 0.2, 0.35),
                0.0,
            );
        }
        self.add_rect(
            sq_min,
            sq_max,
            if center_on {
                OverlayColor::axis_color(GizmoAxis::X, true, 1.0)
            } else {
                OverlayColor::from_rgba_f32(1.0, 1.0, 1.0, 0.75)
            },
            0.0,
            2.0,
        );
    }

    /// Draw the top-right 3D world-axis orientation compass (skipped in 2D;
    /// matches `EditorScene::DrawAxisIndicator`).
    pub fn draw_axis_indicator(&mut self, view: &ViewState) {
        if view.view_2d {
            return;
        }
        let center = Vec2::new(view.viewport_size.x.max(1.0) - 46.0, 50.0);
        self.add_circle_filled(center, 36.0, OverlayColor::from_rgba_f32(0.0, 0.0, 0.0, 0.25));

        let to_view = view.orientation().inverse();
        let view_axes = [to_view * Vec3::X, to_view * Vec3::Y, to_view * Vec3::Z];
        let mut order = [0usize, 1, 2];
        order.sort_by(|&a, &b| {
            view_axes[a]
                .z
                .partial_cmp(&view_axes[b].z)
                .unwrap_or(std::cmp::Ordering::Equal)
        });
        const LABELS: [&str; 3] = ["X", "Y", "Z"];
        for idx in order {
            let axis = GizmoAxis::from_index(idx).unwrap_or(GizmoAxis::X);
            let tip = Vec2::new(
                center.x + view_axes[idx].x * 26.0,
                center.y - view_axes[idx].y * 26.0,
            );
            let color = OverlayColor::axis_color(axis, false, 1.0);
            self.add_line(center, tip, color, 2.0);
            self.add_circle_filled(tip, 7.0, color);
            let sz = Self::measure_text(LABELS[idx]);
            self.add_text(
                Vec2::new(tip.x - sz.x * 0.5, tip.y - sz.y * 0.5),
                OverlayColor::from_rgba_f32(0.0, 0.0, 0.0, 0.9),
                LABELS[idx],
            );
        }
    }

    /// Draw component wireframes & selection bounds for a scene node
    /// (ports `EditorScene::DrawNodeGizmos`).
    pub fn draw_node_gizmo(
        &mut self,
        view: &ViewState,
        node: &SceneGizmoNode,
        game_aspect: f32,
    ) {
        let vp = view.view_projection_matrix();
        let position = node.world_position;
        let scale = node.world_scale.abs();
        let rotation = node.world_rotation.normalize();
        let placed = Mat4::from_rotation_translation(rotation, position);
        let selected = node.selected;
        let wpp = view.world_per_pixel(position);
        let mut drew_something = node.has_mesh;
        let show_colliders = selected || !node.has_mesh;

        let collider_color = OverlayColor::from_rgba_f32(0.35, 0.95, 0.45, 0.65);
        let camera_color = OverlayColor::from_rgba_f32(0.5, 0.8, 1.0, 0.8);
        let light_color = OverlayColor::from_rgba_f32(1.0, 0.85, 0.35, 0.9);
        let selection_color = OverlayColor::from_rgba_f32(1.0, 0.6, 0.1, 1.0);
        let local = |offset: Vec3| position + rotation * offset;

        if let Some(plane) = node.plane_collider
            && plane.normal.length() > 1e-4
        {
            let normal = plane.normal.normalize();
            let color = if selected { selection_color } else { collider_color };
            let thickness = if selected { 2.5 } else { 1.5 };
            if view.view_2d && normal.z.abs() < 1e-4 {
                let along = Vec3::new(-normal.y, normal.x, 0.0);
                let reach = 1e4 * wpp;
                self.draw_line_3d(
                    view,
                    vp,
                    position - along * reach,
                    position + along * reach,
                    color,
                    thickness,
                );
            } else {
                let (u, v) = orthonormal_basis(normal);
                let half = 60.0 * wpp;
                let corners = [
                    position + (u + v) * half,
                    position + (u - v) * half,
                    position - (u + v) * half,
                    position - (u - v) * half,
                ];
                for i in 0..4 {
                    self.draw_line_3d(view, vp, corners[i], corners[(i + 1) % 4], color, thickness);
                }
            }
            self.draw_line_3d(
                view,
                vp,
                position,
                position + normal * 24.0 * wpp,
                collider_color,
                1.5,
            );
            drew_something = true;
        }

        if show_colliders {
            if let Some(box_col) = node.box_collider {
                let half = (box_col.size * scale).abs() * 0.5;
                self.draw_box_3d(view, vp, placed, -half, half, collider_color, 1.0);
                drew_something = true;
            }
            if let Some(sphere) = node.sphere_collider {
                let radius = sphere.radius * scale.max_element();
                for axis in WORLD_AXES {
                    self.draw_circle_3d(view, vp, position, rotation * axis, radius, collider_color, 1.0);
                }
                drew_something = true;
            }
            if let Some(capsule) = node.capsule_collider {
                let radius = capsule.radius * scale.x.max(scale.z);
                let half_h = (capsule.height * scale.y * 0.5 - radius).max(0.0);
                self.draw_upright_collider(
                    view,
                    vp,
                    position,
                    rotation,
                    radius,
                    half_h,
                    true,
                    collider_color,
                );
                drew_something = true;
            }
            if let Some(cylinder) = node.cylinder_collider {
                let radius = cylinder.radius * scale.x.max(scale.z);
                let half_h = cylinder.height * scale.y * 0.5;
                self.draw_upright_collider(
                    view,
                    vp,
                    position,
                    rotation,
                    radius,
                    half_h,
                    false,
                    collider_color,
                );
                drew_something = true;
            }
        }

        if let Some(cam) = node.camera {
            let color = if selected { selection_color } else { camera_color };
            let thickness = if selected { 2.5 } else { 1.5 };
            if cam.fit_height > 0.0 {
                let half_h = cam.fit_height * 0.5;
                let half_w = half_h * game_aspect;
                let c = Vec3::new(position.x, position.y, 0.0);
                let corners = [
                    c + Vec3::new(-half_w, half_h, 0.0),
                    c + Vec3::new(half_w, half_h, 0.0),
                    c + Vec3::new(half_w, -half_h, 0.0),
                    c + Vec3::new(-half_w, -half_h, 0.0),
                ];
                for i in 0..4 {
                    self.draw_line_3d(view, vp, corners[i], corners[(i + 1) % 4], color, thickness);
                }
                if let Some(label) = view.project_world_to_screen_with_vp(vp, corners[0]) {
                    self.add_text(label + Vec2::new(4.0, 2.0), camera_color, &node.name);
                }
            } else {
                let depth = 50.0 * wpp;
                let half_h = depth * (cam.fov_deg.to_radians() * 0.5).tan();
                let half_w = half_h * game_aspect;
                let corners = [
                    local(Vec3::new(-half_w, half_h, -depth)),
                    local(Vec3::new(half_w, half_h, -depth)),
                    local(Vec3::new(half_w, -half_h, -depth)),
                    local(Vec3::new(-half_w, -half_h, -depth)),
                ];
                for i in 0..4 {
                    self.draw_line_3d(view, vp, position, corners[i], color, thickness);
                    self.draw_line_3d(view, vp, corners[i], corners[(i + 1) % 4], color, thickness);
                }
                self.draw_line_3d(
                    view,
                    vp,
                    local(Vec3::new(-half_w * 0.4, half_h * 1.1, -depth)),
                    local(Vec3::new(0.0, half_h * 1.5, -depth)),
                    color,
                    thickness,
                );
                self.draw_line_3d(
                    view,
                    vp,
                    local(Vec3::new(0.0, half_h * 1.5, -depth)),
                    local(Vec3::new(half_w * 0.4, half_h * 1.1, -depth)),
                    color,
                    thickness,
                );
            }
            drew_something = true;
        }

        if node.directional_light {
            if let Some(at) = view.project_world_to_screen_with_vp(vp, position) {
                let color = if selected { selection_color } else { light_color };
                self.add_circle(at, 7.0, color, 2.0);
                for i in 0..8 {
                    let angle = i as f32 * PI / 4.0;
                    let d = Vec2::new(angle.cos(), angle.sin());
                    self.add_line(at + d * 10.0, at + d * 14.0, color, 1.5);
                }
                let dir = rotation * Vec3::NEG_Z;
                self.draw_line_3d(view, vp, position, position + dir * 60.0 * wpp, color, 1.5);
            }
            drew_something = true;
        }

        if let Some(area) = node.area_light {
            let color = if selected { selection_color } else { light_color };
            let right = rotation * Vec3::new(0.5 * area.size.x * node.world_scale.x, 0.0, 0.0);
            let up = rotation * Vec3::new(0.0, 0.5 * area.size.y * node.world_scale.y, 0.0);
            let corners = [
                position - right - up,
                position + right - up,
                position + right + up,
                position - right + up,
            ];
            for i in 0..4 {
                self.draw_line_3d(view, vp, corners[i], corners[(i + 1) % 4], color, 1.5);
            }
            let dir = rotation * Vec3::NEG_Z;
            self.draw_line_3d(view, vp, position, position + dir * 40.0 * wpp, color, 1.5);
            drew_something = true;
        }

        if let Some(vol) = node.light_probe_volume {
            let color = if selected { selection_color } else { light_color };
            let half = (vol.size * node.world_scale).abs() * 0.5;
            let lo = position - half;
            let hi = position + half;
            let corner = |i: usize| {
                Vec3::new(
                    if i & 1 != 0 { hi.x } else { lo.x },
                    if i & 2 != 0 { hi.y } else { lo.y },
                    if i & 4 != 0 { hi.z } else { lo.z },
                )
            };
            for i in 0..8 {
                for bit in [1usize, 2, 4] {
                    if i & bit == 0 {
                        self.draw_line_3d(view, vp, corner(i), corner(i | bit), color, 1.0);
                    }
                }
            }
            if selected {
                let counts = vol.resolution.clamp(IVec3::splat(2), IVec3::splat(16));
                let denom = (counts - IVec3::ONE).as_vec3();
                for z in 0..counts.z {
                    for y in 0..counts.y {
                        for x in 0..counts.x {
                            let t = Vec3::new(x as f32, y as f32, z as f32) / denom;
                            if let Some(at) =
                                view.project_world_to_screen_with_vp(vp, lo + (hi - lo) * t)
                            {
                                self.add_circle_filled(at, 2.0, color);
                            }
                        }
                    }
                }
            }
            drew_something = true;
        }

        if let Some(point) = node.point_light {
            let color = if selected { selection_color } else { light_color };
            if let Some(at) = view.project_world_to_screen_with_vp(vp, position) {
                self.add_circle_filled(at, 5.0, color);
                self.add_circle(at, 9.0, color, 1.5);
            }
            if selected && point.range > 0.01 {
                self.draw_axis_sphere(view, vp, position, point.range, color);
            }
            drew_something = true;
        }

        if let Some(audio) = node.audio_source {
            let audio_color = if selected {
                OverlayColor::from_rgba_f32(0.32, 0.86, 0.96, 0.95)
            } else {
                OverlayColor::from_rgba_f32(0.32, 0.86, 0.96, 0.55)
            };
            let outer_color = OverlayColor::from_rgba_f32(0.32, 0.86, 0.96, 0.35);
            if let Some(at) = view.project_world_to_screen_with_vp(vp, position) {
                self.add_circle_filled(at, 4.5, audio_color);
                self.add_circle(at, 8.5, audio_color, 1.5);
            }
            if selected && audio.spatial_blend > 0.001 {
                if audio.min_distance > 0.01 {
                    self.draw_axis_sphere(view, vp, position, audio.min_distance, audio_color);
                }
                let outer_r = audio.max_distance.min(100.0);
                if outer_r > 0.01 {
                    self.draw_axis_sphere(view, vp, position, outer_r, outer_color);
                }
                if audio.cone_outer_angle < 359.0 {
                    let cone_len = (audio.min_distance * 2.0).max(3.0);
                    let fwd = rotation * Vec3::NEG_Z;
                    let right = rotation * Vec3::X;
                    let up = rotation * Vec3::Y;
                    self.draw_audio_cone(
                        view,
                        vp,
                        position,
                        fwd,
                        right,
                        up,
                        cone_len,
                        audio.cone_inner_angle,
                        audio_color,
                    );
                    if audio.cone_outer_angle > audio.cone_inner_angle + 1.0 {
                        self.draw_audio_cone(
                            view,
                            vp,
                            position,
                            fwd,
                            right,
                            up,
                            cone_len,
                            audio.cone_outer_angle,
                            outer_color,
                        );
                    }
                }
            }
            drew_something = true;
        }

        if selected
            && let Some(bounds) = node.selection_bounds
        {
            self.draw_box_3d(
                view,
                vp,
                bounds.model,
                bounds.local_min,
                bounds.local_max,
                selection_color,
                2.0,
            );
            return;
        }
        if !drew_something
            && !node.is_root
            && let Some(at) = view.project_world_to_screen_with_vp(vp, position)
        {
            self.add_circle(
                at,
                if selected { 7.0 } else { 4.0 },
                if selected {
                    selection_color
                } else {
                    OverlayColor::from_rgba_f32(1.0, 1.0, 1.0, 0.5)
                },
                if selected { 2.0 } else { 1.0 },
            );
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_upright_collider(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        position: Vec3,
        rotation: Quat,
        radius: f32,
        half_height: f32,
        round_caps: bool,
        color: OverlayColor,
    ) {
        let local = |offset: Vec3| position + rotation * offset;
        let up = rotation * Vec3::Y;
        self.draw_circle_3d(view, vp, local(Vec3::new(0.0, half_height, 0.0)), up, radius, color, 1.0);
        self.draw_circle_3d(view, vp, local(Vec3::new(0.0, -half_height, 0.0)), up, radius, color, 1.0);
        const SIDES: [Vec3; 4] = [Vec3::X, Vec3::NEG_X, Vec3::Z, Vec3::NEG_Z];
        for side in SIDES {
            self.draw_line_3d(
                view,
                vp,
                local(side * radius + Vec3::new(0.0, half_height, 0.0)),
                local(side * radius - Vec3::new(0.0, half_height, 0.0)),
                color,
                1.0,
            );
        }
        if !round_caps {
            return;
        }
        for end in [1.0f32, -1.0f32] {
            for side in [Vec3::X, Vec3::Z] {
                let mut prev = local(side * radius + Vec3::new(0.0, end * half_height, 0.0));
                for i in 1..=16 {
                    let angle = (i as f32 / 16.0) * PI;
                    let pt = local(
                        side * radius * angle.cos()
                            + Vec3::new(0.0, end * (half_height + radius * angle.sin()), 0.0),
                    );
                    self.draw_line_3d(view, vp, prev, pt, color, 1.0);
                    prev = pt;
                }
            }
        }
    }

    fn draw_axis_sphere(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        position: Vec3,
        radius: f32,
        color: OverlayColor,
    ) {
        for axis in 0..3 {
            let mut prev = Vec3::ZERO;
            for i in 0..=32 {
                let angle = i as f32 * TAU / 32.0;
                let mut offset = Vec3::ZERO;
                offset[(axis + 1) % 3] = angle.cos() * radius;
                offset[(axis + 2) % 3] = angle.sin() * radius;
                if i > 0 {
                    self.draw_line_3d(view, vp, position + prev, position + offset, color, 1.0);
                }
                prev = offset;
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_audio_cone(
        &mut self,
        view: &ViewState,
        vp: Mat4,
        position: Vec3,
        fwd: Vec3,
        right: Vec3,
        up: Vec3,
        cone_len: f32,
        angle_deg: f32,
        color: OverlayColor,
    ) {
        let half_rad = (angle_deg * 0.5).clamp(1.0, 179.0).to_radians();
        let r = half_rad.sin() * cone_len;
        let d = half_rad.cos() * cone_len;
        let center = position + fwd * d;
        let mut prev = Vec3::ZERO;
        for i in 0..=24 {
            let a = i as f32 * TAU / 24.0;
            let pt = center + (right * a.cos() + up * a.sin()) * r;
            if i > 0 {
                self.draw_line_3d(view, vp, prev, pt, color, 1.0);
            }
            if i % 6 == 0 {
                self.draw_line_3d(view, vp, position, pt, color, 1.0);
            }
            prev = pt;
        }
    }
}

// ------------------------------------------------ Scene Gizmo Descriptions ---

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct PlaneColliderGizmo {
    pub normal: Vec3,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct BoxColliderGizmo {
    pub size: Vec3,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct SphereColliderGizmo {
    pub radius: f32,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct CapsuleColliderGizmo {
    pub radius: f32,
    pub height: f32,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct CylinderColliderGizmo {
    pub radius: f32,
    pub height: f32,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct CameraGizmo {
    pub fov_deg: f32,
    pub fit_height: f32,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct AreaLightGizmo {
    pub size: Vec2,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct LightProbeVolumeGizmo {
    pub size: Vec3,
    pub resolution: IVec3,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct PointLightGizmo {
    pub range: f32,
}

#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct AudioSourceGizmo {
    pub spatial_blend: f32,
    pub min_distance: f32,
    pub max_distance: f32,
    pub cone_inner_angle: f32,
    pub cone_outer_angle: f32,
}

/// Lightweight scene node descriptor passed to `OverlayBatch::draw_node_gizmo`.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct SceneGizmoNode {
    pub uid: u64,
    pub name: String,
    pub is_root: bool,
    pub selected: bool,
    pub has_mesh: bool,
    pub world_position: Vec3,
    pub world_rotation: Quat,
    pub world_scale: Vec3,
    pub selection_bounds: Option<NodeWorldBounds>,
    pub plane_collider: Option<PlaneColliderGizmo>,
    pub box_collider: Option<BoxColliderGizmo>,
    pub sphere_collider: Option<SphereColliderGizmo>,
    pub capsule_collider: Option<CapsuleColliderGizmo>,
    pub cylinder_collider: Option<CylinderColliderGizmo>,
    pub camera: Option<CameraGizmo>,
    pub directional_light: bool,
    pub area_light: Option<AreaLightGizmo>,
    pub light_probe_volume: Option<LightProbeVolumeGizmo>,
    pub point_light: Option<PointLightGizmo>,
    pub audio_source: Option<AudioSourceGizmo>,
}

impl Default for SceneGizmoNode {
    fn default() -> Self {
        Self {
            uid: 0,
            name: String::new(),
            is_root: false,
            selected: false,
            has_mesh: false,
            world_position: Vec3::ZERO,
            world_rotation: Quat::IDENTITY,
            world_scale: Vec3::ONE,
            selection_bounds: None,
            plane_collider: None,
            box_collider: None,
            sphere_collider: None,
            capsule_collider: None,
            cylinder_collider: None,
            camera: None,
            directional_light: false,
            area_light: None,
            light_probe_volume: None,
            point_light: None,
            audio_source: None,
        }
    }
}

// ------------------------------------------------------------ Scene Picking ---

/// Node descriptor for pure-Rust viewport picking (matches `EditorScene::PickNode`).
#[derive(Clone, Copy, Debug, PartialEq, Serialize, Deserialize)]
pub struct PickCandidate {
    pub uid: u64,
    pub world_position: Vec3,
    pub bounds: Option<NodeWorldBounds>,
    pub plane_normal: Option<Vec3>,
    pub camera_fit_height: Option<f32>,
}

/// Pick the best scene node under viewport pixel `mouse` using the 4-tier
/// priority from `EditorScene::PickNode` (`Bounds < Marker < Plane < CameraFrame`).
pub fn pick_node(
    mouse: Vec2,
    view: &ViewState,
    candidates: &[PickCandidate],
    game_aspect: f32,
) -> Option<u64> {
    const TIER_BOUNDS: u8 = 0;
    const TIER_MARKER: u8 = 1;
    const TIER_PLANE: u8 = 2;
    const TIER_CAMERA_FRAME: u8 = 3;

    let ray = view.screen_point_to_ray(mouse);
    let vp = view.view_projection_matrix();

    let mut best_uid: Option<u64> = None;
    let mut best_tier: u8 = u8::MAX;
    let mut best_dist: f32 = 0.0;
    let mut best_size: f32 = 0.0;

    let mut consider = |uid: u64, tier: u8, distance: f32, size: f32| {
        let mut better = tier < best_tier;
        if tier == best_tier {
            let tol = 1e-4 * best_dist.abs().max(1.0);
            if distance < best_dist - tol {
                better = true;
            } else if (distance - best_dist).abs() <= tol {
                better = size < best_size;
            }
        }
        if better {
            best_uid = Some(uid);
            best_tier = tier;
            best_dist = distance;
            best_size = size;
        }
    };

    for cand in candidates {
        if let Some(b) = cand.bounds {
            let mut min = b.local_min;
            let mut max = b.local_max;
            for i in 0..3 {
                if max[i] - min[i] < 1e-4 {
                    min[i] -= 1e-3;
                    max[i] += 1e-3;
                }
            }
            let inv = b.model.inverse();
            let local_origin = inv.transform_point3(ray.origin);
            let local_dir = inv.transform_vector3(ray.direction);
            if let Some(t) = ray_box_intersect(local_origin, local_dir, min, max) {
                let extent = b.model.transform_vector3(max - min).abs();
                let size = extent.x.max(1e-3) * extent.y.max(1e-3) * extent.z.max(1e-3);
                consider(cand.uid, TIER_BOUNDS, t, size);
            }
            continue;
        }

        if let Some(normal) = cand.plane_normal
            && view.view_2d
            && normal.truncate().length() > 1e-4
            && normal.z.abs() < 1e-4
        {
            let n = normal.truncate().normalize();
            let along = Vec3::new(-n.y, n.x, 0.0);
            let reach = 1e4 * view.world_per_pixel(cand.world_position);
            if let (Some(a), Some(b)) = (
                view.project_world_to_screen_with_vp(vp, cand.world_position - along * reach),
                view.project_world_to_screen_with_vp(vp, cand.world_position + along * reach),
            ) {
                let d = distance_to_segment_2d(mouse, a, b);
                if d < PICK_RADIUS_PIXELS {
                    consider(cand.uid, TIER_PLANE, d, 0.0);
                }
            }
            continue;
        }

        if let Some(fit_h) = cand.camera_fit_height
            && fit_h > 0.0
        {
            let half_h = fit_h * 0.5;
            let half_w = half_h * game_aspect;
            let c = Vec3::new(cand.world_position.x, cand.world_position.y, 0.0);
            let corners = [
                c + Vec3::new(-half_w, -half_h, 0.0),
                c + Vec3::new(half_w, -half_h, 0.0),
                c + Vec3::new(half_w, half_h, 0.0),
                c + Vec3::new(-half_w, half_h, 0.0),
            ];
            let mut proj = [Vec2::ZERO; 4];
            let mut visible = true;
            for i in 0..4 {
                if let Some(p) = view.project_world_to_screen_with_vp(vp, corners[i]) {
                    proj[i] = p;
                } else {
                    visible = false;
                    break;
                }
            }
            if visible {
                let mut dist = f32::MAX;
                for i in 0..4 {
                    dist = dist.min(distance_to_segment_2d(mouse, proj[i], proj[(i + 1) % 4]));
                }
                if dist < PICK_RADIUS_PIXELS {
                    consider(cand.uid, TIER_CAMERA_FRAME, dist, 0.0);
                    continue;
                }
            }
        }

        if let Some(screen) = view.project_world_to_screen_with_vp(vp, cand.world_position) {
            let d = (mouse - screen).length();
            if d < PICK_RADIUS_PIXELS * 1.8 {
                consider(cand.uid, TIER_MARKER, d, 0.0);
            }
        }
    }

    best_uid
}

// --------------------------------------------------- High-Level SceneView ---

/// Convenience facade tying `CameraController` + `GizmoController` together for
/// full viewport overlay rendering and interaction.
#[derive(Clone, Debug, Default)]
pub struct SceneView {
    pub camera: CameraController,
    pub gizmo: GizmoController,
    pub game_aspect: f32,
}

impl SceneView {
    pub fn new_3d(viewport_size: Vec2) -> Self {
        Self {
            camera: CameraController::new(ViewState::new_3d(viewport_size)),
            gizmo: GizmoController::new(),
            game_aspect: DEFAULT_GAME_ASPECT,
        }
    }

    pub fn new_2d(viewport_size: Vec2) -> Self {
        Self {
            camera: CameraController::new(ViewState::new_2d(viewport_size)),
            gizmo: GizmoController::new(),
            game_aspect: DEFAULT_GAME_ASPECT,
        }
    }

    /// Build a complete GPUI-ready `OverlayBatch` (grid, node gizmos, active
    /// tool handles, and 3D axis indicator), matching `EditorScene::RenderOverlays`.
    #[allow(clippy::too_many_arguments)]
    pub fn build_overlays(
        &mut self,
        nodes: &[SceneGizmoNode],
        selected_target: Option<&GizmoTargetTransform>,
        local_mouse: Vec2,
        hovered: bool,
        alt_down: bool,
        right_down: bool,
    ) -> OverlayBatch {
        let mut batch = OverlayBatch::new();
        let view = &self.camera.view;
        batch.draw_grid(view);
        for node in nodes {
            batch.draw_node_gizmo(view, node, self.game_aspect);
        }
        self.gizmo.update_hover(
            local_mouse,
            hovered && !alt_down && !right_down,
            alt_down,
            right_down,
            selected_target,
            view,
        );
        if let Some(target) = selected_target {
            batch.draw_tool_handles(view, &self.gizmo, target);
        }
        batch.draw_axis_indicator(view);
        batch
    }
}
