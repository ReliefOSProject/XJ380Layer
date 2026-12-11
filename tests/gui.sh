#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu

output=$1
compiler=$2
mkdir -p "$output/tests"
xdg=$(mktemp -d "$output/tests/.xdg.XXXXXXXX")
trap 'rm -rf "$xdg"' EXIT HUP INT TERM
export XDG_DATA_HOME=$xdg
for test_name in paint clipboard; do
    "$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
        -o "$output/tests/$test_name.elf" "$(dirname "$0")/$test_name.c"
done

xj380=$output/src/xj380
"$xj380" "$output/tests/paint.elf"
printf '%s\n' 'Partial paint commits preserve untouched window pixels and native PNG drawing'
probe=$output/tests/clipboard.elf
"$xj380" "$probe"
printf '%s' 'from host!' | xsel --clipboard --input
"$xj380" "$probe" default
"$xj380" --host-clipboard "$probe" in

ready=$xdg/ready
"$xj380" --host-clipboard "$probe" out >"$ready" &
owner=$!
for attempt in 1 2 3 4 5 6 7 8 9 10; do
    test ! -s "$ready" || break
    sleep .1
done
test -s "$ready"
test "$(xsel --clipboard --output)" = 'from XJ380'
wait "$owner"
printf '%s\n' 'Clipboard snapshots, move claims, UTF-8 selection and opt-in X11 text passed'
