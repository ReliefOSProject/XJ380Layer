// SPDX-License-Identifier: Apache-2.0
#ifndef XJ380LAYER_GUEST_H
#define XJ380LAYER_GUEST_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "files.h"

struct Machine;
struct saved_signal;
struct gui;
struct audio;
struct file_view;
struct rtld;
struct guest_thread;
struct futex_wait;
struct tls_destructor;
struct paste;
struct guest_fonts;
struct xnet_state;

enum {
    XJ_PAGE = 4096,
    XJ_IMAGE_LIMIT = 128 * 1024 * 1024,
    XJ_VECTOR_LIMIT = 4096,
    XJ_CALL_STACK_SIZE = 128 * 1024,
    XJ_THREAD_LIMIT = 64,
    XJ_SIGNAL_COUNT = 32,
    XJ_TERMINAL_BYTES = 1024,
};

#define XJ_ADDRESS_LIMIT UINT64_C(0x800000000000)

struct run_options {
    const char *cwd;
    bool offline;
    bool host_clipboard;
};

struct guest_sigaction {
    uint64_t handler, flags, restorer, mask;
};

struct guest {
    struct Machine *cpu;
    struct Machine *replacement;
    int status;
    int trace;
    int parent_pid;
    uint32_t file_mask;
    struct volume_task task;
    struct guest_sigaction signal_actions[XJ_SIGNAL_COUNT];
    struct saved_signal *signal_frames;
    uint64_t signal_mask_before_wait;
    bool restore_signal_mask;
    int vfork_pipe;
    int terminal_master;
    bool terminal_owner, terminal_child;
    size_t terminal_input_size;
    char terminal_input[XJ_TERMINAL_BYTES];
    struct volume volume;
    struct guest_fonts *fonts;
    struct gui *gui;
    struct audio *audio;
    struct xnet_state *xnet;
    uint64_t xnet_serial;
    struct rtld *rtld;
    uint64_t initializer[6];
    uint64_t env_vector;
    char **environment;
    int ui_language;
    uint64_t function_stack;
    unsigned call_depth;
    struct guest_thread *active_thread;
    struct Machine *main_cpu;
    struct guest_thread *threads[XJ_THREAD_LIMIT];
    struct futex_wait *main_futex;
    struct tls_destructor *destructors;
    size_t destructor_count;
    uint64_t thread_serial;
    struct paste *pastes;
    uint64_t paste_serial;
    struct file_view *views;
    struct fd_entry fds[XJ_FDS];
    char cwd[XJ_PATH];
    const struct run_options *options;
    uint64_t brk_base;
    uint64_t program_break;
    pid_t children[128];
};

int file_image(const char *path, void **image, size_t *size);
int guest_execute(const void *image, size_t size, char *const argv[], char *const env[],
                  const struct run_options *options);
int guest_load(struct guest *guest, const void *image, size_t size,
               const char *name, char *const argv[], char *const env[]);
int guest_stage_exec(struct guest *, const char *, char *const argv[], char *const env[], const char *cwd);
int guest_check(struct guest *, uint64_t address, size_t size, int prot);
int guest_read(struct guest *guest, void *out, uint64_t address, size_t size);
int guest_write(struct guest *guest, uint64_t address, const void *data, size_t size);
int guest_string(struct guest *guest, uint64_t address, char *out, size_t size);
uint64_t guest_alloc(struct guest *guest, uint64_t bytes, int prot);
int guest_release(struct guest *guest, uint64_t addr, uint64_t bytes);
int64_t system_call(struct guest *, uint64_t, const uint64_t[6]);
int64_t memory_call(struct guest *, uint64_t, const uint64_t[6]);
int64_t process_call(struct guest *, uint64_t, const uint64_t[6]);
void guest_signals_start(void);
void guest_signals_fork(struct guest *);
void guest_signals_discard(struct guest *, struct Machine *);
void guest_signals_exec(struct guest *, struct Machine *);
void guest_signals_poll(struct guest *);
bool guest_signals_interrupting(const struct guest *, const struct Machine *);
int guest_signal_wait_mask(struct guest *, uint64_t address, size_t size, uint64_t *saved);
void guest_signal_finish_wait(struct guest *, uint64_t saved, bool interrupted);
int guest_signal_self(struct guest *, unsigned);
int64_t guest_signal_call(struct guest *, uint64_t, const uint64_t[6]);
void task_register(struct guest *, const char *);
void task_window(struct guest *, int);
int64_t task_call(struct guest *, uint64_t, const uint64_t[6]);
int64_t terminal_call(struct guest *, uint64_t, const uint64_t[6]);
int terminal_pair(struct guest *, int pair[2]);
void terminal_reset(struct guest *);
int64_t network_call(struct guest *, uint64_t, const uint64_t[6]);
int64_t xnet_call(struct guest *, uint64_t address);
void xnet_close(struct guest *);
bool xnet_busy(void);
int xnet_address_call(struct guest *, const uint64_t[6]);
int64_t audio_call(struct guest *, const uint64_t[6]);
bool audio_active(const struct guest *);
void audio_close(struct guest *);
int resolve_name(char *, char *, size_t);
int64_t thread_call(struct guest *, uint64_t, const uint64_t[6]);
int thread_sleep(struct guest *, clockid_t, int, struct timespec, uint64_t, bool);
bool threads_run(struct guest *);
void threads_close(struct guest *);
void thread_destruct(struct guest *);
bool thread_resources(const struct guest *);
struct Machine *thread_signal_target(struct guest *, int tid);
int64_t guest_call(struct guest *, uint64_t, const uint64_t[6]);
_Noreturn void guest_exit(struct guest *guest, int status);

#endif
