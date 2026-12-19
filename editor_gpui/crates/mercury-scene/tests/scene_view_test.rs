// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

use glam::{IVec3, Mat4, Vec2, Vec3, Vec4};
use mercury_scene::scene_view::{
    Aabb, AreaLightGizmo, AudioSourceGizmo, BoxColliderGizmo, CameraController, CameraGizmo,
    CameraPreset, CapsuleColliderGizmo, CylinderColliderGizmo, DEFAULT_GAME_ASPECT, FLY_D, FLY_E,
    FLY_Q, FLY_W, GizmoAxis, GizmoController, GizmoHandle, GizmoPlane, GizmoSpace,
    GizmoTargetTransform, GizmoTool, HANDLE_PIXELS, LightProbeVolumeGizmo, NAV_DOWN, NAV_LEFT,
    NAV_RIGHT, NAV_UP, NodeWorldBounds, OVERLAY_CIRCLE, OVERLAY_CIRCLE_FILLED, OVERLAY_LINE,
    OVERLAY_QUAD, OVERLAY_QUAD_FILLED, OVERLAY_RECT, OVERLAY_RECT_FILLED, OVERLAY_TEXT,
    OVERLAY_TRIANGLE_FILLED, OverlayBatch, OverlayColor, PLANE_INNER, PLANE_OUTER, PickCandidate,
    PlaneColliderGizmo, PointLightGizmo, RING_PIXELS, SceneGizmoNode, SceneView,
    SphereColliderGizmo, ViewState, euler_deg_to_quat, orthonormal_basis, pick_node,
    quat_to_euler_deg, ray_plane_intersect,
};

fn assert_vec3_near(a: Vec3, b: Vec3, eps: f32) {
    assert!(
        (a - b).length() <= eps,
        "expected {a:?} ≈ {b:?} (diff={}, eps={eps})",
        (a - b).length()
    );
}

fn assert_vec2_near(a: Vec2, b: Vec2, eps: f32) {
    assert!(
        (a - b).length() <= eps,
        "expected {a:?} ≈ {b:?} (diff={}, eps={eps})",
        (a - b).length()
    );
}

fn assert_near(a: f32, b: f32, eps: f32) {
    assert!(
        (a - b).abs() <= eps,
        "expected {a} ≈ {b} (diff={}, eps={eps})",
        (a - b).abs()
    );
}

// -------------------------------------------- Matrices, Projection & Rays ---

#[test]
fn euler_quat_round_trip_matches_glm_convention() {
    let cases = [
        Vec3::new(0.0, 0.0, 0.0),
        Vec3::new(-25.0, 35.0, 0.0),
        Vec3::new(15.0, -45.0, 30.0),
        Vec3::new(0.0, 0.0, 90.0),
        Vec3::new(-40.0, 20.0, -60.0),
    ];
    for deg in cases {
        let q = euler_deg_to_quat(deg);
        let back = quat_to_euler_deg(q);
        let q2 = euler_deg_to_quat(back);
        // Comparing quaternion equivalence up to sign q == -q
        assert!(
            q.dot(q2).abs() > 0.9999,
            "euler {deg:?} -> {q:?} -> {back:?} -> {q2:?}"
        );
    }

    // Verify camera pitch = -89.9 looks straight down -Y
    let q_top = euler_deg_to_quat(Vec3::new(-89.9, 0.0, 0.0));
    let fwd = q_top * Vec3::NEG_Z;
    assert!(fwd.y < -0.999, "expected downward forward, got {fwd:?}");
}

#[test]
fn perspective_world_to_screen_to_ray_round_trip() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    let test_points = [
        Vec3::ZERO,
        Vec3::new(2.5, 1.2, -1.7),
        Vec3::new(-3.0, -0.5, 2.0),
        Vec3::new(0.0, 3.0, 0.0),
    ];
    for world in test_points {
        let screen = view
            .project_world_to_screen(world)
            .expect("visible point should project");
        let ray = view.screen_point_to_ray(screen);
        let t = (world - ray.origin).dot(ray.direction);
        assert!(t > 0.0, "world point should be in front of ray origin");
        let closest = ray.at(t);
        assert_vec3_near(closest, world, 1e-3);
    }
}

#[test]
fn orthographic_and_2d_world_to_screen_to_ray_round_trip() {
    // 3D orthographic top-down view
    let mut ortho = ViewState::new_3d(Vec2::new(1024.0, 768.0));
    ortho.apply_preset(CameraPreset::Top, None);
    assert!(ortho.orthographic);
    for world in [Vec3::ZERO, Vec3::new(4.0, 0.0, -3.0), Vec3::new(-2.0, 1.5, 2.5)] {
        let px = ortho
            .project_world_to_screen(world)
            .expect("point should project in ortho");
        let ray = ortho.screen_point_to_ray(px);
        let t = (world - ray.origin).dot(ray.direction);
        assert_vec3_near(ray.at(t), world, 1e-3);
    }

    // 2D view (looking down -Z)
    let view2d = ViewState::new_2d(Vec2::new(800.0, 600.0));
    for world in [Vec3::ZERO, Vec3::new(12.0, -8.5, 0.0), Vec3::new(-20.0, 15.0, 0.0)] {
        let px = view2d
            .project_world_to_screen(world)
            .expect("point should project in 2D");
        let ray = view2d.screen_point_to_ray(px);
        let hit = ray_plane_intersect(ray.origin, ray.direction, Vec3::ZERO, Vec3::Z)
            .expect("ray should hit Z=0 plane");
        assert_vec3_near(hit, world, 1e-3);
    }
}

#[test]
fn depth_zero_to_one_clip_space_and_behind_camera_rejection() {
    let view = ViewState::new_3d(Vec2::new(1000.0, 1000.0));
    let vp = view.view_projection_matrix();
    let eye = view.camera_position();
    let fwd = view.forward();

    let near_pt = eye + fwd * view.near;
    let far_pt = eye + fwd * view.far;
    let clip_near = vp * near_pt.extend(1.0);
    let clip_far = vp * far_pt.extend(1.0);
    assert_near(clip_near.z / clip_near.w, 0.0, 1e-4);
    assert_near(clip_far.z / clip_far.w, 1.0, 1e-4);

    // Point behind the camera must return None
    let behind = eye - fwd * 5.0;
    assert!(view.project_world_to_screen(behind).is_none());

    // Target projects to exact viewport center
    let center = view.project_world_to_screen(view.target).unwrap();
    assert_vec2_near(center, Vec2::new(500.0, 500.0), 1e-2);
}

// ------------------------------------------ CameraController & Presets ---

#[test]
fn camera_3d_orbit_pan_zoom_and_fly_invariants() {
    let mut ctrl = CameraController::new(ViewState::new_3d(Vec2::new(1280.0, 720.0)));
    let initial_target = ctrl.view.target;
    let initial_dist = ctrl.view.distance;

    // Orbit keeps target and distance fixed, updates yaw/pitch & clamps pitch
    ctrl.begin_orbit();
    assert!(ctrl.orbit(Vec2::new(100.0, -50.0)));
    assert_vec3_near(ctrl.view.target, initial_target, 1e-5);
    assert_near(ctrl.view.distance, initial_dist, 1e-5);
    assert_near(
        (ctrl.view.position - ctrl.view.target).length(),
        initial_dist,
        1e-4,
    );
    ctrl.orbit(Vec2::new(0.0, -10_000.0));
    assert_near(ctrl.view.pitch, 89.0, 1e-4);
    ctrl.orbit(Vec2::new(0.0, 10_000.0));
    assert_near(ctrl.view.pitch, -89.0, 1e-4);
    ctrl.end_orbit();

    // Pan shifts target & eye strictly perpendicular to forward
    let fwd = ctrl.view.forward();
    let before_target = ctrl.view.target;
    let before_pos = ctrl.view.position;
    assert!(ctrl.pan(Vec2::new(80.0, -40.0)));
    let delta_target = ctrl.view.target - before_target;
    let delta_pos = ctrl.view.position - before_pos;
    assert_vec3_near(delta_target, delta_pos, 1e-4);
    assert_near(delta_target.dot(fwd), 0.0, 1e-4);

    // 3D zoom scales distance by 0.85^steps
    let d0 = ctrl.view.distance;
    assert!(ctrl.zoom(2.0, Vec2::new(640.0, 360.0)));
    assert_near(ctrl.view.distance, d0 * 0.85f32.powi(2), 1e-4);

    // Right-click fly look keeps eye fixed while rotating target
    ctrl.view.pitch = -20.0;
    ctrl.view.sync_position();
    let eye_before = ctrl.view.camera_position();
    assert!(ctrl.fly_look(Vec2::new(120.0, 40.0)));
    assert_vec3_near(ctrl.view.camera_position(), eye_before, 1e-3);

    // WASD/QE ignored without right_down, active with right_down + Shift 3x boost
    let t_before = ctrl.view.target;
    assert!(!ctrl.fly_move(FLY_W | FLY_D | FLY_E, false, false, 0.1));
    assert_vec3_near(ctrl.view.target, t_before, 1e-6);

    assert!(ctrl.fly_move(FLY_W, true, false, 0.1));
    let step_normal = (ctrl.view.target - t_before).length();
    let t_mid = ctrl.view.target;
    assert!(ctrl.fly_move(FLY_W, true, true, 0.1));
    let step_boost = (ctrl.view.target - t_mid).length();
    assert_near(step_boost / step_normal, 3.0, 1e-3);

    // E/Q fly vertically along world Y
    let y0 = ctrl.view.target.y;
    assert!(ctrl.fly_move(FLY_E, true, false, 0.1));
    assert!(ctrl.view.target.y > y0);
    let y1 = ctrl.view.target.y;
    assert!(ctrl.fly_move(FLY_Q, true, false, 0.1));
    assert!(ctrl.view.target.y < y1);

    // Arrow keys work even without right_down
    let before_arrow = ctrl.view.target;
    assert!(ctrl.fly_move(NAV_UP | NAV_RIGHT, false, false, 0.1));
    assert!((ctrl.view.target - before_arrow).length() > 0.1);
}

#[test]
fn camera_2d_pan_and_cursor_centered_zoom_invariant() {
    let mut ctrl = CameraController::new(ViewState::new_2d(Vec2::new(1000.0, 800.0)));
    let cursor = Vec2::new(260.0, 190.0);

    let ray_before = ctrl.view.screen_point_to_ray(cursor);
    let world_before =
        ray_plane_intersect(ray_before.origin, ray_before.direction, Vec3::ZERO, Vec3::Z).unwrap();

    // Zoom in under off-center cursor: the world point under cursor stays pinned!
    assert!(ctrl.zoom(3.0, cursor));
    let ray_after = ctrl.view.screen_point_to_ray(cursor);
    let world_after =
        ray_plane_intersect(ray_after.origin, ray_after.direction, Vec3::ZERO, Vec3::Z).unwrap();
    assert_vec3_near(world_after, world_before, 1e-2);

    // 2D panning via arrows & shift boost
    let t0 = ctrl.view.target;
    assert!(ctrl.fly_move(NAV_RIGHT | NAV_UP, false, false, 0.1));
    let d1 = (ctrl.view.target - t0).length();
    let t1 = ctrl.view.target;
    assert!(ctrl.fly_move(NAV_LEFT | NAV_DOWN, false, true, 0.1));
    let d2 = (ctrl.view.target - t1).length();
    assert_near(d2 / d1, 2.5, 1e-3);
    assert_near(ctrl.view.target.z, 0.0, 1e-6);

    // RMB drag pans in 2D via unified update_navigation
    let t2 = ctrl.view.target;
    assert!(ctrl.update_navigation(Vec2::new(50.0, -30.0), false, true, false, 0, false, 0.0));
    assert!(ctrl.view.target.x < t2.x);
    assert!(ctrl.view.target.y < t2.y);
}

#[test]
fn camera_presets_framing_and_smooth_interpolation() {
    let bounds = Aabb::new(Vec3::new(-4.0, 0.0, -6.0), Vec3::new(8.0, 4.0, 2.0));
    let mut view = ViewState::new_3d(Vec2::new(1280.0, 720.0));

    // Focus bounds keeps all 8 corners inside the viewport
    view.focus_bounds(bounds);
    assert_vec3_near(view.target, bounds.center(), 1e-4);
    for i in 0..8 {
        let corner = Vec3::new(
            if i & 1 != 0 { bounds.max.x } else { bounds.min.x },
            if i & 2 != 0 { bounds.max.y } else { bounds.min.y },
            if i & 4 != 0 { bounds.max.z } else { bounds.min.z },
        );
        let px = view.project_world_to_screen(corner).unwrap();
        assert!(
            px.x >= 0.0 && px.x <= 1280.0 && px.y >= 0.0 && px.y <= 720.0,
            "corner {corner:?} projected outside viewport at {px:?}"
        );
    }

    // Presets & name parsing
    assert_eq!(CameraPreset::from_name("perspective"), Some(CameraPreset::Perspective));
    assert_eq!(CameraPreset::from_name("isometric"), Some(CameraPreset::Isometric));
    assert_eq!(CameraPreset::from_name("top"), Some(CameraPreset::Top));
    assert_eq!(CameraPreset::from_name("front"), Some(CameraPreset::Front));
    assert_eq!(CameraPreset::from_name("right"), Some(CameraPreset::Right));
    assert_eq!(CameraPreset::from_name("left"), Some(CameraPreset::Left));
    assert_eq!(CameraPreset::from_name("back"), Some(CameraPreset::Back));
    assert_eq!(CameraPreset::from_name("bottom"), Some(CameraPreset::Bottom));
    assert_eq!(CameraPreset::from_name("2d"), Some(CameraPreset::View2D));
    assert_eq!(CameraPreset::from_name("unknown"), None);

    view.apply_preset(CameraPreset::Top, Some(bounds));
    assert!(view.orthographic);
    assert!(view.forward().y < -0.999);
    assert_vec3_near(view.target, bounds.center(), 1e-4);

    view.apply_preset(CameraPreset::Right, Some(bounds));
    assert!(!view.orthographic);
    assert_vec3_near(view.forward(), Vec3::NEG_X, 1e-4);

    view.apply_preset(CameraPreset::Front, Some(bounds));
    assert_vec3_near(view.forward(), Vec3::NEG_Z, 1e-4);

    // Smooth camera transition converges cleanly to goal
    let mut ctrl = CameraController::new(ViewState::new_3d(Vec2::new(1280.0, 720.0)));
    ctrl.smooth_apply_preset(CameraPreset::Right, Some(bounds), 12.0);
    assert!(ctrl.is_transitioning());
    for _ in 0..150 {
        ctrl.tick_smooth(1.0 / 60.0);
    }
    assert!(!ctrl.is_transitioning());
    assert_vec3_near(ctrl.view.target, bounds.center(), 1e-3);
    assert_near(ctrl.view.yaw, 90.0, 1e-2);
    assert_near(ctrl.view.pitch, 0.0, 1e-2);
}

// --------------------------------------------------- Gizmo Hit Testing ---

#[test]
fn move_gizmo_hit_test_all_axes_planes_center_and_select_tool() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    let target = GizmoTargetTransform::from_local(Vec3::ZERO, Vec3::ZERO, Vec3::ONE);
    let mut gizmo = GizmoController::new();
    gizmo.tool = GizmoTool::Move;
    gizmo.space = GizmoSpace::World;

    let origin = target.world_position;
    let wpp = view.world_per_pixel(origin);
    let length = HANDLE_PIXELS * wpp;

    // 1. Center handle
    let center_px = view.project_world_to_screen(origin).unwrap();
    let center_ray = view.screen_point_to_ray(center_px);
    assert_eq!(gizmo.hit_test(center_ray, &target, &view), Some(GizmoHandle::Center));

    // 2. X, Y, Z axis shafts (at 75% along each handle)
    for axis in GizmoAxis::ALL {
        let pt = origin + axis.unit_vec() * (length * 0.75);
        let px = view.project_world_to_screen(pt).unwrap();
        let ray = view.screen_point_to_ray(px);
        assert_eq!(
            gizmo.hit_test(ray, &target, &view),
            Some(GizmoHandle::Axis(axis)),
            "failed to hit Move axis {axis:?}"
        );
    }

    // 3. YZ, XZ, XY plane quads (at midpoint between PLANE_INNER and PLANE_OUTER)
    let to_cam = view.camera_position() - origin;
    let mid_frac = 0.5 * (PLANE_INNER + PLANE_OUTER);
    for plane in GizmoPlane::ALL {
        let (a_ax, b_ax) = plane.spanning_axes();
        let mut a = a_ax.unit_vec();
        let mut b = b_ax.unit_vec();
        if a.dot(to_cam) < 0.0 {
            a = -a;
        }
        if b.dot(to_cam) < 0.0 {
            b = -b;
        }
        let quad_mid = origin + (a + b) * (mid_frac * length);
        let px = view.project_world_to_screen(quad_mid).unwrap();
        let ray = view.screen_point_to_ray(px);
        assert_eq!(
            gizmo.hit_test(ray, &target, &view),
            Some(GizmoHandle::Plane(plane)),
            "failed to hit Move plane {plane:?}"
        );
    }

    // 4. Empty space misses
    let miss_ray = view.screen_point_to_ray(Vec2::new(20.0, 20.0));
    assert_eq!(gizmo.hit_test(miss_ray, &target, &view), None);

    // 5. Select tool disables gizmo hit-testing
    gizmo.tool = GizmoTool::Select;
    assert_eq!(gizmo.hit_test(center_ray, &target, &view), None);

    // 6. Highlighted axes helper for multi-axis planes & center
    assert_eq!(GizmoHandle::Axis(GizmoAxis::Y).highlighted_axes(), [false, true, false]);
    assert_eq!(GizmoHandle::Plane(GizmoPlane::XY).highlighted_axes(), [true, true, false]);
    assert_eq!(GizmoHandle::Plane(GizmoPlane::XZ).highlighted_axes(), [true, false, true]);
    assert_eq!(GizmoHandle::Plane(GizmoPlane::YZ).highlighted_axes(), [false, true, true]);
    assert_eq!(GizmoHandle::Center.highlighted_axes(), [true, true, true]);
}

#[test]
fn rotate_and_scale_gizmo_hit_testing_3d_and_2d() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    let target = GizmoTargetTransform::from_local(Vec3::ZERO, Vec3::new(0.0, 45.0, 0.0), Vec3::ONE);
    let mut gizmo = GizmoController::new();
    gizmo.tool = GizmoTool::Rotate;
    gizmo.space = GizmoSpace::World;

    let origin = target.world_position;
    let wpp = view.world_per_pixel(origin);
    let ring_r = RING_PIXELS * wpp;

    // Pick points on each of the 3 rotation rings far from ring intersections
    for axis in GizmoAxis::ALL {
        let (u, v) = orthonormal_basis(axis.unit_vec());
        // Sample around the ring to find a point whose distance to the other 2 rings is large
        let mut hit_this_axis = false;
        for step in 0..24 {
            let angle = (step as f32 / 24.0) * std::f32::consts::TAU;
            let pt = origin + (u * angle.cos() + v * angle.sin()) * ring_r;
            let px = view.project_world_to_screen(pt).unwrap();
            let ray = view.screen_point_to_ray(px);
            if gizmo.hit_test(ray, &target, &view) == Some(GizmoHandle::Axis(axis)) {
                hit_this_axis = true;
                break;
            }
        }
        assert!(hit_this_axis, "failed to hit Rotate ring {axis:?}");
    }

    // 2D mode: Rotate only hits Z ring
    let view2d = ViewState::new_2d(Vec2::new(800.0, 600.0));
    let r2d = RING_PIXELS * view2d.world_per_pixel(Vec3::ZERO);
    let px_z_ring = view2d.project_world_to_screen(Vec3::new(r2d, 0.0, 0.0)).unwrap();
    assert_eq!(
        gizmo.hit_test_screen(px_z_ring, &target, &view2d),
        Some(GizmoHandle::Axis(GizmoAxis::Z))
    );

    // Scale tool always uses Local rotation even when space == World
    gizmo.tool = GizmoTool::Scale;
    gizmo.space = GizmoSpace::World;
    let length = HANDLE_PIXELS * wpp;
    let local_x = target.world_rotation * Vec3::X;
    let px_local_x = view
        .project_world_to_screen(origin + local_x * (length * 0.75))
        .unwrap();
    assert_eq!(
        gizmo.hit_test_screen(px_local_x, &target, &view),
        Some(GizmoHandle::Axis(GizmoAxis::X))
    );
    let center_px = view.project_world_to_screen(origin).unwrap();
    assert_eq!(
        gizmo.hit_test_screen(center_px, &target, &view),
        Some(GizmoHandle::Center)
    );
}

// ------------------------------------ Gizmo Drag & Snapping Transforms ---

#[test]
fn move_drag_local_vs_world_and_ctrl_grid_snapping() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    // Object rotated 90° around Y: local +X points along world -Z!
    let target = GizmoTargetTransform::from_local(
        Vec3::new(1.0, 0.0, 2.0),
        Vec3::new(0.0, 90.0, 0.0),
        Vec3::ONE,
    );

    // 1. World-space X drag moves strictly along +X
    let mut gizmo = GizmoController::new();
    gizmo.tool = GizmoTool::Move;
    gizmo.space = GizmoSpace::World;
    let start_px = view.project_world_to_screen(target.world_position).unwrap();
    let end_px = view
        .project_world_to_screen(target.world_position + Vec3::new(2.3, 0.0, 0.0))
        .unwrap();
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::X), start_px, target, &view));
    let res = gizmo.update_drag(end_px, false, &view).unwrap();
    assert_vec3_near(res.position, Vec3::new(3.3, 0.0, 2.0), 1e-2);

    // With Ctrl snap (3D move step = 0.5): 3.3 snaps to 3.5!
    let snapped = gizmo.update_drag(end_px, true, &view).unwrap();
    assert_vec3_near(snapped.position, Vec3::new(3.5, 0.0, 2.0), 1e-3);
    let final_res = gizmo.end_drag().unwrap();
    assert_eq!(final_res, snapped);
    assert!(!gizmo.is_dragging());

    // 2. Local-space X drag on 90° Y-rotated node moves along world -Z!
    gizmo.space = GizmoSpace::Local;
    let local_x = target.world_rotation * Vec3::X; // (0, 0, -1)
    assert_vec3_near(local_x, Vec3::NEG_Z, 1e-4);
    let end_local_px = view
        .project_world_to_screen(target.world_position + local_x * 1.7)
        .unwrap();
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::X), start_px, target, &view));
    let res_local = gizmo.update_drag(end_local_px, false, &view).unwrap();
    assert_vec3_near(res_local.position, Vec3::new(1.0, 0.0, 0.3), 1e-2);

    // Local Ctrl snap rounds delta (1.7 -> 1.5), so 2.0 - 1.5 = 0.5
    let res_local_snap = gizmo.update_drag(end_local_px, true, &view).unwrap();
    assert_vec3_near(res_local_snap.position, Vec3::new(1.0, 0.0, 0.5), 1e-3);
    assert!(gizmo.cancel_drag().is_some());

    // 3. Plane XZ drag keeps Y fixed
    gizmo.space = GizmoSpace::World;
    let end_plane_px = view
        .project_world_to_screen(target.world_position + Vec3::new(1.4, 0.0, -2.6))
        .unwrap();
    assert!(gizmo.begin_drag(GizmoHandle::Plane(GizmoPlane::XZ), start_px, target, &view));
    let res_plane = gizmo.update_drag(end_plane_px, false, &view).unwrap();
    assert_near(res_plane.position.y, target.local_position.y, 1e-4);
    assert_vec3_near(res_plane.position, Vec3::new(2.4, 0.0, -0.6), 1e-2);

    let res_plane_snap = gizmo.update_drag(end_plane_px, true, &view).unwrap();
    assert_vec3_near(res_plane_snap.position, Vec3::new(2.5, 0.0, -0.5), 1e-3);
    gizmo.end_drag();
}

#[test]
fn move_drag_with_parent_rotation_and_scale() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    // Parent rotated 90° around Y and scaled 2x on all axes
    let parent_rot = euler_deg_to_quat(Vec3::new(0.0, 90.0, 0.0));
    let parent_scale = Vec3::splat(2.0);
    let target = GizmoTargetTransform::with_parent(
        Vec3::ZERO,
        Vec3::ZERO,
        Vec3::ONE,
        Vec3::ZERO,
        parent_rot,
        parent_scale,
    );

    let mut gizmo = GizmoController::new();
    gizmo.tool = GizmoTool::Move;
    gizmo.space = GizmoSpace::World;

    // Drag +4.0 along World +X.
    // Parent +Z points along World +X (rotate (0,0,1) by +90° about Y -> (+1,0,0)).
    // Divided by parent_scale = 2.0 => local_position should become (0, 0, +2.0)!
    let start_px = view.project_world_to_screen(Vec3::ZERO).unwrap();
    let end_px = view.project_world_to_screen(Vec3::new(4.0, 0.0, 0.0)).unwrap();
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::X), start_px, target, &view));
    let res = gizmo.update_drag(end_px, false, &view).unwrap();
    assert_vec3_near(res.position, Vec3::new(0.0, 0.0, 2.0), 1e-2);
}

#[test]
fn rotate_and_scale_drag_with_ctrl_snapping() {
    // 1. Rotate around Z in 2D view (pure-Z path) + 15° Ctrl snapping
    let view2d = ViewState::new_2d(Vec2::new(800.0, 600.0));
    let target = GizmoTargetTransform::from_local(Vec3::ZERO, Vec3::ZERO, Vec3::ONE);
    let center = view2d.project_world_to_screen(Vec3::ZERO).unwrap();

    let mut gizmo = GizmoController::new();
    gizmo.tool = GizmoTool::Rotate;
    gizmo.space = GizmoSpace::Local;

    // Start to the right of center (angle 0 in screen coords), drag 37° counter-clockwise on screen (-Y is up)
    let r = 80.0f32;
    let start_px = center + Vec2::new(r, 0.0);
    let rad = 37.0f32.to_radians();
    let drag_px = center + Vec2::new(r * rad.cos(), -r * rad.sin());

    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::Z), start_px, target, &view2d));
    let rot_free = gizmo.update_drag(drag_px, false, &view2d).unwrap();
    assert_near(rot_free.rotation_deg.z, 37.0, 0.2);

    // Drag to 37° again with Ctrl snap (step = 15° -> 30°; note accum persists so test fresh session)
    gizmo.end_drag();
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::Z), start_px, target, &view2d));
    let rot_snap = gizmo.update_drag(drag_px, true, &view2d).unwrap();
    assert_near(rot_snap.rotation_deg.z, 30.0, 0.05);
    assert!(
        rot_snap
            .rotation_quat
            .dot(euler_deg_to_quat(Vec3::new(0.0, 0.0, 30.0)))
            .abs()
            > 0.9999
    );
    gizmo.end_drag();

    // 2. Scale axis drag + Ctrl 0.1 snapping
    let view3d = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    gizmo.tool = GizmoTool::Scale;
    let wpp = view3d.world_per_pixel(Vec3::ZERO);
    let handle_len = HANDLE_PIXELS * wpp;
    let start_px = view3d.project_world_to_screen(Vec3::ZERO).unwrap();
    // Drag +0.43 handle lengths along +X => scale.x ≈ 1.43, snaps to 1.4
    let end_px = view3d
        .project_world_to_screen(Vec3::new(handle_len * 0.43, 0.0, 0.0))
        .unwrap();
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::X), start_px, target, &view3d));
    let scale_free = gizmo.update_drag(end_px, false, &view3d).unwrap();
    assert_near(scale_free.scale.x, 1.43, 0.03);
    assert_near(scale_free.scale.y, 1.0, 1e-4);
    assert_near(scale_free.scale.z, 1.0, 1e-4);

    let scale_snap = gizmo.update_drag(end_px, true, &view3d).unwrap();
    assert_near(scale_snap.scale.x, 1.4, 1e-3);
    gizmo.end_drag();

    // 3. Uniform center scale drag + Ctrl 0.1 snapping & 0.01 floor
    assert!(gizmo.begin_drag(GizmoHandle::Center, start_px, target, &view3d));
    let uni_free = gizmo
        .update_drag(start_px + Vec2::new(64.0, 0.0), false, &view3d)
        .unwrap();
    assert_vec3_near(uni_free.scale, Vec3::splat(1.64), 1e-3);

    let uni_snap = gizmo
        .update_drag(start_px + Vec2::new(64.0, 0.0), true, &view3d)
        .unwrap();
    assert_vec3_near(uni_snap.scale, Vec3::splat(1.6), 1e-3);

    // Dragging far left clamps to 0.01 (never negative/zero)
    let uni_min = gizmo
        .update_drag(start_px + Vec2::new(-500.0, 0.0), false, &view3d)
        .unwrap();
    assert_vec3_near(uni_min.scale, Vec3::splat(0.01), 1e-3);
    gizmo.end_drag();
}

// ----------------------------------------- OverlayBatch & Scene Picking ---

#[test]
fn overlay_color_packing_matches_theme_unpack_rgba() {
    let c = OverlayColor::new(0x12, 0x34, 0x56, 0x78);
    let packed = c.pack_rgba_u32();
    assert_eq!(packed, 0x7856_3412);
    assert_eq!(OverlayColor::unpack_rgba_u32(packed), c);
}

#[test]
fn overlay_batch_generates_gizmos_aabb_grid_axis_indicator_and_components() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    let target = GizmoTargetTransform::from_local(Vec3::ZERO, Vec3::ZERO, Vec3::ONE);
    let mut gizmo = GizmoController::new();

    // 1. Move gizmo batch
    gizmo.tool = GizmoTool::Move;
    gizmo.set_hovered_handle(Some(GizmoHandle::Axis(GizmoAxis::X)));
    let mut move_batch = OverlayBatch::new();
    move_batch.draw_tool_handles(&view, &gizmo, &target);
    assert!(move_batch.cmds.iter().any(|c| c.kind == OVERLAY_LINE));
    assert_eq!(
        move_batch
            .cmds
            .iter()
            .filter(|c| c.kind == OVERLAY_TRIANGLE_FILLED)
            .count(),
        3,
        "Move gizmo should emit 3 arrowheads"
    );
    assert!(move_batch.cmds.iter().any(|c| c.kind == OVERLAY_QUAD_FILLED));
    assert!(move_batch.cmds.iter().any(|c| c.kind == OVERLAY_QUAD));
    assert!(move_batch.cmds.iter().any(|c| c.kind == OVERLAY_RECT));
    // Highlighted X axis uses yellow highlight color
    let yellow = OverlayColor::axis_color(GizmoAxis::X, true, 1.0).pack_rgba_u32();
    assert!(move_batch.cmds.iter().any(|c| c.rgba == yellow));

    // 2. Rotate gizmo batch (3 rings × 48 segments + center circle)
    gizmo.tool = GizmoTool::Rotate;
    let mut rot_batch = OverlayBatch::new();
    rot_batch.draw_tool_handles(&view, &gizmo, &target);
    assert!(
        rot_batch
            .cmds
            .iter()
            .filter(|c| c.kind == OVERLAY_LINE)
            .count()
            >= 100
    );
    assert_eq!(
        rot_batch
            .cmds
            .iter()
            .filter(|c| c.kind == OVERLAY_CIRCLE)
            .count(),
        1
    );

    // 3. Scale gizmo batch (3 axis lines + 3 filled rect caps + center rect, 0 arrowheads)
    gizmo.tool = GizmoTool::Scale;
    let mut scale_batch = OverlayBatch::new();
    scale_batch.draw_tool_handles(&view, &gizmo, &target);
    assert_eq!(
        scale_batch
            .cmds
            .iter()
            .filter(|c| c.kind == OVERLAY_RECT_FILLED)
            .count(),
        3
    );
    assert_eq!(
        scale_batch
            .cmds
            .iter()
            .filter(|c| c.kind == OVERLAY_TRIANGLE_FILLED)
            .count(),
        0
    );

    // 4. Selection AABB emits 12 edges
    let mut aabb_batch = OverlayBatch::new();
    aabb_batch.draw_aabb(
        &view,
        view.view_projection_matrix(),
        Aabb::new(Vec3::splat(-1.0), Vec3::splat(1.0)),
        OverlayColor::WHITE,
        2.0,
    );
    assert_eq!(aabb_batch.cmds.len(), 12);

    // 5. 3D Grid & 2D Grid
    let mut grid3d = OverlayBatch::new();
    grid3d.draw_grid(&view);
    assert!(grid3d.cmds.len() > 20);
    assert!(grid3d.cmds.iter().all(|c| c.kind == OVERLAY_LINE));

    let view2d = ViewState::new_2d(Vec2::new(800.0, 600.0));
    let mut grid2d = OverlayBatch::new();
    grid2d.draw_grid(&view2d);
    assert!(grid2d.cmds.len() >= 4);

    // 6. Axis indicator: 3D emits X/Y/Z labels + background circle; 2D emits nothing
    let mut axis_3d = OverlayBatch::new();
    axis_3d.draw_axis_indicator(&view);
    let labels: Vec<&str> = axis_3d
        .cmds
        .iter()
        .filter(|c| c.kind == OVERLAY_TEXT)
        .map(|c| axis_3d.text_for(c))
        .collect();
    assert_eq!(labels.len(), 3);
    assert!(labels.contains(&"X") && labels.contains(&"Y") && labels.contains(&"Z"));
    assert_eq!(
        axis_3d
            .cmds
            .iter()
            .filter(|c| c.kind == OVERLAY_CIRCLE_FILLED)
            .count(),
        4
    );

    let mut axis_2d = OverlayBatch::new();
    axis_2d.draw_axis_indicator(&view2d);
    assert!(axis_2d.is_empty());

    // 7. Full SceneView build_overlays with rich node gizmos + JSON round-trip
    let mut sv = SceneView::new_3d(Vec2::new(1280.0, 720.0));
    let nodes = vec![
        SceneGizmoNode {
            uid: 1,
            name: "ColliderBox".into(),
            selected: true,
            world_position: Vec3::ZERO,
            box_collider: Some(BoxColliderGizmo { size: Vec3::ONE }),
            sphere_collider: Some(SphereColliderGizmo { radius: 0.75 }),
            capsule_collider: Some(CapsuleColliderGizmo {
                radius: 0.4,
                height: 2.0,
            }),
            cylinder_collider: Some(CylinderColliderGizmo {
                radius: 0.4,
                height: 1.5,
            }),
            plane_collider: Some(PlaneColliderGizmo { normal: Vec3::Y }),
            selection_bounds: Some(NodeWorldBounds::from_model_and_local(
                Mat4::IDENTITY,
                Vec3::splat(-0.5),
                Vec3::splat(0.5),
            )),
            ..Default::default()
        },
        SceneGizmoNode {
            uid: 2,
            name: "LightsAndCam".into(),
            selected: true,
            world_position: Vec3::new(2.0, 1.0, 0.0),
            camera: Some(CameraGizmo {
                fov_deg: 60.0,
                fit_height: 0.0,
            }),
            directional_light: true,
            area_light: Some(AreaLightGizmo {
                size: Vec2::new(2.0, 1.0),
            }),
            light_probe_volume: Some(LightProbeVolumeGizmo {
                size: Vec3::splat(4.0),
                resolution: IVec3::new(2, 2, 2),
            }),
            point_light: Some(PointLightGizmo { range: 3.0 }),
            audio_source: Some(AudioSourceGizmo {
                spatial_blend: 1.0,
                min_distance: 1.0,
                max_distance: 10.0,
                cone_inner_angle: 45.0,
                cone_outer_angle: 90.0,
            }),
            ..Default::default()
        },
    ];
    let full = sv.build_overlays(&nodes, Some(&target), Vec2::new(640.0, 360.0), true, false, false);
    assert!(!full.is_empty());

    let json = serde_json::to_string(&full).expect("OverlayBatch should serialize");
    let decoded: OverlayBatch = serde_json::from_str(&json).expect("OverlayBatch should deserialize");
    assert_eq!(full, decoded);
}

#[test]
fn scene_picking_respects_bounds_depth_volume_and_tier_priority() {
    let view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    let origin_px = view.project_world_to_screen(Vec3::ZERO).unwrap();

    // Two overlapping boxes at the same depth: smaller volume wins
    let big_box = PickCandidate {
        uid: 10,
        world_position: Vec3::ZERO,
        bounds: Some(NodeWorldBounds::from_model_and_local(
            Mat4::IDENTITY,
            Vec3::splat(-2.0),
            Vec3::splat(2.0),
        )),
        plane_normal: None,
        camera_fit_height: None,
    };
    let small_box = PickCandidate {
        uid: 20,
        world_position: Vec3::ZERO,
        bounds: Some(NodeWorldBounds::from_model_and_local(
            Mat4::IDENTITY,
            Vec3::splat(-0.5),
            Vec3::splat(0.5),
        )),
        plane_normal: None,
        camera_fit_height: None,
    };
    let marker_only = PickCandidate {
        uid: 30,
        world_position: Vec3::ZERO,
        bounds: None,
        plane_normal: None,
        camera_fit_height: None,
    };

    // Bounds tier beats Marker tier; closer ray entry (big_box enters earlier at -2 vs -0.5)
    assert_eq!(
        pick_node(origin_px, &view, &[marker_only, big_box, small_box], DEFAULT_GAME_ASPECT),
        Some(10)
    );

    // When only marker is present, marker is picked
    assert_eq!(
        pick_node(origin_px, &view, &[marker_only], DEFAULT_GAME_ASPECT),
        Some(30)
    );

    // Identical front face depth: smaller box wins tie-breaker
    let thin_small = PickCandidate {
        uid: 40,
        world_position: Vec3::ZERO,
        bounds: Some(NodeWorldBounds::from_model_and_local(
            Mat4::IDENTITY,
            Vec3::new(-0.5, -0.5, -0.5),
            Vec3::new(0.5, 0.5, 0.5),
        )),
        plane_normal: None,
        camera_fit_height: None,
    };
    let wide_same_front = PickCandidate {
        uid: 41,
        world_position: Vec3::ZERO,
        bounds: Some(NodeWorldBounds::from_model_and_local(
            Mat4::IDENTITY,
            Vec3::new(-5.0, -5.0, -0.5),
            Vec3::new(5.0, 5.0, 0.5),
        )),
        plane_normal: None,
        camera_fit_height: None,
    };
    let mut front_view = ViewState::new_3d(Vec2::new(800.0, 600.0));
    front_view.apply_preset(CameraPreset::Front, None);
    let px = front_view.project_world_to_screen(Vec3::ZERO).unwrap();
    assert_eq!(
        pick_node(px, &front_view, &[wide_same_front, thin_small], DEFAULT_GAME_ASPECT),
        Some(40)
    );

    // Unused Vec4 import check — verify clip-space projection invariant
    let clip: Vec4 = front_view.view_projection_matrix() * Vec4::new(0.0, 0.0, 0.0, 1.0);
    assert!(clip.w > 0.0);
}

#[test]
fn rotate_3d_axes_local_vs_world_and_2d_move_snap_step() {
    // 1. 3D rotation around World Y vs Local Y on a tilted node
    let mut view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    view.apply_preset(CameraPreset::TopDown, None);
    let target = GizmoTargetTransform::from_local(
        Vec3::ZERO,
        Vec3::new(30.0, 0.0, 0.0),
        Vec3::ONE,
    );
    let center = view.project_world_to_screen(Vec3::ZERO).unwrap();
    let r = 80.0f32;
    let start_px = center + Vec2::new(r, 0.0);
    let rad = 45.0f32.to_radians();
    let drag_px = center + Vec2::new(r * rad.cos(), -r * rad.sin());

    let mut gizmo = GizmoController::new();
    gizmo.tool = GizmoTool::Rotate;
    gizmo.space = GizmoSpace::World;
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::Y), start_px, target, &view));
    let world_rot = gizmo.update_drag(drag_px, true, &view).unwrap();
    // 45° is an exact multiple of 15° snap; verify quaternion rotated by ±45° around World Y
    let delta_q_world = world_rot.rotation_quat * target.world_rotation.inverse();
    let (axis_w, angle_w) = delta_q_world.to_axis_angle();
    assert_near(angle_w.to_degrees(), 45.0, 0.5);
    assert_near(axis_w.y.abs(), 1.0, 1e-2);
    gizmo.end_drag();

    gizmo.space = GizmoSpace::Local;
    assert!(gizmo.begin_drag(GizmoHandle::Axis(GizmoAxis::Y), start_px, target, &view));
    let local_rot = gizmo.update_drag(drag_px, true, &view).unwrap();
    let delta_q_local = local_rot.rotation_quat * target.world_rotation.inverse();
    let (axis_l, angle_l) = delta_q_local.to_axis_angle();
    let expected_local_y = target.world_rotation * Vec3::Y;
    assert_near(angle_l.to_degrees(), 45.0, 0.5);
    assert_near(axis_l.dot(expected_local_y).abs(), 1.0, 1e-2);
    gizmo.end_drag();

    // 2. 2D Move center drag keeps Z constant and snaps to 1.0 grid
    let view2d = ViewState::new_2d(Vec2::new(800.0, 600.0));
    let target2d = GizmoTargetTransform::from_local(Vec3::new(0.0, 0.0, 5.0), Vec3::ZERO, Vec3::ONE);
    let mut gizmo2d = GizmoController::new();
    gizmo2d.tool = GizmoTool::Move;
    gizmo2d.space = GizmoSpace::World;
    let p0 = view2d.project_world_to_screen(Vec3::new(0.0, 0.0, 5.0)).unwrap();
    let p1 = view2d.project_world_to_screen(Vec3::new(2.7, -1.4, 5.0)).unwrap();
    assert!(gizmo2d.begin_drag(GizmoHandle::Center, p0, target2d, &view2d));
    let res2d = gizmo2d.update_drag(p1, true, &view2d).unwrap();
    assert_vec3_near(res2d.position, Vec3::new(3.0, -1.0, 5.0), 1e-3);
    gizmo2d.end_drag();
}

#[test]
fn frame_map_and_arc_overlay_helpers() {
    let mut view = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    view.frame_map_3d(None);
    assert_vec3_near(view.target, Vec3::ZERO, 1e-5);
    assert_near(view.distance, 12.0, 1e-5);

    view.frame_map_3d(Some(Aabb::new(Vec3::new(-10.0, 0.0, -10.0), Vec3::new(10.0, 4.0, 10.0))));
    assert_vec3_near(view.target, Vec3::new(0.0, 2.0, 0.0), 1e-4);
    assert!(view.distance > 12.0);

    view.frame_map_2d(Vec2::new(5.0, -3.0), 20.0);
    assert!(view.view_2d);
    assert_vec3_near(view.target, Vec3::new(5.0, -3.0, 0.0), 1e-5);

    // 3D arc helper produces expected segment count
    let mut batch = OverlayBatch::new();
    let view3d = ViewState::new_3d(Vec2::new(1280.0, 720.0));
    batch.draw_arc_3d(
        &view3d,
        view3d.view_projection_matrix(),
        Vec3::ZERO,
        Vec3::Y,
        Vec3::X,
        std::f32::consts::FRAC_PI_2,
        2.0,
        16,
        OverlayColor::WHITE,
        2.0,
    );
    assert_eq!(batch.cmds.len(), 16);
}
