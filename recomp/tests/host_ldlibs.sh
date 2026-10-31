# Sourced by the test scripts: host_ldlibs <host cc> prints the extra link libraries the host C
# compiler needs for the runtime. recomp_rt.c's locked-op CAS path (RC-MEM-SPLITLOCK) uses 16-byte
# __atomic_compare_exchange_n; gcc (no -mcx16 / on x86-64 hosts) emits a call to
# __atomic_compare_exchange_16, which lives in libatomic. clang inlines it (arm64 CASP/LDXP, x86 cmpxchg16b)
# and AppleClang has no libatomic, so -latomic is added only when the probe needs it.
# Must go after the sources on the link line (libatomic is linked --as-needed on Debian/Ubuntu gcc).
host_ldlibs() {
  local cc=$1 d
  d=$(mktemp -d) || return 0
  printf '%s\n' 'int main(void){ static __uint128_t v; __uint128_t e = 0;' \
    '  return !__atomic_compare_exchange_n(&v, &e, (__uint128_t)1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }' > "$d/a.c"
  if ! $cc "$d/a.c" -o "$d/a" >/dev/null 2>&1 && $cc "$d/a.c" -latomic -o "$d/a" >/dev/null 2>&1; then
    echo -latomic
  fi
  rm -rf "$d"
}
