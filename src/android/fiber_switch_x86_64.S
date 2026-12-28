// SPDX-License-Identifier: GPL-2.0-or-later
// void PspcFiberSwitch(FiberContext *from, FiberContext *to)
// Saves the SysV callee-saved registers, then restores the target's.
.text
.global PspcFiberSwitch
.type PspcFiberSwitch,@function
PspcFiberSwitch:
    movq %rbx, 0(%rdi)
    movq %rbp, 8(%rdi)
    movq %r12, 16(%rdi)
    movq %r13, 24(%rdi)
    movq %r14, 32(%rdi)
    movq %r15, 40(%rdi)
    leaq 8(%rsp), %rax
    movq %rax, 48(%rdi)
    movq (%rsp), %rax
    movq %rax, 56(%rdi)

    movq 0(%rsi), %rbx
    movq 8(%rsi), %rbp
    movq 16(%rsi), %r12
    movq 24(%rsi), %r13
    movq 32(%rsi), %r14
    movq 40(%rsi), %r15
    movq 48(%rsi), %rsp
    movq 56(%rsi), %rax
    jmp *%rax
.size PspcFiberSwitch, .-PspcFiberSwitch
.section .note.GNU-stack,"",%progbits
