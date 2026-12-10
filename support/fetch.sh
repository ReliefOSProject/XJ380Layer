#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu

project=$1
output=$2
mkdir -p "$output/deps"
cd "$output/deps"
tmp=$(mktemp -d "$PWD/.fetch.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if [ ! -f blink/config.h ] && [ ! -f blink/configure ]; then
    commit=7deaf5bf59766e6ac113997f5896bc9e77a2381d
    curl -fLsS --retry 3 "https://codeload.github.com/jart/blink/tar.gz/$commit" -o "$tmp/blink.tar.gz"
    (cd "$tmp" && printf '%s  blink.tar.gz\n' 2a1228298402b1e9906b507cfefe641fc2cfc1c6031b7bfed980bf3aee15d78c | sha256sum -c)
    mkdir "$tmp/blink"
    tar -xf "$tmp/blink.tar.gz" -C "$tmp/blink" --strip-components=1
    mv -T "$tmp/blink" blink
fi

if [ ! -d kbuild ]; then
    mkdir "$tmp/kbuild"
    (
        cd "$tmp/kbuild"
        while read -r hash path; do
            mkdir -p "${path%/*}"
            curl -fLsS --retry 3 "https://cdn.jsdelivr.net/gh/torvalds/linux@v6.12/$path" -o "$path"
        done < "$project/support/kbuild.sha256"
        sha256sum -c "$project/support/kbuild.sha256"
    )
    mv -T "$tmp/kbuild" kbuild
fi
