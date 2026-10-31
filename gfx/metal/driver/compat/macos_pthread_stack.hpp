#pragma once

#if defined(__APPLE__)
#include <pthread.h>

// Darwin exposes pthread_get_stackaddr_np/pthread_get_stacksize_np instead of
// glibc's pthread_getattr_np. Keep the AnyPS5 stack-bounds query source
// unchanged while providing the equivalent temporary attribute object.
static inline int shtsm_pthread_getattr_np(pthread_t thread, pthread_attr_t* attr) {
    const int init = pthread_attr_init(attr);
    if (init != 0) return init;
    return pthread_attr_setstack(attr, pthread_get_stackaddr_np(thread), pthread_get_stacksize_np(thread));
}

#define pthread_getattr_np shtsm_pthread_getattr_np
#endif
