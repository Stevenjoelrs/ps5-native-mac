// Guest errno helpers for the native Mac port (port addition, not in AnyPS5).
//
// Guest errno is its own thread-local (common/src/support.cpp, __error_nid_postfix) and is FreeBSD-numbered.
// AnyPS5 libc code that calls a host C library function (strtol, strtod, fopen, ...) relies on the host
// setting errno, which on AnyPS5's Linux build *is* the guest errno with Linux numbers. Here such calls go
// through HostCall: host errno is cleared, the function runs, and a host errno it set is translated to the
// FreeBSD number and stored in guest errno. Guest errno is left untouched when the host call did not set
// errno (C: library functions never clear errno).
#ifndef PRX_COMMON_RT_GUEST_ERRNO_HPP
#define PRX_COMMON_RT_GUEST_ERRNO_HPP

#include <cerrno>
#include <type_traits>

extern "C" int* __error_nid_postfix();

namespace rt::guest_errno {

// FreeBSD (PS5) errno numbers used below.
enum : int {
    kEPERM = 1, kENOENT = 2, kESRCH = 3, kEINTR = 4, kEIO = 5, kENXIO = 6, kE2BIG = 7, kENOEXEC = 8,
    kEBADF = 9, kECHILD = 10, kEDEADLK = 11, kENOMEM = 12, kEACCES = 13, kEFAULT = 14, kEBUSY = 16,
    kEEXIST = 17, kEXDEV = 18, kENODEV = 19, kENOTDIR = 20, kEISDIR = 21, kEINVAL = 22, kENFILE = 23,
    kEMFILE = 24, kENOTTY = 25, kETXTBSY = 26, kEFBIG = 27, kENOSPC = 28, kESPIPE = 29, kEROFS = 30,
    kEMLINK = 31, kEPIPE = 32, kEDOM = 33, kERANGE = 34, kEAGAIN = 35, kEINPROGRESS = 36, kEALREADY = 37,
    kENOTSOCK = 38, kEDESTADDRREQ = 39, kEMSGSIZE = 40, kEPROTOTYPE = 41, kENOPROTOOPT = 42,
    kEPROTONOSUPPORT = 43, kEOPNOTSUPP = 45, kEAFNOSUPPORT = 47, kEADDRINUSE = 48, kEADDRNOTAVAIL = 49,
    kENETDOWN = 50, kENETUNREACH = 51, kENETRESET = 52, kECONNABORTED = 53, kECONNRESET = 54, kENOBUFS = 55,
    kEISCONN = 56, kENOTCONN = 57, kETIMEDOUT = 60, kECONNREFUSED = 61, kELOOP = 62, kENAMETOOLONG = 63,
    kEHOSTUNREACH = 65, kENOTEMPTY = 66, kEDQUOT = 69, kENOLCK = 77, kENOSYS = 78, kEOVERFLOW = 84,
    kECANCELED = 85, kEILSEQ = 86,
};

// Host errno (Linux or Darwin numbering) -> FreeBSD number. An errno with no FreeBSD counterpart in this
// table maps to EIO, so the guest always sees a valid FreeBSD value.
inline int FromHost(int host) {
    switch (host) {
    case 0: return 0;
    case EPERM: return kEPERM; case ENOENT: return kENOENT; case ESRCH: return kESRCH; case EINTR: return kEINTR;
    case EIO: return kEIO; case ENXIO: return kENXIO; case E2BIG: return kE2BIG; case ENOEXEC: return kENOEXEC;
    case EBADF: return kEBADF; case ECHILD: return kECHILD; case EDEADLK: return kEDEADLK; case ENOMEM: return kENOMEM;
    case EACCES: return kEACCES; case EFAULT: return kEFAULT; case EBUSY: return kEBUSY; case EEXIST: return kEEXIST;
    case EXDEV: return kEXDEV; case ENODEV: return kENODEV; case ENOTDIR: return kENOTDIR; case EISDIR: return kEISDIR;
    case EINVAL: return kEINVAL; case ENFILE: return kENFILE; case EMFILE: return kEMFILE; case ENOTTY: return kENOTTY;
    case ETXTBSY: return kETXTBSY; case EFBIG: return kEFBIG; case ENOSPC: return kENOSPC; case ESPIPE: return kESPIPE;
    case EROFS: return kEROFS; case EMLINK: return kEMLINK; case EPIPE: return kEPIPE; case EDOM: return kEDOM;
    case ERANGE: return kERANGE; case EAGAIN: return kEAGAIN; case EINPROGRESS: return kEINPROGRESS;
    case EALREADY: return kEALREADY; case ENOTSOCK: return kENOTSOCK; case EDESTADDRREQ: return kEDESTADDRREQ;
    case EMSGSIZE: return kEMSGSIZE; case EPROTOTYPE: return kEPROTOTYPE; case ENOPROTOOPT: return kENOPROTOOPT;
    case EPROTONOSUPPORT: return kEPROTONOSUPPORT; case EOPNOTSUPP: return kEOPNOTSUPP;
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP: return kEOPNOTSUPP;
#endif
    case EAFNOSUPPORT: return kEAFNOSUPPORT; case EADDRINUSE: return kEADDRINUSE;
    case EADDRNOTAVAIL: return kEADDRNOTAVAIL; case ENETDOWN: return kENETDOWN; case ENETUNREACH: return kENETUNREACH;
    case ENETRESET: return kENETRESET; case ECONNABORTED: return kECONNABORTED; case ECONNRESET: return kECONNRESET;
    case ENOBUFS: return kENOBUFS; case EISCONN: return kEISCONN; case ENOTCONN: return kENOTCONN;
    case ETIMEDOUT: return kETIMEDOUT; case ECONNREFUSED: return kECONNREFUSED; case ELOOP: return kELOOP;
    case ENAMETOOLONG: return kENAMETOOLONG; case EHOSTUNREACH: return kEHOSTUNREACH; case ENOTEMPTY: return kENOTEMPTY;
    case EDQUOT: return kEDQUOT; case ENOLCK: return kENOLCK; case ENOSYS: return kENOSYS; case EOVERFLOW: return kEOVERFLOW;
    case ECANCELED: return kECANCELED; case EILSEQ: return kEILSEQ;
    default: return kEIO;
    }
}

inline void Set(int freebsdErrno) { *__error_nid_postfix() = freebsdErrno; }

// Run a host C library call; if it set host errno, store the translated value in guest errno.
template <typename F>
auto HostCall(F&& f) -> decltype(f()) {
    const int savedHost = errno;
    errno = 0;
    if constexpr (std::is_void_v<decltype(f())>) {
        f();
        if (errno != 0) Set(FromHost(errno));
        errno = savedHost;
    } else {
        auto result = f();
        if (errno != 0) Set(FromHost(errno));
        errno = savedHost;
        return result;
    }
}

}  // namespace rt::guest_errno

#endif
