// Must NOT compile for any CASE_*: these signatures need the R-4 thunk generator (ABI_BRIDGE §3.1/§3.2).
#include "ldr/bridge.hpp"
struct Pair { long a, b; };
#if defined(CASE_STRUCT_ARG)
int f(Pair p) { return int(p.a); }
#elif defined(CASE_STRUCT_RET)
Pair f(int) { return {}; }
#elif defined(CASE_LONG_DOUBLE)
long double f(long double x) { return x; }
#elif defined(CASE_INT128)
int f(__int128 x) { return int(x); }
#elif defined(CASE_VARIADIC)
int f(const char*, ...) { return 0; }
#elif defined(CASE_REF_RET)
int& f(int& x) { return x; }
#else
int f(int x) { return x; }  // control: compiles
#endif
void* use = reinterpret_cast<void*>(&ldr::HostThunk<&f>);
