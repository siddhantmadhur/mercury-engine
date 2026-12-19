// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

//! Platform-specific native OS integration shims owned by `mercury_editor`.

pub mod macos;

#[allow(unused_imports)]
pub use macos::{
    consume_cursor_delta, install_gpui_drag_fix, set_cursor_locked, show_about_panel,
    sync_window_menu,
};
