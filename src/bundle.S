/* SPDX-License-Identifier: Apache-2.0 */
.section .rodata

.macro asset name, path
.balign 16
.global bundle_\name, bundle_\name\()_end
.hidden bundle_\name, bundle_\name\()_end
bundle_\name:
.incbin "\path"
bundle_\name\()_end:
.endm

asset files, fmanager.elf
asset terminal, shell.elf
asset background, fm_bg.png
asset folder_icon, folder.png
asset terminal_icon, terminal.png
asset xapi, libxapi.so.1
asset native_runtime, libnative-runtime.so.1

.section .note.GNU-stack,"",@progbits
