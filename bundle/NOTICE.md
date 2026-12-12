# XJ380 file manager and terminal

The XJ380 developers authorized distribution of the two application ELF files
and their accompanying images with XJ380Layer. Copyright in these applications
and images belongs to their respective owners. Apache-2.0 covers the
XJ380Layer compatibility implementation.

The x86-64 `fmanager.elf` and `shell.elf` were built from XJ380 XSK2.1
revision `05c6407475e7b87035efac4b425385a4c0de74b3` using its application
build and stripped with GNU strip. The corresponding `fm_bg.png`,
`folder.png` and `terminal.png` are byte-identical to the previous
bundle. `SHA256SUMS` records the distributed file hashes.

The guest applications link against a Rust runtime archive with SHA-256
`2137fa65410bfecc22371769f3557e8f342216254afe67ad72e76117d1446d08`. It
contains Rust `alloc` and `compiler_builtins` under Apache-2.0 OR MIT and
talc under MIT. License texts are in [licenses](licenses). Upstream source
is available from [Rust](https://github.com/rust-lang/rust),
[compiler-builtins](https://github.com/rust-lang/compiler-builtins) and
[talc](https://github.com/SFBdragon/talc/tree/ad7bae44cec09e810d531b558499bef47ca4d17b).
