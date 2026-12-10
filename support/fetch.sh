#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu

project=$1
output=$2
blink_commit=7deaf5bf59766e6ac113997f5896bc9e77a2381d
blink_hash=2a1228298402b1e9906b507cfefe641fc2cfc1c6031b7bfed980bf3aee15d78c
verify_blink() {
    printf '%s  blink.tar.gz\n' "$blink_hash" | sha256sum -c
}
if [ "${3-}" = --verify-only ]; then
    cd "$output/deps"
    verify_blink
    test -f blink/configure
    cd kbuild
    sha256sum -c "$project/support/kbuild.sha256"
    exit
fi

mkdir -p "$output/deps"
cd "$output/deps"
tmp=$(mktemp -d "$PWD/.fetch.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

if [ ! -f blink.tar.gz ]; then
    curl -fLsS --retry 3 "https://codeload.github.com/jart/blink/tar.gz/$blink_commit" -o "$tmp/blink.tar.gz"
    (cd "$tmp" && verify_blink)
    mv "$tmp/blink.tar.gz" blink.tar.gz
else
    verify_blink
fi
if [ ! -f blink/configure ]; then
    mkdir "$tmp/blink"
    tar -xf blink.tar.gz -C "$tmp/blink" --strip-components=1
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
