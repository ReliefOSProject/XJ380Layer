// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "blink/endian.h"
#include "blink/machine.h"

struct saved_signal {
    struct saved_signal *next;
    struct Machine *cpu;
    uint64_t stack, ip, mask;
    uint32_t flags, mxcsr, alt_flags;
    struct MachineFpu fpu;
    unsigned char registers[sizeof(((struct Machine *)0)->beg)];
    unsigned char xmm[sizeof(((struct Machine *)0)->xmm)];
};

static _Atomic uint32_t incoming;
static const uint64_t unmaskable = (UINT64_C(1) << SIGKILL) | (UINT64_C(1) << SIGSTOP);

static void receive_signal(int signum, siginfo_t *info, void *context)
{
    (void)context;
    switch (signum) {
    case SIGILL: case SIGBUS: case SIGSEGV: case SIGFPE: case SIGTRAP: case SIGSYS:
        if (info->si_code > 0)
            _exit(128 + signum);
        break;
    default:
        break;
    }
    atomic_fetch_or_explicit(&incoming, UINT32_C(1) << signum, memory_order_relaxed);
}

void guest_signals_start(void)
{
    struct sigaction action = {.sa_sigaction = receive_signal, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    for (int signum = 1; signum < XJ_SIGNAL_COUNT; signum++) {
        if (signum != SIGKILL && signum != SIGSTOP && signum != SIGPIPE)
            sigaction(signum, &action, NULL);
    }
}

void guest_signals_fork(struct guest *guest)
{
    atomic_store_explicit(&incoming, 0, memory_order_relaxed);
    guest->cpu->signals = 0;
}

int guest_signal_self(struct guest *guest, unsigned signum)
{
    if (signum == 0)
        return 0;
    if (unmaskable & (UINT64_C(1) << signum))
        return kill(getpid(), signum) < 0 ? -errno : 0;
    guest->cpu->signals |= UINT64_C(1) << signum;
    return 0;
}

void guest_signals_discard(struct guest *guest, struct Machine *cpu)
{
    struct saved_signal **link = &guest->signal_frames;
    while (*link) {
        struct saved_signal *frame = *link;
        if (frame->cpu != cpu) {
            link = &frame->next;
            continue;
        }
        *link = frame->next;
        free(frame);
    }
}

void guest_signals_exec(struct guest *guest, struct Machine *next)
{
    struct Machine *previous = guest->cpu;
    next->sigmask = previous->sigmask;
    next->signals = previous->signals;
    guest_signals_discard(guest, previous);
    for (int signum = 1; signum < XJ_SIGNAL_COUNT; signum++) {
        if (guest->signal_actions[signum].handler != 1)
            guest->signal_actions[signum] = (struct guest_sigaction){0};
    }
}

static bool default_ignored(int signum)
{
    return signum == SIGCHLD || signum == SIGCONT || signum == SIGURG || signum == SIGWINCH;
}

bool guest_signals_interrupting(const struct guest *guest, const struct Machine *cpu)
{
    uint64_t pending = cpu->signals;
    if (cpu == guest->cpu && !guest->active_thread)
        pending |= atomic_load_explicit(&incoming, memory_order_relaxed);
    pending &= ~cpu->sigmask;
    while (pending) {
        unsigned signum = __builtin_ctzll(pending);
        uint64_t handler = guest->signal_actions[signum].handler;
        if (handler != 1 && (handler || !default_ignored(signum)))
            return true;
        pending &= pending - 1;
    }
    return false;
}

static void default_action(struct guest *guest, int signum)
{
    if (default_ignored(signum))
        return;
    switch (signum) {
    case SIGTSTP: case SIGTTIN: case SIGTTOU:
        kill(getpid(), SIGSTOP);
        return;
    default:
        guest_exit(guest, 128 + signum);
    }
}

static int enter_handler(struct guest *guest, int signum, struct guest_sigaction *action,
                         uint64_t restore_mask)
{
    struct Machine *cpu = guest->cpu;
    uint32_t alt_flags = Get32(cpu->sigaltstack.flags);
    bool alternate = (action->flags & SA_ONSTACK) && !alt_flags;
    uint64_t top = alternate ? Get64(cpu->sigaltstack.sp) + Get64(cpu->sigaltstack.size)
                             : Get64(cpu->sp);
    if (cpu->sigdepth == XJ_SIGNAL_COUNT || top < 144 || top >= XJ_ADDRESS_LIMIT ||
        guest_check(guest, action->handler, 1, PROT_EXEC))
        return -EFAULT;
    // Preserve the interrupted code's 128-byte x86-64 red zone.
    uint64_t stack = ((top - 128) & ~UINT64_C(15)) - 8;
    if (!(alt_flags & SS_DISABLE) && (alternate || (alt_flags & SS_ONSTACK)) &&
        stack < Get64(cpu->sigaltstack.sp))
        return -EFAULT;
    int error = guest_write(guest, stack, &action->restorer, sizeof(action->restorer));
    if (error)
        return error;
    struct saved_signal *frame = malloc(sizeof(*frame));
    if (!frame)
        return -ENOMEM;
    *frame = (struct saved_signal){
        .next = guest->signal_frames, .cpu = cpu, .stack = stack,
        .ip = cpu->ip, .mask = restore_mask, .flags = cpu->flags, .mxcsr = cpu->mxcsr,
        .alt_flags = alt_flags, .fpu = cpu->fpu,
    };
    memcpy(frame->registers, cpu->beg, sizeof(frame->registers));
    memcpy(frame->xmm, cpu->xmm, sizeof(frame->xmm));
    guest->signal_frames = frame;
    cpu->sigdepth++;
    if (alternate)
        Put32(cpu->sigaltstack.flags, SS_ONSTACK);
    cpu->sigmask |= action->mask & ~unmaskable;
    if (!(action->flags & SA_NODEFER))
        cpu->sigmask |= UINT64_C(1) << signum;
    cpu->ip = action->handler;
    Put64(cpu->sp, stack);
    Put64(cpu->di, signum);
    Put64(cpu->si, 0);
    Put64(cpu->dx, 0);
    if (action->flags & SA_RESETHAND)
        *action = (struct guest_sigaction){0};
    return 0;
}

void guest_signals_poll(struct guest *guest)
{
    struct Machine *cpu = guest->cpu;
    uint64_t saved = guest->restore_signal_mask ? guest->signal_mask_before_wait : cpu->sigmask;
    guest->restore_signal_mask = false;
    if (!guest->active_thread)
        cpu->signals |= atomic_exchange_explicit(&incoming, 0, memory_order_relaxed);
    uint64_t pending = cpu->signals & ~cpu->sigmask;
    while (pending) {
        unsigned signum = __builtin_ctzll(pending);
        uint64_t bit = UINT64_C(1) << signum;
        cpu->signals &= ~bit;
        pending &= ~bit;
        struct guest_sigaction *action = &guest->signal_actions[signum];
        if (action->handler == 1)
            continue;
        if (action->handler == 0) {
            default_action(guest, signum);
            continue;
        }
        if (enter_handler(guest, signum, action, saved))
            guest_exit(guest, 128 + SIGSEGV);
        return;
    }
    cpu->sigmask = saved;
}

int guest_signal_wait_mask(struct guest *guest, uint64_t address, size_t size, uint64_t *saved)
{
    uint64_t mask;
    if (size != sizeof(mask))
        return -EINVAL;
    int error = guest_read(guest, &mask, address, sizeof(mask));
    if (error)
        return error;
    *saved = guest->cpu->sigmask;
    guest->cpu->sigmask = mask & ~unmaskable;
    return 0;
}

void guest_signal_finish_wait(struct guest *guest, uint64_t saved, bool interrupted)
{
    if (interrupted) {
        // Deliver under the temporary mask, then restore the caller's mask on sigreturn.
        guest->signal_mask_before_wait = saved;
        guest->restore_signal_mask = true;
    } else {
        guest->cpu->sigmask = saved;
    }
}

static int64_t signal_return(struct guest *guest)
{
    struct Machine *cpu = guest->cpu;
    struct saved_signal **link = &guest->signal_frames;
    while (*link && (*link)->cpu != cpu)
        link = &(*link)->next;
    struct saved_signal *frame = *link;
    if (!frame || Get64(cpu->sp) != frame->stack + sizeof(uint64_t))
        return -EFAULT;
    cpu->ip = frame->ip;
    cpu->sigmask = frame->mask;
    cpu->flags = frame->flags;
    cpu->mxcsr = frame->mxcsr;
    cpu->fpu = frame->fpu;
    memcpy(cpu->beg, frame->registers, sizeof(frame->registers));
    memcpy(cpu->xmm, frame->xmm, sizeof(frame->xmm));
    Put32(cpu->sigaltstack.flags, frame->alt_flags);
    cpu->sigdepth--;
    *link = frame->next;
    free(frame);
    return Get64(cpu->ax);
}

static int signal_action(struct guest *guest, const uint64_t a[6])
{
    if (!a[0] || a[0] >= XJ_SIGNAL_COUNT || a[3] != sizeof(uint64_t) ||
        (a[1] && (unmaskable & (UINT64_C(1) << a[0]))))
        return -EINVAL;
    struct guest_sigaction *old = &guest->signal_actions[a[0]], next;
    int error = a[1] ? guest_read(guest, &next, a[1], sizeof(next)) : 0;
    if (!error && a[1] && next.handler > 1 &&
        (guest_check(guest, next.handler, 1, PROT_EXEC) ||
         guest_check(guest, next.restorer, 1, PROT_EXEC)))
        error = -EFAULT;
    if (!error && a[2])
        error = guest_write(guest, a[2], old, sizeof(*old));
    if (!error && a[1])
        *old = next;
    return error;
}

static int signal_mask(struct guest *guest, const uint64_t a[6])
{
    uint64_t current = guest->cpu->sigmask, mask;
    int error = a[1] ? guest_read(guest, &mask, a[1], sizeof(mask)) : 0;
    if (!error && a[1] && a[0] > 2)
        error = -EINVAL;
    if (!error && a[2])
        error = guest_write(guest, a[2], &current, sizeof(current));
    if (!error && a[1]) {
        switch (a[0]) {
        case 0: mask |= current; break;
        case 1: mask = current & ~mask; break;
        default: break;
        }
        guest->cpu->sigmask = mask & ~unmaskable;
    }
    return error;
}

static int signal_stack(struct guest *guest, uint64_t source, uint64_t output)
{
    struct sigaltstack_linux *current = &guest->cpu->sigaltstack, next;
    int error = source ? guest_read(guest, &next, source, sizeof(next)) : 0;
    if (!error && source) {
        uint32_t flags = Get32(next.flags);
        uint64_t base = Get64(next.sp), size = Get64(next.size);
        if (Get32(current->flags) & SS_ONSTACK)
            error = -EPERM;
        else if (flags != 0 && flags != SS_DISABLE)
            error = -EINVAL;
        else if (!flags && size < 2048)
            error = -ENOMEM;
        else if (!flags && (base >= XJ_ADDRESS_LIMIT || size > XJ_ADDRESS_LIMIT - base))
            error = -EFAULT;
        if (flags == SS_DISABLE) {
            memset(&next, 0, sizeof(next));
            Put32(next.flags, SS_DISABLE);
        } else {
            memset(next.pad1_, 0, sizeof(next.pad1_));
        }
    }
    if (!error && output)
        error = guest_write(guest, output, current, sizeof(*current));
    if (!error && source)
        *current = next;
    return error;
}

int64_t guest_signal_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    switch (number) {
    case 13: return signal_action(guest, a);
    case 14: return signal_mask(guest, a);
    case 15: return signal_return(guest);
    case 131: return signal_stack(guest, a[0], a[1]);
    default: return XJ_UNHANDLED;
    }
}
