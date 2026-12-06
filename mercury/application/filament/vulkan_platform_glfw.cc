// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "vulkan_platform_glfw.h"

#if !defined(__APPLE__) && !defined(__EMSCRIPTEN__)

// Include VulkanPlatform.h (which pulls in BlueVK with VK_NO_PROTOTYPES)
// before GLFW/glfw3.h so GLFW does not include vulkan.h with prototypes.
#include <backend/platforms/VulkanPlatform.h>
#include <GLFW/glfw3.h>

#include <algorithm>
#include <atomic>

#include "debugger/debugger.h"

namespace Mercury::fil {

namespace {

class GlfwVulkanPlatform final : public filament::backend::VulkanPlatform {
 public:
  explicit GlfwVulkanPlatform(GLFWwindow* window) {
    if (!window) return;

    uint32_t count = 0;
    const char** required = glfwGetRequiredInstanceExtensions(&count);
    if (required && count > 0) {
      swapchain_extensions_ = ExtensionSet::with_capacity(count);
      for (uint32_t i = 0; i < count; ++i) {
        if (required[i] && required[i][0] != '\0') {
          swapchain_extensions_.push_back(utils::ImmutableCString(required[i]));
        }
      }
    } else {
      PDebug::warn(
          "Vulkan: glfwGetRequiredInstanceExtensions returned no extensions");
    }

    int fb_w = 0;
    int fb_h = 0;
    glfwGetFramebufferSize(window, &fb_w, &fb_h);
    SetExtent(static_cast<uint32_t>(std::max(1, fb_w)),
              static_cast<uint32_t>(std::max(1, fb_h)));
  }

  void SetExtent(uint32_t width, uint32_t height) noexcept {
    width_.store(std::max(1u, width), std::memory_order_relaxed);
    height_.store(std::max(1u, height), std::memory_order_relaxed);
  }

 protected:
  ExtensionSet getSwapchainInstanceExtensions() const override {
    return swapchain_extensions_;
  }

  SurfaceBundle createVkSurfaceKHR(void* nativeWindow, VkInstance instance,
                                   uint64_t /*flags*/) const noexcept override {
    const VkExtent2D extent{width_.load(std::memory_order_relaxed),
                            height_.load(std::memory_order_relaxed)};
    auto* window = static_cast<GLFWwindow*>(nativeWindow);
    if (!window) {
      PDebug::error("Vulkan: null GLFW window passed to createVkSurfaceKHR");
      return std::make_tuple(VK_NULL_HANDLE, extent);
    }

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    const VkResult result =
        glfwCreateWindowSurface(instance, window, nullptr, &surface);
    if (result != VK_SUCCESS || surface == VK_NULL_HANDLE) {
      PDebug::error("Vulkan: glfwCreateWindowSurface failed ({})",
                    static_cast<int32_t>(result));
      return std::make_tuple(VK_NULL_HANDLE, extent);
    }
    return std::make_tuple(surface, extent);
  }

 private:
  ExtensionSet swapchain_extensions_;
  std::atomic<uint32_t> width_{1};
  std::atomic<uint32_t> height_{1};
};

}  // namespace

void VulkanPlatformDeleter::operator()(
    filament::backend::Platform* platform) const {
  delete platform;
}

VulkanPlatformPtr CreateGlfwVulkanPlatform(GLFWwindow* window) {
  return VulkanPlatformPtr(new GlfwVulkanPlatform(window));
}

void SetGlfwVulkanPlatformExtent(filament::backend::Platform* platform,
                                 uint32_t width, uint32_t height) {
  if (!platform) return;
  static_cast<GlfwVulkanPlatform*>(platform)->SetExtent(width, height);
}

}  // namespace Mercury::fil

#endif  // !__APPLE__ && !__EMSCRIPTEN__
