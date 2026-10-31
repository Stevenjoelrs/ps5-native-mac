// Process-level libkernel/libc calls — ported from AnyPS5 core/libs/prx/libkernel/System/src/Process.cpp
// (GPL-2.0, commit 5507642); the pid/uid part lives in ProcessIds.cpp.
//
// Port changes (native Mac, PRX-PORT, item P-25):
//  * getargc/getargv: the guest's argument vector is the one the launcher passes for the title
//    (ProcessSetArguments_nid_no_patch, called once before guest code runs), not the host process's
//    /proc/self/cmdline (Linux-only, and the host launcher's own arguments mean nothing to the title).
//    Asking before the launcher set them is a loud error.
//  * sceKernelGetCurrentCpu: Darwin has no sched_getcpu. The host CPU a thread runs on is not observable
//    on macOS arm64 without private interfaces, so each host thread gets a stable index from a
//    process-wide round-robin counter, folded into the guest thread's affinity mask by AnyPS5's
//    GuestCpuFromHost: the answer is always a CPU the guest thread may run on, and threads spread over
//    the CPUs (what titles use it for: per-CPU sharding). Linux keeps sched_getcpu.
//  * getrusage: macOS reports ru_maxrss in bytes (FreeBSD/Linux: KiB), converted; RUSAGE_THREAD does not
//    exist on Darwin, so the calling thread's user/system time come from Mach thread_info and the per-thread
//    counters are reported as 0 (P-26).
//  * getdtablesize: implemented (FreeBSD: the RLIMIT_NOFILE soft limit; guest descriptors are host ones)
//    instead of aborting.
//  * ApplicationProcessParameters_nid_no_patch (sceKernelGetProcParam) is the loader's contract: the guest
//    image's PT_SCE_PROCPARAM segment (PX-LOADER).
// NOT BUILT YET (needs the libc heap/shutdown and AppMetadata ports). Windows branches removed; the process
// and user ids (getpid … issetugid) moved to ProcessIds.cpp, which is built.
#include <sched.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <pthread.h>
#endif

#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libc/include/HostEntropy.hpp"
#include "prx/libc/include/Shutdown.hpp"
#include "prx/libkernel/AppMetadata/include/AppMetadata.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"
#include "prx/libkernel/KernelErrors.hpp"
#include "prx/libkernel/Pthread/include/Pthread.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>
#include <sys/resource.h>

extern "C" int* APS5_VABI __error_nid_postfix();
extern "C" int APS5_VABI stat_nid_postfix(const char* path, FileStat* sb);
extern "C" int APS5_VABI getpid_nid_postfix();  // ProcessIds.cpp
extern "C" int APS5_VABI getuid_nid_postfix();

// The native loader owns the mapped PT_SCE_PROCPARAM bytes.  Keep this symbol
// weak so the standalone PRX test binary can still provide its fixture symbol,
// while the real launcher resolves it to libldr_rt at final link time.
// A weak null provider keeps the standalone PRX validation binary linkable;
// libldr_rt supplies the strong loader-owned implementation in the launcher.
extern "C" __attribute__((weak)) const void* ldr_process_param(std::size_t* size) {
    if (size != nullptr) *size = 0;
    return nullptr;
}

extern "C" const void* ApplicationProcessParameters_nid_no_patch() {
    if (ldr_process_param == nullptr)
        throw std::runtime_error("sceKernelGetProcParam: no native loader is attached");
    std::size_t size = 0;
    const void* value = ldr_process_param(&size);
    if (value == nullptr || size == 0)
        throw std::runtime_error("sceKernelGetProcParam: executable has no valid PT_SCE_PROCPARAM segment");
    return value;
}

namespace {

constexpr int sceInvalidArgument = static_cast<int>(0x80020016u);
constexpr int errnoNoChild = 10;
constexpr int errnoBadAddress = 14;
constexpr int errnoInvalidArgument = 22;
constexpr int freebsdGroupsMax = 1023;
std::mutex supplementaryGroupsMutex;
std::vector<std::uint32_t> supplementaryGroups{0};
constexpr unsigned freebsdWaitOptions = 0x8000003Fu;

std::atomic<std::uint32_t> gpoBits{0};
constexpr std::array<std::uint8_t, 16> openPsId{'A', 'n', 'y', 'P', 'S', '5', 'O', 'p', 'e', 'n', 'P', 's', 'I', 'd', 0, 1};


class ProcessArguments {
public:
    void Set(int count, const char* const* values) {
        if (count <= 0 || values == nullptr) throw std::invalid_argument("ProcessSetArguments: the title needs at least argv[0]");
        std::lock_guard lock(mutex);
        if (set) throw std::runtime_error("ProcessSetArguments: the guest arguments are already set");
        for (int index = 0; index < count; ++index) {
            if (values[index] == nullptr) throw std::invalid_argument("ProcessSetArguments: null argument");
            arguments.emplace_back(values[index]);
        }
        for (const auto& argument : arguments) pointers.push_back(argument.c_str());
        pointers.push_back(nullptr);
        set = true;
    }

    int GetCount() {
        Require();
        return static_cast<int>(arguments.size());
    }
    const char** GetValues() {
        Require();
        return pointers.data();
    }

private:
    void Require() {
        std::lock_guard lock(mutex);
        if (!set) throw std::runtime_error("getargc/getargv: the launcher has not set the guest arguments (ProcessSetArguments_nid_no_patch)");
    }

    std::mutex mutex;
    bool set = false;
    std::vector<std::string> arguments;
    std::vector<const char*> pointers;
};

ProcessArguments& getProcessArguments() {
    static ProcessArguments arguments;
    return arguments;
}

#if defined(__APPLE__)
unsigned CurrentHostCpuIndex() {
    static std::atomic<unsigned> next{0};
    thread_local const unsigned index = next.fetch_add(1, std::memory_order_relaxed);
    return index;
}

bool CurrentThreadTimes(KernelTimeval* user, KernelTimeval* system) {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    const mach_port_t port = pthread_mach_thread_np(pthread_self());
    if (thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) return false;
    user->tv_sec = info.user_time.seconds;
    user->tv_usec = info.user_time.microseconds;
    system->tv_sec = info.system_time.seconds;
    system->tv_usec = info.system_time.microseconds;
    return true;
}
#endif

bool hasPriorityRange(int policy) {
    return policy == 1 || policy == 3;
}

constexpr int guestNoProcess = 3;
constexpr int guestFault = 14;
constexpr int guestInvalid = 22;
constexpr int guestRlimitCpu = 0;
constexpr int guestRlimitFsize = 1;
constexpr int guestPriorityProcess = 0;
constexpr int guestPriorityGroup = 1;
constexpr int guestPriorityUser = 2;
std::atomic<int> guestNice{0};
constexpr int guestNiceMin = -20;
constexpr int guestNiceMax = 20;
constexpr int guestRlimitData = 2;
constexpr int guestRlimitCore = 4;
constexpr int guestRlimitNofile = 8;
constexpr int guestRlimitSbsize = 9;
constexpr int guestRlimitVmem = 10;
constexpr int guestRlimitNpts = 11;
constexpr int guestRlimitSwap = 12;
constexpr int guestRlimitKqueues = 13;
constexpr int guestRlimitUmtxp = 14;
constexpr int guestRlimitCount = 15;
constexpr std::int64_t guestRlimitInfinity = std::numeric_limits<std::int64_t>::max();

std::int64_t toGuestLimit(rlim_t value) {
    if (value == RLIM_INFINITY || value > static_cast<rlim_t>(guestRlimitInfinity))
        return guestRlimitInfinity;
    return static_cast<std::int64_t>(value);
}

}

extern "C" int* APS5_VABI __error_nid_postfix();

struct GuestResourceLimit {
    std::int64_t rlim_cur;
    std::int64_t rlim_max;
};

struct GuestResourceUsage {
    KernelTimeval ru_utime;
    KernelTimeval ru_stime;
    std::int64_t ru_maxrss;
    std::int64_t ru_ixrss;
    std::int64_t ru_idrss;
    std::int64_t ru_isrss;
    std::int64_t ru_minflt;
    std::int64_t ru_majflt;
    std::int64_t ru_nswap;
    std::int64_t ru_inblock;
    std::int64_t ru_oublock;
    std::int64_t ru_msgsnd;
    std::int64_t ru_msgrcv;
    std::int64_t ru_nsignals;
    std::int64_t ru_nvcsw;
    std::int64_t ru_nivcsw;
};

extern "C" Pthread APS5_VABI scePthreadSelf();

extern "C" {

// Launcher: the title's argv (argv[0] is the guest path of the executable, e.g. /app0/eboot.bin).
void ProcessSetArguments_nid_no_patch(int count, const char* const* values) {
    getProcessArguments().Set(count, values);
}

// unknown data
const char* __progname_nid_postfix = "eboot.bin";
static char* emptyEnvironment[1];
char** environ_nid_postfix = emptyEnvironment;

int APS5_VABI getargc_nid_postfix(void) {
    return getProcessArguments().GetCount();
}

const char** APS5_VABI getargv_nid_postfix(void) {
    return getProcessArguments().GetValues();
}

int APS5_VABI getpagesize_nid_postfix(void) {
    return PS5_PAGE_SIZE;
}

int APS5_VABI sceKernelGetAppInfo(int pid, void* info) {
    if (pid != getpid_nid_postfix()) return SCE_KERNEL_ERROR_EPERM;
    if (info == nullptr) return 0;
    constexpr std::size_t TitleIdOffset = 0x10;
    constexpr std::size_t TitleIdBytes = 10;
    const auto titleId = GetAppTitleId_nid_postfix();
    char field[TitleIdBytes] = {};
    std::strncpy(field, titleId.value, sizeof(field) - 1);
    auto* bytes = static_cast<std::uint8_t*>(info);
    const std::uint32_t appId = 1;
    std::memcpy(bytes, &appId, sizeof(appId));
    std::memcpy(bytes + TitleIdOffset, field, TitleIdBytes);
    return 0;
}

void APS5_VABI exit_nid_postfix(int code) {
    LibcExit_nid_no_patch(code);
}

[[noreturn]] void APS5_VABI _exit_nid_postfix(int status) {
    LibcTerminate_nid_no_patch(status);
}

int APS5_VABI system_nid_postfix(const char* command) {
    constexpr int shellNotExecuted = 127 << 8;
    return command == nullptr ? 1 : shellNotExecuted;
}

int APS5_VABI waitpid_nid_postfix(int pid, int* status, int options) {
    (void)pid;
    (void)status;
    *__error_nid_postfix() = (static_cast<unsigned>(options) & ~freebsdWaitOptions) != 0 ? errnoInvalidArgument : errnoNoChild;
    return -1;
}

int APS5_VABI getrlimit_nid_postfix(int resource, GuestResourceLimit* limit);

int APS5_VABI setrlimit_nid_postfix(int resource, const GuestResourceLimit* limit) {
    if (limit == nullptr) {
        *__error_nid_postfix() = guestFault;
        return -1;
    }
    if (resource < 0 || resource >= guestRlimitCount) {
        *__error_nid_postfix() = guestInvalid;
        return -1;
    }

    GuestResourceLimit requested = *limit;
    if (requested.rlim_cur < 0)
        requested.rlim_cur = guestRlimitInfinity;
    if (requested.rlim_max < 0)
        requested.rlim_max = guestRlimitInfinity;
    if (requested.rlim_cur > requested.rlim_max)
        requested.rlim_cur = requested.rlim_max;

    GuestResourceLimit current{};
    getrlimit_nid_postfix(resource, &current);
    if (requested.rlim_cur != current.rlim_cur || requested.rlim_max != current.rlim_max)
        throw std::runtime_error("setrlimit: changing the limit of resource " + std::to_string(resource) + " is not supported");
    return 0;
}

int APS5_VABI wait_nid_postfix(int* status) {
    return waitpid_nid_postfix(-1, status, 0);
}

int APS5_VABI execvp_nid_postfix(const char* file, char* const* arguments) {
    (void)file;
    (void)arguments;
    NotImplemented_nid_no_patch("execvp: executable replacement");
    return -1;
}

int APS5_VABI execv_nid_postfix(const char* path, char* const* arguments) {
    (void)path;
    (void)arguments;
    NotImplemented_nid_no_patch("execv: executable replacement");
    return -1;
}

int APS5_VABI execve_nid_postfix(const char* path, char* const* arguments, char* const* environment) {
    (void)path;
    (void)arguments;
    (void)environment;
    NotImplemented_nid_no_patch("execve: executable replacement");
    return -1;
}

int APS5_VABI sceKernelGetCurrentCpu(void) {
#if defined(__APPLE__)
    const auto index = CurrentHostCpuIndex();
#else
    const int cpu = ::sched_getcpu();
    if (cpu < 0)
        throw std::system_error(errno, std::generic_category(), "Reading current processor");
    const auto index = static_cast<unsigned>(cpu);
#endif
    return GuestCpuFromHost(index, scePthreadSelf()->affinity.load(std::memory_order_relaxed));
}

int APS5_VABI sceKernelGetMainSocId(void) {
    return 0;
}

int APS5_VABI sceKernelGetCpumode(void) {
    return 0;
}

std::uint64_t APS5_VABI sceKernelGetGPI(void) {
    return gpoBits.load(std::memory_order_relaxed);
}

void APS5_VABI sceKernelSetGPO(std::uint32_t bits) {
    gpoBits.store(bits, std::memory_order_relaxed);
}

int APS5_VABI sceKernelGetOpenPsId(void* openPsIdOutput) {
    if (!openPsIdOutput)
        throw std::invalid_argument("sceKernelGetOpenPsId: null output");
    std::memcpy(openPsIdOutput, openPsId.data(), openPsId.size());
    return 0;
}

void* APS5_VABI sceKernelGetProcParam(void) {
    return const_cast<void*>(ApplicationProcessParameters_nid_no_patch());
}

int APS5_VABI sceKernelUuidCreate(std::uint32_t* uuid) {
    if (!uuid) return sceInvalidArgument;
    std::array<std::uint32_t, 4> value;
    HostEntropy_nid_no_patch(value.data(), sizeof(value));
    value[1] = (value[1] & 0x0fffffffu) | 0x40000000u;
    value[2] = (value[2] & 0xffffff3fu) | 0x80u;
    std::memcpy(uuid, value.data(), sizeof(value));
    return 0;
}

void APS5_VABI sceKernelSync(void) {
    SyncWrittenPaths_nid_no_patch();
}

void APS5_VABI sync_nid_postfix(void) {
    sceKernelSync();
}

int APS5_VABI sched_get_priority_max_nid_postfix(int policy) {
    if (!hasPriorityRange(policy)) {
        *__error_nid_postfix() = guestInvalid;
        return -1;
    }
    return 767;
}

int APS5_VABI sched_get_priority_min_nid_postfix(int policy) {
    if (!hasPriorityRange(policy)) {
        *__error_nid_postfix() = guestInvalid;
        return -1;
    }
    return 256;
}

int APS5_VABI getrusage_nid_postfix(int who, GuestResourceUsage* usage) {
    if (usage == nullptr)
        throw std::invalid_argument("getrusage: usage is null");
    if (who == -1) {
        *usage = {};
        return 0;
    }
    if (who != 0 && who != 1)
        throw std::invalid_argument("getrusage: unsupported who");
    struct rusage native{};
#if defined(__APPLE__)
    if (who == 1) {
        *usage = {};
        if (!CurrentThreadTimes(&usage->ru_utime, &usage->ru_stime)) throw std::runtime_error("getrusage: thread_info failed");
        return 0;
    }
    if (::getrusage(RUSAGE_SELF, &native) != 0)
        throw std::system_error(errno, std::generic_category(), "getrusage: getrusage failed");
    native.ru_maxrss /= 1024;  // Darwin: bytes; FreeBSD: KiB
#else
    if (::getrusage(who == 0 ? RUSAGE_SELF : RUSAGE_THREAD, &native) != 0)
        throw std::system_error(errno, std::generic_category(), "getrusage: getrusage failed");
#endif
    usage->ru_utime.tv_sec = static_cast<std::int64_t>(native.ru_utime.tv_sec);
    usage->ru_utime.tv_usec = static_cast<std::int64_t>(native.ru_utime.tv_usec);
    usage->ru_stime.tv_sec = static_cast<std::int64_t>(native.ru_stime.tv_sec);
    usage->ru_stime.tv_usec = static_cast<std::int64_t>(native.ru_stime.tv_usec);
    usage->ru_maxrss = static_cast<std::int64_t>(native.ru_maxrss);
    usage->ru_ixrss = static_cast<std::int64_t>(native.ru_ixrss);
    usage->ru_idrss = static_cast<std::int64_t>(native.ru_idrss);
    usage->ru_isrss = static_cast<std::int64_t>(native.ru_isrss);
    usage->ru_minflt = static_cast<std::int64_t>(native.ru_minflt);
    usage->ru_majflt = static_cast<std::int64_t>(native.ru_majflt);
    usage->ru_nswap = static_cast<std::int64_t>(native.ru_nswap);
    usage->ru_inblock = static_cast<std::int64_t>(native.ru_inblock);
    usage->ru_oublock = static_cast<std::int64_t>(native.ru_oublock);
    usage->ru_msgsnd = static_cast<std::int64_t>(native.ru_msgsnd);
    usage->ru_msgrcv = static_cast<std::int64_t>(native.ru_msgrcv);
    usage->ru_nsignals = static_cast<std::int64_t>(native.ru_nsignals);
    usage->ru_nvcsw = static_cast<std::int64_t>(native.ru_nvcsw);
    usage->ru_nivcsw = static_cast<std::int64_t>(native.ru_nivcsw);
    return 0;
}

int APS5_VABI getrlimit_nid_postfix(int resource, GuestResourceLimit* limit) {
    if (resource < 0 || resource >= guestRlimitCount) {
        *__error_nid_postfix() = guestInvalid;
        return -1;
    }
    if (limit == nullptr) {
        *__error_nid_postfix() = guestFault;
        return -1;
    }
    switch (resource) {
    case guestRlimitData: {
        rlimit native{};
        if (::getrlimit(RLIMIT_DATA, &native) != 0)
            throw std::system_error(errno, std::generic_category(), "getrlimit: getrlimit failed");
        limit->rlim_cur = toGuestLimit(native.rlim_cur);
        limit->rlim_max = toGuestLimit(native.rlim_max);
        return 0;
    }
    case guestRlimitNofile: {
        rlimit native{};
        if (::getrlimit(RLIMIT_NOFILE, &native) != 0)
            throw std::system_error(errno, std::generic_category(), "getrlimit: getrlimit failed");
        limit->rlim_cur = toGuestLimit(native.rlim_cur);
        limit->rlim_max = toGuestLimit(native.rlim_max);
        return 0;
    }
    case guestRlimitCpu:
    case guestRlimitFsize:
    case guestRlimitCore:
    case guestRlimitSbsize:
    case guestRlimitVmem:
    case guestRlimitNpts:
    case guestRlimitSwap:
    case guestRlimitKqueues:
    case guestRlimitUmtxp:
        limit->rlim_cur = guestRlimitInfinity;
        limit->rlim_max = guestRlimitInfinity;
        return 0;
    default:
        throw std::runtime_error("getrlimit: unsupported resource " + std::to_string(resource));
    }
}

int APS5_VABI getpriority_nid_postfix(int which, int who) {
    if (which != guestPriorityProcess && which != guestPriorityGroup && which != guestPriorityUser) {
        *__error_nid_postfix() = guestInvalid;
        return -1;
    }
    const bool found = which == guestPriorityUser ? (who == 0 ? getuid_nid_postfix() : who) == getuid_nid_postfix()
                                                  : who == 0 || who == getpid_nid_postfix();
    if (!found) {
        *__error_nid_postfix() = guestNoProcess;
        return -1;
    }
    return guestNice.load(std::memory_order_relaxed);
}

int APS5_VABI setpriority_nid_postfix(int which, int who, int niceval) {
    if (which != guestPriorityProcess && which != guestPriorityGroup && which != guestPriorityUser) {
        *__error_nid_postfix() = guestInvalid;
        return -1;
    }
    const bool found = which == guestPriorityUser ? (who == 0 ? getuid_nid_postfix() : who) == getuid_nid_postfix()
                                                  : who == 0 || who == getpid_nid_postfix();
    if (!found) {
        *__error_nid_postfix() = guestNoProcess;
        return -1;
    }
    const int clamped = niceval < guestNiceMin ? guestNiceMin : (niceval > guestNiceMax ? guestNiceMax : niceval);
    guestNice.store(clamped, std::memory_order_relaxed);
    return 0;
}

int APS5_VABI getdtablesize_nid_postfix(void) {
    rlimit native{};
    if (::getrlimit(RLIMIT_NOFILE, &native) != 0)
        throw std::system_error(errno, std::generic_category(), "getdtablesize: getrlimit failed");
    if (native.rlim_cur == RLIM_INFINITY || native.rlim_cur > static_cast<rlim_t>(std::numeric_limits<int>::max()))
        return std::numeric_limits<int>::max();
    return static_cast<int>(native.rlim_cur);
}

int APS5_VABI sceKernelIsTrinityMode(void) {
    return 0;
}

void APS5_VABI sceKernelGetOperationMode(int* mode, int* submode) {
    if (!mode || !submode)
        throw std::invalid_argument("sceKernelGetOperationMode: null output");
    *mode = 2;
    *submode = 0;
}

int APS5_VABI seteuid_nid_postfix(std::uint32_t euid) {
    if (euid != 0)
        throw std::runtime_error("seteuid: unsupported user id " + std::to_string(euid));
    return 0;
}

int APS5_VABI setegid_nid_postfix(std::uint32_t egid) {
    if (egid != 0)
        throw std::runtime_error("setegid: unsupported group id " + std::to_string(egid));
    return 0;
}

int APS5_VABI setuid_nid_postfix(std::uint32_t uid) {
    if (uid != 0)
        throw std::runtime_error("setuid: unsupported user id " + std::to_string(uid));
    return 0;
}

int APS5_VABI setreuid_nid_postfix(std::uint32_t ruid, std::uint32_t euid) {
    constexpr std::uint32_t unchanged = 0xffffffffu;
    if (ruid != 0 && ruid != unchanged)
        throw std::runtime_error("setreuid: unsupported real user id " + std::to_string(ruid));
    if (euid != 0 && euid != unchanged)
        throw std::runtime_error("setreuid: unsupported effective user id " + std::to_string(euid));
    return 0;
}

int APS5_VABI setregid_nid_postfix(std::uint32_t rgid, std::uint32_t egid) {
    constexpr std::uint32_t unchanged = 0xffffffffu;
    if (rgid != 0 && rgid != unchanged)
        throw std::runtime_error("setregid: unsupported real group id " + std::to_string(rgid));
    if (egid != 0 && egid != unchanged)
        throw std::runtime_error("setregid: unsupported effective group id " + std::to_string(egid));
    return 0;
}

int APS5_VABI setgroups_nid_postfix(int count, const std::uint32_t* groups) {
    if (count < 0 || count > freebsdGroupsMax) {
        *__error_nid_postfix() = errnoInvalidArgument;
        return -1;
    }
    if (count > 0 && groups == nullptr) {
        *__error_nid_postfix() = errnoBadAddress;
        return -1;
    }
    if (count > 0 && groups[0] != 0)
        throw std::runtime_error("setgroups: unsupported effective group id " + std::to_string(groups[0]));
    std::lock_guard lock(supplementaryGroupsMutex);
    if (count == 0) {
        supplementaryGroups.resize(1);
        return 0;
    }
    supplementaryGroups.assign(groups, groups + count);
    return 0;
}

int APS5_VABI getgroups_nid_postfix(int capacity, std::uint32_t* groups) {
    std::lock_guard lock(supplementaryGroupsMutex);
    const int count = static_cast<int>(supplementaryGroups.size());
    if (capacity == 0) return count;
    if (capacity < count) {
        *__error_nid_postfix() = errnoInvalidArgument;
        return -1;
    }
    if (groups == nullptr) {
        *__error_nid_postfix() = errnoBadAddress;
        return -1;
    }
    std::copy(supplementaryGroups.begin(), supplementaryGroups.end(), groups);
    return count;
}

}
