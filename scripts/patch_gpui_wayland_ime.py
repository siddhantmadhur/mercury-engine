#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Prepare a build-local patched gpui 0.2.x crate on Linux so Wayland
zwp_text_input_v3 IME is only enabled while an actual text input handler is
focused (preventing press-and-hold accent popups on WASD in the 3D viewport).

Leaves editor/Cargo.toml and editor/Cargo.lock completely untouched
by staging a small virtual workspace under the CMake build directory.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

PATCH_REVISION = "wayland-ime-focus-v1"


def replace_once(text: str, old: str, new: str, label: str) -> str:
    count = text.count(old)
    if count != 1:
        raise RuntimeError(
            f"Expected 1 occurrence for patch {label!r}, found {count}"
        )
    return text.replace(old, new, 1)


def locate_gpui_source(cargo: str, editor_dir: Path) -> Path:
    manifest = editor_dir / "Cargo.toml"

    def run_metadata(offline: bool) -> subprocess.CompletedProcess[str]:
        cmd = [cargo, "metadata", "--format-version", "1", "--manifest-path", str(manifest)]
        if offline:
            cmd.append("--offline")
        return subprocess.run(cmd, capture_output=True, text=True)

    proc = run_metadata(offline=True)
    if proc.returncode != 0:
        fetch = subprocess.run(
            [cargo, "fetch", "--manifest-path", str(manifest), "--locked"],
            capture_output=True,
            text=True,
        )
        if fetch.returncode != 0:
            raise RuntimeError(
                f"cargo fetch failed while locating gpui:\n{fetch.stderr}"
            )
        proc = run_metadata(offline=True)
        if proc.returncode != 0:
            raise RuntimeError(f"cargo metadata failed:\n{proc.stderr}")

    meta = json.loads(proc.stdout)
    for pkg in meta.get("packages", []):
        if pkg.get("name") == "gpui":
            return Path(pkg["manifest_path"]).parent

    raise RuntimeError("Could not find 'gpui' package in cargo metadata")


def patch_wayland_window(window_rs: Path) -> None:
    text = window_rs.read_text(encoding="utf-8")

    # Expose has_input_handler() and surface_id() on WaylandWindowStatePtr.
    text = replace_once(
        text,
        "    pub fn get_ime_area(&self) -> Option<Bounds<Pixels>> {",
        """    pub fn has_input_handler(&self) -> bool {
        self.state.borrow().input_handler.is_some()
    }

    pub fn surface_id(&self) -> ObjectId {
        self.state.borrow().surface.id()
    }

    pub fn get_ime_area(&self) -> Option<Bounds<Pixels>> {""",
        "WaylandWindowStatePtr helpers",
    )

    # Sync Wayland zwp_text_input_v3 enable/disable after each frame draw based
    # on whether any focused element registered a PlatformInputHandler.
    text = replace_once(
        text,
        """    fn completed_frame(&self) {
        let state = self.borrow();
        state.surface.commit();
    }""",
        """    fn completed_frame(&self) {
        let (client, surface_id, has_input_handler) = {
            let state = self.borrow();
            state.surface.commit();
            (
                state.client.clone(),
                state.surface.id(),
                state.input_handler.is_some(),
            )
        };
        client.sync_ime_for_surface(&surface_id, has_input_handler);
    }""",
        "WaylandWindow::completed_frame",
    )

    window_rs.write_text(text, encoding="utf-8")


def patch_wayland_client(client_rs: Path) -> None:
    text = client_rs.read_text(encoding="utf-8")

    # Track IME enter/enabled state in WaylandClientState.
    text = replace_once(
        text,
        """    ime_pre_edit: Option<String>,
    composing: bool,""",
        """    ime_pre_edit: Option<String>,
    composing: bool,
    ime_entered: bool,
    ime_enabled: bool,""",
        "WaylandClientState fields",
    )

    text = replace_once(
        text,
        """            ime_pre_edit: None,
            composing: false,""",
        """            ime_pre_edit: None,
            composing: false,
            ime_entered: false,
            ime_enabled: false,""",
        "WaylandClientState::new",
    )

    # Update enable_ime / disable_ime / update_ime_position and add sync helper.
    text = replace_once(
        text,
        """    pub fn enable_ime(&self) {
        let client = self.get_client();
        let mut state = client.borrow_mut();
        let Some(mut text_input) = state.text_input.take() else {
            return;
        };

        text_input.enable();
        text_input.set_content_type(ContentHint::None, ContentPurpose::Normal);
        if let Some(window) = state.keyboard_focused_window.clone() {
            drop(state);
            if let Some(area) = window.get_ime_area() {
                text_input.set_cursor_rectangle(
                    area.origin.x.0 as i32,
                    area.origin.y.0 as i32,
                    area.size.width.0 as i32,
                    area.size.height.0 as i32,
                );
            }
            state = client.borrow_mut();
        }
        text_input.commit();
        state.text_input = Some(text_input);
    }

    pub fn disable_ime(&self) {
        let client = self.get_client();
        let mut state = client.borrow_mut();
        state.composing = false;
        if let Some(text_input) = &state.text_input {
            text_input.disable();
            text_input.commit();
        }
    }

    pub fn update_ime_position(&self, bounds: Bounds<Pixels>) {
        let client = self.get_client();
        let mut state = client.borrow_mut();
        if state.composing || state.text_input.is_none() || state.pre_edit_text.is_some() {
            return;
        }""",
        """    pub fn enable_ime(&self) {
        let client = self.get_client();
        let mut state = client.borrow_mut();
        let Some(mut text_input) = state.text_input.take() else {
            return;
        };

        text_input.enable();
        text_input.set_content_type(ContentHint::None, ContentPurpose::Normal);
        if let Some(window) = state.keyboard_focused_window.clone() {
            drop(state);
            if let Some(area) = window.get_ime_area() {
                text_input.set_cursor_rectangle(
                    area.origin.x.0 as i32,
                    area.origin.y.0 as i32,
                    area.size.width.0 as i32,
                    area.size.height.0 as i32,
                );
            }
            state = client.borrow_mut();
        }
        text_input.commit();
        state.ime_enabled = true;
        state.text_input = Some(text_input);
    }

    pub fn disable_ime(&self) {
        let client = self.get_client();
        let mut state = client.borrow_mut();
        state.composing = false;
        state.ime_enabled = false;
        if let Some(text_input) = &state.text_input {
            text_input.disable();
            text_input.commit();
        }
    }

    pub fn sync_ime_for_surface(&self, surface_id: &ObjectId, want_enabled: bool) {
        let action = {
            let client = self.get_client();
            let state = client.borrow();
            if !state.ime_entered || state.text_input.is_none() {
                return;
            }
            let is_focused = state
                .keyboard_focused_window
                .as_ref()
                .is_some_and(|w| w.surface_id() == *surface_id);
            if !is_focused {
                return;
            }
            if want_enabled && !state.ime_enabled {
                Some(true)
            } else if !want_enabled && state.ime_enabled {
                Some(false)
            } else {
                None
            }
        };
        match action {
            Some(true) => self.enable_ime(),
            Some(false) => self.disable_ime(),
            None => {}
        }
    }

    pub fn update_ime_position(&self, bounds: Bounds<Pixels>) {
        let client = self.get_client();
        let mut state = client.borrow_mut();
        if !state.ime_enabled
            || state.composing
            || state.text_input.is_none()
            || state.pre_edit_text.is_some()
        {
            return;
        }""",
        "WaylandClientStatePtr IME methods",
    )

    # Only enable IME on zwp_text_input_v3::Event::Enter if a text input handler is focused.
    text = replace_once(
        text,
        """            zwp_text_input_v3::Event::Enter { .. } => {
                drop(state);
                this.enable_ime();
            }
            zwp_text_input_v3::Event::Leave { .. } => {
                drop(state);
                this.disable_ime();
            }""",
        """            zwp_text_input_v3::Event::Enter { .. } => {
                state.ime_entered = true;
                let want_ime = state
                    .keyboard_focused_window
                    .as_ref()
                    .is_some_and(|w| w.has_input_handler());
                drop(state);
                if want_ime {
                    this.enable_ime();
                } else {
                    this.disable_ime();
                }
            }
            zwp_text_input_v3::Event::Leave { .. } => {
                state.ime_entered = false;
                drop(state);
                this.disable_ime();
            }""",
        "zwp_text_input_v3 Enter/Leave",
    )

    # On mouse press reset, only re-enable IME if the focused window still has an input handler.
    text = replace_once(
        text,
        """                            if state.composing && state.text_input.is_some() {
                                drop(state);
                                // text_input_v3 don't have something like a reset function
                                this.disable_ime();
                                this.enable_ime();
                                window.handle_ime(ImeInput::UnmarkText);
                                state = client.borrow_mut();
                            }""",
        """                            if state.composing && state.text_input.is_some() {
                                let want_ime = window.has_input_handler();
                                drop(state);
                                // text_input_v3 don't have something like a reset function
                                this.disable_ime();
                                if want_ime {
                                    this.enable_ime();
                                }
                                window.handle_ime(ImeInput::UnmarkText);
                                state = client.borrow_mut();
                            }""",
        "pointer press IME reset",
    )

    client_rs.write_text(text, encoding="utf-8")


def write_workspace_lockfile(src_lock: Path, dst_lock: Path) -> None:
    """Copy editor/Cargo.lock while converting the gpui entry from a
    crates.io registry package to a local path patch entry so Cargo can build
    with --locked and --offline without modifying the tracked Cargo.lock."""
    raw = src_lock.read_text(encoding="utf-8")
    # Remove source and checksum lines inside the [[package]] block for name = "gpui".
    pattern = re.compile(
        r'(\[\[package\]\]\nname = "gpui"\nversion = "[^"]+"\n)'
        r'source = "[^"]+"\n'
        r'checksum = "[^"]+"\n',
        re.MULTILINE,
    )
    patched, count = pattern.subn(r"\1", raw, count=1)
    if count != 1:
        raise RuntimeError(f"Could not rewrite gpui entry in {src_lock} (matched {count})")
    if not dst_lock.exists() or dst_lock.read_text(encoding="utf-8") != patched:
        dst_lock.write_text(patched, encoding="utf-8")


def ensure_symlink(target: Path, link: Path) -> None:
    if link.is_symlink():
        if os.readlink(link) == str(target):
            return
        link.unlink()
    elif link.exists():
        if link.is_dir():
            shutil.rmtree(link)
        else:
            link.unlink()
    link.symlink_to(target)


def prepare_workspace(editor_dir: Path, out_dir: Path) -> None:
    """Create a Cargo workspace under out_dir mirroring editor's workspace
    members via symlinks (Cargo requires workspace members to live under the
    workspace root) and adding `[patch.crates-io]` for the local patched gpui."""
    for legacy_name in ("editor_gpui", "editor"):
        legacy_member = out_dir / legacy_name
        if legacy_member.is_symlink():
            legacy_member.unlink()
        elif legacy_member.is_dir():
            shutil.rmtree(legacy_member)

    crates_src = editor_dir / "crates"
    crates_dst = out_dir / "crates"
    if crates_src.is_dir():
        crates_dst.mkdir(parents=True, exist_ok=True)
        for member_src in sorted(crates_src.iterdir()):
            if not member_src.is_dir() or not (member_src / "Cargo.toml").is_file():
                continue
            member_dst = crates_dst / member_src.name
            member_dst.mkdir(parents=True, exist_ok=True)
            for entry in sorted(member_src.iterdir()):
                if entry.name == "Cargo.toml":
                    member_toml = entry.read_text(encoding="utf-8")
                    member_toml = re.sub(r"\n?\[profile\.[^\]]+\][\s\S]*$", "\n", member_toml)
                    dst_member_toml = member_dst / "Cargo.toml"
                    if not dst_member_toml.exists() or dst_member_toml.read_text(encoding="utf-8") != member_toml:
                        dst_member_toml.write_text(member_toml, encoding="utf-8")
                else:
                    ensure_symlink(entry, member_dst / entry.name)

        root_toml = (editor_dir / "Cargo.toml").read_text(encoding="utf-8")
        # Remove any existing [patch.crates-io] block before appending our override.
        root_toml = re.sub(
            r"\n?\[patch\.crates-io\]\n(?:(?!\[)[^\n]*\n?)*",
            "\n",
            root_toml,
        ).rstrip()
        content = f'{root_toml}\n\n[patch.crates-io]\ngpui = {{ path = "gpui" }}\n'
    else:
        # Fallback for legacy single-package layout.
        member_dir = out_dir / "editor"
        member_dir.mkdir(parents=True, exist_ok=True)
        ensure_symlink(editor_dir / "src", member_dir / "src")
        ensure_symlink(editor_dir / "assets", member_dir / "assets")
        ensure_symlink(editor_dir / "build.rs", member_dir / "build.rs")
        member_toml = (editor_dir / "Cargo.toml").read_text(encoding="utf-8")
        member_toml = re.sub(r"\n?\[profile\.[^\]]+\][\s\S]*$", "\n", member_toml)
        dst_member_toml = member_dir / "Cargo.toml"
        if not dst_member_toml.exists() or dst_member_toml.read_text(encoding="utf-8") != member_toml:
            dst_member_toml.write_text(member_toml, encoding="utf-8")
        content = """[workspace]
members = ["editor"]
resolver = "2"

[patch.crates-io]
gpui = { path = "gpui" }

[profile.release]
# Preserve proc-macro metadata sections on newer Apple ld/strip toolchains.
strip = "none"
"""

    dst_toml = out_dir / "Cargo.toml"
    if not dst_toml.exists() or dst_toml.read_text(encoding="utf-8") != content:
        dst_toml.write_text(content, encoding="utf-8")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cargo", default="cargo", help="Path to cargo executable")
    parser.add_argument("--editor-dir", required=True, help="Path to editor directory")
    parser.add_argument("--out-dir", required=True, help="Output directory inside build/")
    args = parser.parse_args()

    editor_dir = Path(args.editor_dir).resolve()
    out_dir = Path(args.out_dir).resolve()
    gpui_out = out_dir / "gpui"
    stamp_file = out_dir / ".patch-stamp"

    gpui_src = locate_gpui_source(args.cargo, editor_dir)
    expected_stamp = f"{PATCH_REVISION}:{gpui_src}\n"

    out_dir.mkdir(parents=True, exist_ok=True)
    if not (stamp_file.exists() and stamp_file.read_text(encoding="utf-8") == expected_stamp and gpui_out.is_dir()):
        if gpui_out.exists():
            shutil.rmtree(gpui_out)
        shutil.copytree(gpui_src, gpui_out)
        patch_wayland_window(gpui_out / "src" / "platform" / "linux" / "wayland" / "window.rs")
        patch_wayland_client(gpui_out / "src" / "platform" / "linux" / "wayland" / "client.rs")
        stamp_file.write_text(expected_stamp, encoding="utf-8")

    prepare_workspace(editor_dir, out_dir)
    write_workspace_lockfile(editor_dir / "Cargo.lock", out_dir / "Cargo.lock")
    return 0


if __name__ == "__main__":
    sys.exit(main())
