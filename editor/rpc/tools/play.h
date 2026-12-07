// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * play.h
 *
 * The parts of the play tool group that callers outside play.cc need.
 * INTERNAL header: editor/rpc/tools is excluded from the SDK install.
 */
#ifndef MERCURY_EDITOR_RPC_TOOLS_PLAY_H
#define MERCURY_EDITOR_RPC_TOOLS_PLAY_H

namespace Mercury::rpc {

/**
 * @brief Advances the running inspect_runtime_entity call, if there is one
 *
 * The tool arms a wxTimer that calls this every 100 ms in the editor. A
 * process without a wxApp (the tool tests) has no timer; its pump calls this
 * instead. Does nothing when no inspection is pending. On the UI thread.
 */
void TickRuntimeInspect();

/**
 * @brief Advances the running play_dump / play_capture call, if any
 *
 * Same timer/test-pump contract as TickRuntimeInspect.
 */
void TickPlayArtifacts();

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_PLAY_H
