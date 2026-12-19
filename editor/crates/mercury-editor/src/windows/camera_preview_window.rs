// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Separate native OS window for Live Camera Preview.

use crate::store::EditorStore;
use crate::theme::{self, badge, icon, icons};
use gpui::{
    App, AppContext, Bounds, Context, Corners, Entity, FontWeight, IntoElement, ParentElement,
    Pixels, Render, RenderImage, Styled, Window, WindowBounds, WindowOptions, canvas, div,
    prelude::FluentBuilder as _, px, size,
};
use gpui_component::{Root, TitleBar};
use image::{Frame, RgbaImage};
use smallvec::smallvec;
use std::cell::RefCell;
use std::rc::Rc;
use std::sync::Arc;

pub struct CameraPreviewView {
    store: Entity<EditorStore>,
    #[cfg(target_os = "macos")]
    surface: Option<core_video::pixel_buffer::CVPixelBuffer>,
    image: Option<Arc<RenderImage>>,
    retired_images: Vec<Arc<RenderImage>>,
    last_frame_id: u64,
    last_view_rev: u64,
    camera_label: String,
    canvas_bounds: Rc<RefCell<Bounds<Pixels>>>,
}

impl CameraPreviewView {
    pub fn new(store: Entity<EditorStore>, cx: &mut Context<Self>) -> Self {
        cx.observe(&store, |this, _, cx| {
            if this.sync_preview(cx) {
                cx.notify();
            }
        })
        .detach();

        Self {
            store,
            #[cfg(target_os = "macos")]
            surface: None,
            image: None,
            retired_images: Vec::new(),
            last_frame_id: 0,
            last_view_rev: u64::MAX,
            camera_label: String::new(),
            canvas_bounds: Rc::new(RefCell::new(Bounds::default())),
        }
    }

    fn sync_preview(&mut self, cx: &mut Context<Self>) -> bool {
        let (store_fid, view_rev) = {
            let s = self.store.read(cx);
            (s.preview_frame_id, s.state.view_revision)
        };
        if store_fid == self.last_frame_id && view_rev == self.last_view_rev {
            return false;
        }
        self.last_view_rev = view_rev;
        let b = *self.canvas_bounds.borrow();
        let w = (f32::from(b.size.width).round() as i32).max(320);
        let h = (f32::from(b.size.height).round() as i32).max(180);
        let last_fid = self.last_frame_id;

        #[cfg(target_os = "macos")]
        {
            let (surf_opt, label, next_bgra) = self.store.update(cx, |s, _| {
                let (surf, lbl) = s.preview_acquire_macos_surface(w, h, last_fid);
                if surf.is_some() {
                    (surf, lbl, None)
                } else {
                    (None, lbl, s.preview_copy_bgra(w, h, last_fid))
                }
            });
            if !label.is_empty() {
                self.camera_label = label;
            }
            if let Some(surf) = surf_opt {
                self.surface = Some(surf.pixel_buffer);
                if let Some(old) = self.image.take() {
                    self.retired_images.push(old);
                }
                self.last_frame_id = surf.frame_id;
                return true;
            }
            if let Some(frame) = next_bgra {
                if !frame.label.is_empty() {
                    self.camera_label = frame.label;
                }
                if let Some(rgba) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra) {
                    let img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba)]));
                    if let Some(old) = self.image.replace(img) {
                        self.retired_images.push(old);
                    }
                    self.surface = None;
                    self.last_frame_id = frame.frame_id;
                    return true;
                }
            }
            return false;
        }

        #[cfg(not(target_os = "macos"))]
        {
            let next = self
                .store
                .update(cx, |s, _| s.preview_copy_bgra(w, h, last_fid));
            if let Some(frame) = next {
                if !frame.label.is_empty() {
                    self.camera_label = frame.label;
                }
                if let Some(rgba) = RgbaImage::from_raw(frame.width, frame.height, frame.bgra) {
                    let img = Arc::new(RenderImage::new(smallvec![Frame::new(rgba)]));
                    if let Some(old) = self.image.replace(img) {
                        self.retired_images.push(old);
                    }
                    self.last_frame_id = frame.frame_id;
                    return true;
                }
            }
            false
        }
    }
}

impl Render for CameraPreviewView {
    fn render(&mut self, window: &mut Window, _cx: &mut Context<Self>) -> impl IntoElement {
        for old in self.retired_images.drain(..) {
            let _ = window.drop_image(old);
        }

        let has_camera = !self.camera_label.is_empty();
        let label = if has_camera {
            self.camera_label.clone()
        } else {
            "No camera".to_string()
        };
        #[cfg(target_os = "macos")]
        let surface_opt = self.surface.clone();
        #[cfg(target_os = "macos")]
        let has_image = self.surface.is_some() || self.image.is_some();
        #[cfg(not(target_os = "macos"))]
        let has_image = self.image.is_some();
        let image_arc = self.image.clone();
        let bounds_cell = self.canvas_bounds.clone();

        div()
            .size_full()
            .flex()
            .flex_col()
            .bg(theme::bg_canvas())
            .font_family(theme::font_sans())
            .child(
                TitleBar::new().child(
                    div()
                        .size_full()
                        .pr(px(10.0))
                        .flex()
                        .items_center()
                        .justify_between()
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(6.0))
                                .child(icon(icons::VIDEO, 13.0, theme::text_muted()))
                                .child(
                                    div()
                                        .text_size(px(theme::TEXT_MD))
                                        .font_weight(FontWeight::MEDIUM)
                                        .text_color(theme::text_primary())
                                        .child("Camera Preview"),
                                ),
                        )
                        .child(
                            div()
                                .flex()
                                .items_center()
                                .gap(px(6.0))
                                .child(div().size(px(6.0)).rounded_full().bg(if has_camera {
                                    theme::success()
                                } else {
                                    theme::text_disabled()
                                }))
                                .child(badge(label)),
                        ),
                ),
            )
            .child(
                div()
                    .flex_1()
                    .w_full()
                    .bg(theme::bg_canvas())
                    .relative()
                    .when(!has_image, |s| {
                        s.child(div().absolute().size_full().child(theme::empty_state(
                            icons::CAMERA,
                            "No active scene camera",
                            "Add a Camera to the scene to preview it here",
                        )))
                    })
                    .child(
                        canvas(
                            move |bounds, _, _| {
                                *bounds_cell.borrow_mut() = bounds;
                                bounds
                            },
                            move |bounds, _, window, _| {
                                #[cfg(target_os = "macos")]
                                let painted_surface = if let Some(buf) = surface_opt {
                                    window.paint_surface(bounds, buf);
                                    true
                                } else {
                                    false
                                };
                                #[cfg(not(target_os = "macos"))]
                                let painted_surface = false;
                                if !painted_surface {
                                    if let Some(img) = image_arc.as_ref() {
                                        let _ = window.paint_image(
                                            bounds,
                                            Corners::all(px(0.0)),
                                            img.clone(),
                                            0,
                                            false,
                                        );
                                    }
                                }
                            },
                        )
                        .size_full(),
                    ),
            )
    }
}

pub fn open_or_focus_camera_preview(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).camera_preview_window {
        if existing
            .update(cx, |_, window, _| {
                window.activate_window();
            })
            .is_ok()
        {
            return;
        }
    }

    let bounds = Bounds::centered(None, size(px(560.0), px(360.0)), cx);
    let options = WindowOptions {
        window_bounds: Some(WindowBounds::Windowed(bounds)),
        titlebar: Some(gpui::TitlebarOptions {
            title: Some("Camera Preview".into()),
            ..TitleBar::title_bar_options()
        }),
        app_id: Some(crate::APP_ID.into()),
        window_decorations: crate::platform_window_decorations(),
        ..Default::default()
    };

    if let Ok(handle) = cx.open_window(options, |window, cx| {
        let view = cx.new(|cx| CameraPreviewView::new(store.clone(), cx));
        cx.new(|cx| Root::new(view, window, cx))
    }) {
        store.update(cx, |s, cx| {
            s.camera_preview_window = Some(handle);
            cx.notify();
        });
        crate::store::sync_window_menu_checkmarks(&store, cx);
    }
}

pub fn toggle_camera_preview(store: Entity<EditorStore>, cx: &mut App) {
    if let Some(existing) = store.read(cx).camera_preview_window {
        if crate::store::is_window_open(Some(existing), cx) {
            store.update(cx, |s, cx| {
                s.camera_preview_window = None;
                cx.notify();
            });
            crate::store::close_window_deferred(existing, cx);
            crate::store::sync_window_menu_checkmarks(&store, cx);
            return;
        }
    }
    open_or_focus_camera_preview(store, cx);
}
