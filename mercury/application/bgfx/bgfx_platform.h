// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_APPLICATION_BGFX_PLATFORM_H
#define MERCURY_APPLICATION_BGFX_PLATFORM_H

#include <bgfx/bgfx.h>
#include <cstdint>

struct GLFWwindow;

namespace Mercury::gfx {

// Populates bgfx::PlatformData & bgfx::SwapChain for a GLFW window (or
// headless mode when window == nullptr) across macOS, Linux (X11 / Wayland),
// Windows, and WebGL2.
bool FillBgfxPlatformData(GLFWwindow* window, bgfx::PlatformData& out_pd,
                          bgfx::SwapChain& out_sc);

// Updates native Metal layer drawable geometry on macOS resize.
void ResizeNativeWindowSurface(GLFWwindow* window, int fb_width, int fb_height);

// Selects the optimal BGFX renderer type for the current platform and mode.
bgfx::RendererType::Enum SelectBgfxRendererType(bool headless);

// Releases any platform-specific surface wrappers allocated for `window`.
void ShutdownBgfxPlatform(GLFWwindow* window);

}  // namespace Mercury::gfx

#endif  // MERCURY_APPLICATION_BGFX_PLATFORM_H
