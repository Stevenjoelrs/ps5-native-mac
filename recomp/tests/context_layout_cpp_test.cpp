#include "recomp_rt.h"

#include <cstdint>

int main() {
    RecompCtx c{};
    recomp_ctx_init(&c);
    c.thread = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234));
    c.rip = 0x5678;
    recomp_set_rflags(&c, 0x202u | RT_GS_ZF);
    return c.host_tls != reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1234)) || c.last_pc != 0x5678 ||
                   recomp_get_rflags(&c) != (0x202u | RT_GS_ZF)
               ? 1
               : 0;
}
