/* SPDX-License-Identifier: Apache-2.0 */
#ifndef XJ_NATIVE_ABI
#define XJ_NATIVE_ABI 1
#endif
.section .note.xj380,"a",@note
.p2align 2
.long 6, 4, 1
.asciz "XJ380"
.p2align 2
.long XJ_NATIVE_ABI
.section .note.GNU-stack,"",@progbits
