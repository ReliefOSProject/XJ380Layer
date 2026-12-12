# XSK2.1 compatibility

The bundled file manager and terminal were refreshed from XSK2.1. Their
revision and checksums are in the [bundle notice](../bundle/NOTICE.md).
On first open, the volume updates matching factory copies. Existing
documents and locally replaced application files keep their contents.

| Area | Behavior in XJ380Layer |
| --- | --- |
| Process and loader | Native ELF, `RunEnv` with a working directory, `waitid`, resource accounting and process priority. GS base is inherited by clone and fork and cleared by exec. |
| Descriptor and memory I/O | `ppoll` with guest signal masks and timeout writeback, anonymous memory files, file seals, shared mappings, `msync` and `fallocate`. Persistent files use the virtual volume. |
| Signal waits | Native masks use bit positions equal to the signal number, with signals 1 through 31. Signals directed at local guest threads coalesce. The signal number is available from a synchronous wait. Linux real-time payload queues and Linux signal frames require a separate Linux guest ABI. |
| Paint and controls | Alpha bitmap composition, scene and wallpaper checkpoints, and checkbox state through XAPI Paint. |
| Windows | Native input messages 21 through 27 and client decoration on X11. Managed fullscreen, maximize, activation and gesture-based move or resize depend on the host window manager's EWMH support. Pointer lock and GPU image import report unavailable. |
| XNet | V1 TCP and UDP, IPv4 and IPv6, 256 KiB per I/O request, cancellation, DNS with one result, and socket readiness and options. The interface named `host` represents the routes available to the layer's sockets. The host resolver handles DNS. Interface configuration, network change watches and native Wi-Fi operations report unavailable. |
| Storage | XAPI mount enumeration and mount metadata expose the persistent SQLite root. Physical disk enumeration, formatting, partition changes and host mounts are outside the guest filesystem. |
| System services | Host power control, the XJ380 Dock and its global configuration, and system account or driver management require services outside this layer. |
| Linux compatibility | XSK2.1's Firefox ESR profile uses a Linux interpreter, Linux namespaces, seccomp and Xwayland. The layer loads the XJ380 native interpreter ABI. That Linux guest profile and Linux `ptrace` are unavailable. |

Use `--offline` to disable guest TCP, UDP and DNS. An XNet resolver can report
its timeout or cancellation while a host DNS lookup finishes in the background.
Guest processes launched independently can run concurrently and share the
same persistent volume. Guest threads are scheduled cooperatively.

`make O=out check check-gui` exercises the syscall, XAPI and desktop paths.
In an X11 session, the launcher can start the two bundled applications
concurrently from the **File Manager** and **Terminal** buttons.
