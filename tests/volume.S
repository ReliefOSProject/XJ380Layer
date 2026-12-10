/* SPDX-License-Identifier: Apache-2.0 */
.global _start
.text
_start:
    mov 8(%rsi), %r14
    movb (%r14), %r14b
    movzbl %r14b, %r14d
    mov $2, %eax
    lea path(%rip), %rdi
    xor %esi, %esi
    cmp $'r', %r14b
    je open_file
    mov $1089, %esi   /* O_WRONLY | O_CREAT | O_APPEND */
open_file:
    mov $420, %edx
    syscall
    cmp $0, %rax
    jl fail
    mov %eax, %edi
    lea byte(%rip), %rsi
    mov $1, %edx
    cmp $'r', %r14b
    jne append
    xor %r15d, %r15d
next_byte:
    xor %eax, %eax
    syscall
    test %rax, %rax
    je at_eof
    cmp $1, %rax
    jne fail
    cmpb $'X', (%rsi)
    jne fail
    inc %r15d
    jmp next_byte
at_eof:
    cmp $12, %r15d
    jne fail
    jmp success
append:
    mov $1, %eax
    syscall
    cmp $1, %rax
    jne fail
success:
    xor %edi, %edi
    jmp exit
fail:
    mov $1, %edi
exit:
    mov $60, %eax
    syscall
.section .rodata
path:
    .asciz "/user/concurrent.txt"
.data
byte:
    .byte 'X'
.section .note.GNU-stack,"",@progbits
