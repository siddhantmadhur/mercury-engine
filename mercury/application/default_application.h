// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURYENGINE_DEFAULT_APPLICATION_H
#define MERCURYENGINE_DEFAULT_APPLICATION_H

#if defined(MERCURY_GRAPHICS_BGFX) || defined(MERCURY_GRAPHICS_VULKAN) || \
    defined(MERCURY_GRAPHICS_METAL) || defined(MERCURY_GRAPHICS_WEBGL) || \
    defined(MERCURY_GRAPHICS_D3D)
#include "application/bgfx_application.h"
namespace Mercury {
/**
 * @brief The application backend selected when Mercury was built
 *
 * This is @ref Mercury::BgfxApplication (BGFX over Metal on macOS,
 * Vulkan/OpenGL on Linux, Direct3D 11/12 or Vulkan on Windows, or WebGL2 on
 * WebAssembly), so game code can construct `Mercury::DefaultApplication`
 * without naming a renderer.
 */
using DefaultApplication = BgfxApplication;
}  // namespace Mercury
#else
#error "No MERCURY_GRAPHICS_* backend selected"
#endif

#endif  // MERCURYENGINE_DEFAULT_APPLICATION_H
