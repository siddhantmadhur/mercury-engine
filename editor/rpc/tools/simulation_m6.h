// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * simulation_m6.h
 *
 * Tick hook for async M6 simulation/profiling RPC jobs (test_gameplay and
 * profile_simulation_frame), mirroring play.h so headless tests can pump jobs
 * without a wxApp timer.
 */
#ifndef MERCURY_EDITOR_RPC_TOOLS_SIMULATION_M6_H
#define MERCURY_EDITOR_RPC_TOOLS_SIMULATION_M6_H

namespace Mercury::rpc {

// Advances any pending test_gameplay or profile_simulation_frame job.
void TickSimulationJobs();

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_SIMULATION_M6_H
