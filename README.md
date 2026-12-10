# XJ380Layer

XJ380Layer is a userspace loader for native x86-64 XJ380 applications on Linux.
The compatibility code is licensed under [Apache-2.0](LICENSE). It uses the
[ISC-licensed Blink CPU emulator](https://github.com/jart/blink) with guest
address translation and a separate XJ380 syscall dispatcher.

```sh
make O=out fetch
make O=out -j
make O=out check
out/src/xj380 /path/to/application.elf "an argument"
```

The build needs a C compiler, GNU Make, curl, tar, and coreutils. Use
`make O=out DESTDIR=/path/to/staging install` to stage the executable and
licenses. The build uses Linux 6.12's directory Kbuild rules and fixdep.

The current implementation loads fixed-address static ELF executables and
supports standard input, output, and exit. `XJ380_TRACE=1` logs syscall
numbers and results.

Each Linux user has a persistent volume at
`${XDG_DATA_HOME:-$HOME/.local/share}/xj380layer/volume.sqlite3`. Concurrent
processes share the same volume. Guest paths resolve inside that database.
The syscall dispatcher also provides private guest mappings, standard
descriptors, directory enumeration and XAPI file operations.
