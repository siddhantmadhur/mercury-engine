// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Inspector panel: editable entity header, collapsible component sections with
//! floating `⋮` menus, searchable floating "+ Add Component" popover dropdown,
//! floating dropdowns for enums & resources (+ "Edit in UI Builder" shortcuts),
//! and `.masset` Asset Inspector.

use crate::ffi::{AssetInspector, PropertyInfo};
use crate::store::EditorStore;
use crate::theme::{
    self, badge, ghost_btn, icon, icon_btn, icon_toggle, icons, menu_icon, meta_text, panel_title,
    primary_btn, switch,
};
use crate::windows::animator_window::open_or_focus_animator;
use crate::windows::input_actions_window::open_or_focus_input_actions;
use crate::windows::ui_builder_window::open_or_focus_ui_builder;
use gpui::{
    AnyElement, App, AppContext, Bounds, ClipboardItem, Context, Corner, Corners, Entity,
    EventEmitter, FocusHandle, Focusable, FontWeight, Hsla, InteractiveElement, IntoElement,
    KeyDownEvent, MouseButton, MouseDownEvent, MouseMoveEvent, MouseUpEvent, ParentElement, Render,
    RenderImage, ScrollDelta, ScrollWheelEvent, SharedString, StatefulInteractiveElement, Styled,
    Window, canvas, div, point, prelude::FluentBuilder as _, px, rgba, size,
};
use gpui_component::Sizable as _;
use gpui_component::button::{Button, ButtonVariants as _};
use gpui_component::dock::{Panel, PanelEvent};
use gpui_component::input::{Input, InputEvent, InputState};
use gpui_component::menu::{DropdownMenu as _, PopupMenuItem};
use gpui_component::popover::Popover;
use image::{Frame, RgbaImage};
use smallvec::smallvec;
use std::collections::{BTreeMap, HashSet};
use std::sync::Arc;

const LABEL_W: f32 = 88.0;

#[derive(Clone, Copy)]
struct ActiveScrub {
    field: usize, // 0=pos, 1=rot, 2=scale
    axis: usize,  // 0=x, 1=y, 2=z
    start_x: f32,
    start_pos: [f32; 3],
    start_rot: [f32; 3],
    start_scale: [f32; 3],
    step: f32,
}

#[derive(Clone, PartialEq, Eq)]
enum TextEditTarget {
    NodeName,
    NodeTag,
    NodeLayer,
    CompString(usize, String),
    CompNodePath(usize, String),
    CompColorHex(usize, String),
    CompVec2(usize, String),
    CompVec3(usize, String),
    CompRaw(usize, String),
    AssetString(String),
    AssetColorHex(String),
}

#[derive(Clone, Copy)]
struct PreviewDrag {
    last_x: f32,
    last_y: f32,
    locked_cursor: bool,
}

pub struct InspectorPanel {
    store: Entity<EditorStore>,
    focus_handle: FocusHandle,
    scrub: Option<ActiveScrub>,
    collapsed: HashSet<String>,

    comp_search: Entity<InputState>,
    text_target: Option<TextEditTarget>,
    text_input: Entity<InputState>,
    last_key: (bool, u64, u64, u64, String, u64),

    // Cached preview image (2D image or 3D model/material/prefab render)
    preview_image: Option<Arc<RenderImage>>,
    preview_dims: (u32, u32),
    retired_preview_images: Vec<Arc<RenderImage>>,
    preview_key: Option<(String, u64, i32, i32, i32)>,
    preview_asset_path: String,
    preview_yaw: f32,
    preview_pitch: f32,
    preview_zoom: f32,
    preview_drag: Option<PreviewDrag>,
}

impl Drop for InspectorPanel {
    fn drop(&mut self) {
        if let Some(d) = self.preview_drag.take()
            && d.locked_cursor
        {
            crate::platform::set_cursor_locked(false);
        }
    }
}

impl EventEmitter<PanelEvent> for InspectorPanel {}

impl Focusable for InspectorPanel {
    fn focus_handle(&self, _cx: &App) -> FocusHandle {
        self.focus_handle.clone()
    }
}

impl Panel for InspectorPanel {
    fn panel_name(&self) -> &'static str {
        "Inspector"
    }

    fn title(&mut self, _window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        panel_title(icons::SLIDERS, "Inspector")
    }

    fn title_suffix(
        &mut self,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Option<impl IntoElement> {
        let store = self.store.read(cx);
        if let Some(n) = store.inspector.as_ref() {
            Some(meta_text(format!("{} components", n.components.len())))
        } else {
            store
                .asset_inspector
                .as_ref()
                .map(|a| meta_text(a.asset_type.clone()))
        }
    }

    fn inner_padding(&self, _cx: &App) -> bool {
        false
    }
}

fn prop_row(label: impl Into<SharedString>, value: impl IntoElement) -> gpui::Div {
    div()
        .w_full()
        .min_h(px(28.0))
        .px(px(12.0))
        .flex()
        .items_center()
        .gap(px(8.0))
        .child(
            div()
                .flex_none()
                .w(px(LABEL_W))
                .truncate()
                .text_size(px(theme::TEXT_SM + 0.5))
                .text_color(theme::text_muted())
                .child(label.into()),
        )
        .child(div().flex_1().min_w_0().flex().items_center().child(value))
}

fn field() -> gpui::Div {
    div()
        .h(px(theme::CONTROL_H))
        .rounded(px(theme::RADIUS_SM))
        .bg(theme::bg_input())
        .border_1()
        .border_color(theme::border())
        .flex()
        .items_center()
}

fn section() -> gpui::Div {
    div()
        .w_full()
        .flex()
        .flex_col()
        .pb(px(8.0))
        .border_b_1()
        .border_color(theme::border())
}

fn meta_card() -> gpui::Div {
    div()
        .mx(px(12.0))
        .mb(px(10.0))
        .pb(px(8.0))
        .rounded(px(theme::RADIUS_MD))
        .bg(theme::bg_chrome())
        .border_1()
        .border_color(theme::border())
        .flex()
        .flex_col()
}

fn format_bytes(bytes: u64) -> String {
    const KB: f64 = 1024.0;
    const MB: f64 = KB * 1024.0;
    const GB: f64 = MB * 1024.0;
    let b = bytes as f64;
    if bytes < 1024 {
        format!("{bytes} B")
    } else if b < MB {
        format!("{:.1} KB", b / KB)
    } else if b < GB {
        format!("{:.2} MB", b / MB)
    } else {
        format!("{:.2} GB", b / GB)
    }
}

fn format_count(n: u64) -> String {
    let s = n.to_string();
    let mut out = String::with_capacity(s.len() + s.len() / 3);
    for (i, ch) in s.chars().enumerate() {
        if i > 0 && (s.len() - i).is_multiple_of(3) {
            out.push(',');
        }
        out.push(ch);
    }
    out
}

fn channels_label(ch: i32) -> &'static str {
    match ch {
        1 => "Grayscale (1 ch)",
        2 => "Grayscale + Alpha (2 ch)",
        3 => "RGB (3 ch)",
        4 => "RGBA (4 ch)",
        _ => "Unknown",
    }
}

fn texture_filter_option_label(raw: &str) -> String {
    match raw {
        "inherit" => "Inherit".to_string(),
        "linear" => "Linear".to_string(),
        "nearest" => "Nearest".to_string(),
        other => other.to_string(),
    }
}

fn texture_filter_options(prop: &PropertyInfo, is_asset: bool) -> Vec<String> {
    if !prop.enum_values.is_empty() {
        return prop.enum_values.clone();
    }
    if is_asset {
        vec!["linear".to_string(), "nearest".to_string()]
    } else {
        vec![
            "inherit".to_string(),
            "linear".to_string(),
            "nearest".to_string(),
        ]
    }
}

fn asset_kind_glyph(kind: &str) -> (&'static str, Hsla) {
    let glyph = match kind {
        "folder" => icons::FOLDER,
        "image" => icons::IMAGE,
        "model" | "prefab" => icons::BOX,
        "material" | "asset" => icons::COMPONENT,
        "map" => icons::MAP,
        "audio" => icons::PLAY,
        "ui" => icons::LAYOUT_TEMPLATE,
        "input" => icons::GAMEPAD,
        "animator" => icons::WORKFLOW,
        "script" => icons::FILE_CODE,
        _ => icons::FILE,
    };
    (glyph, theme::text_primary())
}

fn meta_section_header(glyph: &'static str, title: &'static str) -> gpui::Div {
    div()
        .w_full()
        .h(px(34.0))
        .px(px(12.0))
        .mb(px(4.0))
        .border_b_1()
        .border_color(theme::border())
        .flex()
        .items_center()
        .gap(px(6.0))
        .child(icon(glyph, 13.0, theme::text_muted()))
        .child(
            div()
                .font_family(theme::font_title())
                .text_size(px(13.5))
                .font_weight(FontWeight::SEMIBOLD)
                .text_color(theme::text_primary())
                .child(title),
        )
}

fn meta_kv_row(label: impl Into<SharedString>, value: impl Into<SharedString>, mono: bool) -> gpui::Div {
    div()
        .w_full()
        .min_h(px(24.0))
        .px(px(12.0))
        .flex()
        .items_center()
        .justify_between()
        .gap(px(10.0))
        .child(
            div()
                .flex_none()
                .text_size(px(theme::TEXT_SM))
                .text_color(theme::text_muted())
                .child(label.into()),
        )
        .child(
            div()
                .flex_1()
                .min_w_0()
                .truncate()
                .text_right()
                .when(mono, |s| {
                    s.font_family(theme::font_mono())
                        .font_weight(FontWeight::SEMIBOLD)
                })
                .text_size(px(theme::TEXT_SM))
                .text_color(theme::text_primary())
                .child(value.into()),
        )
}

fn parse_hex_color(input: &str) -> Option<[f32; 4]> {
    let s = input.trim().trim_start_matches('#');
    if s.len() == 6 {
        let r = u8::from_str_radix(&s[0..2], 16).ok()? as f32 / 255.0;
        let g = u8::from_str_radix(&s[2..4], 16).ok()? as f32 / 255.0;
        let b = u8::from_str_radix(&s[4..6], 16).ok()? as f32 / 255.0;
        Some([r, g, b, 1.0])
    } else if s.len() == 8 {
        let r = u8::from_str_radix(&s[0..2], 16).ok()? as f32 / 255.0;
        let g = u8::from_str_radix(&s[2..4], 16).ok()? as f32 / 255.0;
        let b = u8::from_str_radix(&s[4..6], 16).ok()? as f32 / 255.0;
        let a = u8::from_str_radix(&s[6..8], 16).ok()? as f32 / 255.0;
        Some([r, g, b, a])
    } else {
        None
    }
}

fn component_icon(comp_type: &str) -> &'static str {
    let t = comp_type.to_ascii_lowercase();
    if t.contains("light") {
        icons::SUN
    } else if t.contains("camera") {
        icons::CAMERA
    } else if t.contains("ui") {
        icons::LAYOUT_TEMPLATE
    } else if t.contains("anim") {
        icons::WORKFLOW
    } else if t.contains("mesh") || t.contains("render") || t.contains("model") {
        icons::BOX
    } else if t.contains("script") || t.contains("behaviour") || t.contains("behavior") {
        icons::FILE_CODE
    } else if t.contains("sprite") || t.contains("image") || t.contains("texture") {
        icons::IMAGE
    } else {
        icons::COMPONENT
    }
}

fn stepper(
    id_base: usize,
    value_text: String,
    on_dec: impl Fn(&gpui::ClickEvent, &mut Window, &mut App) + 'static,
    on_inc: impl Fn(&gpui::ClickEvent, &mut Window, &mut App) + 'static,
) -> AnyElement {
    let step_btn = |id: (&'static str, usize), path: &'static str| {
        div()
            .id(id)
            .flex_none()
            .w(px(22.0))
            .h_full()
            .flex()
            .items_center()
            .justify_center()
            .cursor_pointer()
            .hover(|s| s.bg(theme::bg_hover()))
            .child(icon(path, 11.0, theme::text_muted()))
    };
    field()
        .w(px(136.0))
        .overflow_hidden()
        .child(step_btn(("step-dec", id_base), icons::MINUS).on_click(on_dec))
        .child(
            div()
                .flex_1()
                .min_w_0()
                .truncate()
                .text_center()
                .font_family(theme::font_mono())
                .text_size(px(theme::TEXT_SM))
                .text_color(theme::text_primary())
                .child(value_text),
        )
        .child(step_btn(("step-inc", id_base), icons::PLUS).on_click(on_inc))
        .into_any_element()
}

impl InspectorPanel {
    pub fn new(store: Entity<EditorStore>, window: &mut Window, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, store, cx| {
            let s = store.read(cx);
            let changed = this.last_key.0 != s.state.has_project
                || this.last_key.1 != s.state.map_revision
                || this.last_key.2 != s.state.selection_revision
                || this.last_key.3 != s.state.selected_uid
                || this.last_key.4 != s.state.selected_asset
                || this.last_key.5 != s.asset_preview_rev;
            if changed {
                this.last_key = (
                    s.state.has_project,
                    s.state.map_revision,
                    s.state.selection_revision,
                    s.state.selected_uid,
                    s.state.selected_asset.clone(),
                    s.asset_preview_rev,
                );
                cx.notify();
            }
        })
        .detach();
        let comp_search = cx.new(|cx| InputState::new(window, cx).placeholder("Search components…"));
        let text_input = cx.new(|cx| InputState::new(window, cx).placeholder("Value…"));

        cx.subscribe_in(&comp_search, window, |_, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::Change) {
                cx.notify();
            }
        })
        .detach();

        cx.subscribe_in(&text_input, window, |this, _, ev: &InputEvent, _, cx| {
            if matches!(ev, InputEvent::PressEnter { .. } | InputEvent::Blur) {
                this.commit_text_edit(cx);
            }
        })
        .detach();

        cx.observe_window_activation(window, |this, window, cx| {
            if !window.is_window_active() {
                this.end_preview_orbit(cx);
            }
        })
        .detach();

        Self {
            store,
            focus_handle: cx.focus_handle(),
            scrub: None,
            collapsed: HashSet::new(),
            comp_search,
            text_target: None,
            text_input,
            last_key: (false, u64::MAX, u64::MAX, u64::MAX, String::new(), 0),
            preview_image: None,
            preview_dims: (0, 0),
            retired_preview_images: Vec::new(),
            preview_key: None,
            preview_asset_path: String::new(),
            preview_yaw: 35.0,
            preview_pitch: 22.0,
            preview_zoom: 1.0,
            preview_drag: None,
        }
    }

    fn end_preview_orbit(&mut self, cx: &mut Context<Self>) {
        if let Some(d) = self.preview_drag.take() {
            if d.locked_cursor {
                crate::platform::set_cursor_locked(false);
            }
            cx.notify();
        }
    }

    fn clear_asset_preview(&mut self) {
        if let Some(d) = self.preview_drag.take()
            && d.locked_cursor
        {
            crate::platform::set_cursor_locked(false);
        }
        if let Some(old) = self.preview_image.take() {
            self.retired_preview_images.push(old);
        }
        self.preview_dims = (0, 0);
        self.preview_key = None;
    }

    fn ensure_asset_preview(
        &mut self,
        asset: &AssetInspector,
        preview_rev: u64,
        cx: &mut Context<Self>,
    ) {
        if !asset.has_preview {
            self.clear_asset_preview();
            self.preview_asset_path = asset.path.clone();
            return;
        }
        if self.preview_asset_path != asset.path {
            if let Some(d) = self.preview_drag.take()
                && d.locked_cursor
            {
                crate::platform::set_cursor_locked(false);
            }
            self.preview_asset_path = asset.path.clone();
            self.preview_yaw = 35.0;
            self.preview_pitch = 22.0;
            self.preview_zoom = 1.0;
        }
        if asset.preview_loading {
            if let Some(old) = self.preview_image.take() {
                self.retired_preview_images.push(old);
            }
            self.preview_dims = (0, 0);
            self.preview_key = None;
            return;
        }
        let yaw_tenths = (self.preview_yaw * 10.0).round() as i32;
        let pitch_tenths = (self.preview_pitch * 10.0).round() as i32;
        let zoom_hundredths = (self.preview_zoom * 100.0).round() as i32;
        let key = (
            asset.path.clone(),
            preview_rev,
            yaw_tenths,
            pitch_tenths,
            zoom_hundredths,
        );
        if self.preview_key.as_ref() == Some(&key) {
            return;
        }
        self.preview_key = Some(key);

        let (req_w, req_h) = if asset.preview_is_3d {
            (320, 220)
        } else {
            (512, 512)
        };
        let yaw = self.preview_yaw;
        let pitch = self.preview_pitch;
        let zoom = self.preview_zoom;
        let path = asset.path.clone();

        let next = self.store.update(cx, |s, _| {
            s.asset_preview_bgra(&path, req_w, req_h, yaw, pitch, zoom)
        });
        if let Some(frame) = next
            && let Some(rgba) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra)
        {
            let img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba)]));
            if let Some(old) = self.preview_image.replace(img) {
                self.retired_preview_images.push(old);
            }
            self.preview_dims = (frame.width, frame.height);
            return;
        }
        if let Some(old) = self.preview_image.take() {
            self.retired_preview_images.push(old);
        }
        self.preview_dims = (0, 0);
    }

    fn begin_preview_orbit(
        &mut self,
        ev: &MouseDownEvent,
        locked_cursor: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        window.focus(&self.focus_handle);
        if let Some(prev) = self.preview_drag.take()
            && prev.locked_cursor
        {
            crate::platform::set_cursor_locked(false);
        }
        if locked_cursor {
            crate::platform::set_cursor_locked(true);
        }
        self.preview_drag = Some(PreviewDrag {
            last_x: f32::from(ev.position.x),
            last_y: f32::from(ev.position.y),
            locked_cursor,
        });
        cx.notify();
    }

    fn on_preview_orbit_move(
        &mut self,
        ev: &MouseMoveEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(drag) = self.preview_drag.as_mut() else {
            return;
        };
        if ev.pressed_button.is_none() {
            self.end_preview_orbit(cx);
            return;
        }
        let (dx, dy) = if drag.locked_cursor {
            if let Some((hdx, hdy)) = crate::platform::consume_cursor_delta() {
                (hdx, hdy)
            } else {
                let x = f32::from(ev.position.x);
                let y = f32::from(ev.position.y);
                let d = (x - drag.last_x, y - drag.last_y);
                drag.last_x = x;
                drag.last_y = y;
                d
            }
        } else {
            let x = f32::from(ev.position.x);
            let y = f32::from(ev.position.y);
            let d = (x - drag.last_x, y - drag.last_y);
            drag.last_x = x;
            drag.last_y = y;
            d
        };
        if dx.abs() < 1e-4 && dy.abs() < 1e-4 {
            return;
        }
        self.preview_yaw = (self.preview_yaw - dx * 0.65).rem_euclid(360.0);
        self.preview_pitch = (self.preview_pitch + dy * 0.5).clamp(-80.0, 80.0);
        cx.notify();
    }

    fn on_preview_orbit_up(
        &mut self,
        _ev: &MouseUpEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.end_preview_orbit(cx);
    }

    fn on_preview_wheel(
        &mut self,
        ev: &ScrollWheelEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let delta_y = match ev.delta {
            ScrollDelta::Lines(d) => d.y,
            ScrollDelta::Pixels(d) => f32::from(d.y) / 40.0,
        };
        if delta_y.abs() <= 1e-4 {
            return;
        }
        let factor = (1.12_f32).powf(delta_y.clamp(-4.0, 4.0));
        self.preview_zoom = (self.preview_zoom * factor).clamp(0.4, 3.0);
        cx.notify();
    }

    fn begin_text_edit(
        &mut self,
        target: TextEditTarget,
        cur: &str,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let initial = cur.to_string();
        self.text_target = Some(target);
        self.text_input.update(cx, |st, cx| {
            st.set_value(initial, window, cx);
            st.focus(window, cx);
        });
        cx.notify();
    }

    fn commit_text_edit(&mut self, cx: &mut Context<Self>) {
        let Some(target) = self.text_target.take() else {
            return;
        };
        let val = self.text_input.read(cx).value().to_string();
        self.store.update(cx, |s, cx| match target {
            TextEditTarget::NodeName => {
                if !val.trim().is_empty() {
                    s.set_selected_name(val.trim(), cx);
                }
            }
            TextEditTarget::NodeTag => s.set_selected_tag(val.trim(), cx),
            TextEditTarget::NodeLayer => {
                if let Ok(layer) = val.trim().parse::<i32>() {
                    s.set_selected_layer(layer, cx);
                }
            }
            TextEditTarget::CompString(ci, prop) => s.set_component_string(ci, &prop, &val, cx),
            TextEditTarget::CompNodePath(ci, prop) => {
                s.set_component_node_path(ci, &prop, &val, cx)
            }
            TextEditTarget::CompColorHex(ci, prop) => {
                if let Some(rgba) = parse_hex_color(&val) {
                    s.set_component_color(ci, &prop, rgba, false, cx);
                }
            }
            TextEditTarget::CompVec2(ci, prop) => {
                let parts: Vec<f32> = val
                    .split(|c: char| c == ',' || c.is_whitespace())
                    .filter(|s| !s.is_empty())
                    .filter_map(|s| s.parse::<f32>().ok())
                    .collect();
                if parts.len() >= 2 {
                    s.set_component_vec2(ci, &prop, [parts[0], parts[1]], false, cx);
                }
            }
            TextEditTarget::CompVec3(ci, prop) => {
                let parts: Vec<f32> = val
                    .split(|c: char| c == ',' || c.is_whitespace())
                    .filter(|s| !s.is_empty())
                    .filter_map(|s| s.parse::<f32>().ok())
                    .collect();
                if parts.len() >= 3 {
                    s.set_component_vec3(ci, &prop, [parts[0], parts[1], parts[2]], false, cx);
                }
            }
            TextEditTarget::CompRaw(ci, prop) => {
                s.set_component_raw_value(ci, &prop, val.trim(), cx);
            }
            TextEditTarget::AssetString(prop) => {
                let encoded = serde_json::to_string(&val).unwrap_or_else(|_| "\"\"".into());
                s.set_asset_prop(&prop, "string", &encoded, cx);
            }
            TextEditTarget::AssetColorHex(prop) => {
                if let Some(rgba) = parse_hex_color(&val) {
                    let enc = serde_json::to_string(&rgba).unwrap_or_else(|_| "[1,1,1,1]".into());
                    s.set_asset_prop(&prop, "color", &enc, cx);
                }
            }
        });
    }

    fn on_scrub_move(
        &mut self,
        ev: &MouseMoveEvent,
        _window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(s) = self.scrub else {
            return;
        };
        let dx = f32::from(ev.position.x) - s.start_x;
        let mult = if ev.modifiers.shift { 0.1 } else { 1.0 };
        let delta = dx * s.step * mult;
        let mut pos = s.start_pos;
        let mut rot = s.start_rot;
        let mut scale = s.start_scale;
        match s.field {
            0 => pos[s.axis] += delta,
            1 => rot[s.axis] += delta,
            _ => scale[s.axis] += delta,
        }
        self.store.update(cx, |store, cx| {
            store.set_selected_transform(pos, rot, scale, true, cx);
        });
    }

    fn on_scrub_up(&mut self, _ev: &MouseUpEvent, _window: &mut Window, cx: &mut Context<Self>) {
        if self.scrub.take().is_some() {
            self.store.update(cx, |store, cx| store.commit_edit(cx));
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn render_vec3_row(
        &self,
        label: &'static str,
        field_idx: usize,
        vals: [f32; 3],
        pos: [f32; 3],
        rot: [f32; 3],
        scale: [f32; 3],
        step: f32,
        cx: &mut Context<Self>,
    ) -> impl IntoElement {
        let axis_specs: [(&'static str, Hsla); 3] = [
            ("X", theme::axis_x()),
            ("Y", theme::axis_y()),
            ("Z", theme::axis_z()),
        ];
        let scrubbing = self.scrub.map(|s| (s.field, s.axis));

        prop_row(
            label,
            div()
                .w_full()
                .flex()
                .gap(px(4.0))
                .children((0..3).map(|axis| {
                    let (axis_lbl, axis_col) = axis_specs[axis];
                    let active = scrubbing == Some((field_idx, axis));
                    let v = vals[axis];
                    field()
                        .id(("tf-scrub", field_idx * 10 + axis))
                        .flex_1()
                        .min_w_0()
                        .overflow_hidden()
                        .pl(px(6.0))
                        .pr(px(4.0))
                        .gap(px(5.0))
                        .when(active, |s| s.border_color(axis_col))
                        .hover(|s| s.border_color(theme::border_strong()))
                        .cursor_ew_resize()
                        .on_mouse_down(
                            MouseButton::Left,
                            cx.listener(move |this, ev: &MouseDownEvent, _, cx| {
                                this.scrub = Some(ActiveScrub {
                                    field: field_idx,
                                    axis,
                                    start_x: f32::from(ev.position.x),
                                    start_pos: pos,
                                    start_rot: rot,
                                    start_scale: scale,
                                    step,
                                });
                                cx.notify();
                            }),
                        )
                        .child(
                            div()
                                .flex_none()
                                .text_size(px(theme::TEXT_XS))
                                .font_weight(FontWeight::BOLD)
                                .text_color(axis_col)
                                .child(axis_lbl),
                        )
                        .child(
                            div()
                                .flex_1()
                                .min_w_0()
                                .truncate()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_primary())
                                .child(format!("{v:.2}")),
                        )
                })),
        )
    }

    fn render_property(
        &self,
        comp_idx: Option<usize>,
        pi: usize,
        prop: PropertyInfo,
        cx: &mut Context<Self>,
    ) -> AnyElement {
        let id_base = comp_idx.unwrap_or(999) * 1000 + pi;
        let prop_name = prop.name.clone();
        let is_asset = comp_idx.is_none();

        let val_el: AnyElement = match prop.kind.as_str() {
            "bool" => {
                let cur = prop.value.as_bool().unwrap_or(false);
                let pname = prop_name.clone();
                switch(("prop-bool", id_base), cur)
                    .on_click(cx.listener(move |this, _, _, cx| {
                        this.store.update(cx, |s, cx| {
                            if let Some(ci) = comp_idx {
                                s.set_component_bool(ci, &pname, !cur, cx);
                            } else {
                                s.set_asset_prop(
                                    &pname,
                                    "bool",
                                    if !cur { "true" } else { "false" },
                                    cx,
                                );
                            }
                        });
                    }))
                    .into_any_element()
            }
            "enum" if prop_name == "texture_filter" => {
                let opts = texture_filter_options(&prop, is_asset);
                let default_val = opts.first().cloned().unwrap_or_default();
                let cur = prop
                    .value
                    .as_str()
                    .filter(|s| !s.is_empty())
                    .map(str::to_owned)
                    .unwrap_or(default_val);
                let store_seg = self.store.clone();
                let pname_seg = prop_name.clone();
                field()
                    .w_full()
                    .p(px(2.0))
                    .gap(px(2.0))
                    .children(opts.into_iter().enumerate().map(|(oi, opt)| {
                        let is_cur = opt == cur;
                        let label = texture_filter_option_label(&opt);
                        let opt_val = opt;
                        let pname = pname_seg.clone();
                        let st = store_seg.clone();
                        div()
                            .id(("prop-tex-filter", id_base * 16 + oi))
                            .flex_1()
                            .h_full()
                            .rounded(px(theme::RADIUS_SM - 1.0))
                            .flex()
                            .items_center()
                            .justify_center()
                            .cursor_pointer()
                            .text_size(px(theme::TEXT_SM))
                            .when(is_cur, |el| {
                                el.bg(theme::bg_selected())
                                    .font_weight(FontWeight::MEDIUM)
                                    .text_color(theme::text_primary())
                            })
                            .when(!is_cur, |el| {
                                el.text_color(theme::text_muted())
                                    .hover(|s| s.bg(theme::bg_hover()).text_color(theme::text_primary()))
                            })
                            .on_click(move |_, _, cx| {
                                st.update(cx, |s, cx| {
                                    if let Some(ci) = comp_idx {
                                        s.set_component_string(ci, &pname, &opt_val, cx);
                                    } else {
                                        let enc = serde_json::to_string(&opt_val)
                                            .unwrap_or_else(|_| "\"\"".into());
                                        s.set_asset_prop(&pname, "enum", &enc, cx);
                                    }
                                });
                            })
                            .child(label)
                    }))
                    .into_any_element()
            }
            "enum" => {
                let cur = prop.value.as_str().unwrap_or("").to_string();
                let opts = prop.enum_values.clone();
                let store_menu = self.store.clone();
                let pname_menu = prop_name.clone();
                let cur_for_menu = cur.clone();
                Button::new(("prop-enum-dd", id_base))
                    .outline()
                    .xsmall()
                    .w_full()
                    .justify_between()
                    .label(if cur.is_empty() {
                        "(select)".to_string()
                    } else {
                        cur
                    })
                    .dropdown_caret(true)
                    .dropdown_menu(move |mut menu, _, _| {
                        menu = menu.min_w(px(160.0)).max_h(px(260.0)).scrollable(true);
                        for opt in &opts {
                            let is_cur = *opt == cur_for_menu;
                            let opt_val = opt.clone();
                            let pname = pname_menu.clone();
                            let st = store_menu.clone();
                            menu = menu.item(
                                PopupMenuItem::new(opt.clone())
                                    .checked(is_cur)
                                    .on_click(move |_, _, cx| {
                                        st.update(cx, |s, cx| {
                                            if let Some(ci) = comp_idx {
                                                s.set_component_string(ci, &pname, &opt_val, cx);
                                            } else {
                                                let enc = serde_json::to_string(&opt_val)
                                                    .unwrap_or_else(|_| "\"\"".into());
                                                s.set_asset_prop(&pname, "enum", &enc, cx);
                                            }
                                        });
                                    }),
                            );
                        }
                        menu
                    })
                    .into_any_element()
            }
            "color" => {
                let arr = prop.value.as_array();
                let ch = |i: usize, def: f64| -> u32 {
                    let v = arr
                        .and_then(|a| a.get(i))
                        .and_then(|v| v.as_f64())
                        .unwrap_or(def);
                    (v.clamp(0.0, 1.0) * 255.0).round() as u32
                };
                let packed =
                    (ch(0, 1.0) << 24) | (ch(1, 1.0) << 16) | (ch(2, 1.0) << 8) | ch(3, 1.0);
                let hex_str = if (packed & 0xff) == 0xff {
                    format!("#{:06X}", packed >> 8)
                } else {
                    format!("#{:08X}", packed)
                };
                let target = match comp_idx {
                    Some(ci) => TextEditTarget::CompColorHex(ci, prop_name.clone()),
                    None => TextEditTarget::AssetColorHex(prop_name.clone()),
                };
                let is_editing = self.text_target.as_ref() == Some(&target);
                if is_editing {
                    div()
                        .w_full()
                        .flex()
                        .items_center()
                        .gap(px(6.0))
                        .child(
                            div()
                                .flex_none()
                                .size(px(18.0))
                                .rounded(px(4.0))
                                .border_1()
                                .border_color(theme::border_strong())
                                .bg(rgba(packed)),
                        )
                        .child(div().flex_1().child(Input::new(&self.text_input).small().h(px(28.0))))
                        .into_any_element()
                } else {
                    let hex_click = hex_str.clone();
                    field()
                        .id(("prop-col", id_base))
                        .w_full()
                        .px(px(6.0))
                        .gap(px(6.0))
                        .cursor_text()
                        .hover(|s| s.border_color(theme::border_strong()))
                        .on_click(cx.listener(move |this, _, window, cx| {
                            this.begin_text_edit(target.clone(), &hex_click, window, cx);
                        }))
                        .child(
                            div()
                                .flex_none()
                                .size(px(16.0))
                                .rounded(px(3.0))
                                .border_1()
                                .border_color(theme::border_strong())
                                .bg(rgba(packed)),
                        )
                        .child(
                            div()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(theme::text_primary())
                                .child(hex_str),
                        )
                        .into_any_element()
                }
            }
            "vec2" => {
                let a = prop.value.as_array();
                let x = a.and_then(|v| v.first()).and_then(|v| v.as_f64()).unwrap_or(0.0);
                let y = a.and_then(|v| v.get(1)).and_then(|v| v.as_f64()).unwrap_or(0.0);
                let cur = format!("{x:.3}, {y:.3}");
                if let Some(ci) = comp_idx {
                    let target = TextEditTarget::CompVec2(ci, prop_name.clone());
                    if self.text_target.as_ref() == Some(&target) {
                        div()
                            .w_full()
                            .child(Input::new(&self.text_input).small().h(px(28.0)))
                            .into_any_element()
                    } else {
                        let cur_click = cur.clone();
                        field()
                            .id(("prop-v2", id_base))
                            .w_full()
                            .px(px(7.0))
                            .cursor_text()
                            .hover(|s| s.border_color(theme::border_strong()))
                            .on_click(cx.listener(move |this, _, window, cx| {
                                this.begin_text_edit(target.clone(), &cur_click, window, cx);
                            }))
                            .child(
                                div()
                                    .truncate()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_primary())
                                    .child(cur),
                            )
                            .into_any_element()
                    }
                } else {
                    div()
                        .font_family(theme::font_mono())
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::text_secondary())
                        .child(cur)
                        .into_any_element()
                }
            }
            "vec3" => {
                let a = prop.value.as_array();
                let x = a.and_then(|v| v.first()).and_then(|v| v.as_f64()).unwrap_or(0.0);
                let y = a.and_then(|v| v.get(1)).and_then(|v| v.as_f64()).unwrap_or(0.0);
                let z = a.and_then(|v| v.get(2)).and_then(|v| v.as_f64()).unwrap_or(0.0);
                let cur = format!("{x:.3}, {y:.3}, {z:.3}");
                if let Some(ci) = comp_idx {
                    let target = TextEditTarget::CompVec3(ci, prop_name.clone());
                    if self.text_target.as_ref() == Some(&target) {
                        div()
                            .w_full()
                            .child(Input::new(&self.text_input).small().h(px(28.0)))
                            .into_any_element()
                    } else {
                        let cur_click = cur.clone();
                        field()
                            .id(("prop-v3", id_base))
                            .w_full()
                            .px(px(7.0))
                            .cursor_text()
                            .hover(|s| s.border_color(theme::border_strong()))
                            .on_click(cx.listener(move |this, _, window, cx| {
                                this.begin_text_edit(target.clone(), &cur_click, window, cx);
                            }))
                            .child(
                                div()
                                    .truncate()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_primary())
                                    .child(cur),
                            )
                            .into_any_element()
                    }
                } else {
                    div()
                        .font_family(theme::font_mono())
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::text_secondary())
                        .child(cur)
                        .into_any_element()
                }
            }
            "float" => {
                let f = prop.value.as_f64().unwrap_or(0.0);
                let pname_dec = prop_name.clone();
                let pname_inc = prop_name.clone();
                let store_dec = self.store.clone();
                let store_inc = self.store.clone();
                stepper(
                    id_base,
                    format!("{f:.3}"),
                    move |_, _, cx| {
                        store_dec.update(cx, |s, cx| {
                            if let Some(ci) = comp_idx {
                                s.set_component_float(ci, &pname_dec, f - 0.1, false, cx);
                            } else {
                                s.set_asset_prop(
                                    &pname_dec,
                                    "float",
                                    &format!("{}", f - 0.1),
                                    cx,
                                );
                            }
                        });
                    },
                    move |_, _, cx| {
                        store_inc.update(cx, |s, cx| {
                            if let Some(ci) = comp_idx {
                                s.set_component_float(ci, &pname_inc, f + 0.1, false, cx);
                            } else {
                                s.set_asset_prop(
                                    &pname_inc,
                                    "float",
                                    &format!("{}", f + 0.1),
                                    cx,
                                );
                            }
                        });
                    },
                )
            }
            "int" => {
                let n = prop.value.as_i64().unwrap_or(0);
                let pname_dec = prop_name.clone();
                let pname_inc = prop_name.clone();
                let store_dec = self.store.clone();
                let store_inc = self.store.clone();
                stepper(
                    id_base,
                    format!("{n}"),
                    move |_, _, cx| {
                        store_dec.update(cx, |s, cx| {
                            if let Some(ci) = comp_idx {
                                s.set_component_int(ci, &pname_dec, n - 1, false, cx);
                            } else {
                                s.set_asset_prop(&pname_dec, "int", &format!("{}", n - 1), cx);
                            }
                        });
                    },
                    move |_, _, cx| {
                        store_inc.update(cx, |s, cx| {
                            if let Some(ci) = comp_idx {
                                s.set_component_int(ci, &pname_inc, n + 1, false, cx);
                            } else {
                                s.set_asset_prop(&pname_inc, "int", &format!("{}", n + 1), cx);
                            }
                        });
                    },
                )
            }
            "resource" => {
                let cur = prop.value.as_str().unwrap_or("").to_string();
                let display = if cur.is_empty() {
                    "(none)".to_string()
                } else {
                    cur.rsplit('/').next().unwrap_or(&cur).to_string()
                };
                let low = cur.to_ascii_lowercase();
                let cur_for_open = cur.clone();
                let cur_for_menu = cur.clone();
                let asset_type = prop.asset_type.clone();
                let pname_pick = prop_name.clone();
                let store_pick = self.store.clone();

                div()
                    .w_full()
                    .flex()
                    .items_center()
                    .gap(px(4.0))
                    .child(
                        div().flex_1().min_w_0().child(
                            Button::new(("res-dd", id_base))
                                .outline()
                                .xsmall()
                                .w_full()
                                .justify_between()
                                .label(display)
                                .dropdown_caret(true)
                                .dropdown_menu(move |mut menu, _, cx| {
                                    let files = store_pick
                                        .update(cx, |s, _| s.list_project_files(&asset_type));
                                    menu =
                                        menu.min_w(px(220.0)).max_h(px(280.0)).scrollable(true);
                                    // "(none)" clear item
                                    {
                                        let st = store_pick.clone();
                                        let pn = pname_pick.clone();
                                        menu = menu.item(
                                            PopupMenuItem::new("(none)")
                                                .checked(cur_for_menu.is_empty())
                                                .on_click(move |_, _, cx| {
                                                    st.update(cx, |s, cx| {
                                                        if let Some(ci) = comp_idx {
                                                            s.set_component_resource(
                                                                ci, &pn, "", cx,
                                                            );
                                                        } else {
                                                            s.set_asset_prop(
                                                                &pn, "resource", "\"\"", cx,
                                                            );
                                                        }
                                                    });
                                                }),
                                        );
                                    }
                                    if !files.is_empty() {
                                        menu = menu.separator();
                                    }
                                    for f in files {
                                        let is_cur = f == cur_for_menu;
                                        let st = store_pick.clone();
                                        let pn = pname_pick.clone();
                                        let val = f.clone();
                                        let label = f
                                            .strip_prefix("res://")
                                            .unwrap_or(&f)
                                            .to_string();
                                        menu = menu.item(
                                            PopupMenuItem::new(label)
                                                .checked(is_cur)
                                                .on_click(move |_, _, cx| {
                                                    st.update(cx, |s, cx| {
                                                        if let Some(ci) = comp_idx {
                                                            s.set_component_resource(
                                                                ci, &pn, &val, cx,
                                                            );
                                                        } else {
                                                            let enc = serde_json::to_string(&val)
                                                                .unwrap_or_else(|_| "\"\"".into());
                                                            s.set_asset_prop(
                                                                &pn, "resource", &enc, cx,
                                                            );
                                                        }
                                                    });
                                                }),
                                        );
                                    }
                                    menu
                                }),
                        ),
                    )
                    .when(low.ends_with(".uxml"), |s| {
                        let p = cur_for_open.clone();
                        s.child(
                            icon_btn(
                                ("open-uxml", id_base),
                                icons::LAYOUT_TEMPLATE,
                                "Edit in UI Builder",
                            )
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store.update(cx, |s, cx| s.open_in_ui_builder(&p, cx));
                                open_or_focus_ui_builder(this.store.clone(), cx);
                            })),
                        )
                    })
                    .when(low.ends_with(".manim"), |s| {
                        let p = cur_for_open.clone();
                        s.child(
                            icon_btn(("open-anim", id_base), icons::WORKFLOW, "Open in Animator")
                                .on_click(cx.listener(move |this, _, _, cx| {
                                    this.store.update(cx, |s, cx| s.open_in_animator(&p, cx));
                                    open_or_focus_animator(this.store.clone(), cx);
                                })),
                        )
                    })
                    .when(low.ends_with(".minput"), |s| {
                        let p = cur_for_open.clone();
                        s.child(
                            icon_btn(
                                ("open-inp", id_base),
                                icons::GAMEPAD,
                                "Open in Input Actions",
                            )
                            .on_click(cx.listener(move |this, _, _, cx| {
                                this.store
                                    .update(cx, |s, cx| s.open_in_input_actions(&p, cx));
                                open_or_focus_input_actions(this.store.clone(), cx);
                            })),
                        )
                    })
                    .into_any_element()
            }
            "string" | "node_path" => {
                let cur = prop.value.as_str().unwrap_or("").to_string();
                let target = if is_asset {
                    TextEditTarget::AssetString(prop_name.clone())
                } else if prop.kind == "node_path" {
                    TextEditTarget::CompNodePath(comp_idx.unwrap_or(0), prop_name.clone())
                } else {
                    TextEditTarget::CompString(comp_idx.unwrap_or(0), prop_name.clone())
                };
                let is_editing = self.text_target.as_ref() == Some(&target);
                if is_editing {
                    div()
                        .w_full()
                        .child(Input::new(&self.text_input).small().h(px(28.0)))
                        .into_any_element()
                } else {
                    let cur_edit = cur.clone();
                    field()
                        .id(("prop-str", id_base))
                        .w_full()
                        .px(px(6.0))
                        .cursor_text()
                        .hover(|s| s.border_color(theme::border_strong()))
                        .on_click(cx.listener(move |this, _, window, cx| {
                            this.begin_text_edit(target.clone(), &cur_edit, window, cx);
                        }))
                        .child(
                            div()
                                .truncate()
                                .font_family(theme::font_mono())
                                .text_size(px(theme::TEXT_SM))
                                .text_color(if cur.is_empty() {
                                    theme::text_disabled()
                                } else {
                                    theme::text_primary()
                                })
                                .child(if cur.is_empty() { "—".to_string() } else { cur }),
                        )
                        .into_any_element()
                }
            }
            _ => {
                let raw_str = match &prop.value {
                    serde_json::Value::String(s) => s.clone(),
                    other => other.to_string(),
                };
                if let Some(ci) = comp_idx {
                    let target = TextEditTarget::CompRaw(ci, prop_name.clone());
                    if self.text_target.as_ref() == Some(&target) {
                        div()
                            .w_full()
                            .child(Input::new(&self.text_input).small().h(px(28.0)))
                            .into_any_element()
                    } else {
                        let cur_click = raw_str.clone();
                        field()
                            .id(("prop-raw", id_base))
                            .w_full()
                            .px(px(7.0))
                            .cursor_text()
                            .hover(|s| s.border_color(theme::border_strong()))
                            .on_click(cx.listener(move |this, _, window, cx| {
                                this.begin_text_edit(target.clone(), &cur_click, window, cx);
                            }))
                            .child(
                                div()
                                    .truncate()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_SM))
                                    .text_color(theme::text_secondary())
                                    .child(if raw_str.is_empty() {
                                        "—".to_string()
                                    } else {
                                        raw_str
                                    }),
                            )
                            .into_any_element()
                    }
                } else {
                    div()
                        .min_w_0()
                        .truncate()
                        .font_family(theme::font_mono())
                        .text_size(px(theme::TEXT_SM))
                        .text_color(theme::text_secondary())
                        .child(raw_str)
                        .into_any_element()
                }
            }
        };

        let reset_btn = if let (Some(ci), true) = (comp_idx, prop.overridden) {
            let pname_rst = prop_name.clone();
            let st_rst = self.store.clone();
            Some(
                icon_btn(("prop-rst", id_base), icons::ROTATE_CCW, "Reset to Default")
                    .on_click(move |_, _, cx| {
                        st_rst.update(cx, |s, cx| s.reset_component_prop(ci, &pname_rst, cx));
                    }),
            )
        } else {
            None
        };

        prop_row(
            prop_name,
            div()
                .w_full()
                .flex()
                .items_center()
                .gap(px(4.0))
                .child(div().flex_1().min_w_0().child(val_el))
                .when_some(reset_btn, |el, btn| el.child(btn)),
        )
        .into_any_element()
    }

    fn render_asset_inspector(
        &mut self,
        asset: AssetInspector,
        preview_rev: u64,
        cx: &mut Context<Self>,
    ) -> gpui::Div {
        self.ensure_asset_preview(&asset, preview_rev, cx);

        let (kind_glyph, kind_tint) = asset_kind_glyph(&asset.kind);
        let is_3d_preview = asset.preview_is_3d;
        let is_image = asset.kind == "image";
        let is_model = asset.kind == "model";
        let is_folder = asset.is_dir || asset.kind == "folder";
        let is_map = asset.ext == ".mmap";
        let is_uxml = asset.ext == ".uxml";
        let is_minput = asset.ext == ".minput";
        let is_manim = asset.ext == ".manim";

        let preview_img = self.preview_image.clone();
        let preview_dims = self.preview_dims;
        let is_dragging_orbit = self.preview_drag.is_some();
        let orbit_modified = is_3d_preview
            && ((self.preview_yaw - 35.0).abs() > 0.5
                || (self.preview_pitch - 22.0).abs() > 0.5
                || (self.preview_zoom - 1.0).abs() > 0.02);
        let cur_yaw = self.preview_yaw;
        let cur_pitch = self.preview_pitch;
        let is_loading_preview = asset.preview_loading;
        let loading_pct = (asset.preview_progress.clamp(0.0, 1.0) * 100.0).round() as i32;

        let res_for_primary = asset.path.clone();
        let rel_for_primary = asset.rel_path.clone();
        let rel_for_ext = if asset.rel_path.is_empty() {
            asset.path.trim_start_matches("res://").to_string()
        } else {
            asset.rel_path.clone()
        };
        let rel_for_reveal = rel_for_ext.clone();
        let res_for_copy = asset.path.clone();
        let res_for_audio = asset.path.clone();

        let img_overlay_label = if is_image && asset.image_width > 0 && asset.image_height > 0 {
            if asset.image_format.is_empty() {
                Some(format!("{} × {}", asset.image_width, asset.image_height))
            } else {
                Some(format!(
                    "{} × {} · {}",
                    asset.image_width, asset.image_height, asset.image_format
                ))
            }
        } else {
            None
        };

        let size_display = if is_folder {
            format_bytes(asset.size_bytes)
        } else if asset.size_bytes >= 1024 {
            format!(
                "{} ({} B)",
                format_bytes(asset.size_bytes),
                format_count(asset.size_bytes)
            )
        } else {
            format_bytes(asset.size_bytes)
        };

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            .when(is_3d_preview, |s| {
                s.on_mouse_down(
                    MouseButton::Right,
                    cx.listener(|this, ev: &MouseDownEvent, window, cx| {
                        this.begin_preview_orbit(ev, true, window, cx);
                    }),
                )
            })
            .on_mouse_move(cx.listener(Self::on_preview_orbit_move))
            .on_mouse_up(MouseButton::Left, cx.listener(Self::on_preview_orbit_up))
            .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_preview_orbit_up))
            .on_mouse_up(MouseButton::Right, cx.listener(Self::on_preview_orbit_up))
            .on_mouse_up_out(MouseButton::Right, cx.listener(Self::on_preview_orbit_up))
            .on_key_down(cx.listener(|this, ev: &KeyDownEvent, _, cx| {
                if ev.keystroke.key == "escape" {
                    this.end_preview_orbit(cx);
                }
            }))
            // Header
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .px(px(12.0))
                    .py(px(10.0))
                    .gap(px(10.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .child(
                        div()
                            .flex_none()
                            .size(px(32.0))
                            .rounded(px(theme::RADIUS_SM))
                            .bg(theme::bg_elevated())
                            .border_1()
                            .border_color(theme::border())
                            .flex()
                            .items_center()
                            .justify_center()
                            .child(icon(kind_glyph, 16.0, kind_tint)),
                    )
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .flex_col()
                            .gap(px(2.0))
                            .child(
                                div()
                                    .truncate()
                                    .font_family(theme::font_title())
                                    .text_size(px(16.0))
                                    .font_weight(FontWeight::MEDIUM)
                                    .text_color(theme::text_primary())
                                    .child(asset.name.clone()),
                            )
                            .child(
                                div()
                                    .truncate()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .text_color(theme::text_muted())
                                    .child(asset.path.clone()),
                            ),
                    )
                    .child(badge(asset.asset_type.clone())),
            )
            // Scrollable body
            .child(
                div()
                    .id("asset-insp-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .flex()
                    .flex_col()
                    // Error banner (e.g. corrupt image or failed model import)
                    .when(!asset.error.is_empty(), |el| {
                        el.child(
                            div()
                                .mx(px(12.0))
                                .mt(px(10.0))
                                .px(px(10.0))
                                .py(px(8.0))
                                .rounded(px(theme::RADIUS))
                                .bg(theme::bg_elevated())
                                .border_1()
                                .border_color(theme::err_tint())
                                .flex()
                                .items_start()
                                .gap(px(8.0))
                                .child(icon(icons::TRIANGLE_ALERT, 14.0, theme::err_tint()))
                                .child(
                                    div()
                                        .flex_1()
                                        .min_w_0()
                                        .text_size(px(theme::TEXT_SM))
                                        .text_color(theme::text_primary())
                                        .child(asset.error.clone()),
                                ),
                        )
                    })
                    // Visual preview card (images, 3D models, prefabs, materials)
                    .when(asset.has_preview, |el| {
                        el.child(
                            section()
                                .px(px(12.0))
                                .pt(px(10.0))
                                .pb(px(10.0))
                                .gap(px(6.0))
                                .child(
                                    div()
                                        .id("asset-preview-box")
                                        .w_full()
                                        .h(px(210.0))
                                        .rounded(px(theme::RADIUS_MD))
                                        .overflow_hidden()
                                        .relative()
                                        .bg(theme::bg_canvas())
                                        .border_1()
                                        .border_color(theme::border())
                                        .when(is_3d_preview, |s| {
                                            s.cursor_grab()
                                                .on_mouse_down(
                                                    MouseButton::Left,
                                                    cx.listener(
                                                        |this, ev: &MouseDownEvent, window, cx| {
                                                            this.begin_preview_orbit(
                                                                ev, false, window, cx,
                                                            );
                                                        },
                                                    ),
                                                )
                                                .on_scroll_wheel(cx.listener(Self::on_preview_wheel))
                                        })
                                        .child(
                                            canvas(
                                                move |bounds, _, _| bounds,
                                                move |bounds, _, window, _| {
                                                    let Some(img) = preview_img.as_ref() else {
                                                        return;
                                                    };
                                                    let (iw, ih) = preview_dims;
                                                    if iw == 0 || ih == 0 {
                                                        return;
                                                    }
                                                    let pad = if is_3d_preview { 0.0 } else { 8.0 };
                                                    let bw =
                                                        (f32::from(bounds.size.width) - pad * 2.0)
                                                            .max(1.0);
                                                    let bh =
                                                        (f32::from(bounds.size.height) - pad * 2.0)
                                                            .max(1.0);
                                                    let scale =
                                                        (bw / iw as f32).min(bh / ih as f32);
                                                    let draw_w = iw as f32 * scale;
                                                    let draw_h = ih as f32 * scale;
                                                    let ox = f32::from(bounds.origin.x)
                                                        + (f32::from(bounds.size.width) - draw_w)
                                                            * 0.5;
                                                    let oy = f32::from(bounds.origin.y)
                                                        + (f32::from(bounds.size.height) - draw_h)
                                                            * 0.5;
                                                    let dest = Bounds::new(
                                                        point(px(ox), px(oy)),
                                                        size(px(draw_w), px(draw_h)),
                                                    );
                                                    let _ = window.paint_image(
                                                        dest,
                                                        Corners::all(px(if is_3d_preview {
                                                            0.0
                                                        } else {
                                                            3.0
                                                        })),
                                                        img.clone(),
                                                        0,
                                                        false,
                                                    );
                                                },
                                            )
                                            .size_full(),
                                        )
                                        .when(self.preview_image.is_none(), |s| {
                                            s.child(
                                                div()
                                                    .absolute()
                                                    .inset_0()
                                                    .flex()
                                                    .flex_col()
                                                    .items_center()
                                                    .justify_center()
                                                    .gap(px(6.0))
                                                    .child(icon(
                                                        kind_glyph,
                                                        22.0,
                                                        theme::text_disabled(),
                                                    ))
                                                    .child(
                                                        div()
                                                            .text_size(px(theme::TEXT_XS))
                                                            .text_color(theme::text_muted())
                                                            .child(if is_loading_preview {
                                                                if loading_pct > 0 {
                                                                    format!(
                                                                        "Loading 3D preview… {loading_pct}%"
                                                                    )
                                                                } else {
                                                                    "Loading 3D preview…".to_string()
                                                                }
                                                            } else {
                                                                "Preview unavailable".to_string()
                                                            }),
                                                    ),
                                            )
                                        })
                                        // 3D orbit hint pill
                                        .when(is_3d_preview && self.preview_image.is_some(), |s| {
                                            s.child(
                                                div()
                                                    .absolute()
                                                    .left(px(8.0))
                                                    .bottom(px(8.0))
                                                    .px(px(8.0))
                                                    .py(px(3.0))
                                                    .rounded(px(theme::RADIUS_SM))
                                                    .bg(rgba(0x201f20e6))
                                                    .border_1()
                                                    .border_color(theme::border())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .text_color(theme::text_secondary())
                                                    .child(if is_dragging_orbit {
                                                        format!(
                                                            "Yaw {:.0}° · Pitch {:.0}°",
                                                            cur_yaw, cur_pitch
                                                        )
                                                    } else {
                                                        "Right-drag or drag to orbit · Scroll to zoom"
                                                            .to_string()
                                                    }),
                                            )
                                        })
                                        // 3D reset view button
                                        .when(orbit_modified, |s| {
                                            s.child(
                                                div()
                                                    .absolute()
                                                    .right(px(8.0))
                                                    .top(px(8.0))
                                                    .child(
                                                        icon_btn(
                                                            "asset-preview-reset",
                                                            icons::ROTATE_CCW,
                                                            "Reset 3D preview camera",
                                                        )
                                                        .bg(rgba(0x201f20e6))
                                                        .on_click(cx.listener(|this, _, _, cx| {
                                                            this.preview_yaw = 35.0;
                                                            this.preview_pitch = 22.0;
                                                            this.preview_zoom = 1.0;
                                                            this.end_preview_orbit(cx);
                                                            cx.notify();
                                                        })),
                                                    ),
                                            )
                                        })
                                        // Image dimensions pill
                                        .when_some(img_overlay_label, |s, lbl| {
                                            s.child(
                                                div()
                                                    .absolute()
                                                    .right(px(8.0))
                                                    .bottom(px(8.0))
                                                    .px(px(8.0))
                                                    .py(px(3.0))
                                                    .rounded(px(theme::RADIUS_SM))
                                                    .bg(rgba(0x201f20e6))
                                                    .border_1()
                                                    .border_color(theme::border())
                                                    .font_family(theme::font_mono())
                                                    .text_size(px(theme::TEXT_XS))
                                                    .font_weight(FontWeight::SEMIBOLD)
                                                    .text_color(theme::text_primary())
                                                    .child(lbl),
                                            )
                                        }),
                                ),
                        )
                    })
                    // Quick action buttons
                    .child(
                        div()
                            .w_full()
                            .px(px(12.0))
                            .py(px(10.0))
                            .flex()
                            .flex_col()
                            .gap(px(8.0))
                            .when(is_folder, |s| {
                                let rel = rel_for_primary.clone();
                                s.child(
                                    primary_btn(
                                        "asset-open-dir",
                                        Some(icons::FOLDER_OPEN),
                                        "Open Folder",
                                    )
                                    .w_full()
                                    .h(px(32.0))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store
                                            .update(cx, |s, cx| s.open_project_dir(rel.clone(), cx));
                                    })),
                                )
                            })
                            .when(is_map, |s| {
                                let rp = res_for_primary.clone();
                                s.child(
                                    primary_btn("asset-open-map", Some(icons::MAP), "Open Map")
                                        .w_full()
                                        .h(px(32.0))
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, cx| {
                                                s.open_map_res(&rp, cx);
                                            });
                                        })),
                                )
                            })
                            .when(is_model, |s| {
                                let rp = res_for_primary.clone();
                                s.child(
                                    primary_btn(
                                        "asset-import-model",
                                        Some(icons::BOX),
                                        "Import into Scene",
                                    )
                                    .w_full()
                                    .h(px(32.0))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.import_model(&rp, cx));
                                    })),
                                )
                            })
                            .when(is_uxml, |s| {
                                let rp = res_for_primary.clone();
                                s.child(
                                    primary_btn(
                                        "asset-open-uxml",
                                        Some(icons::LAYOUT_TEMPLATE),
                                        "Open in UI Builder",
                                    )
                                    .w_full()
                                    .h(px(32.0))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.open_in_ui_builder(&rp, cx));
                                        open_or_focus_ui_builder(this.store.clone(), cx);
                                    })),
                                )
                            })
                            .when(is_minput, |s| {
                                let rp = res_for_primary.clone();
                                s.child(
                                    primary_btn(
                                        "asset-open-minput",
                                        Some(icons::GAMEPAD),
                                        "Open in Input Actions",
                                    )
                                    .w_full()
                                    .h(px(32.0))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store
                                            .update(cx, |s, cx| s.open_in_input_actions(&rp, cx));
                                        open_or_focus_input_actions(this.store.clone(), cx);
                                    })),
                                )
                            })
                            .when(is_manim, |s| {
                                let rp = res_for_primary.clone();
                                s.child(
                                    primary_btn(
                                        "asset-open-manim",
                                        Some(icons::WORKFLOW),
                                        "Open in Animator",
                                    )
                                    .w_full()
                                    .h(px(32.0))
                                    .on_click(cx.listener(move |this, _, _, cx| {
                                        this.store.update(cx, |s, cx| s.open_in_animator(&rp, cx));
                                        open_or_focus_animator(this.store.clone(), cx);
                                    })),
                                )
                            })
                            .when(asset.is_audio, |s| {
                                let rp = res_for_audio.clone();
                                s.child(
                                    div()
                                        .w_full()
                                        .flex()
                                        .items_center()
                                        .gap(px(6.0))
                                        .child(
                                            ghost_btn(
                                                "asset-audio-play",
                                                Some(icons::PLAY),
                                                format!("Preview ({:.2}s)", asset.audio_length),
                                                true,
                                            )
                                            .flex_1()
                                            .justify_center()
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, _| {
                                                    s.preview_audio_clip(&rp);
                                                });
                                            })),
                                        )
                                        .child(
                                            ghost_btn(
                                                "asset-audio-stop",
                                                Some(icons::STOP),
                                                "Stop",
                                                false,
                                            )
                                            .on_click(cx.listener(|this, _, _, cx| {
                                                this.store
                                                    .update(cx, |s, _| s.stop_audio_preview());
                                            })),
                                        ),
                                )
                            })
                            .child(
                                div()
                                    .w_full()
                                    .flex()
                                    .items_center()
                                    .gap(px(6.0))
                                    .when(!is_folder, |row| {
                                        let p = rel_for_ext.clone();
                                        row.child(
                                            ghost_btn(
                                                "asset-open-ext",
                                                Some(icons::EXTERNAL_LINK),
                                                "Open",
                                                false,
                                            )
                                            .flex_1()
                                            .justify_center()
                                            .on_click(cx.listener(move |this, _, _, cx| {
                                                this.store.update(cx, |s, _| {
                                                    s.open_in_external_editor(&p);
                                                });
                                            })),
                                        )
                                    })
                                    .child(
                                        ghost_btn(
                                            "asset-reveal",
                                            Some(icons::FOLDER_OPEN),
                                            "Reveal",
                                            false,
                                        )
                                        .flex_1()
                                        .justify_center()
                                        .on_click(cx.listener(move |this, _, _, cx| {
                                            this.store.update(cx, |s, _| {
                                                s.reveal_in_os(&rel_for_reveal);
                                            });
                                        })),
                                    )
                                    .child(
                                        icon_btn("asset-copy-res", icons::COPY, "Copy res:// Path")
                                            .on_click(move |_, _, cx| {
                                                cx.write_to_clipboard(ClipboardItem::new_string(
                                                    res_for_copy.clone(),
                                                ));
                                            }),
                                    ),
                            ),
                    )
                    // Image metadata section
                    .when(is_image && asset.image_width > 0 && asset.image_height > 0, |el| {
                        let w = asset.image_width as u64;
                        let h = asset.image_height as u64;
                        let aspect = asset.image_width as f64 / asset.image_height as f64;
                        let raw_rgba = w.saturating_mul(h).saturating_mul(4);
                        el.child(
                            meta_card()
                                .child(meta_section_header(icons::IMAGE, "Image"))
                                .child(meta_kv_row(
                                    "Dimensions",
                                    format!("{} × {} px", asset.image_width, asset.image_height),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Aspect Ratio",
                                    format!("{aspect:.2} : 1"),
                                    true,
                                ))
                                .when(!asset.image_format.is_empty(), |s| {
                                    s.child(meta_kv_row("Format", asset.image_format.clone(), false))
                                })
                                .when(asset.image_channels > 0, |s| {
                                    s.child(meta_kv_row(
                                        "Channels",
                                        channels_label(asset.image_channels),
                                        false,
                                    ))
                                })
                                .child(meta_kv_row(
                                    "Alpha",
                                    if asset.image_has_alpha { "Yes" } else { "No" },
                                    false,
                                ))
                                .when(asset.image_is_hdr, |s| {
                                    s.child(meta_kv_row("Dynamic Range", "HDR (float)", false))
                                })
                                .child(meta_kv_row(
                                    "Raw RGBA",
                                    format_bytes(raw_rgba),
                                    true,
                                )),
                        )
                    })
                    // 3D Model metadata section
                    .when(is_model && (asset.model_meshes > 0 || asset.model_nodes > 0), |el| {
                        let d = asset.model_dimensions;
                        let mat_names = asset.model_material_names.clone();
                        let anim_names = asset.model_animation_names.clone();
                        el.child(
                            meta_card()
                                .child(meta_section_header(icons::BOX, "3D Model"))
                                .child(meta_kv_row(
                                    "Triangles",
                                    format_count(asset.model_triangles),
                                    true,
                                ))
                                .when(asset.model_simplified && asset.model_preview_triangles > 0, |s| {
                                    s.child(meta_kv_row(
                                        "Preview Mesh",
                                        format!(
                                            "{} tris (capped)",
                                            format_count(asset.model_preview_triangles)
                                        ),
                                        true,
                                    ))
                                })
                                .child(meta_kv_row(
                                    "Vertices",
                                    format_count(asset.model_vertices),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Meshes",
                                    format!("{}", asset.model_meshes),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Materials",
                                    format!("{}", asset.model_materials),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Nodes",
                                    format!("{}", asset.model_nodes),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Bounds Size",
                                    format!("{:.2} × {:.2} × {:.2} m", d[0], d[1], d[2]),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Rigging",
                                    if asset.model_skinned { "Skinned" } else { "Rigid" },
                                    false,
                                ))
                                .when(asset.model_animations > 0, |s| {
                                    s.child(meta_kv_row(
                                        "Animations",
                                        format!("{} clips", asset.model_animations),
                                        true,
                                    ))
                                })
                                .when(!mat_names.is_empty(), |s| {
                                    s.child(
                                        div()
                                            .mx(px(12.0))
                                            .mt(px(8.0))
                                            .pt(px(8.0))
                                            .border_t_1()
                                            .border_color(theme::border())
                                            .flex()
                                            .flex_col()
                                            .gap(px(6.0))
                                            .child(
                                                div()
                                                    .text_size(px(theme::TEXT_SM))
                                                    .text_color(theme::text_muted())
                                                    .child("Material Slots"),
                                            )
                                            .child(
                                                div()
                                                    .flex()
                                                    .flex_wrap()
                                                    .gap(px(4.0))
                                                    .children(mat_names.into_iter().map(|n| {
                                                        badge(n)
                                                            .bg(theme::bg_input())
                                                            .text_color(theme::text_primary())
                                                    })),
                                            ),
                                    )
                                })
                                .when(!anim_names.is_empty(), |s| {
                                    s.child(
                                        div()
                                            .mx(px(12.0))
                                            .mt(px(8.0))
                                            .pt(px(8.0))
                                            .border_t_1()
                                            .border_color(theme::border())
                                            .flex()
                                            .flex_col()
                                            .gap(px(6.0))
                                            .child(
                                                div()
                                                    .text_size(px(theme::TEXT_SM))
                                                    .text_color(theme::text_muted())
                                                    .child("Animation Clips"),
                                            )
                                            .child(
                                                div()
                                                    .flex()
                                                    .flex_wrap()
                                                    .gap(px(4.0))
                                                    .children(anim_names.into_iter().map(|n| {
                                                        badge(n)
                                                            .bg(theme::bg_input())
                                                            .text_color(theme::text_primary())
                                                    })),
                                            ),
                                    )
                                }),
                        )
                    })
                    // Folder metadata section
                    .when(is_folder, |el| {
                        el.child(
                            meta_card()
                                .child(meta_section_header(icons::FOLDER, "Folder"))
                                .child(meta_kv_row(
                                    "Items",
                                    format!("{}", asset.dir_item_count),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Folders",
                                    format!("{}", asset.dir_folder_count),
                                    true,
                                ))
                                .child(meta_kv_row(
                                    "Files",
                                    format!("{}", asset.dir_file_count),
                                    true,
                                )),
                        )
                    })
                    // Audio metadata section
                    .when(asset.is_audio, |el| {
                        el.child(
                            meta_card()
                                .child(meta_section_header(icons::PLAY, "Audio"))
                                .child(meta_kv_row(
                                    "Duration",
                                    format!("{:.2} s", asset.audio_length),
                                    true,
                                ))
                                .when(!asset.ext.is_empty(), |s| {
                                    s.child(meta_kv_row(
                                        "Format",
                                        asset.ext.trim_start_matches('.').to_uppercase(),
                                        false,
                                    ))
                                }),
                        )
                    })
                    // Editable `.masset` properties section
                    .when(!asset.properties.is_empty(), |el| {
                        el.child(
                            meta_card()
                                .child(meta_section_header(icons::SLIDERS, "Properties"))
                                .children(
                                    asset
                                        .properties
                                        .into_iter()
                                        .enumerate()
                                        .map(|(pi, prop)| self.render_property(None, pi, prop, cx)),
                                ),
                        )
                    })
                    // Universal File Info metadata section
                    .child(
                        meta_card()
                            .child(meta_section_header(icons::INFO, "File Info"))
                            .child(meta_kv_row("Type", asset.asset_type, false))
                            .child(meta_kv_row(
                                if is_folder { "Direct Size" } else { "Size" },
                                size_display,
                                true,
                            ))
                            .when(asset.line_count > 0, |s| {
                                s.child(meta_kv_row(
                                    "Lines",
                                    format_count(asset.line_count as u64),
                                    true,
                                ))
                            })
                            .when(!asset.modified.is_empty(), |s| {
                                s.child(meta_kv_row("Modified", asset.modified, true))
                            })
                            .when(!asset.ext.is_empty(), |s| {
                                s.child(meta_kv_row("Extension", asset.ext, true))
                            })
                            .when(!asset.rel_path.is_empty(), |s| {
                                s.child(meta_kv_row("Location", asset.rel_path, true))
                            }),
                    ),
            )
    }
}

impl Render for InspectorPanel {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        for old in self.retired_preview_images.drain(..) {
            let _ = window.drop_image(old);
        }

        let (inspector, asset_insp, preview_rev) = {
            let store_ref = self.store.read(cx);
            (
                store_ref.inspector.clone(),
                store_ref.asset_inspector.clone(),
                store_ref.asset_preview_rev,
            )
        };

        // If no scene node is selected, show File / Asset Inspector for the selected item.
        let Some(node) = inspector else {
            if let Some(asset) = asset_insp {
                return self.render_asset_inspector(asset, preview_rev, cx);
            }

            self.clear_asset_preview();
            return div()
                .size_full()
                .bg(theme::bg_panel())
                .track_focus(&self.focus_handle)
                .child(theme::empty_state(
                    icons::SLIDERS,
                    "Nothing selected",
                    "Select an object in the Hierarchy or an asset in the Project Browser",
                ));
        };

        self.clear_asset_preview();

        let active = node.active;
        let pos = node.position;
        let rot = node.rotation;
        let scale = node.scale;
        let comp_count = node.components.len();
        let editing_name = self.text_target == Some(TextEditTarget::NodeName);
        let cur_node_name = node.name.clone();
        let tf_collapsed = self.collapsed.contains("Transform");

        // Floating searchable Add Component popover dropdown
        let comp_search_ent = self.comp_search.clone();
        let comp_search_reset = self.comp_search.clone();
        let comp_search_focus = self.comp_search.focus_handle(cx);
        let store_add_comp = self.store.clone();
        let add_component_dropdown = Popover::new("add-comp-popover")
            .anchor(Corner::TopLeft)
            .track_focus(&comp_search_focus)
            .on_open_change(move |open, window, cx| {
                if *open {
                    comp_search_reset.update(cx, |st, cx| {
                        st.set_value(String::new(), window, cx);
                    });
                }
            })
            .trigger(
                Button::new("insp-add-comp-btn")
                    .outline()
                    .small()
                    .w_full()
                    .icon(menu_icon(icons::PLUS))
                    .label("Add Component")
                    .dropdown_caret(true),
            )
            .content(move |pop_state, _, cx| {
                let query = comp_search_ent.read(cx).value().to_lowercase();
                let available = store_add_comp.read(cx).available_components.clone();
                let mut by_cat: BTreeMap<String, Vec<_>> = BTreeMap::new();
                for info in available {
                    if query.is_empty()
                        || info.name.to_lowercase().contains(&query)
                        || info.category.to_lowercase().contains(&query)
                    {
                        let cat = if info.category.is_empty() {
                            "General".to_string()
                        } else {
                            info.category.clone()
                        };
                        by_cat.entry(cat).or_default().push(info);
                    }
                }
                let pop_ent = cx.entity().clone();
                let st_for_items = store_add_comp.clone();
                let _ = pop_state;

                div()
                    .w(px(270.0))
                    .flex()
                    .flex_col()
                    .gap(px(6.0))
                    .child(Input::new(&comp_search_ent).small().h(px(28.0)))
                    .child(if by_cat.is_empty() {
                        div()
                            .py(px(14.0))
                            .text_center()
                            .text_size(px(theme::TEXT_SM))
                            .text_color(theme::text_muted())
                            .child("No matching components")
                            .into_any_element()
                    } else {
                        div()
                            .id("add-comp-pop-scroll")
                            .max_h(px(300.0))
                            .overflow_y_scroll()
                            .flex()
                            .flex_col()
                            .gap(px(6.0))
                            .children(by_cat.into_iter().enumerate().map(|(gi, (cat, items))| {
                                let pop_e = pop_ent.clone();
                                let st_e = st_for_items.clone();
                                div()
                                    .flex()
                                    .flex_col()
                                    .gap(px(1.0))
                                    .child(
                                        div()
                                            .px(px(6.0))
                                            .py(px(2.0))
                                            .text_size(px(10.0))
                                            .font_weight(FontWeight::SEMIBOLD)
                                            .text_color(theme::text_muted())
                                            .child(cat.to_uppercase()),
                                    )
                                    .children(items.into_iter().enumerate().map(move |(ii, info)| {
                                        let cname = info.name.clone();
                                        let pop_c = pop_e.clone();
                                        let st_c = st_e.clone();
                                        div()
                                            .id(("add-c-row", gi * 100 + ii))
                                            .h(px(26.0))
                                            .px(px(8.0))
                                            .rounded(px(theme::RADIUS_SM))
                                            .hover(|s| s.bg(theme::bg_hover()))
                                            .flex()
                                            .items_center()
                                            .gap(px(8.0))
                                            .cursor_pointer()
                                            .on_click(move |_, window, cx| {
                                                st_c.update(cx, |s, cx| {
                                                    s.add_component(&cname, cx);
                                                });
                                                pop_c.update(cx, |p, cx| p.dismiss(window, cx));
                                            })
                                            .child(icon(
                                                component_icon(&info.name),
                                                13.0,
                                                theme::text_muted(),
                                            ))
                                            .child(
                                                div()
                                                    .flex_1()
                                                    .truncate()
                                                    .text_size(px(theme::TEXT_SM + 0.5))
                                                    .text_color(theme::text_primary())
                                                    .child(info.name),
                                            )
                                    }))
                            }))
                            .into_any_element()
                    })
            });

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_panel())
            .track_focus(&self.focus_handle)
            .on_mouse_move(cx.listener(Self::on_scrub_move))
            .on_mouse_up(MouseButton::Left, cx.listener(Self::on_scrub_up))
            .on_mouse_up_out(MouseButton::Left, cx.listener(Self::on_scrub_up))
            // Entity header (click name to rename inline)
            .child(
                div()
                    .w_full()
                    .flex_none()
                    .px(px(12.0))
                    .py(px(10.0))
                    .gap(px(10.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .child(
                        div()
                            .flex_none()
                            .size(px(32.0))
                            .rounded(px(theme::RADIUS + 1.0))
                            .bg(theme::bg_elevated())
                            .border_1()
                            .border_color(theme::border())
                            .flex()
                            .items_center()
                            .justify_center()
                            .child(icon(icons::BOX, 16.0, theme::accent_text())),
                    )
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .flex_col()
                            .gap(px(2.0))
                            .child(if editing_name {
                                Input::new(&self.text_input).small().h(px(28.0)).into_any_element()
                            } else {
                                let n = cur_node_name.clone();
                                div()
                                    .id("insp-node-name")
                                    .truncate()
                                    .text_size(px(13.5))
                                    .font_weight(FontWeight::SEMIBOLD)
                                    .text_color(if active {
                                        theme::text_primary()
                                    } else {
                                        theme::text_muted()
                                    })
                                    .cursor_text()
                                    .on_click(cx.listener(move |this, _, window, cx| {
                                        this.begin_text_edit(
                                            TextEditTarget::NodeName,
                                            &n,
                                            window,
                                            cx,
                                        );
                                    }))
                                    .child(cur_node_name)
                                    .into_any_element()
                            })
                            .child(
                                div()
                                    .truncate()
                                    .font_family(theme::font_mono())
                                    .text_size(px(theme::TEXT_XS))
                                    .text_color(theme::text_muted())
                                    .child(node.path.clone()),
                            ),
                    )
                    .child(
                        icon_toggle(
                            "insp-active",
                            if active { icons::EYE } else { icons::EYE_OFF },
                            if active {
                                "Active — click to disable"
                            } else {
                                "Inactive — click to enable"
                            },
                            !active,
                        )
                        .on_click(cx.listener(move |this, _, _, cx| {
                            this.store
                                .update(cx, |s, cx| s.set_selected_active(!active, cx));
                        })),
                    ),
            )
            // Tag & Layer metadata bar
            .child({
                let cur_tag = node.tag.clone();
                let cur_layer = node.layer;
                let editing_tag = self.text_target == Some(TextEditTarget::NodeTag);
                let editing_layer = self.text_target == Some(TextEditTarget::NodeLayer);
                let tag_click = cur_tag.clone();
                let layer_click = cur_layer.to_string();
                div()
                    .w_full()
                    .flex_none()
                    .px(px(12.0))
                    .py(px(6.0))
                    .border_b_1()
                    .border_color(theme::border_subtle())
                    .flex()
                    .items_center()
                    .gap(px(10.0))
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_XS + 0.5))
                                    .text_color(theme::text_muted())
                                    .child("Tag"),
                            )
                            .child(if editing_tag {
                                div()
                                    .flex_1()
                                    .child(Input::new(&self.text_input).small().h(px(26.0)))
                                    .into_any_element()
                            } else {
                                field()
                                    .id("insp-node-tag")
                                    .flex_1()
                                    .min_w_0()
                                    .px(px(6.0))
                                    .cursor_text()
                                    .hover(|s| s.border_color(theme::border_strong()))
                                    .on_click(cx.listener(move |this, _, window, cx| {
                                        this.begin_text_edit(
                                            TextEditTarget::NodeTag,
                                            &tag_click,
                                            window,
                                            cx,
                                        );
                                    }))
                                    .child(
                                        div()
                                            .truncate()
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(if cur_tag.is_empty() {
                                                theme::text_disabled()
                                            } else {
                                                theme::text_primary()
                                            })
                                            .child(if cur_tag.is_empty() {
                                                "Untagged".to_string()
                                            } else {
                                                cur_tag
                                            }),
                                    )
                                    .into_any_element()
                            }),
                    )
                    .child(
                        div()
                            .w(px(90.0))
                            .flex_none()
                            .flex()
                            .items_center()
                            .gap(px(6.0))
                            .child(
                                div()
                                    .text_size(px(theme::TEXT_XS + 0.5))
                                    .text_color(theme::text_muted())
                                    .child("Layer"),
                            )
                            .child(if editing_layer {
                                div()
                                    .flex_1()
                                    .child(Input::new(&self.text_input).small().h(px(26.0)))
                                    .into_any_element()
                            } else {
                                field()
                                    .id("insp-node-layer")
                                    .flex_1()
                                    .px(px(6.0))
                                    .cursor_text()
                                    .hover(|s| s.border_color(theme::border_strong()))
                                    .on_click(cx.listener(move |this, _, window, cx| {
                                        this.begin_text_edit(
                                            TextEditTarget::NodeLayer,
                                            &layer_click,
                                            window,
                                            cx,
                                        );
                                    }))
                                    .child(
                                        div()
                                            .font_family(theme::font_mono())
                                            .text_size(px(theme::TEXT_SM))
                                            .text_color(theme::text_primary())
                                            .child(format!("{cur_layer}")),
                                    )
                                    .into_any_element()
                            }),
                    )
            })
            // Scrollable component sections
            .child(
                div()
                    .id("inspector-scroll")
                    .flex_1()
                    .overflow_y_scroll()
                    .pt(px(10.0))
                    .flex()
                    .flex_col()
                    .when(node.has_transform, |el| {
                        el.child(
                            meta_card()
                                .when(tf_collapsed, |s| s.pb(px(0.0)))
                                .child(
                                    div()
                                        .id("sec-tf")
                                        .w_full()
                                        .h(px(34.0))
                                        .pl(px(10.0))
                                        .pr(px(8.0))
                                        .when(!tf_collapsed, |s| {
                                            s.mb(px(4.0))
                                                .border_b_1()
                                                .border_color(theme::border())
                                        })
                                        .flex()
                                        .items_center()
                                        .gap(px(6.0))
                                        .cursor_pointer()
                                        .hover(|s| s.bg(theme::bg_hover()))
                                        .on_click(cx.listener(|this, _, _, cx| {
                                            if !this.collapsed.remove("Transform") {
                                                this.collapsed.insert("Transform".into());
                                            }
                                            cx.notify();
                                        }))
                                        .child(icon(
                                            if tf_collapsed {
                                                icons::CHEVRON_RIGHT
                                            } else {
                                                icons::CHEVRON_DOWN
                                            },
                                            12.0,
                                            theme::text_muted(),
                                        ))
                                        .child(icon(icons::MOVE, 13.0, theme::text_secondary()))
                                        .child(
                                            div()
                                                .flex_1()
                                                .font_family(theme::font_title())
                                                .text_size(px(13.5))
                                                .font_weight(FontWeight::SEMIBOLD)
                                                .text_color(theme::text_primary())
                                                .child("Transform"),
                                        ),
                                )
                                .when(!tf_collapsed, |s| {
                                    s.child(self.render_vec3_row(
                                        "Position", 0, pos, pos, rot, scale, 0.05, cx,
                                    ))
                                    .child(self.render_vec3_row(
                                        "Rotation", 1, rot, pos, rot, scale, 0.5, cx,
                                    ))
                                    .child(self.render_vec3_row(
                                        "Scale", 2, scale, pos, rot, scale, 0.02, cx,
                                    ))
                                }),
                        )
                    })
                    .children(
                        node.components
                            .into_iter()
                            .filter(|c| c.comp_type != "Transform")
                            .map(|comp| {
                                let comp_idx = comp.index;
                                let comp_type = comp.comp_type.clone();
                                let comp_icon = component_icon(&comp_type);
                                let is_collapsed = self.collapsed.contains(&comp_type);
                                let key_toggle = comp_type.clone();
                                let removable = comp.removable;
                                let store_menu = self.store.clone();

                                let ui_doc_res = if comp_type == "UIDocument" {
                                    comp.properties
                                        .iter()
                                        .find(|p| p.name == "source_asset")
                                        .and_then(|p| p.value.as_str())
                                        .filter(|s| !s.is_empty())
                                        .map(|s| s.to_string())
                                } else {
                                    None
                                };

                                meta_card()
                                    .when(is_collapsed, |s| s.pb(px(0.0)))
                                    .child(
                                        div()
                                            .w_full()
                                            .h(px(34.0))
                                            .pl(px(10.0))
                                            .pr(px(6.0))
                                            .when(!is_collapsed, |s| {
                                                s.mb(px(4.0))
                                                    .border_b_1()
                                                    .border_color(theme::border())
                                            })
                                            .flex()
                                            .items_center()
                                            .gap(px(5.0))
                                            .hover(|s| s.bg(theme::bg_hover()))
                                            .child(
                                                div()
                                                    .id(("sec-hdr", comp_idx))
                                                    .flex_1()
                                                    .min_w_0()
                                                    .h_full()
                                                    .flex()
                                                    .items_center()
                                                    .gap(px(6.0))
                                                    .cursor_pointer()
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        if !this.collapsed.remove(&key_toggle) {
                                                            this.collapsed
                                                                .insert(key_toggle.clone());
                                                        }
                                                        cx.notify();
                                                    }))
                                                    .child(icon(
                                                        if is_collapsed {
                                                            icons::CHEVRON_RIGHT
                                                        } else {
                                                            icons::CHEVRON_DOWN
                                                        },
                                                        12.0,
                                                        theme::text_muted(),
                                                    ))
                                                    .child(icon(
                                                        comp_icon,
                                                        13.0,
                                                        theme::text_secondary(),
                                                    ))
                                                    .child(
                                                        div()
                                                            .flex_1()
                                                            .min_w_0()
                                                            .truncate()
                                                            .font_family(theme::font_title())
                                                            .text_size(px(13.5))
                                                            .font_weight(FontWeight::SEMIBOLD)
                                                            .text_color(theme::text_primary())
                                                            .child(comp_type),
                                                    ),
                                            )
                                            // Component options dropdown (`⋮`)
                                            .child(
                                                Button::new(("comp-menu", comp_idx))
                                                    .ghost()
                                                    .xsmall()
                                                    .icon(menu_icon(icons::ELLIPSIS_VERTICAL))
                                                    .dropdown_menu_with_anchor(
                                                        Corner::TopRight,
                                                        move |mut menu, _, _| {
                                                            let st_up = store_menu.clone();
                                                            let st_dn = store_menu.clone();
                                                            let st_rst = store_menu.clone();
                                                            let st_rm = store_menu.clone();
                                                            menu = menu
                                                                .item(
                                                                    PopupMenuItem::new("Move Up")
                                                                        .icon(menu_icon(
                                                                            icons::ARROW_UP,
                                                                        ))
                                                                        .disabled(comp_idx <= 1)
                                                                        .on_click(move |_, _, cx| {
                                                                            st_up.update(
                                                                                cx,
                                                                                |s, cx| {
                                                                                    s.move_component(
                                                                                        comp_idx,
                                                                                        comp_idx - 1,
                                                                                        cx,
                                                                                    );
                                                                                },
                                                                            );
                                                                        }),
                                                                )
                                                                .item(
                                                                    PopupMenuItem::new("Move Down")
                                                                        .icon(menu_icon(
                                                                            icons::ARROW_DOWN,
                                                                        ))
                                                                        .disabled(
                                                                            comp_idx + 1
                                                                                >= comp_count,
                                                                        )
                                                                        .on_click(move |_, _, cx| {
                                                                            st_dn.update(
                                                                                cx,
                                                                                |s, cx| {
                                                                                    s.move_component(
                                                                                        comp_idx,
                                                                                        comp_idx + 1,
                                                                                        cx,
                                                                                    );
                                                                                },
                                                                            );
                                                                        }),
                                                                )
                                                                .item(
                                                                    PopupMenuItem::new(
                                                                        "Reset to Defaults",
                                                                    )
                                                                    .icon(menu_icon(
                                                                        icons::ROTATE_CCW,
                                                                    ))
                                                                    .on_click(move |_, _, cx| {
                                                                        st_rst.update(
                                                                            cx,
                                                                            |s, cx| {
                                                                                s.reset_component(
                                                                                    comp_idx, cx,
                                                                                );
                                                                            },
                                                                        );
                                                                    }),
                                                                );
                                                            if removable {
                                                                menu = menu.separator().item(
                                                                    PopupMenuItem::new(
                                                                        "Remove Component",
                                                                    )
                                                                    .icon(menu_icon(icons::TRASH))
                                                                    .on_click(move |_, _, cx| {
                                                                        st_rm.update(
                                                                            cx,
                                                                            |s, cx| {
                                                                                s.remove_component(
                                                                                    comp_idx, cx,
                                                                                );
                                                                            },
                                                                        );
                                                                    }),
                                                                );
                                                            }
                                                            menu
                                                        },
                                                    ),
                                            ),
                                    )
                                    .when(!is_collapsed, |s| {
                                        s.when(comp.properties.is_empty(), |el| {
                                            el.child(
                                                div()
                                                    .px(px(12.0))
                                                    .text_size(px(theme::TEXT_SM))
                                                    .text_color(theme::text_disabled())
                                                    .child("No editable properties"),
                                            )
                                        })
                                        .children(comp.properties.into_iter().enumerate().map(
                                            |(pi, prop)| {
                                                self.render_property(Some(comp_idx), pi, prop, cx)
                                            },
                                        ))
                                        .when_some(ui_doc_res, |el, res_path| {
                                            el.child(
                                                div().px(px(12.0)).pt(px(6.0)).child(
                                                    ghost_btn(
                                                        ("uidoc-edit", comp_idx),
                                                        Some(icons::LAYOUT_TEMPLATE),
                                                        "Edit in UI Builder",
                                                        true,
                                                    )
                                                    .w_full()
                                                    .justify_center()
                                                    .on_click(cx.listener(move |this, _, _, cx| {
                                                        this.store.update(cx, |s, cx| {
                                                            s.open_in_ui_builder(&res_path, cx)
                                                        });
                                                        open_or_focus_ui_builder(
                                                            this.store.clone(),
                                                            cx,
                                                        );
                                                    })),
                                                ),
                                            )
                                        })
                                    })
                            }),
                    )
                    // Floating "+ Add Component ▾" dropdown button
                    .child(
                        div()
                            .p(px(12.0))
                            .flex()
                            .flex_col()
                            .child(add_component_dropdown),
                    ),
            )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn texture_filter_widget_labels_and_default_options() {
        assert_eq!(texture_filter_option_label("inherit"), "Inherit");
        assert_eq!(texture_filter_option_label("linear"), "Linear");
        assert_eq!(texture_filter_option_label("nearest"), "Nearest");

        let mat_prop = PropertyInfo {
            name: "texture_filter".to_string(),
            kind: "enum".to_string(),
            value: serde_json::json!("linear"),
            enum_values: vec!["linear".to_string(), "nearest".to_string()],
            ..Default::default()
        };
        assert_eq!(
            texture_filter_options(&mat_prop, true),
            vec!["linear", "nearest"]
        );

        let sprite_prop = PropertyInfo {
            name: "texture_filter".to_string(),
            kind: "enum".to_string(),
            value: serde_json::json!("inherit"),
            enum_values: vec![
                "inherit".to_string(),
                "linear".to_string(),
                "nearest".to_string(),
            ],
            ..Default::default()
        };
        assert_eq!(
            texture_filter_options(&sprite_prop, false),
            vec!["inherit", "linear", "nearest"]
        );

        let fallback_prop = PropertyInfo {
            name: "texture_filter".to_string(),
            kind: "enum".to_string(),
            ..Default::default()
        };
        assert_eq!(
            texture_filter_options(&fallback_prop, true),
            vec!["linear", "nearest"]
        );
        assert_eq!(
            texture_filter_options(&fallback_prop, false),
            vec!["inherit", "linear", "nearest"]
        );
    }
}
