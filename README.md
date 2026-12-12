# XJ380Layer

XJ380Layer runs native x86-64 XJ380 ELF applications on ReliefOS and x86-64
Linux. It uses the [ISC-licensed Blink emulator](https://github.com/jart/blink)
for guest CPU execution, an independent XJ380 syscall implementation, and an
XAPI runtime built for the guest ABI. The compatibility code is licensed under
[Apache-2.0](LICENSE).

## Install and run

Select **Install XJ380Layer** in ReliefOS Installer, or install the package
from a signed RPR repository that contains it. The Installer option is
unchecked by default.

```sh
sudo pacman -S reliefos-xj380layer
xj380 ./application.elf "an argument" ""
xj380-gui
```

The FLTK launcher accepts an ELF path, guest working directory, arguments,
and guest environment variables. Enter one argument or `NAME=VALUE` per line.
Choose **Read from the guest volume** to browse volume paths. **Run** starts
another job while existing jobs keep running. The launcher shows each job's
output and exit status. The **File Manager** and **Terminal** buttons start
the original XJ380 applications supplied in the package. See the
[bundle notice](bundle/NOTICE.md) for their provenance and license terms.
When opening an existing volume, the updated bundle replaces copies that
still match the previously shipped binaries. Applications you replaced
yourself keep their current contents.

## Persistent volume

Each host user has a SQLite-backed virtual filesystem at
`${XDG_DATA_HOME:-$HOME/.local/share}/xj380layer/volume.sqlite3`. Programs
running under the same user and data directory share the volume. Guest paths
resolve inside it. Package removal leaves the volume in the user's data
directory. The XJ380 file manager's mount list shows the SQLite volume at
`/`. The native photo album uses `/users/guest/picture`. Its read, write and
delete permission requests apply to that volume's guest account.

```sh
xj380 --import ./application.elf /user/application.elf
xj380 --guest --cwd /user --env LANG=zh_CN.UTF-8 /user/application.elf "a value"
xj380 --export /user/report.txt ./report.txt
xj380 --guest /apps/system/fmanager/fmanager.elf
xj380 --guest /apps/system/shell/shell.elf
```

Import copies a host file to a path whose parent directory already exists in
the guest volume. Export creates a new host file. Guest environment defaults
are read from `/system/system.env` and `/users/guest/user.env`. The second
file overrides the first, and `--env` overrides the launch environment.
XAPI applications obtain their session language from `LC_ALL`, `LC_MESSAGES`,
or `LANG` in that order. The default is Simplified Chinese. Add `--offline` to
disable guest network access, or `--host-clipboard` to opt into X11 clipboard
text sharing.

XAPI TTF font calls read the requested named font from
`/system/resources/font` in the guest volume. Create that directory in the
guest, then import the font file under its XJ380 name, for example
`XJ380L.ttf`.

## Run a batch

Pass a JSON array of up to 64 jobs to `xj380 --batch jobs.json`. Each job
requires `program`. The optional fields are `args`, `env`, `cwd`, `guest`,
`offline`, and `host_clipboard`. Jobs start concurrently, with stdin connected
to `/dev/null`. The launcher reports each exit status and returns the first
nonzero status in job order.

```json
[
  {"program": "/user/application.elf", "guest": true, "args": ["input file", ""], "cwd": "/user"},
  {"program": "./other.elf", "env": ["LANG=zh_CN.UTF-8"], "offline": true}
]
```

## Compatibility

- Native static ELF, PIE and dynamically linked ELF for the XJ380 interpreter
  ABI. The built-in guest libraries provide XAPI and native runtime symbols.
  Import extra native shared libraries under `/system/lib` when required.
- File and directory operations, POSIX directory streams, XAPI standard
  I/O streams and formatted output, descriptor I/O,
  process creation and waiting, shared-address-space `clone` threads, TLS,
  GS base, in-process futex waits and wakes, signal waits, `ppoll`, clocks,
  POSIX `umask`, and shared memory-file mappings.
- POSIX networking and native XNet v1 for IPv4 and IPv6 TCP and UDP, asynchronous
  DNS, cancellation, and read-only interface queries. XNet handles are scoped
  to each guest image.
- X11 windows, raster and SVG drawing, built-in XAPI fonts with text metrics
  and caret positioning, controls, Paint checkpoints and checkboxes, client-decorated
  windows, native keyboard and pointer events, native file dialogs,
  XIM, clipboard, animations, notifications, display size queries, and ALSA PCM
  playback.
- XAPI TTF font handles load `XJ380F.ttf`, `XJ380C.ttf`, `XJ380L.ttf`, and
  `XJ380B.ttf` from `/system/resources/font` in the persistent guest volume.
  Font metrics, drawing, caret queries, and unload use the host's Pango and
  Fontconfig libraries.
- The application set and individual XAPI families have different coverage.
  XJ380 account elevation, protected screen capture, system administration,
  and global XJ380 IME engines remain outside the current implementation.
  XAPI features that rely on additional guest resources require those files
  in the volume.

Set `XJ380_TRACE=1` to log guest syscall numbers and return values. For a
compatibility report, include the application revision, how it was launched,
and the failing operation or syscall.

See [XSK2.1 compatibility](docs/xsk21.md) for covered interfaces, backend
requirements and remaining gaps from that update.

## Build

Use a Linux x86-64 host with C and C++17 compilers, GNU Make, pkg-config,
curl, tar, and coreutils. Install development headers for FLTK, SQLite, X11,
Cairo, Pango, GdkPixbuf, GLib/GIO, json-c, librsvg (2.52 or newer), libpng,
Fontconfig, and ALSA.
The build uses the Linux 6.12 directory Kbuild rules and fixdep. The
`check-gui` target also needs Xvfb, xauth, and xsel. Install xdotool to include
the native input event regression.

```sh
make O=out fetch
make O=out -j4 check check-gui
out/src/xj380 /path/to/application.elf "an argument"
make O=out DESTDIR=/path/to/staging install
```
