// shtsm RHI trace (RHI-P0): trace-only host overrides of the title's AgcRHI command thunks.
// See shtsm_rhi_trace.cpp and internal design notes (not included).
#pragma once

namespace shtsm {

// Installs the counting wrappers into the loader's address table (ldr_override_install) for the loaded executable
// `exeHandle`. Call after ldr_load_with_dependencies and before ldr_start_all. Reads APS5_RHI_TRACE itself and does
// nothing (installs nothing: zero runtime cost) unless it is set to a non-zero value. Returns the number of hooks
// installed.
int RhiTraceInstall(int exeHandle);

}  // namespace shtsm
