#pragma once
#include <cerrno>

namespace GuestSockets {

constexpr int GuestErrorIo = 5;

constexpr int GuestErrorFromHost(int hostError) {
    switch (hostError) {
        case EPERM: return 1;
        case EINTR: return 4;
        case EBADF: return 9;
        case ENOMEM: return 12;
        case EACCES: return 13;
        case EFAULT: return 14;
        case EINVAL: return 22;
        case ENFILE: return 23;
        case EMFILE: return 24;
        case EPIPE: return 32;
        case EAGAIN: return 35;
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK: return 35;
#endif
        case EINPROGRESS: return 36;
        case EALREADY: return 37;
        case ENOTSOCK: return 38;
        case EDESTADDRREQ: return 39;
        case EMSGSIZE: return 40;
        case EPROTOTYPE: return 41;
        case ENOPROTOOPT: return 42;
        case EPROTONOSUPPORT: return 43;
        case ESOCKTNOSUPPORT: return 44;
        case EOPNOTSUPP: return 45;
        case EPFNOSUPPORT: return 46;
        case EAFNOSUPPORT: return 47;
        case EADDRINUSE: return 48;
        case EADDRNOTAVAIL: return 49;
        case ENETDOWN: return 50;
        case ENETUNREACH: return 51;
        case ENETRESET: return 52;
        case ECONNABORTED: return 53;
        case ECONNRESET: return 54;
        case ENOBUFS: return 55;
        case EISCONN: return 56;
        case ENOTCONN: return 57;
        case ESHUTDOWN: return 58;
        case ETOOMANYREFS: return 59;
        case ETIMEDOUT: return 60;
        case ECONNREFUSED: return 61;
        case EHOSTDOWN: return 64;
        case EHOSTUNREACH: return 65;
        case EPROTO: return 92;
        default: return GuestErrorIo;
    }
}

}
