// SPDX-License-Identifier: Apache-2.0
#include "elf.h"
#include "gui.h"
#include "clipboard.h"
#include "xnet_abi.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "blink/endian.h"
#include "blink/flags.h"
#include "blink/machine.h"

extern struct guest *current_guest;

static int64_t dispatch(struct guest *guest, uint64_t number, const uint64_t args[6])
{
    int64_t result = file_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = xapi_file_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = memory_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = gui_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = system_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = process_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = terminal_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = network_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = thread_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    result = guest_signal_call(guest, number, args);
    if (result != XJ_UNHANDLED)
        return result;
    switch (number) {
    case 7448: case 7449: case 7472:
        return task_call(guest, number, args);
    case 7492:
        return clipboard_call(guest, args);
    case 7495:
        return audio_call(guest, args);
    case 7503:
        return xnet_call(guest, args[0]);
    case XJ_NET_ADDRESS:
        return xnet_address_call(guest, args);
    case XJ_RTLD_FINI:
        return guest->active_thread ? -EINVAL : rtld_finish(guest);
    case 60:
    case 231:
        guest_exit(guest, (int)args[0]);
    default:
        return -ENOSYS;
    }
}

void __wrap_OpSyscall(P)
{
    (void)rde;
    (void)disp;
    (void)uimm0;
    uint64_t number = Get64(m->ax);
    const uint64_t args[] = {Get64(m->di), Get64(m->si), Get64(m->dx),
                             Get64(m->r10), Get64(m->r8), Get64(m->r9)};
    Put64(m->cx, m->ip);
    Put64(m->r11, ExportFlags(m->flags));
    int64_t result = dispatch(current_guest, number, args);
    if (current_guest->trace)
        fprintf(stderr, "xj380: syscall %" PRIu64 " -> %" PRId64 "\n", number, result);
    Put64(m->ax, result);
    guest_signals_poll(current_guest);
}
