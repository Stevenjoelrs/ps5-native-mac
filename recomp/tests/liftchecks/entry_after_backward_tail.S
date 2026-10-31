# EXPECT: exit 0, ""
# A backward edge can make a reachable block sort below the declared function
# entry. The generated function must jump to its entry label before any map
# ordered block, then follow the guest edge to the lower block.
# EXPECT-C: goto L_[0-9a-f]+;
.intel_syntax noprefix
.text
.p2align 4
shared_tail:
  mov eax, 7
  ret
.globl fn
fn:
  mov eax, 3
  jmp shared_tail
