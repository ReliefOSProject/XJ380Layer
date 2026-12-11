// SPDX-License-Identifier: Apache-2.0
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#undef errno
extern int errno;

struct output {
    char *data;
    size_t capacity, length;
};

static size_t available(const struct output *out, size_t length)
{
    if (out->length >= out->capacity)
        return 0;
    size_t left = out->capacity - out->length;
    return left < length ? left : length;
}

static void write_text(struct output *out, const char *text, size_t length)
{
    size_t count = available(out, length);
    if (count)
        memcpy(out->data + out->length, text, count);
    out->length += length;
}

static void pad(struct output *out, size_t length, char character)
{
    size_t count = available(out, length);
    if (count)
        memset(out->data + out->length, character, count);
    out->length += length;
}

struct format {
    unsigned width;
    int precision;
    bool left, zeros, alternate;
    char sign;
};

static void print_field(struct output *out, struct format spec, const char *prefix, size_t prefix_size,
                        const char *text, size_t size, size_t zeros)
{
    size_t length = prefix_size + size + zeros;
    size_t margin = spec.width > length ? spec.width - length : 0;
    if (!spec.left && !spec.zeros)
        pad(out, margin, ' ');
    write_text(out, prefix, prefix_size);
    if (!spec.left && spec.zeros)
        zeros += margin;
    pad(out, zeros, '0');
    write_text(out, text, size);
    if (spec.left)
        pad(out, margin, ' ');
}

static int digits(const char **cursor)
{
    int value = 0;
    while (**cursor >= '0' && **cursor <= '9') {
        int digit = *(*cursor)++ - '0';
        value = value <= (INT_MAX - digit) / 10 ? value * 10 + digit : INT_MAX;
    }
    return value;
}

enum length { DEFAULT, BYTE, SHORT, LONG, WIDE, SIZE, MAXIMUM, DIFFERENCE };

static enum length field_length(const char **cursor)
{
    const char *p = *cursor;
    enum length result = DEFAULT;
    switch (*p) {
    case 'h':
        result = *++p == 'h' ? BYTE : SHORT;
        p += result == BYTE;
        break;
    case 'l':
        result = *++p == 'l' ? WIDE : LONG;
        p += result == WIDE;
        break;
    case 'j': result = MAXIMUM; p++; break;
    case 'z': result = SIZE; p++; break;
    case 't': result = DIFFERENCE; p++; break;
    }
    *cursor = p;
    return result;
}

static intmax_t signed_argument(va_list *args, enum length size)
{
    switch (size) {
    case BYTE: return (signed char)va_arg(*args, int);
    case SHORT: return (short)va_arg(*args, int);
    case LONG: return va_arg(*args, long);
    case WIDE: return va_arg(*args, long long);
    case SIZE: return va_arg(*args, ssize_t);
    case MAXIMUM: return va_arg(*args, intmax_t);
    case DIFFERENCE: return va_arg(*args, ptrdiff_t);
    default: return va_arg(*args, int);
    }
}

static uintmax_t unsigned_argument(va_list *args, enum length size)
{
    switch (size) {
    case BYTE: return (unsigned char)va_arg(*args, int);
    case SHORT: return (unsigned short)va_arg(*args, int);
    case LONG: return va_arg(*args, unsigned long);
    case WIDE: return va_arg(*args, unsigned long long);
    case MAXIMUM: return va_arg(*args, uintmax_t);
    case SIZE: case DIFFERENCE: return va_arg(*args, size_t);
    default: return va_arg(*args, unsigned int);
    }
}

static void print_number(struct output *out, struct format spec, uintmax_t value, char conversion)
{
    bool hex = conversion == 'x' || conversion == 'X' || conversion == 'p';
    unsigned base = hex ? 16U : conversion == 'o' ? 8U : 10U;
    const char *alphabet = conversion == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
    char buffer[32], prefix[3];
    char *cursor = buffer + sizeof(buffer);
    size_t prefix_size = 0;
    if (spec.sign)
        prefix[prefix_size++] = spec.sign;
    if ((spec.alternate && hex && value) || conversion == 'p') {
        prefix[prefix_size++] = '0';
        prefix[prefix_size++] = conversion == 'X' ? 'X' : 'x';
    }
    if (value || spec.precision != 0 || conversion == 'p') {
        do {
            *--cursor = alphabet[value % base];
            value /= base;
        } while (value);
    }
    size_t size = buffer + sizeof(buffer) - cursor;
    size_t zeros = spec.precision > 0 && (size_t)spec.precision > size ? spec.precision - size : 0;
    if (spec.alternate && conversion == 'o' && !zeros && (!size || *cursor != '0'))
        zeros++;
    if (spec.precision >= 0)
        spec.zeros = false;
    print_field(out, spec, prefix, prefix_size, cursor, size, zeros);
}

static int format_output(struct output *out, const char *format, va_list *args)
{
    while (*format) {
        if (*format != '%') {
            write_text(out, format++, 1);
            continue;
        }
        format++;
        struct format spec = {.precision = -1};
        while (*format && strchr("-0#+ ", *format)) {
            switch (*format++) {
            case '-': spec.left = true; break;
            case '0': spec.zeros = true; break;
            case '#': spec.alternate = true; break;
            case '+': spec.sign = '+'; break;
            case ' ': if (!spec.sign) spec.sign = ' '; break;
            }
        }
        if (*format == '*') {
            int width = va_arg(*args, int);
            spec.width = width < 0 ? (unsigned)(-(int64_t)width) : (unsigned)width;
            if (width < 0)
                spec.left = true;
            format++;
        } else {
            spec.width = digits(&format);
        }
        if (*format == '.') {
            format++;
            spec.precision = *format == '*' ? (format++, va_arg(*args, int)) : digits(&format);
        }
        enum length length = field_length(&format);
        char conversion = *format;
        if (!conversion)
            return -EINVAL;
        format++;
        if (conversion == 'd' || conversion == 'i') {
            intmax_t value = signed_argument(args, length);
            if (value < 0)
                spec.sign = '-';
            print_number(out, spec, value < 0 ? UINTMAX_C(0) - (uintmax_t)value : (uintmax_t)value, conversion);
        } else if (strchr("uoxXp", conversion)) {
            spec.sign = 0;
            uintmax_t value = conversion == 'p' ? (uintptr_t)va_arg(*args, void *)
                                               : unsigned_argument(args, length);
            print_number(out, spec, value, conversion);
        } else if (conversion == 's' && length == DEFAULT) {
            const char *text = va_arg(*args, const char *);
            if (!text)
                text = "(null)";
            size_t size = spec.precision < 0 ? strlen(text) : strnlen(text, spec.precision);
            spec.zeros = false;
            print_field(out, spec, NULL, 0, text, size, 0);
        } else if ((conversion == 'c' && length == DEFAULT) || conversion == '%') {
            char character = conversion == '%' ? '%' : (char)va_arg(*args, int);
            spec.zeros = false;
            print_field(out, spec, NULL, 0, &character, 1, 0);
        } else {
            return -EINVAL;
        }
        if (out->length > INT_MAX)
            return -EOVERFLOW;
    }
    return out->length > INT_MAX ? -EOVERFLOW : (int)out->length;
}

int vsnprintf(char *dest, size_t size, const char *format, va_list args)
{
    struct output out = {.data = dest, .capacity = size ? size - 1 : 0};
    va_list copy;
    va_copy(copy, args);
    int result = format_output(&out, format, &copy);
    va_end(copy);
    if (size)
        dest[out.length < size ? out.length : size - 1] = 0;
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result;
}

int snprintf(char *dest, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsnprintf(dest, size, format, args);
    va_end(args);
    return result;
}

int vsprintf(char *dest, const char *format, va_list args)
{
    return vsnprintf(dest, (size_t)INT_MAX + 1, format, args);
}

int sprintf(char *dest, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vsprintf(dest, format, args);
    va_end(args);
    return result;
}

int vdprintf(int fd, const char *format, va_list args)
{
    int bytes = vsnprintf(NULL, 0, format, args);
    if (bytes < 0)
        return -1;
    char *buffer = malloc((size_t)bytes + 1);
    if (!buffer)
        return -1;
    int result = vsnprintf(buffer, (size_t)bytes + 1, format, args);
    for (int offset = 0; result >= 0 && offset < bytes;) {
        ssize_t written = write(fd, buffer + offset, bytes - offset);
        if (written == -1 && errno == EINTR)
            continue;
        if (written <= 0) {
            if (!written)
                errno = EIO;
            result = -1;
        } else {
            offset += written;
        }
    }
    free(buffer);
    return result;
}

int dprintf(int fd, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vdprintf(fd, format, args);
    va_end(args);
    return result;
}
