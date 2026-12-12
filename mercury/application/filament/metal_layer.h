// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_ENGINE_FILAMENT_METAL_LAYER_H
#define MERCURY_ENGINE_FILAMENT_METAL_LAYER_H

struct GLFWwindow;

namespace Mercury::fil {

// The CAMetalLayer of a GLFW window's content view, making one if needed.
// Filament's Metal backend on Apple platforms creates windowed SwapChains
// directly from this layer. Returns nullptr on non-Apple platforms.
void* CocoaGetMetalLayer(GLFWwindow* window);

// Synchronizes the window's CAMetalLayer drawableSize and contentsScale with
// the current framebuffer dimensions after a resize or monitor change.
void CocoaResizeMetalLayer(GLFWwindow* window, int fb_width, int fb_height);

}  // namespace Mercury::fil

#endif  // MERCURY_ENGINE_FILAMENT_METAL_LAYER_H
