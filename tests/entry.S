/* SPDX-License-Identifier: Apache-2.0 */
.global _start
.text
_start:
    cmp $3, %rdi
    jne fail
    mov 8(%rsi), %r12
    cmpb $0, (%r12)
    jne fail
    mov 16(%rsi), %r12
    cmpb $32, (%r12)
    jne fail
    mov (%rdx), %r12
    cmpb $'P', (%r12)
    jne fail
    movabs $0x100000001, %rax
    syscall
    cmp $-38, %rax
    jne fail
    mov $1, %eax
    mov $1, %edi
    lea message(%rip), %rsi
    mov $message_end-message, %edx
    syscall
    cmp $message_end-message, %rax
    jne fail
    mov $60, %eax
    mov $23, %edi
    syscall
fail:
    mov $60, %eax
    mov $1, %edi
    syscall
.section .rodata
message:
    .ascii "XJ380 ELF entry"
message_end:
.section .note.GNU-stack,"",@progbits
