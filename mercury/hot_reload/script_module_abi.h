// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * script_module_abi.h
 *
 * Stable C entry-point contract for reloadable C++ gameplay modules
 * (.dylib on macOS, .so on Linux, .dll on Windows).
 *
 * A reloadable script library links against the host engine (or uses the
 * Mercury headers against a shared host TypeRegistry) and exports:
 *
 *   extern "C" {
 *     uint32_t mercury_module_api_version();
 *     void mercury_module_register(Mercury::TypeRegistry* registry);
 *     void mercury_module_unregister(Mercury::TypeRegistry* registry);
 *   }
 *
 * Use the convenience macros at the bottom of this header:
 *
 *   MERCURY_HOT_RELOAD_MODULE_BEGIN()
 *     MERCURY_HOT_RELOAD_REGISTER(PlayerController)
 *     MERCURY_HOT_RELOAD_REGISTER(EnemyAI)
 *   MERCURY_HOT_RELOAD_MODULE_END()
 *
 * All registered Behaviours must implement Reflect(Reflector&) for every
 * field whose runtime value should survive a hot reload.
 */
#ifndef MERCURY_HOT_RELOAD_SCRIPT_MODULE_ABI_H
#define MERCURY_HOT_RELOAD_SCRIPT_MODULE_ABI_H

#include <cstdint>

namespace Mercury {

class TypeRegistry;

// Bump whenever the binary contract of Behaviour, Reflector, or TypeRegistry
// entry points changes in an incompatible way.
inline constexpr uint32_t kScriptModuleApiVersion = 1u;

using ModuleApiVersionFn = uint32_t (*)();
using ModuleRegisterFn = void (*)(TypeRegistry* registry);
using ModuleUnregisterFn = void (*)(TypeRegistry* registry);

inline constexpr const char* kModuleApiVersionSymbol =
    "mercury_module_api_version";
inline constexpr const char* kModuleRegisterSymbol = "mercury_module_register";
inline constexpr const char* kModuleUnregisterSymbol =
    "mercury_module_unregister";

}  // namespace Mercury

#if defined(_WIN32)
#define MERCURY_MODULE_EXPORT __declspec(dllexport)
#else
#define MERCURY_MODULE_EXPORT __attribute__((visibility("default")))
#endif

// Helper to register a Behaviour subclass into an explicit host TypeRegistry
// pointer (essential when the host is statically linked and the module is
// loaded with RTLD_LOCAL).
#define MERCURY_HOT_RELOAD_MODULE_BEGIN()                                      \
  extern "C" MERCURY_MODULE_EXPORT uint32_t mercury_module_api_version() {     \
    return ::Mercury::kScriptModuleApiVersion;                                 \
  }                                                                            \
  extern "C" MERCURY_MODULE_EXPORT void mercury_module_unregister(             \
      ::Mercury::TypeRegistry* /*registry*/) {}                                \
  extern "C" MERCURY_MODULE_EXPORT void mercury_module_register(               \
      ::Mercury::TypeRegistry* _mercury_host_registry) {                       \
    if (!_mercury_host_registry) return;

#define MERCURY_HOT_RELOAD_REGISTER(Type)                                      \
  ::Mercury::RegisterScriptInto<Type>(*_mercury_host_registry, #Type);

#define MERCURY_HOT_RELOAD_MODULE_END() }

#endif  // MERCURY_HOT_RELOAD_SCRIPT_MODULE_ABI_H
