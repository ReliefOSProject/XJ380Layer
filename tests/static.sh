#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu

output=$1
compiler=$2
src=$(dirname "$0")
mkdir -p "$output/tests"
xdg=$(mktemp -d "$output/tests/.xdg.XXXXXXXX")
trap 'rm -rf "$xdg"' EXIT HUP INT TERM
export XDG_DATA_HOME=$xdg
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

"$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/static-tls.elf" "$src/static-tls.c"
"$output/src/xj380" "$output/tests/static-tls.elf"
printf '%s\n' 'Static local-exec TLS initialized data, BSS and alignment passed'

"$compiler" -D_GNU_SOURCE -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/native-threads.elf" "$src/native-threads.c"
timeout 15 "$output/src/xj380" "$output/tests/native-threads.elf"
printf '%s\n' 'Native clone, TLS, GS, futexes, thread signals and exit TID clearing passed'

"$compiler" -nostdlib -static -no-pie -Wl,-Ttext=0x200000 -o "$output/tests/volume.elf" "$src/volume.S"
runners=
for run in 1 2 3 4 5 6 7 8 9 10 11 12; do
    "$output/src/xj380" "$output/tests/volume.elf" w &
    runners="$runners $!"
done
for runner in $runners; do
    wait "$runner"
done
"$output/src/xj380" "$output/tests/volume.elf" r
test -s "$xdg/xj380layer/volume.sqlite3"
printf '%s\n' 'Concurrent append and restart persistence passed'

"$compiler" -D_GNU_SOURCE -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/file-times.elf" "$src/file-times.c"
"$output/src/xj380" "$output/tests/file-times.elf"
"$output/src/xj380" "$output/tests/file-times.elf" read
printf '%s\n' 'File timestamps persisted across launches with nanosecond precision'

"$compiler" -D_GNU_SOURCE -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/memfd.elf" "$src/memfd.c"
"$output/src/xj380" "$output/tests/memfd.elf"
printf '%s\n' 'Memory files, shared mappings, seals and volume allocation passed'

for hash_style in both gnu; do
    fixture=$output/tests/dynamic-files-$hash_style.elf
    "$compiler" -D_GNU_SOURCE -nostdlib -fPIE -pie -ffreestanding -fno-stack-protector \
        "-Wl,--dynamic-linker,/system/lib/ld-xj380-x86_64.so.1,--hash-style=$hash_style,-z,now" \
        -o "$fixture" "$src/dynamic-files.c" "$src/../src/native_abi.S" \
        -L"$output/src" -l:libxapi.so.1
    "$output/src/xj380" "$fixture"
done
printf '%s\n' 'Dynamic file operations, POSIX umask and XAPI mount queries passed with both hash styles'

"$compiler" -nostdlib -fPIC -pie -ffreestanding -fno-stack-protector \
    -Wl,--dynamic-linker,/system/lib/ld-xj380-x86_64.so.1,-z,now \
    -o "$output/tests/dynamic-stdio.elf" "$src/dynamic-stdio.c" "$src/../src/native_abi.S" \
    -L"$output/src" -l:libxapi.so.1
text=$(printf 'input\n' | "$output/src/xj380" "$output/tests/dynamic-stdio.elf" \
    2>"$xdg/stdio-stderr")
test "$text" = 'stdio 42'
test "$(cat "$xdg/stdio-stderr")" = 'stderr'
printf '%s\n' 'Dynamic XAPI standard streams, formatted output, seeking and append passed'

"$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/process.elf" "$src/process.c"
"$output/src/xj380" --import "$output/tests/process.elf" /user/process.elf
"$output/src/xj380" --guest /user/process.elf
"$output/src/xj380" --guest /user/process.elf waitid
"$output/src/xj380" --guest /user/process.elf terminal
printf '%s\n' 'Fork, exec, vfork, spawn, wait and inherited descriptor state passed'
printf '%s\n' 'Terminal spawned a guest ELF with bidirectional PTY stdio'

"$output/src/xj380" --guest /user/process.elf language 0
"$output/src/xj380" --env LANG=ja_JP.UTF-8 --guest /user/process.elf language 4
"$output/src/xj380" --env LANG=en_US --env LC_MESSAGES=zh_TW.UTF-8 --guest /user/process.elf language 3
"$output/src/xj380" --env LANG=en_US --env LC_ALL=de_DE --guest /user/process.elf language 6
printf '%s\n' 'Native UI language follows the guest locale'

printf 'LAYER=system\nLITERAL="$(true) # UTF-8"\n' > "$xdg/system.env"
printf '\357\273\277# Account variables\r\nexport LAYER = "account" # override\r\nEMPTY=\r\n' > "$xdg/user.env"
"$output/src/xj380" --import "$xdg/system.env" /system/system.env
"$output/src/xj380" --import "$xdg/user.env" /users/guest/user.env
"$output/src/xj380" --env LAYER=command --guest /user/process.elf environment 2>"$xdg/reload.log"
grep -F '/users/guest/user.env: Invalid argument' "$xdg/reload.log"
printf '%s\n' 'Packed environment, reload rollback, launch overrides and inheritance passed'

"$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/network.elf" "$src/network.c"
"$output/src/xj380" "$output/tests/network.elf"
"$output/src/xj380" --offline "$output/tests/network.elf" offline
printf '%s\n' 'TCP, UDP, socket flags, DNS, offline mode, select and ppoll passed'

"$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/xnet.elf" "$src/xnet.c"
timeout 15 "$output/src/xj380" "$output/tests/xnet.elf"
"$output/src/xj380" --offline "$output/tests/xnet.elf" offline
printf '%s\n' 'Native XNet handles, TCP, IPv4/IPv6 UDP, 256 KiB transfers, readiness and cancellation passed'

"$compiler" -nostdlib -fPIC -pie -ffreestanding -fno-stack-protector \
    -Wl,--dynamic-linker,/system/lib/ld-xj380-x86_64.so.1,-z,now \
    -o "$output/tests/dynamic-xnet.elf" "$src/dynamic-xnet.c" "$src/../src/native_abi.S" \
    -L"$output/src" -l:libxapi.so.1
"$output/src/xj380" "$output/tests/dynamic-xnet.elf"
printf '%s\n' 'Dynamic XNet exports, address conversion, and unavailable Wi-Fi reporting passed'
