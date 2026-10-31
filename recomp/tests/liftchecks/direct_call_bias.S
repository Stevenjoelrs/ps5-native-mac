# EXPECT: exit 0, ""
# Direct calls and direct tail jumps re-publish the caller's module bias before entering the callee,
# so a context left naming another module by an indirect tail transfer is never inherited.
# EXPECT-C: c->module_load_bias = rb; c->module_load_bias_valid = 1;\n?
# EXPECT-C: RECOMP_TAIL\(f_[0-9a-f]+\(c\)\)
.intel_syntax noprefix
.text
.globl f
f:
  call g
  jmp g
.globl g
g:
  mov eax, 1
  ret
