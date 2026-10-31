#include "rt/host_thread_clock.hpp"

#include <pthread.h>
#include <time.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_info.h>
#endif

namespace rt::prxhost {

#if defined(__APPLE__)
bool BindCurrentThreadCpuClock(ThreadCpuClock* clock, int* error) {
    const mach_port_t port = pthread_mach_thread_np(pthread_self());
    if (port == MACH_PORT_NULL) {
        *error = 3;  // ESRCH
        return false;
    }
    clock->handle = port;
    return true;
}

bool ReadThreadCpuNanos(const ThreadCpuClock& clock, std::uint64_t* nanos) {
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(static_cast<mach_port_t>(clock.handle), THREAD_EXTENDED_INFO,
                    reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS)
        return false;
    *nanos = info.pth_user_time + info.pth_system_time;
    return true;
}
#else
bool BindCurrentThreadCpuClock(ThreadCpuClock* clock, int* error) {
    clockid_t id{};
    const int result = pthread_getcpuclockid(pthread_self(), &id);
    if (result != 0) {
        *error = result;
        return false;
    }
    clock->handle = static_cast<std::uint64_t>(static_cast<std::int64_t>(id));
    return true;
}

bool ReadThreadCpuNanos(const ThreadCpuClock& clock, std::uint64_t* nanos) {
    struct timespec t{};
    if (clock_gettime(static_cast<clockid_t>(static_cast<std::int64_t>(clock.handle)), &t) != 0) return false;
    *nanos = static_cast<std::uint64_t>(t.tv_sec) * 1000000000ULL + static_cast<std::uint64_t>(t.tv_nsec);
    return true;
}
#endif

}  // namespace rt::prxhost
