// SPDX-License-Identifier: Apache-2.0
#include "launch.h"

#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int env_name_length(const char *value)
{
    const char *end = strchr(value, '=');
    size_t length = end ? (size_t)(end - value) : 0;
    if (!length || length >= XJ_PATH)
        return -1;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = value[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            c == '_' || (i && c >= '0' && c <= '9'))
            continue;
        return -1;
    }
    return (int)length;
}

static int read_volume_file(const char *cwd, const char *path, void **data, size_t *size)
{
    char base[XJ_PATH], canonical[XJ_PATH];
    int error = volume_path("/", cwd ? cwd : "/", base);
    if (!error)
        error = volume_path(base, path, canonical);
    if (error)
        return error;
    struct volume volume;
    error = volume_open(&volume);
    if (!error) {
        error = volume_image(&volume, canonical, data, size);
        volume_close(&volume);
    }
    return error;
}

int launch_program(bool in_volume, char *const argv[], char *const overrides[],
                   const struct run_options *options)
{
    char *env[XJ_VECTOR_LIMIT + 1] = {"PATH=/apps:/system/bin", "HOME=/user"};
    size_t used = 2;
    for (size_t i = 0; overrides[i]; i++) {
        int length = env_name_length(overrides[i]);
        if (length < 0) {
            fputs("xj380: expected a guest environment entry in NAME=VALUE form\n", stderr);
            return 2;
        }
        size_t slot = 0;
        while (slot < used && (strncmp(env[slot], overrides[i], length) || env[slot][length] != '='))
            slot++;
        if (slot == XJ_VECTOR_LIMIT)
            return 2;
        env[slot] = overrides[i];
        used += slot == used;
    }
    void *image = NULL;
    size_t size = 0;
    int status = in_volume ? read_volume_file(options->cwd, argv[0], &image, &size)
                           : file_image(argv[0], &image, &size);
    if (!status)
        status = guest_execute(image, size, argv, env, options);
    free(image);
    if (status < 0) {
        fprintf(stderr, "xj380: %s: %s\n", argv[0], strerror(-status));
        return status == -ENOENT ? 127 : 126;
    }
    return status;
}

static int write_host_file(const char *path, const void *data, size_t size)
{
    const char *slash = strrchr(path, '/');
    int prefix = slash ? (int)(slash - path + 1) : 0;
    char *temp;
    if (asprintf(&temp, "%.*s.xj380.XXXXXX", prefix, path) < 0)
        return -ENOMEM;
    int fd = mkstemp(temp);
    int error = fd < 0 ? -errno : 0;
    for (size_t offset = 0; !error && offset < size;) {
        ssize_t count = write(fd, (const char *)data + offset, size - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            error = count ? -errno : -EIO;
        else
            offset += count;
    }
    if (fd >= 0) {
        if (!error && fsync(fd) < 0)
            error = -errno;
        if (close(fd) < 0 && !error)
            error = -errno;
        if (!error && link(temp, path) < 0)
            error = -errno;
        unlink(temp);
    }
    free(temp);
    return error;
}

int exchange_file(bool importing, const char *from, const char *to)
{
    void *data = NULL;
    size_t size = 0;
    int error;
    if (importing) {
        char canonical[XJ_PATH];
        error = volume_path("/", to, canonical);
        if (!error)
            error = file_image(from, &data, &size);
        if (!error) {
            struct volume volume;
            error = volume_open(&volume);
            if (!error) {
                error = volume_replace(&volume, canonical, data, size, 0644);
                volume_close(&volume);
            }
        }
    } else {
        error = read_volume_file("/", from, &data, &size);
        if (!error)
            error = write_host_file(to, data, size);
    }
    free(data);
    if (error)
        fprintf(stderr, "xj380: %s -> %s: %s\n", from, to, strerror(-error));
    return error ? 1 : 0;
}

struct job {
    char **argv;
    char **env;
    bool in_volume;
    struct run_options options;
    pid_t pid;
};

static char *json_string(struct json_object *object)
{
    if (!json_object_is_type(object, json_type_string))
        return NULL;
    const char *value = json_object_get_string(object);
    return strlen(value) == (size_t)json_object_get_string_len(object) ? (char *)value : NULL;
}

static char **json_vector(struct json_object *array, char *first)
{
    if (array && !json_object_is_type(array, json_type_array))
        return NULL;
    size_t entries = array ? json_object_array_length(array) : 0;
    size_t start = first ? 1 : 0;
    if (entries > XJ_VECTOR_LIMIT - start)
        return NULL;
    char **vector = calloc(start + entries + 1, sizeof(*vector));
    if (!vector)
        return NULL;
    if (first)
        vector[0] = first;
    for (size_t i = 0; i < entries; i++) {
        vector[start + i] = json_string(json_object_array_get_idx(array, i));
        if (!vector[start + i]) {
            free(vector);
            return NULL;
        }
    }
    return vector;
}

static int parse_job(struct json_object *object, struct job *job)
{
    if (!json_object_is_type(object, json_type_object))
        return -1;
    char *program = NULL;
    struct json_object *args = NULL, *env = NULL;
    json_object_object_foreach(object, key, value) {
        if (!strcmp(key, "program"))
            program = json_string(value);
        else if (!strcmp(key, "args") && json_object_is_type(value, json_type_array))
            args = value;
        else if (!strcmp(key, "env") && json_object_is_type(value, json_type_array))
            env = value;
        else if (!strcmp(key, "cwd") && json_string(value))
            job->options.cwd = json_string(value);
        else if (!strcmp(key, "guest") && json_object_is_type(value, json_type_boolean))
            job->in_volume = json_object_get_boolean(value);
        else if (!strcmp(key, "offline") && json_object_is_type(value, json_type_boolean))
            job->options.offline = json_object_get_boolean(value);
        else if (!strcmp(key, "host_clipboard") && json_object_is_type(value, json_type_boolean))
            job->options.host_clipboard = json_object_get_boolean(value);
        else
            return -1;
    }
    if (!program || !*program)
        return -1;
    job->argv = json_vector(args, program);
    job->env = json_vector(env, NULL);
    if (!job->argv || !job->env)
        return -1;
    for (size_t i = 0; job->env[i]; i++) {
        if (env_name_length(job->env[i]) < 0)
            return -1;
    }
    return 0;
}

int launch_batch(const char *path)
{
    enum { JOB_LIMIT = 64, BATCH_LIMIT = 1024 * 1024 };
    void *file = NULL;
    size_t size = 0;
    int error = file_image(path, &file, &size);
    if (error) {
        fprintf(stderr, "xj380: %s: %s\n", path, strerror(-error));
        return 2;
    }
    struct json_tokener *parser = json_tokener_new();
    struct json_object *batch = NULL;
    if (parser && size <= BATCH_LIMIT) {
        json_tokener_set_flags(parser, JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
        batch = json_tokener_parse_ex(parser, file, (int)size);
    }
    bool valid = parser && json_tokener_get_error(parser) == json_tokener_success &&
                 json_object_is_type(batch, json_type_array);
    if (parser)
        json_tokener_free(parser);
    free(file);

    size_t count = valid ? json_object_array_length(batch) : 0;
    struct job jobs[JOB_LIMIT] = {0};
    int result = 2;
    if (!count || count > JOB_LIMIT) {
        fprintf(stderr, "xj380: %s: expected an array of 1 to %d jobs\n", path, JOB_LIMIT);
        goto out;
    }
    for (size_t i = 0; i < count; i++) {
        if (parse_job(json_object_array_get_idx(batch, i), &jobs[i])) {
            fprintf(stderr, "xj380: %s: invalid job %zu\n", path, i + 1);
            goto out;
        }
    }

    result = 0;
    for (size_t i = 0; i < count; i++) {
        struct job *job = &jobs[i];
        job->pid = fork();
        if (job->pid == 0) {
            int input = open("/dev/null", O_RDONLY);
            if (input < 0 || dup2(input, STDIN_FILENO) < 0)
                _exit(126);
            if (input != STDIN_FILENO)
                close(input);
            int status = launch_program(job->in_volume, job->argv, job->env, &job->options);
            fflush(NULL);
            _exit(status);
        }
        if (job->pid < 0) {
            perror("xj380: start batch job");
            result = 1;
            break;
        }
    }
    for (size_t i = 0; i < count && jobs[i].pid > 0; i++) {
        int status;
        pid_t rc;
        do {
            rc = waitpid(jobs[i].pid, &status, 0);
        } while (rc < 0 && errno == EINTR);
        int code = rc < 0 ? 1 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        fprintf(stderr, "xj380: job %zu exited with %d\n", i + 1, code);
        if (!result)
            result = code;
    }
out:
    for (size_t i = 0; i < count && i < JOB_LIMIT; i++) {
        free(jobs[i].argv);
        free(jobs[i].env);
    }
    json_object_put(batch);
    return result;
}
