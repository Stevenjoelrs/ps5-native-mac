// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>

namespace AgcDriver::Metal {

// Completion actions (MetalRuntime::AfterBatch and the runtime's own releases) of batches that were submitted and
// not reaped yet, over every MetalRuntime of the process. They run only when a CPU thread calls Reap, so the AnyPS5
// queue workers must keep reaping while this is non-zero (Driver::completionsPending, driver/src port of
// DeferredLabels.cpp): the Vulkan recorder counts its own completions into Recorder::PendingCompletionLabels, which
// the Metal device never touches. Without this the flip's deferred EOP interrupt never ran (boot b33/b34).
std::uint64_t PendingCompletionActions();

// GX-BATCH-ADAPTIVE: batches committed and not yet completed by the GPU, over every MetalRuntime of the process
// (last submitted serial minus last completed serial; 0 = the GPU has nothing queued). Two relaxed loads.
std::uint64_t BatchesInFlight();

}
