/* SPDX-License-Identifier: Apache-2.0 */
#define XJ_NATIVE_ABI 3
#include "native_abi.S"

.text
.macro thread_call name, number
.global \name
.type \name, @function
\name:
    mov $\number, %eax
    syscall
    ret
.size \name, .-\name
.endm

thread_call xj_thread_create, 0xfffff003
thread_call xj_thread_join, 0xfffff004
