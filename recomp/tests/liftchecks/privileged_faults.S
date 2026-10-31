# EXPECT: exit 0, ""
# Privileged user-mode instructions are precise guest #GP faults and terminate
# CFG exploration.  The generated C must keep the fault visible rather than
# silently treating them as no-ops or reporting them as unlifted.
# EXPECT-C: recomp_raise\(c, RECOMP_EXC_GP
# EXPECT-NOT-ERR: unlifted instruction
.intel_syntax noprefix
.text
.globl priv_cli
priv_cli:
  cli
  mov eax, 1
  ret

.globl priv_sti
priv_sti:
  sti
  mov eax, 2
  ret

.globl priv_in
priv_in:
  in al, dx
  ret

.globl priv_out
priv_out:
  out dx, al
  ret

.globl priv_ins
priv_ins:
  insb byte ptr [rdi], dx
  ret

.globl priv_outs
priv_outs:
  outsb dx, byte ptr [rsi]
  ret

.globl priv_iret
priv_iret:
  iretd

.globl priv_retf
priv_retf:
  retf
