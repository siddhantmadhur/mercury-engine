// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Test reloadable gameplay module (compiled twice with HOT_RELOAD_MOD_VERSION=1
// and HOT_RELOAD_MOD_VERSION=2 to verify macOS dlopen cache bypass, live
// Behaviour state preservation, new field defaults, and code replacement).

#include "hot_reload/script_module_abi.h"
#include "scripting/behaviour.h"

#ifndef HOT_RELOAD_MOD_VERSION
#define HOT_RELOAD_MOD_VERSION 1
#endif

#if HOT_RELOAD_MOD_VERSION == 99
// Intentionally mismatched ABI version for rollback testing.
extern "C" MERCURY_MODULE_EXPORT uint32_t mercury_module_api_version() {
  return ::Mercury::kScriptModuleApiVersion + 42u;
}
extern "C" MERCURY_MODULE_EXPORT void mercury_module_register(
    ::Mercury::TypeRegistry* /*registry*/) {}
#else

class HotReloadCounter : public Mercury::Behaviour {
 public:
  void Reflect(Mercury::Reflector& r) override {
    r.Field("score", score);
    r.Field("speed", speed);
    r.Field("label", label);
#if HOT_RELOAD_MOD_VERSION >= 2
    r.Field("bonus", bonus);
#endif
  }

  void OnFrame(double /*dt*/) override {
#if HOT_RELOAD_MOD_VERSION == 1
    score += 1;
#elif HOT_RELOAD_MOD_VERSION == 2
    score += 10 + bonus;
#else
    score += 100;
#endif
  }

  int score = 0;
  float speed = 1.0f;
  std::string label = "init";
#if HOT_RELOAD_MOD_VERSION >= 2
  int bonus = 5;
#endif
};

MERCURY_HOT_RELOAD_MODULE_BEGIN()
  MERCURY_HOT_RELOAD_REGISTER(HotReloadCounter)
MERCURY_HOT_RELOAD_MODULE_END()

#endif
