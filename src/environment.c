// SPDX-License-Identifier: Apache-2.0
#include "environment.h"
#include "guest.h"

#include <errno.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { ENV_BYTES = 64 * 1024, ENV_ENTRIES = 256, ENV_ENTRY_BYTES = 4096 };

static char *const default_entries[] = {"PATH=/apps:/system/bin", "HOME=/user", NULL};

int env_name_length(const char *entry)
{
    const char *end = strchr(entry, '=');
    size_t length = end ? (size_t)(end - entry) : 0;
    if (!length || length >= XJ_PATH)
        return -1;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = entry[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            c == '_' || (i && c >= '0' && c <= '9'))
            continue;
        return -1;
    }
    return (int)length;
}

static size_t env_slot(char *const entries[], size_t count, const char *entry, size_t name)
{
    size_t slot = 0;
    while (slot < count && (strncmp(entries[slot], entry, name) || entries[slot][name] != '='))
        slot++;
    return slot;
}

static void free_entries(char **entries)
{
    if (entries) {
        for (size_t i = 0; entries[i]; i++)
            free(entries[i]);
        free(entries);
    }
}

static bool space(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static int parse_entry(char *entry)
{
    char *equals = strchr(entry, '=');
    if (!equals)
        return -EINVAL;
    char *name_end = equals;
    while (name_end > entry && space(name_end[-1]))
        name_end--;
    *name_end = '=';
    char *out = name_end + 1;
    char *keep = out;
    char *value = equals + 1;
    char quote = 0;
    bool after_space = space(*value);
    while (space(*value))
        value++;
    while (*value) {
        char c = *value++;
        if (!quote && after_space && c == '#')
            break;
        if (c == '\\' && quote != '\'') {
            if (!*value)
                return -EINVAL;
            *out++ = *value++;
            keep = out;
            after_space = false;
        } else if (c == '\'' || c == '"') {
            if (!quote) {
                quote = c;
            } else if (c == quote) {
                quote = 0;
                keep = out;
            } else {
                *out++ = c;
            }
            after_space = false;
        } else {
            *out++ = c;
            after_space = !quote && space(c);
            if (!after_space)
                keep = out;
        }
    }
    *keep = 0;
    if (quote)
        return -EINVAL;
    return env_name_length(entry);
}

static int load_file(struct volume *volume, const char *path, char **entries, size_t *count)
{
    void *file;
    size_t size;
    int error = volume_image_bounded(volume, path, &file, &size, ENV_BYTES);
    if (error)
        return error == -ENOENT ? 0 : error;
    char *data = realloc(file, size + 1);
    if (!data) {
        free(file);
        return -ENOMEM;
    }
    if (memchr(data, 0, size) || !g_utf8_validate(data, size, NULL))
        error = -EINVAL;
    if (!error) {
        data[size] = 0;
        char *next = size >= 3 && !memcmp(data, "\xef\xbb\xbf", 3) ? data + 3 : data;
        char *line;
        while (!error && (line = strsep(&next, "\n"))) {
            while (space(*line))
                line++;
            if (!*line || *line == '#')
                continue;
            if (!strncmp(line, "export", 6) && space(line[6])) {
                line += 6;
                while (space(*line))
                    line++;
            }
            int length = parse_entry(line);
            if (length < 0) {
                error = -EINVAL;
                break;
            }
            size_t slot = env_slot(entries, *count, line, length);
            if (slot == ENV_ENTRIES || strlen(line) >= ENV_ENTRY_BYTES) {
                error = -E2BIG;
                break;
            }
            char *entry = strdup(line);
            if (!entry) {
                error = -ENOMEM;
                break;
            }
            free(entries[slot]);
            entries[slot] = entry;
            *count += slot == *count;
        }
    }
    free(data);
    return error;
}

static size_t packed_size(char *const entries[])
{
    size_t size = 1;
    for (size_t i = 0; entries[i]; i++)
        size += strlen(entries[i]) + 1;
    return size;
}

static int reload_environment(struct guest *guest)
{
    char **entries = calloc(ENV_ENTRIES + 1, sizeof(*entries));
    if (!entries)
        return -ENOMEM;
    size_t count = 0;
    int error = 0;
    while (default_entries[count]) {
        entries[count] = strdup(default_entries[count]);
        if (!entries[count]) {
            error = -ENOMEM;
            break;
        }
        count++;
    }
    static const char *const paths[] = {"/system/system.env", "/users/guest/user.env"};
    for (size_t i = 0; !error && i < sizeof(paths) / sizeof(paths[0]); i++) {
        error = load_file(&guest->volume, paths[i], entries, &count);
        if (error)
            fprintf(stderr, "xj380: %s: %s\n", paths[i], strerror(-error));
    }
    if (!error && packed_size(entries) > ENV_BYTES)
        error = -E2BIG;
    if (error) {
        free_entries(entries);
        return error;
    }
    environment_close(guest);
    guest->environment = entries;
    return 0;
}

void environment_close(struct guest *guest)
{
    free_entries(guest->environment);
    guest->environment = NULL;
}

char *const *environment_values(const struct guest *guest)
{
    return guest->environment ? guest->environment : default_entries;
}

static int ui_language(char *const entries[], size_t count)
{
    const char *locale = NULL;
    const char *const variables[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
    for (size_t i = 0; i < sizeof(variables) / sizeof(variables[0]); i++) {
        size_t length = strlen(variables[i]);
        size_t slot = env_slot(entries, count, variables[i], length);
        if (slot < count && entries[slot][length + 1]) {
            locale = entries[slot] + length + 1;
            break;
        }
    }
    if (!locale)
        return 0;

    // Array indexes are the language identifiers in the XJ380 ABI.
    static const char *const languages[] = {"zh_CN", "en", "zh_MS", "zh_TW", "ja", "fr", "de"};
    size_t locale_length = strcspn(locale, ".@");
    size_t language_length = strcspn(locale, "_-.@");
    for (size_t i = 0; i < sizeof(languages) / sizeof(languages[0]); i++) {
        size_t length = strlen(languages[i]);
        if ((length == locale_length || length == language_length) &&
            !strncmp(locale, languages[i], length))
            return (int)i;
    }
    return 0;
}

int environment_start(struct guest *guest, char *const overrides[], char ***launch)
{
    int error = reload_environment(guest);
    if (error == -ENOMEM)
        return error;
    char *const *defaults = environment_values(guest);
    char **entries = calloc(XJ_VECTOR_LIMIT + 1, sizeof(*entries));
    if (!entries)
        return -ENOMEM;
    size_t count = 0;
    for (; defaults[count]; count++)
        entries[count] = defaults[count];
    for (size_t i = 0; overrides[i]; i++) {
        int length = env_name_length(overrides[i]);
        size_t slot = length < 0 ? XJ_VECTOR_LIMIT : env_slot(entries, count, overrides[i], length);
        if (slot == XJ_VECTOR_LIMIT) {
            free(entries);
            return length < 0 ? -EINVAL : -E2BIG;
        }
        entries[slot] = overrides[i];
        count += slot == count;
    }
    guest->ui_language = ui_language(entries, count);
    *launch = entries;
    return 0;
}

int64_t environment_call(struct guest *guest, const uint64_t a[6])
{
    int error = a[2] ? reload_environment(guest) : 0;
    if (error)
        return error;
    char *const *entries = environment_values(guest);
    size_t size = packed_size(entries);
    if (!a[0])
        return (int64_t)size;
    if (a[1] < size)
        return -ERANGE;
    char *data = calloc(size, 1);
    if (!data)
        return -ENOMEM;
    size_t offset = 0;
    for (size_t i = 0; entries[i]; i++) {
        size_t length = strlen(entries[i]) + 1;
        memcpy(data + offset, entries[i], length);
        offset += length;
    }
    error = guest_write(guest, a[0], data, size);
    free(data);
    return error ? error : (int64_t)size;
}
