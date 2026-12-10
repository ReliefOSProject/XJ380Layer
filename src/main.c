// SPDX-License-Identifier: Apache-2.0
#include "launch.h"

#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static int usage(FILE *stream, int status)
{
    fputs("Usage: xj380 [options] [--] ELF [argument ...]\n"
          "       xj380 --import HOST_FILE GUEST_PATH\n"
          "       xj380 --export GUEST_PATH HOST_FILE\n"
          "       xj380 --batch JOBS.json\n"
          "\n"
          "  --guest           Read ELF from the persistent guest volume\n"
          "  --cwd PATH        Set the guest working directory\n"
          "  --env NAME=VALUE  Set a guest environment entry (repeatable)\n"
          "  --offline         Disable guest networking\n"
          "  --host-clipboard  Share the X11 clipboard with the guest\n", stream);
    return status;
}

int main(int argc, char **argv)
{
    setlocale(LC_CTYPE, "");
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2)
        return usage(stderr, 2);
    if (!strcmp(argv[1], "--help"))
        return usage(stdout, 0);
    bool importing = !strcmp(argv[1], "--import");
    if (importing || !strcmp(argv[1], "--export"))
        return argc == 4 ? exchange_file(importing, argv[2], argv[3]) : usage(stderr, 2);
    if (!strcmp(argv[1], "--batch"))
        return argc == 3 ? launch_batch(argv[2]) : usage(stderr, 2);

    struct run_options options = {0};
    char *env[XJ_VECTOR_LIMIT + 1] = {0};
    size_t count = 0;
    bool in_volume = false;
    int index = 1;
    while (index < argc && argv[index][0] == '-') {
        const char *flag = argv[index++];
        if (!strcmp(flag, "--"))
            break;
        if (!strcmp(flag, "--guest"))
            in_volume = true;
        else if (!strcmp(flag, "--offline"))
            options.offline = true;
        else if (!strcmp(flag, "--host-clipboard"))
            options.host_clipboard = true;
        else if (!strcmp(flag, "--cwd") && index < argc)
            options.cwd = argv[index++];
        else if (!strcmp(flag, "--env") && index < argc && count < XJ_VECTOR_LIMIT)
            env[count++] = argv[index++];
        else
            return usage(stderr, 2);
    }
    if (index == argc)
        return usage(stderr, 2);
    return launch_program(in_volume, argv + index, env, &options);
}
