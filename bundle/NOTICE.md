# XJ380 file manager and terminal

The XJ380 developers authorized distribution of the two application ELF files
and their accompanying images with XJ380Layer. Copyright in these applications
and images belongs to their respective owners. Apache-2.0 covers the
XJ380Layer compatibility implementation.

The original x86-64 `fmanager.elf` and `shell.elf` were built from XJ380
revision `76381caa8e9c639bb0dcb8f7852f3f61e276653a` using its application
build and stripped with GNU strip. `fm_bg.png`, `folder.png` and
`terminal.png` are from the same revision. `SHA256SUMS` records the
distributed file hashes.

The guest applications link against a Rust runtime archive with SHA-256
`2137fa65410bfecc22371769f3557e8f342216254afe67ad72e76117d1446d08`. It
contains Rust `alloc` and `compiler_builtins` under Apache-2.0 OR MIT and
talc under MIT. License texts are in [licenses](licenses). Upstream source
is available from [Rust](https://github.com/rust-lang/rust),
[compiler-builtins](https://github.com/rust-lang/compiler-builtins) and
[talc](https://github.com/SFBdragon/talc/tree/ad7bae44cec09e810d531b558499bef47ca4d17b).
