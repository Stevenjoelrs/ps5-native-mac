#ifndef CORE_LIBS_PRX_LIBC_INCLUDE_HOSTTHREADLOCAL_HPP
#define CORE_LIBS_PRX_LIBC_INCLUDE_HOSTTHREADLOCAL_HPP

#include <memory>
#include <stdexcept>

template<typename TValue, typename TTag>
TValue& HostThreadLocal() {
    static thread_local TValue value;
    return value;
}

#endif
