// Ported from AnyPS5 core/libs/prx/libc/include/General.hpp (GPL-2.0, commit 5507642).
// Changes for the native Mac port:
//  * NotImplemented_nid_no_patch is [[noreturn]] and aborts the process with the NID / function name
//    (AnyPS5 throws std::runtime_error, which a guest frame could swallow; the fail-loudly rule: never a silent
//    stub, unimplemented entry points fail loudly). Every such entry point is listed by prx/tools/list_unimplemented.py.
//  * Windows-only declarations removed (no Windows host).
//  * The path-mapping helpers are declared as in AnyPS5; GuestPaths.cpp implements them over the mount table
//    (rt/mounts.hpp), plus GuestPathIsReadOnly / GuestWorkingDirectory.
#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_GENERAL_HPP

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "general/ExportMacros.hpp"
#include "general/LogMacros.hpp"
#include "general/VabiMacros.hpp"

extern "C" [[noreturn]] void NotImplemented_nid_no_patch(const char* funcName);
extern "C" void CxaFinalize_nid_no_patch(void* dsoHandle);
extern "C" bool StopAtPrefixLetter_nid_no_patch(const char* str, char** endptr, int base);
extern "C" int KeepHostStandardError_nid_no_patch();
extern "C" int HostStandardError_nid_no_patch();

// Host-internal (never guest-visible: *_nid_no_patch is not NID-patched); C linkage only fixes the name.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type-c-linkage"
#endif
extern "C" std::filesystem::path ResolvePath_nid_no_patch(const char* path);
extern "C" std::filesystem::path RelinkedModulePath_nid_no_patch(const std::filesystem::path& path);
extern "C" int SetWorkingDirectory_nid_no_patch(const char* resolved);
extern "C" bool FinalPathComponentIsDot_nid_no_patch(const char* path);
extern "C" int RenameGuestPath_nid_no_patch(const char* from, const char* to);
extern "C" void AddPathAlias_nid_no_patch(const char* guestPrefix, const char* hostPath);
extern "C" void RemovePathAlias_nid_no_patch(const char* guestPrefix);
extern "C" void RecordWrittenPath_nid_no_patch(const std::filesystem::path& path);
extern "C" std::vector<std::filesystem::path> WrittenPaths_nid_no_patch();
extern "C" void SyncWrittenPaths_nid_no_patch();
extern "C" void BlockPathAlias_nid_no_patch(const char* guestPrefix);
// Port additions (prx/libc/src/GuestPaths.cpp): whether a resolved host path lies in a read-only mount
// (/app0), and the guest working directory as a guest path.
extern "C" bool GuestPathIsReadOnly_nid_no_patch(const std::filesystem::path& host);
// True when `host` is the host directory of a guest mount point (/app0, /temp0, /download0, a save-data alias):
// FreeBSD refuses to remove or rename a mount point (EBUSY), so guest code can never delete or move the
// directories the runtime config names (review P-1).
extern "C" bool GuestPathIsMountRoot_nid_no_patch(const std::filesystem::path& host);
extern "C" std::filesystem::path GuestWorkingDirectory_nid_no_patch();
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#define APS5_INVALID_ARG_EX throw std::invalid_argument(std::string(__func__) + ": invalid argument")

#define APS5_DUMMY_FUN                         \
    int DummyFunction_nid_no_patch() {         \
        NotImplemented_nid_no_patch(__func__); \
    }

#endif
