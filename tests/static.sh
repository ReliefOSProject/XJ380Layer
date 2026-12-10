#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu

output=$1
compiler=$2
src=$(dirname "$0")
mkdir -p "$output/tests"
"$compiler" -nostdlib -static -no-pie -Wl,-Ttext=0x200000 -o "$output/tests/entry.elf" "$src/entry.S"
status=0
text=$("$output/src/xj380" "$output/tests/entry.elf" '' ' "literal"' ) || status=$?
test "$status" = 23
test "$text" = 'XJ380 ELF entry'

printf '\177ELF' > "$output/tests/truncated.elf"
status=0
"$output/src/xj380" "$output/tests/truncated.elf" 2>"$output/tests/truncated.log" || status=$?
test "$status" = 126
printf '%s\n' 'Static ELF, entry vectors, high syscall bits, and malformed ELF passed'
