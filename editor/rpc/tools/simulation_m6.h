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

#include <string>

namespace Mercury::rpc {

// Advances any pending test_gameplay or profile_simulation_frame job.
void TickSimulationJobs();

// Evaluates a single AssertionSpec JSON against a map of frame -> dump JSON.
// Exposed so tests can verify parity against the Go evaluator in
// cli/internal/gametest.
std::string EvaluateGameplayAssertionJsonForTest(const std::string& spec_json,
                                                 const std::string& dumps_json);

}  // namespace Mercury::rpc

#endif  // MERCURY_EDITOR_RPC_TOOLS_SIMULATION_M6_H
