// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

/* XAPI fseek takes a 32-bit offset. */
typedef struct FILE FILE;
extern FILE *stdin, *stdout, *stderr;
FILE *fopen(const char *, const char *);
int fclose(FILE *);
int fseek(FILE *, int, int);
long ftell(FILE *);
int fileno(FILE *);
int feof(FILE *);
int ferror(FILE *);
void clearerr(FILE *);
int fflush(FILE *);
int fgetc(FILE *);
int fputc(int, FILE *);
int fputs(const char *, FILE *);
char *fgets(char *, int, FILE *);
int ungetc(int, FILE *);
size_t fread(void *, size_t, size_t, FILE *);
size_t fwrite(const void *, size_t, size_t, FILE *);
int fprintf(FILE *, const char *, ...);
int dprintf(int, const char *, ...);
int printf(const char *, ...);

static int test_stdio(void)
{
    char text[32];
    if (fileno(stdin) != 0 || fileno(stdout) != 1 || fileno(stderr) != 2 ||
        fgets(text, sizeof(text), stdin) != text || strcmp(text, "input\n") ||
        fgetc(stdin) != -1 || !feof(stdin) || ferror(stdin))
        return 1;
    if (printf("stdio ") != 6 || dprintf(fileno(stdout), "%d\n", 42) != 3 ||
        fputs("stderr\n", stderr) < 0 || fflush(NULL))
        return 2;

    const char *path = "/user/xapi-stdio";
    FILE *file = fopen(path, "w+x");
    if (!file || fprintf(file, "%s=%04d\n", "line", 42) != 10 ||
        fwrite("tail", 2, 2, file) != 2 || ftell(file) != 14)
        return 3;
    if (fseek(file, 0, SEEK_SET) || fgets(text, sizeof(text), file) != text ||
        strcmp(text, "line=0042\n") || ftell(file) != 10)
        return 4;
    if (fgetc(file) != 't' || ftell(file) != 11 || ungetc('T', file) != 'T' ||
        ftell(file) != 10 || fgetc(file) != 'T' || fseek(file, -2, SEEK_CUR) ||
        fgetc(file) != '\n' || ftell(file) != 10)
        return 5;
    if (fflush(file) || read(fileno(file), text, 1) != 1 || text[0] != 't' ||
        fwrite("AIL", 1, 3, file) != 3 || fgetc(file) != -1 || !feof(file) ||
        ferror(file) || ungetc('!', file) != '!' || feof(file) || fgetc(file) != '!')
        return 6;
    if (fseek(file, -4, SEEK_END) || fread(text, 2, 3, file) != 2 ||
        memcmp(text, "tAIL", 4) || !feof(file) || fclose(file))
        return 7;
    if (fopen(path, "wx") || errno != EEXIST || fopen(path, "rx") || errno != EINVAL)
        return 8;
    file = fopen(path, "a+b");
    if (!file || fseek(file, 0, SEEK_SET) || fputc('?', file) != '?' ||
        ftell(file) != 15 || fclose(file))
        return 9;
    file = fopen(path, "r");
    if (!file || fputc('?', file) != -1 || errno != EBADF || !ferror(file))
        return 10;
    clearerr(file);
    if (ferror(file) || fseek(file, -5, SEEK_END) || fread(text, 1, 5, file) != 5 ||
        memcmp(text, "tAIL?", 5) || fclose(file) || unlink(path))
        return 11;
    return 0;
}

__attribute__((force_align_arg_pointer))
void _start(void)
{
    _exit(test_stdio());
}
