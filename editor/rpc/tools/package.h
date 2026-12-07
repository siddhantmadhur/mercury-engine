// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Helpers exposed from editor/rpc/tools/package.cc so headless tests can pump
// an asynchronous package_project call without a wxTimer.
#ifndef MERCURY_EDITOR_RPC_TOOLS_PACKAGE_H
#define MERCURY_EDITOR_RPC_TOOLS_PACKAGE_H

namespace Mercury::rpc {

/// @brief Advances the running package_project call, if any.
void TickPackageProject();

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_PACKAGE_H
