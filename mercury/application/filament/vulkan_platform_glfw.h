// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_ENGINE_FILAMENT_VULKAN_PLATFORM_GLFW_H
#define MERCURY_ENGINE_FILAMENT_VULKAN_PLATFORM_GLFW_H

#if !defined(__APPLE__) && !defined(__EMSCRIPTEN__)

#include <cstdint>
#include <memory>

struct GLFWwindow;

namespace filament::backend {
class Platform;
}  // namespace filament::backend

namespace Mercury::fil {

struct VulkanPlatformDeleter {
  void operator()(filament::backend::Platform* platform) const;
};

using VulkanPlatformPtr =
    std::unique_ptr<filament::backend::Platform, VulkanPlatformDeleter>;

// Creates a VulkanPlatform that delegates instance extension discovery and
// VkSurfaceKHR creation to GLFW so Wayland, X11, and Win32 windows all get a
// valid surface matching GLFW's active runtime platform.
VulkanPlatformPtr CreateGlfwVulkanPlatform(GLFWwindow* window);

// Updates the fallback swapchain extent used on platforms (such as Wayland)
// whose surface capabilities report an undefined currentExtent.
void SetGlfwVulkanPlatformExtent(filament::backend::Platform* platform,
                                 uint32_t width, uint32_t height);

}  // namespace Mercury::fil

#endif  // !__APPLE__ && !__EMSCRIPTEN__

#endif  // MERCURY_ENGINE_FILAMENT_VULKAN_PLATFORM_GLFW_H
