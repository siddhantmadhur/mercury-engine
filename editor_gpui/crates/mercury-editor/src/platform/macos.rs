// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! macOS Cocoa/AppKit/CoreGraphics shims compiled directly into `mercury_editor`
//! via `macos_helpers.mm` (no-op stubs on non-macOS targets).

#[cfg(target_os = "macos")]
mod imp {
    use std::ffi::{CString, c_char, c_float, c_int};

    unsafe extern "C" {
        fn mercury_macos_install_gpui_drag_fix();
        fn mercury_macos_set_cursor_locked(locked: c_int);
        fn mercury_macos_consume_cursor_delta(
            out_dx: *mut c_float,
            out_dy: *mut c_float,
        ) -> c_int;
        fn mercury_macos_sync_window_menu(checked_titles_pipe: *const c_char);
        fn mercury_macos_show_about_panel();
    }

    pub fn install_gpui_drag_fix() {
        unsafe { mercury_macos_install_gpui_drag_fix() };
    }

    pub fn set_cursor_locked(locked: bool) {
        unsafe { mercury_macos_set_cursor_locked(i32::from(locked)) };
    }

    pub fn consume_cursor_delta() -> Option<(f32, f32)> {
        let mut dx: c_float = 0.0;
        let mut dy: c_float = 0.0;
        let ok = unsafe { mercury_macos_consume_cursor_delta(&mut dx, &mut dy) };
        if ok != 0 { Some((dx, dy)) } else { None }
    }

    pub fn sync_window_menu(checked_titles: &[&str]) {
        let joined = checked_titles.join("|");
        let c_str = CString::new(joined).unwrap_or_default();
        unsafe { mercury_macos_sync_window_menu(c_str.as_ptr()) };
    }

    #[allow(dead_code)]
    pub fn show_about_panel() {
        unsafe { mercury_macos_show_about_panel() };
    }
}

#[cfg(not(target_os = "macos"))]
mod imp {
    pub fn install_gpui_drag_fix() {}

    pub fn set_cursor_locked(_locked: bool) {}

    pub fn consume_cursor_delta() -> Option<(f32, f32)> {
        None
    }

    pub fn sync_window_menu(_checked_titles: &[&str]) {}

    #[allow(dead_code)]
    pub fn show_about_panel() {}
}

/// Registers `rightMouseDragged:` and `otherMouseDragged:` selectors on
/// `GPUIView` (GPUI 0.2.2 omits them even though its event parser handles them).
pub fn install_gpui_drag_fix() {
    imp::install_gpui_drag_fix();
}

/// Locks or unlocks the hardware cursor (hiding it and disassociating pointer
/// motion from cursor position on macOS).
pub fn set_cursor_locked(locked: bool) {
    imp::set_cursor_locked(locked);
}

/// Consumes the pending hardware mouse delta since the last call, if supported.
pub fn consume_cursor_delta() -> Option<(f32, f32)> {
    imp::consume_cursor_delta()
}

/// Detaches the visible "Window" menu from `NSApp.windowsMenu`, strips
/// AppKit-injected items, and updates native checkmarks for `checked_titles`.
pub fn sync_window_menu(checked_titles: &[&str]) {
    imp::sync_window_menu(checked_titles);
}

/// Shows the standard native macOS About panel for Mercury Editor.
#[allow(dead_code)]
pub fn show_about_panel() {
    imp::show_about_panel();
}
