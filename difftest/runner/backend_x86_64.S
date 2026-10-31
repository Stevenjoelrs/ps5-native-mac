/* backend_x86_64.S — native x86-64 execution trampolines for the difftest
 * reference backend. Thread-safe: all scratch lives in TLS (local-exec,
 * static link), so no general-purpose register is needed to save state.
 *
 *   void dt_x86_enter(const dt_state *st, const void *fximage, uint64_t target)
 *     Saves host callee-saved registers, loads x87+MXCSR via FXRSTOR from
 *     fximage, YMM0-15, RFLAGS and all 16 GPRs from *st, then jumps to target.
 *   dt_exit:
 *     Every snippet ends with "jmp dt_exit". Stores all GPRs, RFLAGS, FXSAVE
 *     image and YMM0-15 into TLS, restores host state, returns from
 *     dt_x86_enter.
 */
    .intel_syntax noprefix
    .text

    .equ ST_RFLAGS, 0x80
    .equ ST_YMM,    0x120

    .globl dt_x86_enter
    .type  dt_x86_enter, @function
dt_x86_enter:
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov  qword ptr fs:[dt_tls_hostrsp@tpoff], rsp
    mov  qword ptr fs:[dt_tls_target@tpoff], rdx
    fxrstor64 [rsi]
    vmovdqu ymm0,  [rdi + ST_YMM + 32*0]
    vmovdqu ymm1,  [rdi + ST_YMM + 32*1]
    vmovdqu ymm2,  [rdi + ST_YMM + 32*2]
    vmovdqu ymm3,  [rdi + ST_YMM + 32*3]
    vmovdqu ymm4,  [rdi + ST_YMM + 32*4]
    vmovdqu ymm5,  [rdi + ST_YMM + 32*5]
    vmovdqu ymm6,  [rdi + ST_YMM + 32*6]
    vmovdqu ymm7,  [rdi + ST_YMM + 32*7]
    vmovdqu ymm8,  [rdi + ST_YMM + 32*8]
    vmovdqu ymm9,  [rdi + ST_YMM + 32*9]
    vmovdqu ymm10, [rdi + ST_YMM + 32*10]
    vmovdqu ymm11, [rdi + ST_YMM + 32*11]
    vmovdqu ymm12, [rdi + ST_YMM + 32*12]
    vmovdqu ymm13, [rdi + ST_YMM + 32*13]
    vmovdqu ymm14, [rdi + ST_YMM + 32*14]
    vmovdqu ymm15, [rdi + ST_YMM + 32*15]
    push qword ptr [rdi + ST_RFLAGS]
    popfq                                   /* flags now guest; MOVs below keep them */
    mov  rax, [rdi + 8*0]
    mov  rcx, [rdi + 8*1]
    mov  rdx, [rdi + 8*2]
    mov  rbx, [rdi + 8*3]
    mov  rsp, [rdi + 8*4]
    mov  rbp, [rdi + 8*5]
    mov  rsi, [rdi + 8*6]
    mov  r8,  [rdi + 8*8]
    mov  r9,  [rdi + 8*9]
    mov  r10, [rdi + 8*10]
    mov  r11, [rdi + 8*11]
    mov  r12, [rdi + 8*12]
    mov  r13, [rdi + 8*13]
    mov  r14, [rdi + 8*14]
    mov  r15, [rdi + 8*15]
    mov  rdi, [rdi + 8*7]
    jmp  qword ptr fs:[dt_tls_target@tpoff]
    .size dt_x86_enter, .-dt_x86_enter

    .globl dt_exit
    .type  dt_exit, @function
dt_exit:
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*0],  rax
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*1],  rcx
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*2],  rdx
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*3],  rbx
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*4],  rsp
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*5],  rbp
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*6],  rsi
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*7],  rdi
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*8],  r8
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*9],  r9
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*10], r10
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*11], r11
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*12], r12
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*13], r13
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*14], r14
    mov  qword ptr fs:[dt_tls_out@tpoff + 8*15], r15
    mov  rsp, qword ptr fs:0                /* thread pointer (TCB self) */
    lea  rsp, [rsp + dt_tls_stack@tpoff + 4096]
    pushfq
    pop  rax
    mov  qword ptr fs:[dt_tls_out@tpoff + ST_RFLAGS], rax
    fxsave64 fs:[dt_tls_fx@tpoff]
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*0],  ymm0
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*1],  ymm1
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*2],  ymm2
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*3],  ymm3
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*4],  ymm4
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*5],  ymm5
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*6],  ymm6
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*7],  ymm7
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*8],  ymm8
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*9],  ymm9
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*10], ymm10
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*11], ymm11
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*12], ymm12
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*13], ymm13
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*14], ymm14
    vmovdqu fs:[dt_tls_out@tpoff + ST_YMM + 32*15], ymm15
    vzeroupper
    fninit
    push 0x1F80
    ldmxcsr [rsp]
    add  rsp, 8
    cld
    mov  rsp, qword ptr fs:[dt_tls_hostrsp@tpoff]
    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbp
    pop  rbx
    ret
    .size dt_exit, .-dt_exit

    .section .note.GNU-stack,"",@progbits
