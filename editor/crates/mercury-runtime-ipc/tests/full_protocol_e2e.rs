// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! End-to-end Rust <-> C++ integration tests exercising the complete Phase 6
//! `mercury_runtime_host` IPC protocol, MessagePack `bin` fields, Yoga UI
//! layout, Embree GI baking with interleaved `BakeProgress` events, surface
//! frame accessors (macOS `CVPixelBuffer` & SHM BGRA8), and `SIGKILL` crash +
//! automatic full-state resync recovery.

use mercury_runtime_ipc::surface_shm::bgra_checksum;
use mercury_runtime_ipc::{
    BakeLightProbesParams, BakeProgressEvent, CaptureViewportParams, ComponentDelta, CrashReport,
    LatestSurfaceFrame, NodeAddedDelta, RenderMode, RuntimeSupervisor, SceneDelta, SetCameraParams,
    SupervisorConfig, SurfaceKind, TransformDelta, TransportKind, UiPointerKind,
    UiPreviewKeyParams, UiPreviewPointerParams, fnv1a64,
};
use serde_json::json;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const PNG_MAGIC: &[u8; 8] = b"\x89PNG\r\n\x1a\n";

fn repo_root() -> PathBuf {
    let manifest_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
    manifest_dir
        .ancestors()
        .nth(3)
        .expect("expected repo root 3 levels above crate manifest")
        .to_path_buf()
}

fn discover_runtime_host_binary() -> Option<PathBuf> {
    if let Ok(path) = std::env::var("MERCURY_RUNTIME_HOST_BIN") {
        let p = PathBuf::from(path);
        if p.is_file() {
            return Some(p);
        }
    }

    let root = repo_root();
    let exe_suffix = std::env::consts::EXE_SUFFIX;
    let bin_name = format!("mercury_runtime_host{exe_suffix}");

    let candidates = [
        root.join("build/release/bin").join(&bin_name),
        root.join("build/release").join(&bin_name),
        root.join("build/debug/bin").join(&bin_name),
        root.join("build/debug").join(&bin_name),
        root.join("build/relwithdebinfo/bin").join(&bin_name),
        root.join("build/bin").join(&bin_name),
        root.join("build").join(&bin_name),
    ];

    candidates.into_iter().find(|p| p.is_file())
}

struct TempProjectDir(PathBuf);

impl TempProjectDir {
    fn path(&self) -> &Path {
        &self.0
    }
}

impl Drop for TempProjectDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

fn copy_dir_recursive(src: &Path, dst: &Path) -> std::io::Result<()> {
    std::fs::create_dir_all(dst)?;
    for entry in std::fs::read_dir(src)? {
        let entry = entry?;
        let name = entry.file_name();
        let name_s = name.to_string_lossy();
        if name_s.starts_with('.') || name_s == "build" || name_s == "target" {
            continue;
        }
        let from = entry.path();
        let to = dst.join(&name);
        if entry.file_type()?.is_dir() {
            copy_dir_recursive(&from, &to)?;
        } else if entry.file_type()?.is_file() {
            std::fs::copy(&from, &to)?;
        }
    }
    Ok(())
}

fn prepare_cooked_roll_a_ball(tag: &str) -> TempProjectDir {
    let src = repo_root().join("examples/roll_a_ball");
    assert!(
        src.join("roll_a_ball.mproj").is_file(),
        "expected examples/roll_a_ball/roll_a_ball.mproj"
    );
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let dst = std::env::temp_dir().join(format!(
        "mercury_e2e_{tag}_{}_{nanos}",
        std::process::id()
    ));
    copy_dir_recursive(&src, &dst).expect("failed to copy examples/roll_a_ball to temp dir");
    let mut opts = mercury_cook::CookOptions::new(&dst, mercury_cook::TargetProfile::Desktop);
    if let Ok(model_cook) = std::env::var("MERCURY_MODEL_COOK_BIN") {
        let p = PathBuf::from(model_cook);
        if p.is_file() {
            opts.model_cook_bin = Some(p);
        }
    }
    opts.quiet = true;
    mercury_cook::cook_project_dir(&opts).expect("failed to cook temp roll_a_ball project");
    TempProjectDir(dst)
}

// ============================================================================
// Minimal, dependency-free FlatBuffers builder for test CookedMap ("MMAP"),
// CookedVisualTree ("MUIX"), CookedStyleSheet ("MUSS"), and CookedAsset ("MAST")
// ============================================================================

struct MiniFb {
    buf: Vec<u8>,
    head: usize,
}

impl MiniFb {
    fn new(cap: usize) -> Self {
        let cap = cap.max(256);
        Self {
            buf: vec![0u8; cap],
            head: cap,
        }
    }

    fn offset(&self) -> u32 {
        (self.buf.len() - self.head) as u32
    }

    fn ensure_space(&mut self, needed: usize) {
        if self.head >= needed {
            return;
        }
        let old_len = self.buf.len();
        let used = old_len - self.head;
        let new_len = (old_len * 2).max(used + needed + 256);
        let mut new_buf = vec![0u8; new_len];
        let new_head = new_len - used;
        new_buf[new_head..].copy_from_slice(&self.buf[self.head..]);
        self.buf = new_buf;
        self.head = new_head;
    }

    fn align(&mut self, alignment: usize, additional: usize) {
        let align_mask = alignment - 1;
        let used = (self.buf.len() - self.head) + additional;
        let pad = (!used + 1) & align_mask;
        self.ensure_space(pad + additional);
        self.head -= pad;
        for b in &mut self.buf[self.head..self.head + pad] {
            *b = 0;
        }
    }

    fn push_bytes(&mut self, bytes: &[u8]) {
        self.ensure_space(bytes.len());
        self.head -= bytes.len();
        self.buf[self.head..self.head + bytes.len()].copy_from_slice(bytes);
    }

    fn push_u8(&mut self, v: u8) {
        self.push_bytes(&[v]);
    }

    fn push_u16(&mut self, v: u16) {
        self.align(2, 2);
        self.push_bytes(&v.to_le_bytes());
    }

    fn push_i32(&mut self, v: i32) {
        self.align(4, 4);
        self.push_bytes(&v.to_le_bytes());
    }

    fn push_u32(&mut self, v: u32) {
        self.align(4, 4);
        self.push_bytes(&v.to_le_bytes());
    }

    fn push_u64(&mut self, v: u64) {
        self.align(8, 8);
        self.push_bytes(&v.to_le_bytes());
    }

    fn push_uoffset(&mut self, target: u32) {
        self.align(4, 4);
        let rel = (self.offset() + 4) - target;
        self.push_bytes(&rel.to_le_bytes());
    }

    fn create_string(&mut self, s: &str) -> u32 {
        let len = s.len();
        self.align(4, len + 1 + 4);
        self.push_u8(0);
        self.push_bytes(s.as_bytes());
        self.push_u32(len as u32);
        self.offset()
    }

    fn create_uoffset_vector(&mut self, offsets: &[u32]) -> u32 {
        self.align(4, 4 * (offsets.len() + 1));
        for &off in offsets.iter().rev() {
            self.push_uoffset(off);
        }
        self.push_u32(offsets.len() as u32);
        self.offset()
    }

    fn build_table(&mut self, num_fields: usize, write_fields: impl FnOnce(&mut TableWriter<'_>)) -> u32 {
        let end_off = self.offset();
        let mut writer = TableWriter {
            fb: self,
            slots: vec![0u32; num_fields],
            max_align: 4,
        };
        write_fields(&mut writer);
        let slots = writer.slots;
        let max_align = writer.max_align;

        self.align(max_align, 4);
        self.push_i32(0); // placeholder for soffset_to_vtable
        let table_loc = self.offset();
        let table_size = (table_loc - end_off) as u16;

        // Write vtable (align 2).
        self.align(2, 4 + 2 * num_fields);
        for &field_off in slots.iter().rev() {
            let voff = if field_off == 0 {
                0u16
            } else {
                (table_loc - field_off) as u16
            };
            self.push_u16(voff);
        }
        self.push_u16(table_size);
        let vtable_size = (4 + 2 * num_fields) as u16;
        self.push_u16(vtable_size);
        let vtable_loc = self.offset();

        // Patch soffset_to_vtable at table_loc.
        let soffset = (vtable_loc as i32) - (table_loc as i32);
        let table_idx = self.buf.len() - (table_loc as usize);
        self.buf[table_idx..table_idx + 4].copy_from_slice(&soffset.to_le_bytes());

        table_loc
    }

    fn finish(mut self, root_table: u32, file_id: [u8; 4]) -> Vec<u8> {
        self.align(8, 8);
        self.push_bytes(&file_id);
        self.push_uoffset(root_table);
        self.buf[self.head..].to_vec()
    }
}

struct TableWriter<'a> {
    fb: &'a mut MiniFb,
    slots: Vec<u32>,
    max_align: usize,
}

impl TableWriter<'_> {
    fn field_u8(&mut self, idx: usize, v: u8) {
        self.fb.push_u8(v);
        self.slots[idx] = self.fb.offset();
    }

    fn field_bool(&mut self, idx: usize, v: bool) {
        self.field_u8(idx, u8::from(v));
    }

    fn field_i32(&mut self, idx: usize, v: i32) {
        self.max_align = self.max_align.max(4);
        self.fb.push_i32(v);
        self.slots[idx] = self.fb.offset();
    }

    fn field_u32(&mut self, idx: usize, v: u32) {
        self.max_align = self.max_align.max(4);
        self.fb.push_u32(v);
        self.slots[idx] = self.fb.offset();
    }

    fn field_u64(&mut self, idx: usize, v: u64) {
        self.max_align = self.max_align.max(8);
        self.fb.push_u64(v);
        self.slots[idx] = self.fb.offset();
    }

    fn field_uoffset(&mut self, idx: usize, target: u32) {
        self.max_align = self.max_align.max(4);
        self.fb.push_uoffset(target);
        self.slots[idx] = self.fb.offset();
    }

    fn field_struct(&mut self, idx: usize, align: usize, raw_bytes: &[u8]) {
        self.max_align = self.max_align.max(align);
        self.fb.align(align, raw_bytes.len());
        self.fb.push_bytes(raw_bytes);
        self.slots[idx] = self.fb.offset();
    }
}

fn fb_resource_ref(fb: &mut MiniFb, res_path: &str) -> u32 {
    let p = fb.create_string(res_path);
    let h = fnv1a64(res_path.as_bytes());
    fb.build_table(2, |t| {
        t.field_u64(0, h);
        t.field_uoffset(1, p);
    })
}

/// Builds a FlatBuffers `CookedMap` (`"MMAP"`) containing a root `"World"` node.
fn build_minimal_cooked_map(root_uid: u64) -> Vec<u8> {
    let mut fb = MiniFb::new(512);
    let world_name = fb.create_string("World");
    let root_node = fb.build_table(9, |t| {
        t.field_i32(0, -1);
        t.field_u64(1, root_uid);
        t.field_uoffset(2, world_name);
        t.field_bool(5, true);
    });
    let nodes_vec = fb.create_uoffset_vector(&[root_node]);
    let editor_ver = fb.create_string("1.0.0");
    let map = fb.build_table(5, |t| {
        t.field_u32(0, 2);
        t.field_uoffset(1, editor_ver);
        t.field_bool(2, false);
        t.field_uoffset(3, nodes_vec);
    });
    fb.finish(map, *b"MMAP")
}

/// Builds a FlatBuffers `CookedAsset` (`"MAST"`) Material override.
fn build_cooked_material_asset(res_path: &str) -> Vec<u8> {
    let mut fb = MiniFb::new(512);
    let type_name = fb.create_string("Material");
    let res_ref = fb_resource_ref(&mut fb, res_path);
    let asset = fb.build_table(6, |t| {
        t.field_u32(0, 2);
        t.field_uoffset(1, type_name);
        t.field_u64(2, fnv1a64(b"Material"));
        t.field_uoffset(3, res_ref);
    });
    fb.finish(asset, *b"MAST")
}

/// Helper for a `StyleLength` FlatBuffers struct (`{ value: f32, unit: u8, pad: [u8; 3] }`).
fn style_length_px(px: f32) -> [u8; 8] {
    let mut out = [0u8; 8];
    out[0..4].copy_from_slice(&px.to_le_bytes());
    out[4] = 0; // LengthUnit::Pixel
    out
}

/// Helper for a `Color` FlatBuffers struct (`{ r, g, b, a: f32 }`).
fn color_bytes(r: f32, g: f32, b: f32, a: f32) -> [u8; 16] {
    let mut out = [0u8; 16];
    out[0..4].copy_from_slice(&r.to_le_bytes());
    out[4..8].copy_from_slice(&g.to_le_bytes());
    out[8..12].copy_from_slice(&b.to_le_bytes());
    out[12..16].copy_from_slice(&a.to_le_bytes());
    out
}

fn fb_style_decl_length(fb: &mut MiniFb, prop_id: u8, px: f32) -> u32 {
    let len_bytes = style_length_px(px);
    let val_tbl = fb.build_table(1, |t| {
        t.field_struct(0, 4, &len_bytes);
    });
    fb.build_table(3, |t| {
        t.field_u8(0, prop_id);
        t.field_u8(1, 1); // StyleValue::StyleLengthValue
        t.field_uoffset(2, val_tbl);
    })
}

fn fb_style_decl_enum(fb: &mut MiniFb, prop_id: u8, enum_val: i32) -> u32 {
    let val_tbl = fb.build_table(1, |t| {
        t.field_i32(0, enum_val);
    });
    fb.build_table(3, |t| {
        t.field_u8(0, prop_id);
        t.field_u8(1, 4); // StyleValue::StyleEnumValue
        t.field_uoffset(2, val_tbl);
    })
}

fn fb_style_decl_color(fb: &mut MiniFb, prop_id: u8, rgba: [f32; 4]) -> u32 {
    let col_bytes = color_bytes(rgba[0], rgba[1], rgba[2], rgba[3]);
    let val_tbl = fb.build_table(1, |t| {
        t.field_struct(0, 4, &col_bytes);
    });
    fb.build_table(3, |t| {
        t.field_u8(0, prop_id);
        t.field_u8(1, 3); // StyleValue::StyleColorValue
        t.field_uoffset(2, val_tbl);
    })
}

fn fb_id_rule(fb: &mut MiniFb, id_name: &str, decls: &[u32], line: i32) -> u32 {
    let name_s = fb.create_string(id_name);
    let simple = fb.build_table(5, |t| {
        t.field_uoffset(1, name_s);
    });
    let parts = fb.create_uoffset_vector(&[simple]);
    let sel_text = fb.create_string(&format!("#{id_name}"));
    let complex = fb.build_table(4, |t| {
        t.field_uoffset(0, parts);
        t.field_i32(2, 10000);
        t.field_uoffset(3, sel_text);
    });
    let sels = fb.create_uoffset_vector(&[complex]);
    let decls_vec = fb.create_uoffset_vector(decls);
    fb.build_table(4, |t| {
        t.field_uoffset(0, sels);
        t.field_uoffset(1, decls_vec);
        t.field_i32(3, line);
    })
}

/// Builds a FlatBuffers `CookedStyleSheet` (`"MUSS"`) with a flex-row container
/// and two sized child panels (`left-panel` 200x120, `right-panel` 240x120).
fn build_cooked_test_uss(res_path: &str) -> Vec<u8> {
    let mut fb = MiniFb::new(2048);
    let src = fb_resource_ref(&mut fb, res_path);

    // StylePropertyId: Width=0, Height=1, FlexDirection=6, BackgroundColor=40
    // FlexDirection::kRow = 2 (Column=0, ColumnReverse=1, Row=2)
    let r0_d0 = fb_style_decl_enum(&mut fb, 6, 2);
    let r0_d1 = fb_style_decl_length(&mut fb, 0, 600.0);
    let r0_d2 = fb_style_decl_length(&mut fb, 1, 200.0);
    let rule0 = fb_id_rule(&mut fb, "row-container", &[r0_d0, r0_d1, r0_d2], 1);

    let r1_d0 = fb_style_decl_length(&mut fb, 0, 200.0);
    let r1_d1 = fb_style_decl_length(&mut fb, 1, 120.0);
    let r1_d2 = fb_style_decl_color(&mut fb, 40, [0.2, 0.45, 0.9, 1.0]);
    let rule1 = fb_id_rule(&mut fb, "left-panel", &[r1_d0, r1_d1, r1_d2], 2);

    let r2_d0 = fb_style_decl_length(&mut fb, 0, 240.0);
    let r2_d1 = fb_style_decl_length(&mut fb, 1, 120.0);
    let r2_d2 = fb_style_decl_length(&mut fb, 20, 0.0); // MarginLeft = 0px
    let r2_d3 = fb_style_decl_length(&mut fb, 21, 0.0); // MarginTop = 0px
    let r2_d4 = fb_style_decl_color(&mut fb, 40, [0.9, 0.25, 0.2, 1.0]);
    let rule2 = fb_id_rule(
        &mut fb,
        "right-panel",
        &[r2_d0, r2_d1, r2_d2, r2_d3, r2_d4],
        3,
    );

    let rules = fb.create_uoffset_vector(&[rule0, rule1, rule2]);
    let sheet = fb.build_table(4, |t| {
        t.field_u32(0, 1);
        t.field_uoffset(1, src);
        t.field_uoffset(3, rules);
    });
    fb.finish(sheet, *b"MUSS")
}

/// Builds a FlatBuffers `CookedVisualTree` (`"MUIX"`) referencing `sheet_path`.
fn build_cooked_test_uxml(res_path: &str, sheet_path: &str) -> Vec<u8> {
    let mut fb = MiniFb::new(1024);
    let src = fb_resource_ref(&mut fb, res_path);
    let sheet_ref = fb_resource_ref(&mut fb, sheet_path);
    let root_sheets = fb.create_uoffset_vector(&[sheet_ref]);

    let make_attr = |fb: &mut MiniFb, k: &str, v: &str| {
        let ks = fb.create_string(k);
        let vs = fb.create_string(v);
        fb.build_table(2, |t| {
            t.field_uoffset(0, ks);
            t.field_uoffset(1, vs);
        })
    };

    // Node 0: UXML root
    let t_uxml = fb.create_string("UXML");
    let n0 = fb.build_table(8, |t| {
        t.field_i32(0, -1);
        t.field_uoffset(1, t_uxml);
        t.field_uoffset(3, root_sheets);
        t.field_i32(7, 1);
    });

    // Node 1: row-container
    let a_row = make_attr(&mut fb, "name", "row-container");
    let a_row_vec = fb.create_uoffset_vector(&[a_row]);
    let t_ve1 = fb.create_string("VisualElement");
    let n1 = fb.build_table(8, |t| {
        t.field_i32(0, 0);
        t.field_uoffset(1, t_ve1);
        t.field_uoffset(2, a_row_vec);
        t.field_i32(7, 2);
    });

    // Node 2: left-panel
    let a_left = make_attr(&mut fb, "name", "left-panel");
    let a_left_vec = fb.create_uoffset_vector(&[a_left]);
    let t_ve2 = fb.create_string("VisualElement");
    let n2 = fb.build_table(8, |t| {
        t.field_i32(0, 1);
        t.field_uoffset(1, t_ve2);
        t.field_uoffset(2, a_left_vec);
        t.field_i32(7, 3);
    });

    // Node 3: right-panel (Button)
    let a_right_name = make_attr(&mut fb, "name", "right-panel");
    let a_right_text = make_attr(&mut fb, "text", "Play");
    let a_right_vec = fb.create_uoffset_vector(&[a_right_name, a_right_text]);
    let t_btn = fb.create_string("Button");
    let n3 = fb.build_table(8, |t| {
        t.field_i32(0, 1);
        t.field_uoffset(1, t_btn);
        t.field_uoffset(2, a_right_vec);
        t.field_i32(7, 4);
    });

    let nodes = fb.create_uoffset_vector(&[n0, n1, n2, n3]);
    let tree = fb.build_table(4, |t| {
        t.field_u32(0, 1);
        t.field_uoffset(1, src);
        t.field_uoffset(3, nodes);
    });
    fb.finish(tree, *b"MUIX")
}

/// Write a tiny valid mono PCM 16-bit WAV file for audio preview testing.
fn write_minimal_wav(path: &Path) {
    let sample_rate: u32 = 22050;
    let num_samples: u32 = 1102;
    let data_bytes: u32 = num_samples * 2;
    let riff_size: u32 = 36 + data_bytes;

    let mut out = Vec::with_capacity(44 + data_bytes as usize);
    out.extend_from_slice(b"RIFF");
    out.extend_from_slice(&riff_size.to_le_bytes());
    out.extend_from_slice(b"WAVE");
    out.extend_from_slice(b"fmt ");
    out.extend_from_slice(&16u32.to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes()); // PCM
    out.extend_from_slice(&1u16.to_le_bytes()); // mono
    out.extend_from_slice(&sample_rate.to_le_bytes());
    out.extend_from_slice(&(sample_rate * 2).to_le_bytes());
    out.extend_from_slice(&2u16.to_le_bytes());
    out.extend_from_slice(&16u16.to_le_bytes());
    out.extend_from_slice(b"data");
    out.extend_from_slice(&data_bytes.to_le_bytes());
    for i in 0..num_samples {
        let t = (i as f32) / (sample_rate as f32);
        let s = ((2.0 * std::f32::consts::PI * 440.0 * t).sin() * 8000.0) as i16;
        out.extend_from_slice(&s.to_le_bytes());
    }
    std::fs::write(path, out).expect("failed to write temp wav");
}

fn build_demo_scene_delta(root_uid: u64, cube_uid: u64, floor_uid: u64, cam_uid: u64) -> SceneDelta {
    SceneDelta {
        nodes_added: vec![
            NodeAddedDelta {
                uid: Some(cube_uid),
                parent_uid: Some(root_uid),
                name: "HeroCube".into(),
                tag: Some("Player".into()),
                active: Some(true),
                components: vec![
                    ComponentDelta::new(
                        "Transform",
                        json!({
                            "position": [0.0, 1.0, 0.0],
                            "rotation": [0.0, 0.0, 0.0],
                            "scale": [1.0, 1.0, 1.0],
                        }),
                    ),
                    ComponentDelta::new(
                        "MeshRenderer",
                        json!({
                            "mesh": "cube",
                            "color": [0.95, 0.35, 0.15, 1.0],
                            "visible": true,
                        }),
                    ),
                    ComponentDelta::new(
                        "BoxCollider",
                        json!({
                            "size": [1.0, 1.0, 1.0],
                        }),
                    ),
                ],
                ..Default::default()
            },
            NodeAddedDelta {
                uid: Some(floor_uid),
                parent_uid: Some(root_uid),
                name: "Floor".into(),
                active: Some(true),
                components: vec![
                    ComponentDelta::new(
                        "Transform",
                        json!({
                            "position": [0.0, -0.5, 0.0],
                            "scale": [8.0, 0.5, 8.0],
                        }),
                    ),
                    ComponentDelta::new(
                        "MeshRenderer",
                        json!({
                            "mesh": "cube",
                            "color": [0.35, 0.38, 0.42, 1.0],
                            "visible": true,
                        }),
                    ),
                ],
                ..Default::default()
            },
            NodeAddedDelta {
                uid: Some(cam_uid),
                parent_uid: Some(root_uid),
                name: "SceneCamera".into(),
                active: Some(true),
                components: vec![
                    ComponentDelta::new(
                        "Transform",
                        json!({
                            "position": [0.0, 2.0, 6.0],
                        }),
                    ),
                    ComponentDelta::new(
                        "Camera",
                        json!({
                            "fov": 60.0,
                            "enabled": true,
                        }),
                    ),
                ],
                ..Default::default()
            },
        ],
        ..Default::default()
    }
}

#[test]
fn full_phase6_protocol_end_to_end() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!("skipping full_phase6_protocol_end_to_end: mercury_runtime_host binary not found");
        return;
    };

    let roll_a_ball_dir = prepare_cooked_roll_a_ball("phase6");
    let roll_a_ball = roll_a_ball_dir.path();

    let cfg = SupervisorConfig::new(&bin).with_env("MERCURY_AUDIO_NO_DEVICE", "1");
    let mut sup = RuntimeSupervisor::spawn(cfg).expect("failed to spawn mercury_runtime_host");

    // 1. SetProjectRoot on examples/roll_a_ball
    let proj = sup
        .set_project_root(roll_a_ball.to_str().unwrap(), None)
        .expect("SetProjectRoot failed");
    assert!(proj.has_mproj, "expected roll_a_ball.mproj to be detected");
    assert!(!proj.project_name.is_empty());

    // 2. LoadCookedMap ("MMAP")
    let root_uid = 100u64;
    let cube_uid = 200u64;
    let floor_uid = 201u64;
    let cam_uid = 202u64;
    let cooked_map = build_minimal_cooked_map(root_uid);
    let loaded = sup
        .load_cooked_map(&cooked_map, Some("res://Content/Maps/test_e2e.mmap"))
        .expect("LoadCookedMap failed");
    assert_eq!(loaded.root_uid, root_uid);
    assert_eq!(loaded.node_count, 1);

    // 3. ApplySceneDelta (structural add + transform-only fast path)
    let add_delta = build_demo_scene_delta(root_uid, cube_uid, floor_uid, cam_uid);
    let add_res = sup
        .apply_scene_delta(&add_delta)
        .expect("ApplySceneDelta (add) failed");
    assert!(!add_res.fast_path);
    assert_eq!(add_res.applied_added, 3);
    assert_eq!(add_res.node_count, 4);

    let move_delta = SceneDelta {
        set_transforms: vec![TransformDelta {
            uid: cube_uid,
            position: Some([0.0, 1.5, 0.0]),
            scale: Some([2.0, 2.0, 2.0]),
            ..Default::default()
        }],
        ..Default::default()
    };
    let move_res = sup
        .apply_scene_delta(&move_delta)
        .expect("ApplySceneDelta (transform) failed");
    assert!(move_res.fast_path, "expected transform-only fast path");
    assert_eq!(move_res.applied_transforms, 1);

    // 4. SetSelectedUid
    let sel = sup
        .set_selected_uid(Some(cube_uid))
        .expect("SetSelectedUid failed");
    assert_eq!(sel.selected_uid, cube_uid);
    assert!(sel.found);

    // 5. GetNodeBounds
    let bounds = sup
        .get_node_bounds(&[cube_uid])
        .expect("GetNodeBounds failed");
    assert_eq!(bounds.len(), 1);
    assert!(bounds[0].valid, "expected valid HeroCube bounds");
    assert!(
        (bounds[0].min[1] - 0.5).abs() < 0.05 && (bounds[0].max[1] - 2.5).abs() < 0.05,
        "expected HeroCube world Y bounds in [0.5, 2.5], got {:?}",
        bounds[0]
    );

    // 6. Raycast (hit & exclude_uids)
    let hit = sup
        .raycast([0.0, 1.5, 6.0], [0.0, 0.0, -1.0], 100.0, &[])
        .expect("Raycast failed")
        .expect("expected raycast hit on HeroCube");
    assert_eq!(hit.uid, cube_uid);
    assert!(hit.distance > 4.0 && hit.distance < 6.0);

    let excluded_hit = sup
        .raycast([0.0, 1.5, 6.0], [0.0, 0.0, -1.0], 100.0, &[cube_uid])
        .expect("Raycast with exclude_uids failed");
    assert!(
        excluded_hit.as_ref().is_none_or(|h| h.uid != cube_uid),
        "excluded HeroCube should not be hit"
    );

    // 7. ResizeSurface + SetCamera + PickAt + RenderFrame
    sup.resize_surface(SurfaceKind::MainViewport, 320, 240, 1.0)
        .expect("ResizeSurface main_viewport failed");
    sup.resize_surface(SurfaceKind::CameraPreview, 160, 120, 1.0)
        .expect("ResizeSurface camera_preview failed");
    sup.resize_surface(SurfaceKind::UiBuilder, 600, 200, 1.0)
        .expect("ResizeSurface ui_builder failed");

    let cam_res = sup
        .set_camera(&SetCameraParams {
            surface: Some(SurfaceKind::MainViewport),
            position: Some([0.0, 1.5, 6.0]),
            target: Some([0.0, 1.5, 0.0]),
            fov: Some(60.0),
            render_mode: Some(RenderMode::Lit),
            lighting_enabled: Some(true),
            render_immediately: Some(true),
            ..Default::default()
        })
        .expect("SetCamera failed");
    assert!(cam_res.rendered);

    let pick = sup
        .pick_at(160.0, 120.0, 320.0, 240.0)
        .expect("PickAt failed");
    assert_eq!(
        pick.uid,
        Some(cube_uid),
        "expected center pixel PickAt to hit HeroCube, got {pick:?}"
    );

    let rendered = sup
        .render_frame(SurfaceKind::MainViewport)
        .expect("RenderFrame main_viewport failed");
    assert_eq!(rendered.width, 320);
    assert_eq!(rendered.height, 240);
    assert_ne!(rendered.checksum, 0);
    assert_eq!(
        sup.read_slot_checksum(SurfaceKind::MainViewport, rendered.generation, rendered.slot),
        Some(rendered.checksum)
    );
    assert!(sup.latest_frame(SurfaceKind::MainViewport).is_some());
    #[cfg(target_os = "macos")]
    if sup.active_transport() == Some(TransportKind::IoSurface) {
        let mac_frame = sup
            .latest_macos_frame(SurfaceKind::MainViewport)
            .expect("expected latest_macos_frame");
        assert_eq!(mac_frame.frame_id, rendered.frame_id);
        assert!(!mac_frame.iosurface.is_null());
        assert!(sup.latest_pixel_buffer(SurfaceKind::MainViewport).is_some());
    }

    // CameraPreview surface render
    sup.set_camera(&SetCameraParams {
        surface: Some(SurfaceKind::CameraPreview),
        camera_entity_uid: Some(cam_uid),
        render_immediately: Some(false),
        ..Default::default()
    })
    .expect("SetCamera camera_preview failed");
    let cam_preview_frame = sup
        .render_frame(SurfaceKind::CameraPreview)
        .expect("RenderFrame camera_preview failed");
    assert_eq!(cam_preview_frame.width, 160);
    assert_eq!(cam_preview_frame.height, 120);

    // 8. CaptureViewport -> assert valid PNG signature
    let cap = sup
        .capture_viewport(&CaptureViewportParams {
            width: Some(160),
            height: Some(120),
            format: Some("png".into()),
            ..Default::default()
        })
        .expect("CaptureViewport failed");
    assert_eq!(cap.width, 160);
    assert_eq!(cap.height, 120);
    assert_eq!(cap.format, "png");
    assert!(
        cap.png_bytes.starts_with(PNG_MAGIC),
        "CaptureViewport did not return a valid PNG header"
    );

    // 9. RenderAssetPreview -> assert valid PNG signature
    let preview = sup
        .render_asset_preview("res://Content/Assets/player.masset", 30.0, -20.0, 1.0, 96, 96)
        .expect("RenderAssetPreview failed");
    assert_eq!(preview.width, 96);
    assert_eq!(preview.height, 96);
    assert!(
        preview.png_bytes.starts_with(PNG_MAGIC),
        "RenderAssetPreview did not return a valid PNG header"
    );

    // 10. ReloadCookedAsset ("MAST")
    let mat_bytes = build_cooked_material_asset("res://Content/Assets/player.masset");
    let reload = sup
        .reload_cooked_asset("res://Content/Assets/player.masset", &mat_bytes)
        .expect("ReloadCookedAsset failed");
    assert_eq!(reload.kind, "Material");

    // 11. LoadCookedUi ("MUIX" + "MUSS") + UiPreviewPointer + UiPreviewKey
    let uss_path = "res://Content/Interface/test_e2e.uss";
    let uxml_path = "res://Content/Interface/test_e2e.uxml";
    let uss_fb = build_cooked_test_uss(uss_path);
    let uxml_fb = build_cooked_test_uxml(uxml_path, uss_path);

    let ui_res = sup
        .load_cooked_ui(
            &uxml_fb,
            &[uss_fb.as_slice()],
            600,
            200,
            None,
            Some([0.1, 0.1, 0.12, 1.0]),
        )
        .expect("LoadCookedUi failed");
    assert!(
        !ui_res.layout_rects.is_empty(),
        "expected non-empty Yoga layout_rects"
    );
    let right_rect = ui_res
        .layout_rects
        .iter()
        .find(|r| r.name == "right-panel")
        .expect("expected right-panel in layout_rects");
    assert!(
        (right_rect.x - 200.0).abs() < 2.0 && (right_rect.width - 240.0).abs() < 2.0,
        "unexpected Yoga flex-row layout for right-panel: {right_rect:?}"
    );
    assert!(ui_res.rendered);

    let ptr_res = sup
        .ui_preview_pointer(&UiPreviewPointerParams {
            kind: UiPointerKind::Down,
            x: 260.0,
            y: 40.0,
            button: Some(0),
            wheel_x: None,
            wheel_y: None,
            mods: Some(0),
        })
        .expect("UiPreviewPointer failed");
    assert!(ptr_res.rendered);

    let key_res = sup
        .ui_preview_key(&UiPreviewKeyParams {
            key: 32,
            mods: Some(0),
            pressed: true,
            character: Some(' ' as u32),
        })
        .expect("UiPreviewKey failed");
    assert!(key_res.rendered);

    // 12. InspectAsset on examples/roll_a_ball material
    let meta = sup
        .inspect_asset("res://Content/Assets/player.masset")
        .expect("InspectAsset failed");
    assert!(meta.is_object(), "expected JSON object metadata, got {meta}");

    // 13. BakeLightProbes with interleaved BakeProgress events
    let mut progress_events: Vec<BakeProgressEvent> = Vec::new();
    let bake = sup
        .bake_light_probes_with_progress(
            &BakeLightProbesParams {
                min_spacing: Some(2.0),
                max_bricks: Some(16),
                rays_per_probe: Some(16),
                bounces: Some(1),
                fit_rays: Some(16),
                ..Default::default()
            },
            |ev| progress_events.push(ev.clone()),
        )
        .expect("BakeLightProbes failed");
    assert!(
        !progress_events.is_empty(),
        "expected interleaved BakeProgress events during BakeLightProbes"
    );
    assert_eq!(
        progress_events.last().map(|e| e.stage.as_str()),
        Some("complete")
    );
    if bake.probes_count > 0 {
        assert!(
            bake.cooked_bytes.starts_with(b"MGI3"),
            "expected MGI3 magic in cooked GI bytes"
        );
    }

    // 14. PreviewAudioClip & StopAudioPreview (using a temp project with a WAV clip)
    let tmp_proj_dir =
        std::env::temp_dir().join(format!("mrc_e2e_audio_proj_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&tmp_proj_dir);
    std::fs::create_dir_all(tmp_proj_dir.join("audio")).expect("failed to create temp audio dir");
    std::fs::write(
        tmp_proj_dir.join("audio_test.mproj"),
        "[project]\nformat = 2\n\n[project.props]\nname = \"AudioTest\"\n",
    )
    .expect("failed to write temp mproj");
    write_minimal_wav(&tmp_proj_dir.join("audio/tone.wav"));
    mercury_cook::cook_project_dir(&mercury_cook::CookOptions::new(
        &tmp_proj_dir,
        mercury_cook::TargetProfile::Desktop,
    ))
    .expect("failed to cook temp audio project");

    sup.set_project_root(tmp_proj_dir.to_str().unwrap(), None)
        .expect("SetProjectRoot on temp audio project failed");
    let audio_res = sup
        .preview_audio_clip("res://audio/tone.wav", 0.5, false)
        .expect("PreviewAudioClip failed");
    assert!(!audio_res.backend.is_empty());
    assert!(audio_res.duration > 0.0);
    let stop_res = sup.stop_audio_preview().expect("StopAudioPreview failed");
    assert!(stop_res.stopped);
    let _ = std::fs::remove_dir_all(&tmp_proj_dir);

    sup.shutdown();
}

#[test]
fn shm_transport_exposes_direct_bgra8_frame_slice_for_viewport() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!(
            "skipping shm_transport_exposes_direct_bgra8_frame_slice_for_viewport: mercury_runtime_host binary not found"
        );
        return;
    };

    let mut cfg = SupervisorConfig::new(&bin);
    cfg.preferred_transport = TransportKind::Shm;
    let mut sup = RuntimeSupervisor::spawn(cfg).expect("failed to spawn worker");
    assert_eq!(sup.active_transport(), Some(TransportKind::Shm));

    let cooked_map = build_minimal_cooked_map(1);
    sup.load_cooked_map(&cooked_map, None)
        .expect("LoadCookedMap failed");
    sup.resize_surface(SurfaceKind::MainViewport, 128, 96, 1.0)
        .expect("ResizeSurface failed");
    let frame = sup
        .render_frame(SurfaceKind::MainViewport)
        .expect("RenderFrame failed");

    let shm = sup
        .latest_shm_frame(SurfaceKind::MainViewport)
        .expect("expected latest_shm_frame");
    assert_eq!(shm.width, 128);
    assert_eq!(shm.height, 96);
    assert!(shm.stride >= 128 * 4);
    assert_eq!(shm.bytes.len(), (shm.stride as usize) * (shm.height as usize));
    assert_eq!(shm.frame_id, frame.frame_id);
    assert_eq!(
        bgra_checksum(shm.bytes, shm.width as usize, shm.height as usize, shm.stride as usize),
        frame.checksum
    );

    match sup
        .latest_frame(SurfaceKind::MainViewport)
        .expect("expected latest_frame")
    {
        LatestSurfaceFrame::Shm(view) => assert_eq!(view.checksum, frame.checksum),
        #[cfg(target_os = "macos")]
        LatestSurfaceFrame::Macos(_) => panic!("expected Shm frame when TransportKind::Shm is active"),
    }

    sup.shutdown();
}

#[cfg(unix)]
#[test]
fn sigkill_crash_auto_resyncs_full_project_scene_camera_surfaces_and_ui() {
    let Some(bin) = discover_runtime_host_binary() else {
        eprintln!(
            "skipping sigkill_crash_auto_resyncs_full_project_scene_camera_surfaces_and_ui: mercury_runtime_host binary not found"
        );
        return;
    };

    let roll_a_ball_dir = prepare_cooked_roll_a_ball("sigkill");
    let roll_a_ball = roll_a_ball_dir.path();
    let cfg = SupervisorConfig::new(&bin).with_env("MERCURY_AUDIO_NO_DEVICE", "1");
    let mut sup = RuntimeSupervisor::spawn(cfg).expect("failed to spawn worker");

    let crash_notifications: Arc<Mutex<Vec<CrashReport>>> = Arc::new(Mutex::new(Vec::new()));
    let crash_cb_store = Arc::clone(&crash_notifications);
    sup.set_crash_callback(move |report| {
        crash_cb_store.lock().unwrap().push(report.clone());
    });

    // Populate full state WITHOUT registering any manual resync callback —
    // RuntimeSupervisor's built-in WorkerSessionState must restore everything!
    let root_uid = 1000u64;
    let cube_uid = 2000u64;
    let floor_uid = 2001u64;
    let cam_uid = 2002u64;

    sup.set_project_root(roll_a_ball.to_str().unwrap(), None)
        .expect("SetProjectRoot failed");
    sup.resize_surface(SurfaceKind::MainViewport, 256, 192, 1.0)
        .expect("ResizeSurface main_viewport failed");
    sup.resize_surface(SurfaceKind::UiBuilder, 600, 200, 1.0)
        .expect("ResizeSurface ui_builder failed");
    sup.load_cooked_map(&build_minimal_cooked_map(root_uid), Some("res://test.mmap"))
        .expect("LoadCookedMap failed");
    sup.apply_scene_delta(&build_demo_scene_delta(root_uid, cube_uid, floor_uid, cam_uid))
        .expect("ApplySceneDelta (add) failed");
    sup.apply_scene_delta(&SceneDelta {
        set_transforms: vec![TransformDelta {
            uid: cube_uid,
            position: Some([0.0, 2.0, 0.0]),
            scale: Some([2.0, 2.0, 2.0]),
            ..Default::default()
        }],
        ..Default::default()
    })
    .expect("ApplySceneDelta (move) failed");
    sup.set_selected_uid(Some(cube_uid))
        .expect("SetSelectedUid failed");
    sup.set_camera(&SetCameraParams {
        surface: Some(SurfaceKind::MainViewport),
        position: Some([0.0, 2.0, 6.0]),
        target: Some([0.0, 2.0, 0.0]),
        fov: Some(60.0),
        render_immediately: Some(true),
        ..Default::default()
    })
    .expect("SetCamera failed");

    let uss_path = "res://Content/Interface/resync_test.uss";
    let uxml_path = "res://Content/Interface/resync_test.uxml";
    let uss_fb = build_cooked_test_uss(uss_path);
    let uxml_fb = build_cooked_test_uxml(uxml_path, uss_path);
    sup.load_cooked_ui(&uxml_fb, &[uss_fb.as_slice()], 600, 200, None, None)
        .expect("LoadCookedUi failed");

    let first_pid = sup.worker_pid().expect("missing worker pid");
    let kill_time = Instant::now();
    let rc = unsafe { libc::kill(first_pid as libc::pid_t, libc::SIGKILL) };
    assert_eq!(rc, 0, "failed to SIGKILL pid {first_pid}");

    // Immediately invoke operations that depend on ALL restored state:
    // 1. RenderFrame requires MainViewport surface + scene + camera.
    let recovered_frame = sup
        .render_frame(SurfaceKind::MainViewport)
        .expect("RenderFrame after SIGKILL failed");
    let recovery_elapsed = kill_time.elapsed();

    let new_pid = sup.worker_pid().expect("missing respawned worker pid");
    assert_ne!(new_pid, first_pid);
    assert_eq!(sup.respawn_count(), 1);
    assert_ne!(recovered_frame.checksum, 0);
    assert_eq!(
        sup.read_slot_checksum(
            SurfaceKind::MainViewport,
            recovered_frame.generation,
            recovered_frame.slot
        ),
        Some(recovered_frame.checksum)
    );

    // 2. Bounds & PickAt & Raycast prove cooked map + structural delta + transform delta + camera were restored!
    let bounds = sup
        .get_node_bounds(&[cube_uid])
        .expect("GetNodeBounds after resync failed");
    assert_eq!(bounds.len(), 1);
    assert!(bounds[0].valid);
    assert!(
        (bounds[0].min[1] - 1.0).abs() < 0.05 && (bounds[0].max[1] - 3.0).abs() < 0.05,
        "expected resynced HeroCube Y bounds in [1.0, 3.0], got {:?}",
        bounds[0]
    );

    let pick = sup
        .pick_at(128.0, 96.0, 256.0, 192.0)
        .expect("PickAt after resync failed");
    assert_eq!(pick.uid, Some(cube_uid));

    // 3. InspectAsset proves project root was restored!
    let meta = sup
        .inspect_asset("res://Content/Assets/player.masset")
        .expect("InspectAsset after resync failed");
    assert!(meta.is_object());

    // 4. UiPreviewPointer proves cooked UI + UiBuilder surface were restored!
    let ptr = sup
        .ui_preview_pointer(&UiPreviewPointerParams {
            kind: UiPointerKind::Move,
            x: 260.0,
            y: 40.0,
            button: None,
            wheel_x: None,
            wheel_y: None,
            mods: None,
        })
        .expect("UiPreviewPointer after resync failed");
    assert!(ptr.rendered);
    assert!(!ptr.layout_rects.is_empty());

    // 5. CaptureViewport proves offscreen capture works seamlessly after recovery!
    let cap = sup
        .capture_viewport(&CaptureViewportParams {
            width: Some(128),
            height: Some(96),
            format: Some("png".into()),
            ..Default::default()
        })
        .expect("CaptureViewport after resync failed");
    assert!(cap.png_bytes.starts_with(PNG_MAGIC));

    // 6. CrashReport recorded & crash callback fired!
    let reports = sup.drain_crash_reports();
    assert_eq!(reports.len(), 1);
    assert_eq!(reports[0].crashed_pid, Some(first_pid));
    assert_eq!(reports[0].new_pid, new_pid);
    assert_eq!(reports[0].respawn_number, 1);
    assert_eq!(crash_notifications.lock().unwrap().len(), 1);
    assert!(
        recovery_elapsed < Duration::from_secs(5),
        "SIGKILL full-state recovery took {:?}",
        recovery_elapsed
    );

    eprintln!(
        "SIGKILL full-state resync recovered pid {first_pid} -> {new_pid} in {:?}",
        recovery_elapsed
    );
    sup.shutdown();
}

#[test]
fn set_telemetry_toggles_runtime_host_and_respects_disable_env() {
    let Some(worker_bin) = discover_runtime_host_binary() else {
        eprintln!("skipping SetTelemetry E2E test: mercury_runtime_host binary not built");
        return;
    };

    // When MERCURY_DISABLE_SENTRY=1, SetTelemetry(true) keeps crash reporting off.
    let mut cfg = SupervisorConfig::new(&worker_bin).with_env("MERCURY_DISABLE_SENTRY", "1");
    cfg.preferred_transport = TransportKind::Shm;
    let mut sup = RuntimeSupervisor::spawn(cfg).expect("spawn runtime_host");
    let res_on = sup
        .set_telemetry(true)
        .expect("SetTelemetry(true) IPC failed");
    assert!(res_on.ok);
    assert!(
        !res_on.crash_reports,
        "MERCURY_DISABLE_SENTRY=1 must block runtime_host Sentry opt-in"
    );
    let res_off = sup
        .set_telemetry(false)
        .expect("SetTelemetry(false) IPC failed");
    assert!(res_off.ok);
    assert!(!res_off.crash_reports);
    sup.shutdown();

    // Without opt-out env vars (pointing at a dummy loopback DSN so no external
    // network traffic occurs), SetTelemetry dynamically enables and disables
    // crash reporting inside mercury_runtime_host.
    let mut cfg_opt_in = SupervisorConfig::new(&worker_bin)
        .with_env("MERCURY_DISABLE_SENTRY", "0")
        .with_env("DO_NOT_TRACK", "0")
        .with_env("MERCURY_RUNTIME_HOST_CRASH_REPORTS", "0")
        .with_env("MERCURY_SENTRY_DSN", "http://publickey@127.0.0.1:1/42");
    cfg_opt_in.preferred_transport = TransportKind::Shm;
    let mut sup2 = RuntimeSupervisor::spawn(cfg_opt_in).expect("spawn runtime_host opt-in");
    let enabled = sup2
        .set_telemetry(true)
        .expect("SetTelemetry(true) opt-in failed");
    assert!(enabled.ok);
    assert!(
        enabled.crash_reports,
        "SetTelemetry(true) should dynamically activate runtime_host crash reporting"
    );
    let disabled = sup2
        .set_telemetry(false)
        .expect("SetTelemetry(false) revoke failed");
    assert!(disabled.ok);
    assert!(
        !disabled.crash_reports,
        "SetTelemetry(false) should dynamically shut down runtime_host crash reporting"
    );
    sup2.shutdown();
}
