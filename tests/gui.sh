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
printf '%s\n' 'Partial paints, native PNGs, and fullscreen windows passed'

src=$(dirname "$0")
if command -v xdotool >/dev/null 2>&1; then
    "$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
        -o "$output/tests/native-window.elf" "$src/native-window.c"
    "$xj380" "$output/tests/native-window.elf" >"$xdg/window-ready" &
    window_probe=$!
    for attempt in 1 2 3 4 5 6 7 8 9 10; do
        test ! -s "$xdg/window-ready" || break
        sleep .1
    done
    test -s "$xdg/window-ready"
    window=$(xdotool search --name '^XJ380 native input ABI$')
    xdotool windowfocus "$window" mousemove --window "$window" 81 73 click 1 click 4 key a mousemove 0 0
    wait "$window_probe"
    printf '%s\n' 'Native window state, keyboard focus, evdev keys, pointer buttons and wheel passed'
fi

"$compiler" -nostdlib -static -no-pie -fno-stack-protector -Wl,-Ttext=0x200000 \
    -o "$output/tests/font-setup.elf" "$src/font-setup.c"
"$xj380" "$output/tests/font-setup.elf"
font=$(fc-match -f '%{file}' sans-serif)
test -r "$font"
"$xj380" --import "$font" /system/resources/font/XJ380L.ttf
for test_name in dynamic-text dynamic-paint; do
    "$compiler" -nostdlib -fPIC -pie -ffreestanding -fno-stack-protector \
        -Wl,--dynamic-linker,/system/lib/ld-xj380-x86_64.so.1,-z,now \
        -o "$output/tests/$test_name.elf" "$src/$test_name.c" "$src/../src/native_abi.S" \
        -L"$output/src" -l:libxapi.so.1
    "$xj380" "$output/tests/$test_name.elf"
    printf '%s\n' "$test_name passed"
done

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
