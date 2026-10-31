# EXPECT: exit 0, ""
# 66-prefixed push/pop move rsp by 2 and store/load 2 bytes (not 8).
# EXPECT-C: rsp -= 2; S?WR16\(rsp
# EXPECT-C: S?RD16\(rsp\); rsp \+= 2;
.intel_syntax noprefix
.text
.globl p16
p16:
  push ax
  pop cx
  ret
