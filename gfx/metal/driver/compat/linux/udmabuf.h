#pragma once

// Linux's udmabuf UAPI is optional in AnyPS5. Darwin uses the copied-memory
// fallback, but the request layout and ioctl number are still needed to parse
// the shared source.
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>

struct udmabuf_create {
    uint32_t memfd;
    uint32_t flags;
    uint64_t offset;
    uint64_t size;
};

#ifndef UDMABUF_CREATE
#define UDMABUF_CREATE _IOW('u', 0x42, struct udmabuf_create)
#endif

#ifndef UDMABUF_FLAGS_CLOEXEC
#define UDMABUF_FLAGS_CLOEXEC 1u
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002u
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif

#if defined(__APPLE__)
static inline int memfd_create(const char*, unsigned int) {
    errno = ENOTSUP;
    return -1;
}
#endif
