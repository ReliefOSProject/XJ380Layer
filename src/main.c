// SPDX-License-Identifier: Apache-2.0
#include "guest.h"

#include <errno.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 2 || !strcmp(argv[1], "--help")) {
        fputs("Usage: xj380 <XJ380 ELF path> [arguments ...]\n", argc >= 2 ? stdout : stderr);
        return argc >= 2 ? 0 : 2;
    }

    setlocale(LC_CTYPE, "");
    signal(SIGPIPE, SIG_IGN);
    void *image = NULL;
    size_t size;
    int status = file_image(argv[1], &image, &size);
    char *const env[] = {"PATH=/apps:/system/bin", "HOME=/user", NULL};
    if (!status)
        status = guest_execute(image, size, argv + 1, env, &(struct run_options){0});
    free(image);
    if (status < 0) {
        fprintf(stderr, "xj380: %s: %s\n", argv[1], strerror(-status));
        return status == -ENOENT ? 127 : 126;
    }
    return status;
}
