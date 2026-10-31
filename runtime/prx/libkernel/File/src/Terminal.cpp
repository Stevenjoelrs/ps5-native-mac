#include "prx/libc/include/general/VabiMacros.hpp"
#include "prx/libkernel/Socket/include/SocketRuntime.hpp"
#include <cstdint>
#include <stdexcept>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int* APS5_VABI __error_nid_postfix();

namespace {
constexpr int BadDescriptor = 9;
constexpr int BadAddress = 14;
constexpr int InvalidArgument = 22;
constexpr int NotTerminal = 25;
constexpr int OperationNotSupported = 45;
constexpr int AddressNotAvailable = 49;
constexpr int SetNow = 0;
constexpr int SetDrain = 1;
constexpr int SetFlush = 2;
constexpr int SetSoft = 0x10;
constexpr int InternetFamily = 2;
constexpr int InputQueue = 1;
constexpr int OutputQueue = 2;
constexpr int BothQueues = 3;
constexpr int OutputOff = 1;
constexpr int InputOn = 4;
constexpr int StandardStreams = 3;

int Fail(int error) {
    *__error_nid_postfix() = error;
    return -1;
}

bool HostOpen(int descriptor) { return ::fcntl(descriptor, F_GETFD) != -1; }
bool HostPipe(int descriptor) {
    struct stat status{};
    return ::fstat(descriptor, &status) == 0 && S_ISFIFO(status.st_mode);
}

int TerminalError(int descriptor) {
    const int family = GuestSockets::Family(descriptor);
    if (family >= 0) return family == InternetFamily ? AddressNotAvailable : OperationNotSupported;
    if (descriptor < 0 || !HostOpen(descriptor)) return BadDescriptor;
    return NotTerminal;
}

int ProcessGroupError(int descriptor, const char* pipeMessage) {
    const int error = TerminalError(descriptor);
    if (error == NotTerminal && descriptor >= StandardStreams && HostPipe(descriptor)) throw std::runtime_error(pipeMessage);
    return error;
}
}

extern "C" {
int APS5_VABI tcgetattr_nid_postfix(int descriptor, void* attributes) {
    static_cast<void>(attributes);
    return Fail(TerminalError(descriptor));
}

int APS5_VABI tcsetattr_nid_postfix(int descriptor, int action, const void* attributes) {
    if ((action & SetSoft) != 0 && attributes == nullptr) throw std::invalid_argument("tcsetattr: attributes is null");
    const int mode = action & ~SetSoft;
    if (mode != SetNow && mode != SetDrain && mode != SetFlush) return Fail(InvalidArgument);
    if (attributes == nullptr) return Fail(BadAddress);
    return Fail(TerminalError(descriptor));
}

int APS5_VABI tcsendbreak_nid_postfix(int descriptor, int duration) {
    static_cast<void>(duration);
    return Fail(TerminalError(descriptor));
}

int APS5_VABI tcdrain_nid_postfix(int descriptor) { return Fail(TerminalError(descriptor)); }

int APS5_VABI tcflush_nid_postfix(int descriptor, int queue) {
    if (queue != InputQueue && queue != OutputQueue && queue != BothQueues) return Fail(InvalidArgument);
    return Fail(TerminalError(descriptor));
}

int APS5_VABI tcflow_nid_postfix(int descriptor, int action) {
    if (action < OutputOff || action > InputOn) return Fail(InvalidArgument);
    return Fail(TerminalError(descriptor));
}

int APS5_VABI tcgetpgrp_nid_postfix(int descriptor) {
    return Fail(ProcessGroupError(descriptor, "tcgetpgrp: the SIGIO owner of a pipe is not supported"));
}

int APS5_VABI tcsetpgrp_nid_postfix(int descriptor, int group) {
    static_cast<void>(group);
    return Fail(ProcessGroupError(descriptor, "tcsetpgrp: the SIGIO owner of a pipe is not supported"));
}
}
