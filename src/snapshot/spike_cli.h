#ifndef _BS_SNAPSHOT_SPIKE_CLI_H_
#define _BS_SNAPSHOT_SPIKE_CLI_H_

#include <stdbool.h>

#include "platformdefs.h"
#include "runner.h"
#include "vm.h"

// Runs the one-shot builtin owner-token inventory after VM creation. Returns
// false when the spike was requested but could not be written; callers retain
// ownership of the process-level failure policy (the CLI loop exits).
bool spikeCliWriteBuiltinOwnerInventoryAtVmInit(VMContext* vm, const CommandLineArgs* args, bool* completed);

// Captures the requested donor slice at the canonical post-full-frame boundary.
// The completed flag is caller-owned so it survives game reloads exactly like
// the Phase-0 loop-local state did.
void spikeCliWriteDonorSliceAtPostFrameBoundary(Runner* runner, VMContext* vm, const CommandLineArgs* args, bool* completed);

#endif /* _BS_SNAPSHOT_SPIKE_CLI_H_ */
