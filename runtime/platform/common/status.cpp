#include "platform/status.hpp"

namespace rt::platform {

const char* ErrName(Err e) {
    switch (e) {
        case Err::Ok: return "Ok";
        case Err::Invalid: return "Invalid";
        case Err::Unaligned: return "Unaligned";
        case Err::NoSpace: return "NoSpace";
        case Err::NoMemory: return "NoMemory";
        case Err::NotFound: return "NotFound";
        case Err::Timeout: return "Timeout";
        case Err::Interrupted: return "Interrupted";
        case Err::Unsupported: return "Unsupported";
        case Err::Os: return "Os";
    }
    return "?";
}

}  // namespace rt::platform
