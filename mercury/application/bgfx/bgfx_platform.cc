// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "application/bgfx/bgfx_platform.h"

#include <GLFW/glfw3.h>

#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
#include <CoreGraphics/CGGeometry.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>
extern "C" void* glfwGetCocoaWindow(GLFWwindow* window);
#elif defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32 1
#include <GLFW/glfw3native.h>
#elif !defined(__EMSCRIPTEN__)
#define GLFW_EXPOSE_NATIVE_X11 1
#define GLFW_EXPOSE_NATIVE_WAYLAND 1
#include <GLFW/glfw3native.h>
#endif

namespace Mercury::gfx {

namespace {

#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
bool ShouldDisableVsync() {
  const char* env = std::getenv("MERCURY_DISABLE_VSYNC");
  return env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

void UpdateLayerGeometry(id ns_window, id layer, int fb_width, int fb_height) {
#if defined(__x86_64__)
  const double scale = reinterpret_cast<double (*)(id, SEL)>(
      objc_msgSend_fpret)(ns_window, sel_registerName("backingScaleFactor"));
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

void* CocoaGetOrAttachMetalLayer(GLFWwindow* window) {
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
#endif

}  // namespace

bool FillBgfxPlatformData(GLFWwindow* window, bgfx::PlatformData& out_pd,
                          bgfx::SwapChain& out_sc) {
#if defined(__EMSCRIPTEN__)
  if (window) {
    out_sc.nwh = const_cast<char*>("#canvas");
  }
  (void)out_pd;
  return true;
#elif defined(__APPLE__)
  if (window) {
    out_sc.nwh = CocoaGetOrAttachMetalLayer(window);
    if (!out_sc.nwh) return false;
  }
  (void)out_pd;
  return true;
#elif defined(_WIN32)
  if (window) {
    out_sc.nwh = glfwGetWin32Window(window);
    if (!out_sc.nwh) return false;
  }
  (void)out_pd;
  return true;
#else
  if (window) {
    if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) {
      out_sc.ndt = glfwGetWaylandDisplay();
      out_sc.nwh = glfwGetWaylandWindow(window);
      out_pd.type = bgfx::NativeWindowHandleType::Wayland;
    } else {
      out_sc.ndt = glfwGetX11Display();
      out_sc.nwh = reinterpret_cast<void*>(
          static_cast<uintptr_t>(glfwGetX11Window(window)));
      out_pd.type = bgfx::NativeWindowHandleType::Default;
    }
    if (!out_sc.nwh) return false;
  }
  return true;
#endif
}

void ResizeNativeWindowSurface(GLFWwindow* window, int fb_width,
                               int fb_height) {
#if defined(__APPLE__) && !defined(__EMSCRIPTEN__)
  if (!window || fb_width <= 0 || fb_height <= 0) return;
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
#else
  (void)window;
  (void)fb_width;
  (void)fb_height;
#endif
}

bgfx::RendererType::Enum SelectBgfxRendererType(bool headless) {
  (void)headless;
  if (const char* override_env = std::getenv("MERCURY_BGFX_BACKEND");
      override_env && *override_env) {
    std::string b(override_env);
    if (b == "metal") return bgfx::RendererType::Metal;
    if (b == "vulkan") return bgfx::RendererType::Vulkan;
    if (b == "opengl" || b == "gl") return bgfx::RendererType::OpenGL;
    if (b == "opengles" || b == "gles") return bgfx::RendererType::OpenGLES;
    if (b == "d3d12") return bgfx::RendererType::Direct3D12;
    if (b == "d3d11") return bgfx::RendererType::Direct3D11;
    if (b == "noop") return bgfx::RendererType::Noop;
  }
#if defined(__EMSCRIPTEN__)
  return bgfx::RendererType::OpenGLES;
#elif defined(__APPLE__)
  return bgfx::RendererType::Metal;
#elif defined(_WIN32)
  return bgfx::RendererType::Direct3D11;
#else
  return bgfx::RendererType::Vulkan;
#endif
}

void ShutdownBgfxPlatform(GLFWwindow* /*window*/) {}

}  // namespace Mercury::gfx
