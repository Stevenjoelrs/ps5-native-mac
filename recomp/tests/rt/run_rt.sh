#!/usr/bin/env bash
# Runtime regression tests on hand-written guests (review-recomp).
#   run_rt.sh <recompc> <src_dir> <work_dir> "<x86 cc>" "<host cc>"
set -uo pipefail
recompc=$1 src=$2 work=$3 x86cc=$4 hostcc=$5
source "$(dirname "${BASH_SOURCE[0]}")/../host_ldlibs.sh"
hostlibs=$(host_ldlibs "$hostcc")
mkdir -p "$work" && cd "$work"
fail=0
build() {  # build <name>
  $x86cc -ffreestanding -nostdlib -Wl,-e,0 -Wl,--no-gc-sections -fPIE -pie "$src/tests/rt/$1.S" -o "$1.elf" &&
  "$recompc" "$1.elf" -o "$1.c" 2> "$1.err" || { cat "$1.err"; return 1; }
  for opt in -O0 -O2; do
    $hostcc $opt -I"$src/runtime" -I"$src/../shared" "$src/tests/rt/harness_call.c" "$src/tests/guest_loader.c" "$1.c" "$src/runtime/recomp_rt.c" "$src/runtime/recomp_simd.c" "$src/runtime/recomp_x87.c" -lm $hostlibs -o "$1$opt" || return 1
  done
}
check() {  # check <name> <fn> <expect> args...
  local n=$1 fn=$2 want=$3; shift 3
  for opt in -O0 -O2; do
    got=$( (ulimit -s 8192; timeout 60 ./"$n$opt" "$n.elf" "$fn" "$@") 2>&1 ); rc=$?
    if [[ $rc == 0 && $got == "$want" ]]; then echo "PASS $n $fn $* $opt"; else echo "FAIL $n $fn $* $opt: rc=$rc got '$got' want '$want'"; fail=1; fi
  done
}
check_abort() {  # check_abort <name> <fn> <stderr substring>
  local n=$1 fn=$2 want=$3
  for opt in -O0 -O2; do
    err=$(timeout 60 ./"$n$opt" "$n.elf" "$fn" 2>&1 >/dev/null); rc=$?
    if [[ $rc == 134 && $err == *"$want"* ]]; then echo "PASS $n $fn aborts $opt"; else echo "FAIL $n $fn $opt: rc=$rc stderr '$err'"; fail=1; fi
  done
}
build tailchain || fail=1
check tailchain ping 42 3000000
build backward_entry || fail=1
check backward_entry backward_entry 42
build badtarget || fail=1
check badtarget target 7
check_abort badtarget jmp_mid "FATAL indirect control transfer"
check_abort badtarget call_mid "FATAL indirect control transfer"
check_hook() {  # check_hook <name> <fn> <resume fn> <stdout> <stderr> [args...]
  local n=$1 fn=$2 res=$3 want=$4 wanterr=$5; shift 5
  for opt in -O0 -O2; do
    got=$(RT_RESUME=$res timeout 60 ./"$n$opt" "$n.elf" "$fn" "$@" 2>err.txt); rc=$?
    if [[ $rc == 0 && $got == "$want" && $(cat err.txt) == "$wanterr" ]]; then echo "PASS $n $fn hook $opt"; else echo "FAIL $n $fn hook $opt: rc=$rc got '$got' stderr '$(cat err.txt)'"; fail=1; fi
  done
}
build faults || fail=1
check faults getpc_delta 0
check_abort faults div_zero "FATAL guest #DE divide error at"
check_abort faults do_ud2 "FATAL guest #UD invalid opcode at"
# precise state: the fault reports the pc of div/idiv and the registers before it; the hook resumes at handler
check_hook faults div_zero handler 99 "exception 0 at +14 rax=5 rdx=77 mxcsr=1f80 xmm0=0 info=0"
check_hook faults idiv_ovf handler 99 "exception 0 at +24 rax=0 rdx=9223372036854775808 mxcsr=1f80 xmm0=0 info=0"
check_hook faults do_ud2 handler 99 "exception 6 at +5 rax=1 rdx=0 mxcsr=1f80 xmm0=0 info=0"
# int n (item RC-EBOOT-DIAG): #GP with error code n*8+2 at the int; resumable after it; int 3 is #BP after it.
check_hook faults do_int41 handler 99 "exception 13 at +5 rax=1 rdx=0 mxcsr=1f80 xmm0=0 info=20a"
check_hook faults do_int41 next 7 "exception 13 at +5 rax=1 rdx=0 mxcsr=1f80 xmm0=0 info=20a"
check_hook faults do_int3n next 8 "exception 3 at +7 rax=2 rdx=0 mxcsr=1f80 xmm0=0 info=0"
check_hook faults do_int4n next 9 "exception 4 at +7 rax=3 rdx=0 mxcsr=1f80 xmm0=0 info=0"
# no hook (no guest handler): the PS5 default action, the process dies of SIGBUS (SIGTRAP for int 3,
# SIGFPE for int 4: FreeBSD amd64 trap() T_OFLOW -> SIGFPE/FPE_INTOVF)
check_signal() {  # check_signal <name> <fn> <signal> <stderr substring>
  local n=$1 fn=$2 sig=$3 want=$4
  for opt in -O0 -O2; do
    err=$(timeout 60 ./"$n$opt" "$n.elf" "$fn" 2>&1 >/dev/null); rc=$?
    if [[ $rc == $((128 + $(kill -l $sig))) && $err == *"$want"* ]]; then echo "PASS $n $fn SIG$sig $opt"; else echo "FAIL $n $fn $opt: rc=$rc stderr '$err'"; fail=1; fi
  done
}
check_signal faults do_int41 BUS "guest 'int 0x41' at"
check_signal faults do_int3n TRAP "guest 'int 0x3' at"
check_signal faults do_int4n FPE "guest 'int 0x4' at"
build mxcsr || fail=1
ONE=0x3f800000 THREE=0x40400000 FMIN=0x00800000 DEN=0x00000001 HALF=0x3f000000
check mxcsr mx_div $((0x1fa0)) 0x1f80 $ONE $THREE          # 1/3: PE
check mxcsr mx_div $((0x1f84)) 0x1f80 $ONE 0               # 1/0: ZE only
check mxcsr mx_div $((0x1f81)) 0x1f80 0 0                  # 0/0: IE
check mxcsr mx_div $((0x1f81)) 0x1f80 0x7fa00000 $ONE      # SNaN / 1: IE
check mxcsr mx_div $((0x1f80)) 0x1f80 0x7fc00000 $ONE      # QNaN / 1: nothing
check mxcsr mx_div $((0x1f80)) 0x1f80 $ONE $ONE            # exact
check mxcsr mx_add $((0x1fa2)) 0x1f80 $ONE $DEN            # denormal operand + inexact: DE PE
check mxcsr mx_add $((0x1fc0)) 0x1fc0 $ONE $DEN            # DAZ: no DE, exact
check mxcsr mx_mul $((0x1fa8)) 0x1f80 0x7f7fffff 0x40000000  # MAX*2: OE PE
check mxcsr mx_mul $((0x1fb0)) 0x1f80 $FMIN 0x3f000001     # MIN*(0.5+u): tiny inexact: UE PE
check mxcsr mx_mul $((0x9fb0)) 0x9f80 $FMIN $HALF          # FTZ, exact tiny: flushed, UE PE
check mxcsr mul_res 0 0x9f80 $FMIN $HALF                   # ... result +0
check mxcsr mul_res $((0x400000)) 0x1f80 $FMIN $HALF       # no FTZ: denormal MIN/2
# x86 tininess is AFTER rounding: (1-2^-23)*MIN(1+2^-23) = MIN(1-2^-46) rounds to MIN, not tiny: PE only
check mxcsr mx_mul $((0x1fa0)) 0x1f80 0x3f7ffffe 0x00800001
check mxcsr mul_res $((0x800000)) 0x9f80 0x3f7ffffe 0x00800001  # ... and FTZ does not flush it
check mxcsr sticky $((0x1fa4)) 0x1f80                      # PE then ZE accumulate
check mxcsr sticky $((0x1fa5)) 0x1f81                      # a loaded flag stays set; new flags OR in
# ZM clear: 1/0 -> #XM with ZE recorded and xmm0 unchanged; PM clear: 1/3 -> #XM with PE
check_hook mxcsr xm_div handler 99 "exception 19 at +28 rax=7 rdx=0 mxcsr=1d84 xmm0=3f800000 info=4" 0x1d80 $ONE 0
check_hook mxcsr xm_div handler 99 "exception 19 at +28 rax=7 rdx=$((THREE)) mxcsr=fa0 xmm0=3f800000 info=20" 0x0f80 $ONE $THREE
# IM and PM clear, SNaN: pre-computation IE only (no PE)
check_hook mxcsr xm_div handler 99 "exception 19 at +28 rax=7 rdx=$((ONE)) mxcsr=f01 xmm0=7fa00000 info=1" 0x0f00 0x7fa00000 $ONE
check_hook mxcsr ldmx_gp handler_pop8 98 "exception 13 at +12 rax=5 rdx=0 mxcsr=1f80 xmm0=0 info=0" 0x11f80
# x87 state images, BCD, #MF, cpuid/xgetbv/rdtsc/fsbase, SSE4a, raw syscall table (x87sys.S)
build x87sys || fail=1
check x87sys env_tags $((0x37F30001FFF))        # tags R7 valid R6 zero rest empty; TOP 6; FNSTENV masks all
check x87sys env_roundtrip 2
check x87sys fxsave_fields $((0x1FA803800037F))  # FCW FSW FTW(abridged) FOP(D9 FA)
check x87sys fxrstor_rt 1008
check x87sys xsave_rt $((1234 | 6 << 32))        # ymm2 upper restored; XSTATE_BV = SSE|AVX (x87 in init state)
check x87sys bcd_rt $((0x1234567890123))
check x87sys fsin_range $((0x401))               # |x| >= 2^63: C2 = 1, ST0 unchanged
check x87sys do_cpuid $((0x6874754100000010)) 0
check x87sys do_cpuid $((0x0010080000840F70)) 1
check x87sys do_cpuid_cd $((0x178BFBFF7ED8320B)) 1
check x87sys do_cpuid $((0x219C91A900000000)) 7
check x87sys do_cpuid_cd $((0x2FD3FBFFF5C2B7FF)) 0x80000001
check x87sys do_cpuid 0 0x99
check x87sys do_xgetbv 7 0
check x87sys do_xgetbv 0 1
check x87sys do_rdtsc 1
check x87sys do_fsbase $((0x123456789)) 0x123456789
check x87sys do_extrq 52 0x12345
check x87sys do_insertq 2881486848 0 0xabc
check x87sys do_insertq 18446744069415632895 0xffffffffffffffff 0
export RT_SYSCALL=1
check x87sys do_syscall 11 5 6 42
check x87sys do_syscall 9223372036854775830 1 2 43   # errno 22 with CF
unset RT_SYSCALL
check_hook x87sys fxrstor_gp handler 99 "exception 13 at +22 rax=5 rdx=0 mxcsr=1f80 xmm0=0 info=0"
check_hook x87sys fxsave_misaligned handler 99 "exception 13 at +12 rax=6 rdx=0 mxcsr=1f80 xmm0=0 info=0"
check_hook x87sys fsbase_gp handler 99 "exception 13 at +15 rax=4 rdx=0 mxcsr=1f80 xmm0=0 info=0"
check_hook x87sys mf_pending handler 99 "exception 16 at +27 rax=3 rdx=0 mxcsr=1f80 xmm0=0 info=0"
# review RC-2 (reviews/RC-2.md)
build review_gaps || fail=1
check review_gaps popf_keeps_if $((0x200))
check review_gaps popfw_keeps_if $((0xad7))
check review_gaps divss_mx $((0x1f80)) 0x1f80 0x7f800000 0           # inf/0: no ZE
check review_gaps divss_mx $((0x1f80)) 0x1f80 0xff800000 0x80000000  # -inf/-0: no ZE
check review_gaps divss_mx $((0x1fc0)) 0x1fc0 0x7f800000 1           # DAZ: inf/denormal(=0): no ZE
check review_gaps divss_mx $((0x1f84)) 0x1f80 0x3f800000 0           # 1/0: ZE
check review_gaps divsd_mx $((0x1f80)) 0x1f80 0x7ff0000000000000 0   # inf/0 (double): no ZE
check review_gaps divsd_mx $((0x1f84)) 0x1f80 0xc000000000000000 0   # -2/0: ZE
check review_gaps fma_mx $((0x1f80)) 0x1f80 0x7fc00000 0 0x7f800000            # 0*inf + QNaN: no IE
check review_gaps fma_res $((0x7fc00000)) 0x1f80 0x7fc00000 0 0x7f800000      # ... result = the QNaN addend
check review_gaps fma_mx $((0x1f81)) 0x1f80 0x7fa00000 0 0x7f800000            # 0*inf + SNaN: IE
check review_gaps fma_mx $((0x1f81)) 0x1f80 0x3f800000 0x80000000 0xff800000   # -0*-inf + 1: IE
check review_gaps fmad_mx $((0x1f80)) 0x1f80 0xfff0000000000000 0 0x7ff8000000000000  # double: no IE
check review_gaps fmad_mx $((0x1f81)) 0x1f80 0xfff0000000000000 0 0x7ff4000000000000  # double SNaN: IE
check_hook review_gaps int3_trap handler 99 "exception 3 at +6 rax=1 rdx=0 mxcsr=1f80 xmm0=0 info=0"
# review RC-3 (x87): FCOMI flags, store DE, FLDENV/FRSTOR/FXRSTOR ES/B
build review_rc3 || fail=1
check review_rc3 fcomi_lt 1
check review_rc3 fucomip_eq $((0x40 | 0x7000))
check review_rc3 fucomi_nan $((0x45))
check review_rc3 fcomip_gt 0
check review_rc3 fcomi_is_unmasked 0                # unmasked #IS: OF SF AF still cleared (RC-3b #1)
check review_rc3 fucomip_snan_unmasked 1           # unmasked #IA: CF kept, OF SF AF cleared
check review_rc3 fstp_m32_den $((0x130))   # denormal ST0, DM unmasked: no DE, UE|PE, +0 stored
check review_rc3 fst_m64_den $((0x130))
check review_rc3 fistp_m32_den $((0x120))  # integer/BCD stores: PE only, 0 stored
check review_rc3 fisttp_m64_den $((0x120))
check review_rc3 fistp_m16_den $((0x120))
check review_rc3 fbstp_den $((0x120))
for f in ldenv_sw rstor_sw fxrstor_sw; do                # ES/B recomputed from flags & ~mask
  check review_rc3 $f $((0x8081)) 0x37E 0x0001   # IE set, IM clear, image ES/B clear -> ES|B set
  check review_rc3 $f $((0x0001)) 0x37F 0x8081   # IE set but masked, image ES/B set -> cleared
  check review_rc3 $f $((0x3820)) 0x37F 0xB8A0   # PE masked, TOP 7 kept, image ES/B dropped
  check review_rc3 $f $((0x8090)) 0x36F 0x0010   # UE unmasked -> ES|B
done
# RC-3 #4: FXSAVE/FXRSTOR and the XSAVE family never check FSW.ES (no #MF); XSAVES/XRSTORS at CPL3 #GP
for f in nomf_xsave nomf_xsave64 nomf_xsaveopt nomf_xsavec nomf_xrstor nomf_xrstor_x87; do
  check review_rc3 $f $((0x8084))
done
check_hook review_rc3 nomf_xsaves handler 99 "exception 13 at +19 rax=7 rdx=0 mxcsr=1f80 xmm0=0 info=0"
check_hook review_rc3 nomf_xrstors handler 99 "exception 13 at +19 rax=7 rdx=0 mxcsr=1f80 xmm0=0 info=0"
# RC-3 #5: compacted XSAVEC / XRSTOR (SDM Operation): MXCSR follows TO_BE_SAVED[1] / TO_BE_RESTORED[1]
check review_rc3 xsavec_rfbm4 $((0xffffffff))                 # RFBM = AVX only: MXCSR not written
check review_rc3 xsavec_hdr 9223372036854775812                 # XSTATE_BV 0 ^ XCOMP_BV (2^63 | 4)
check review_rc3 xsavec_hdr_rest 18446744073709551615         # header bytes 16..63 untouched
check review_rc3 xsavec_mx $((0x200001fa0))                   # MXCSR != 1F80 forces XSTATE_BV[1]
check review_rc3 xsavec_off $((0x40300000055))                # AVX at 576, XMM/MXCSR untouched
check review_rc3 xrstorc $((0x7700001f80)) 4 0x1fc0           # compacted RFBM = 4: MXCSR not loaded
check review_rc3 xrstorc $((0x7700001f80)) 4 0xffffffff       # ... so a reserved-bit image is no #GP
check review_rc3 xrstorc $((0x7700001fc0)) 6 0x1fc0
check review_rc3 xrstorc $((0x1fc0)) 2 0x1fc0
check review_rc3 xrstorc_init $((0x1f80))                     # TO_BE_INITIALIZED[1]: MXCSR := 1F80
check review_rc3 xrstor_std4 $((0x1fc0))                      # standard RFBM = 4 still loads MXCSR
# RC-3 #7: r11 after syscall = final RFLAGS, including the result CF
export RT_SYSCALL=1
check review_rc3 syscall_r11_ok 0 5 6 42
check review_rc3 syscall_r11_err 3 1 2 43
unset RT_SYSCALL
# AES-NI / PCLMULQDQ / SHA-NI known answers (FIPS-197 C.1 + B, FIPS 180-4 SHA-256, bitwise clmul), compiler-
# generated guest code recompiled; the portable C path (default host flags) and the arm64 crypto path.
$x86cc -O2 -maes -mpclmul -msha -mssse3 -msse4.1 -fno-builtin -fno-stack-protector -ffreestanding -nostdlib -Wl,-e,0 \
  -Wl,--no-gc-sections -fPIE -pie "$src/tests/rt/crypto_kat.c" -o crypto_kat.elf && "$recompc" crypto_kat.elf -o crypto_kat.c 2> crypto_kat.err || fail=1
for v in portable arm; do
  fl=""; [[ $v == arm ]] && fl="-march=armv8-a+aes"
  $hostcc -O2 $fl -I"$src/runtime" -I"$src/../shared" "$src/tests/rt/harness_call.c" "$src/tests/guest_loader.c" crypto_kat.c "$src/runtime/recomp_rt.c" \
    "$src/runtime/recomp_simd.c" -lm $hostlibs -o crypto_kat_$v || { fail=1; continue; }
  for f in aes128_fips197 aes128_fips197b sha256_abc clmul_ref; do
    got=$(timeout 60 ./crypto_kat_$v crypto_kat.elf $f 2>&1)
    if [[ $got == 1 ]]; then echo "PASS crypto_kat $v $f"; else echo "FAIL crypto_kat $v $f: '$got'"; fail=1; fi
  done
done
# arm64 crypto-extension helpers == portable helpers on 200k pseudo-random states/keys
if $hostcc -O2 -march=armv8-a+aes -I"$src/runtime" -I"$src/../shared" "$src/tests/rt/crypto_equiv.c" -o crypto_equiv 2> crypto_equiv.err; then
  got=$(./crypto_equiv 200000); if [[ $got == 0 ]]; then echo "PASS crypto_equiv"; else echo "FAIL crypto_equiv: $got mismatches"; fail=1; fi
else echo "FAIL crypto_equiv: build"; cat crypto_equiv.err; fail=1; fi
exit $fail
