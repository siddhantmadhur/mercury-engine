// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "metal_layer.h"

#if defined(__APPLE__)

// Plain C++ (no Objective-C sources) so the engine stays one cc_library:
// the few AppKit calls go through the Objective-C runtime directly.
#include <CoreGraphics/CGGeometry.h>
#include <GLFW/glfw3.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>

#include <cstdlib>
#include <cstring>

extern "C" void* glfwGetCocoaWindow(GLFWwindow* window);  // GLFW native API

namespace Mercury::fil {

namespace {

bool ShouldDisableVsync() {
  const char* env = std::getenv("MERCURY_DISABLE_VSYNC");
  return env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

void UpdateLayerGeometry(id ns_window, id layer, int fb_width, int fb_height) {
#if defined(__x86_64__)
  const double scale = reinterpret_cast<double (*)(id, SEL)>(objc_msgSend_fpret)(
      ns_window, sel_registerName("backingScaleFactor"));
#else
  const double scale = reinterpret_cast<double (*)(id, SEL)>(objc_msgSend)(
      ns_window, sel_registerName("backingScaleFactor"));
#endif
  reinterpret_cast<void (*)(id, SEL, double)>(objc_msgSend)(
      layer, sel_registerName("setContentsScale:"), scale);
  if (fb_width > 0 && fb_height > 0) {
    const CGSize drawable_size{static_cast<CGFloat>(fb_width),
                               static_cast<CGFloat>(fb_height)};
    reinterpret_cast<void (*)(id, SEL, CGSize)>(objc_msgSend)(
        layer, sel_registerName("setDrawableSize:"), drawable_size);
  }
}

}  // namespace

void* CocoaGetMetalLayer(GLFWwindow* window) {
  if (!window) return nullptr;
  id ns_window = reinterpret_cast<id>(glfwGetCocoaWindow(window));
  if (ns_window == nil) return nullptr;

  id view = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      ns_window, sel_registerName("contentView"));
  id metal_class = reinterpret_cast<id>(objc_getClass("CAMetalLayer"));
  id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      view, sel_registerName("layer"));
  if (layer == nil ||
      !reinterpret_cast<BOOL (*)(id, SEL, id)>(objc_msgSend)(
          layer, sel_registerName("isKindOfClass:"), metal_class)) {
    reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend)(
        view, sel_registerName("setWantsLayer:"), YES);
    layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
        metal_class, sel_registerName("layer"));
    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
        view, sel_registerName("setLayer:"), layer);
  }
  reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend)(
      layer, sel_registerName("setOpaque:"), YES);
  if (ShouldDisableVsync()) {
    reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend)(
        layer, sel_registerName("setDisplaySyncEnabled:"), NO);
  }
  int fb_w = 0;
  int fb_h = 0;
  glfwGetFramebufferSize(window, &fb_w, &fb_h);
  UpdateLayerGeometry(ns_window, layer, fb_w, fb_h);
  return layer;
}

void CocoaResizeMetalLayer(GLFWwindow* window, int fb_width, int fb_height) {
  if (!window) return;
  id ns_window = reinterpret_cast<id>(glfwGetCocoaWindow(window));
  if (ns_window == nil) return;
  id view = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      ns_window, sel_registerName("contentView"));
  id metal_class = reinterpret_cast<id>(objc_getClass("CAMetalLayer"));
  id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
      view, sel_registerName("layer"));
  if (layer == nil ||
      !reinterpret_cast<BOOL (*)(id, SEL, id)>(objc_msgSend)(
          layer, sel_registerName("isKindOfClass:"), metal_class)) {
    return;
  }
  UpdateLayerGeometry(ns_window, layer, fb_width, fb_height);
}

}  // namespace Mercury::fil

#else

#include <GLFW/glfw3.h>

namespace Mercury::fil {

void* CocoaGetMetalLayer(GLFWwindow* /*window*/) { return nullptr; }
void CocoaResizeMetalLayer(GLFWwindow* /*window*/, int /*fb_width*/,
                           int /*fb_height*/) {}

}  // namespace Mercury::fil

#endif  // __APPLE__
