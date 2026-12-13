// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * input_actions_codegen.h
 *
 * Unity's "Generate C# Class" for .minput files: a C++ header struct with one
 * typed member and constexpr path per action, so scripts name actions with a
 * compile-time symbol and a renamed or deleted action fails to compile instead
 * of returning null.
 *
 *   GameInput input(*GetInputActions());
 *   if (input.Player.Jump->WasPressedThisFrame()) Jump();
 */
#ifndef MERCURY_INPUT_INPUT_ACTIONS_CODEGEN_H
#define MERCURY_INPUT_INPUT_ACTIONS_CODEGEN_H

#include <string>
#include <string_view>
#include <vector>

#include "input/input_actions.h"

namespace Mercury {

struct InputActionsSource {
  std::string source;
  std::vector<std::string> errors;
};

std::string InputActionIdentifier(std::string_view name);

InputActionsSource GenerateInputActionsCpp(const InputActionsDesc& desc,
                                           std::string_view class_name,
                                           std::string_view source_path);

}  // namespace Mercury

#endif  // MERCURY_INPUT_INPUT_ACTIONS_CODEGEN_H
