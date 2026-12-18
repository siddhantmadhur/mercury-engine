// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef MERCURY_EDITOR_RPC_TOOLS_ASYNC_TICK_H
#define MERCURY_EDITOR_RPC_TOOLS_ASYNC_TICK_H

#include "rpc/tools/assets_build.h"
#include "rpc/tools/hot_reload.h"
#include "rpc/tools/package.h"
#include "rpc/tools/play.h"
#include "rpc/tools/simulation_m6.h"

namespace Mercury::rpc {

// Marks whether a live editor frame loop is pumping TickAsyncTools().
// Headless tests leave this false so capture_viewport runs synchronously.
void SetSpatialCaptureFrameLoopActive(bool active);
void TickSpatialCapture();

inline void TickAsyncTools() {
  TickScriptBuild();
  TickPackageProject();
  TickRuntimeInspect();
  TickPlayArtifacts();
  TickHotReload();
  TickSimulationJobs();
  TickSpatialCapture();
}

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_ASYNC_TICK_H
