// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * hot_reload.h
 *
 * Advances pending hot-reload / live-tuning RPC requests talking to the
 * running game process via stdin + `.mercury/tmp/` JSON files.
 * INTERNAL header: editor/rpc/tools is excluded from the SDK install.
 */
#ifndef MERCURY_EDITOR_RPC_TOOLS_HOT_RELOAD_H
#define MERCURY_EDITOR_RPC_TOOLS_HOT_RELOAD_H

namespace Mercury::rpc {

void TickHotReload();

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_HOT_RELOAD_H
