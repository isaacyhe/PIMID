/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pimid_omp_pe_invoke.S: calls fn(args[0], ..., args[n-1]) with every argument pointer-sized (x86-64 System V):
 * the first six in registers, the rest on the stack. Used by the PE runtime to start a target region's outlined
 * function and its teams and parallel regions. args has at least six readable entries.
 *
 *   void __pimid_omp_invoke(void *fn, long n, void *const *args);
 */
    .text
    .globl  __pimid_omp_invoke
    .hidden __pimid_omp_invoke
    .type   __pimid_omp_invoke, @function
    .p2align 4
__pimid_omp_invoke:
    pushq   %rbp
    movq    %rsp, %rbp
    pushq   %rbx
    pushq   %r12                    /* the stack is 16-byte aligned here */
    movq    %rdi, %r11              /* fn */
    movq    %rsi, %r12              /* n */
    movq    %rdx, %rbx              /* args */
    movq    %r12, %rax
    subq    $6, %rax                /* arguments on the stack */
    jle     2f
    testq   $1, %rax                /* keep the stack 16-byte aligned at the call */
    jz      1f
    subq    $8, %rsp
1:  leaq    -1(%r12), %rcx          /* push args[n-1] .. args[6] */
3:  pushq   (%rbx,%rcx,8)
    decq    %rcx
    cmpq    $6, %rcx
    jge     3b
2:  movq    0(%rbx), %rdi
    movq    8(%rbx), %rsi
    movq    16(%rbx), %rdx
    movq    24(%rbx), %rcx
    movq    32(%rbx), %r8
    movq    40(%rbx), %r9
    xorl    %eax, %eax              /* no vector registers (variadic callees) */
    call    *%r11
    leaq    -16(%rbp), %rsp
    popq    %r12
    popq    %rbx
    popq    %rbp
    ret
    .size   __pimid_omp_invoke, .-__pimid_omp_invoke
    .section .note.GNU-stack,"",@progbits
