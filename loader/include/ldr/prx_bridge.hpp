// Adapter: the loader as the PRX libraries' rt::guest::Bridge (runtime/prx/common/include/rt/guest_call.hpp).
// Needs -I<native>/runtime/prx/common/include -I<native>/shared.
#pragma once
#include "rt/guest_call.hpp"

namespace ldr {
rt::guest::Bridge PrxBridge();
}
