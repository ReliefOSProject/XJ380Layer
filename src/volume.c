// SPDX-License-Identifier: Apache-2.0
#include "volume.h"
#include "launch.h"

#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <pwd.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NOW_SECONDS "CAST(strftime('%s','now') AS INTEGER)"
#define CHANGE_TIME "ctime=" NOW_SECONDS ",ctime_ns=0"
#define MODIFY_TIME "atime=coalesce(atime,mtime),mtime=" NOW_SECONDS ",mtime_ns=0," CHANGE_TIME
#define NODE_COLUMNS "id,length(data),mode,coalesce(atime,mtime),atime_ns," \
    "mtime,mtime_ns,coalesce(ctime,mtime),ctime_ns"

static int sql_error(int code)
{
    switch (code & 255) {
    case SQLITE_OK:
    case SQLITE_DONE:
        return 0;
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
        return -EBUSY;
    case SQLITE_FULL:
        return -ENOSPC;
    case SQLITE_TOOBIG:
        return -EFBIG;
    case SQLITE_NOMEM:
        return -ENOMEM;
    case SQLITE_READONLY:
    case SQLITE_PERM:
        return -EACCES;
    default:
        return -EIO;
    }
}

static int exec_sql(struct volume *volume, const char *sql)
{
    return sql_error(sqlite3_exec(volume->db, sql, NULL, NULL, NULL));
}

static int prepare(struct volume *volume, sqlite3_stmt **stmt, const char *sql)
{
    return sql_error(sqlite3_prepare_v2(volume->db, sql, -1, stmt, NULL));
}

static void bind_path(sqlite3_stmt *stmt, int index, const char *path)
{
    sqlite3_bind_text(stmt, index, path, -1, SQLITE_STATIC);
}

static int finish(sqlite3_stmt *stmt)
{
    int error = sql_error(sqlite3_step(stmt));
    sqlite3_finalize(stmt);
    return error;
}

static int transaction_end(struct volume *volume, int result)
{
    int error = result;
    if (!result)
        error = exec_sql(volume, "COMMIT");
    if (error)
        exec_sql(volume, "ROLLBACK");
    return error;
}

#define BUNDLE_ASSET(name) \
    extern const unsigned char bundle_##name[], bundle_##name##_end[]
BUNDLE_ASSET(files);
BUNDLE_ASSET(terminal);
BUNDLE_ASSET(background);
BUNDLE_ASSET(folder_icon);
BUNDLE_ASSET(terminal_icon);

static int volume_revision(struct volume *volume, int *revision)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "PRAGMA user_version");
    if (!error) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW)
            *revision = sqlite3_column_int(stmt, 0);
        else
            error = rc == SQLITE_DONE ? -EIO : sql_error(rc);
        sqlite3_finalize(stmt);
    }
    return error;
}

static int seed_bundle(struct volume *volume)
{
    int revision = 0;
    int error = volume_revision(volume, &revision);
    if (error || revision >= 2)
        return error;
    error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    error = volume_revision(volume, &revision);
    if (error || revision >= 2)
        return transaction_end(volume, error);

    error = exec_sql(volume,
        "INSERT OR IGNORE INTO nodes(path,mode) VALUES"
        " ('/apps/system/fmanager',16877),('/apps/system/shell',16877),"
        " ('/system/resources/image',16877),('/system/resources/icon',16877),"
        " ('/system/resources/svg',16877);");

    static const struct {
        const char *path;
        const unsigned char *start, *end;
        int mode;
    } assets[] = {
        {XJ_FILE_MANAGER, bundle_files, bundle_files_end, S_IFREG | 0755},
        {XJ_TERMINAL, bundle_terminal, bundle_terminal_end, S_IFREG | 0755},
        {"/system/resources/image/fm_bg.png", bundle_background, bundle_background_end, S_IFREG | 0644},
        {"/system/resources/icon/folder.png", bundle_folder_icon, bundle_folder_icon_end, S_IFREG | 0644},
        {"/system/resources/icon/terminal.png", bundle_terminal_icon, bundle_terminal_icon_end, S_IFREG | 0644},
    };
    for (size_t i = 0; !error && revision == 0 && i < sizeof(assets) / sizeof(*assets); i++) {
        sqlite3_stmt *stmt;
        error = prepare(volume, &stmt, "INSERT OR IGNORE INTO nodes(path,mode,data) VALUES(?,?,?)");
        if (!error) {
            bind_path(stmt, 1, assets[i].path);
            sqlite3_bind_int(stmt, 2, assets[i].mode);
            sqlite3_bind_blob(stmt, 3, assets[i].start,
                              (int)((uintptr_t)assets[i].end - (uintptr_t)assets[i].start),
                              SQLITE_STATIC);
            error = finish(stmt);
        }
    }
    if (!error)
        error = exec_sql(volume, "PRAGMA user_version=2");
    return transaction_end(volume, error);
}

static int update_bundled_app(struct volume *volume, const char *path, int old_size, const char *old_hash,
                              const unsigned char *image, size_t size)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt,
        "SELECT id,data FROM nodes WHERE path=? AND length(data)=? AND (mode & 61440)=32768");
    if (error)
        return error;
    bind_path(stmt, 1, path);
    sqlite3_bind_int(stmt, 2, old_size);
    int rc = sqlite3_step(stmt);
    int64_t id = 0;
    if (rc == SQLITE_ROW) {
        const void *data = sqlite3_column_blob(stmt, 1);
        if (!data) {
            error = -ENOMEM;
        } else {
            char *hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, old_size);
            if (hash && !strcmp(hash, old_hash))
                id = sqlite3_column_int64(stmt, 0);
            g_free(hash);
        }
    } else {
        error = sql_error(rc);
    }
    sqlite3_finalize(stmt);
    if (error || !id)
        return error;
    error = prepare(volume, &stmt, "UPDATE nodes SET data=?," MODIFY_TIME " WHERE id=?");
    if (error)
        return error;
    sqlite3_bind_blob(stmt, 1, image, (int)size, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 2, id);
    return finish(stmt);
}

static int migrate_volume(struct volume *volume)
{
    int revision = 0;
    int error = volume_revision(volume, &revision);
    if (error || revision >= 5)
        return error;
    error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    error = volume_revision(volume, &revision);
    if (!error && revision < 3)
        error = exec_sql(volume,
            "ALTER TABLE nodes ADD COLUMN atime INTEGER;"
            "ALTER TABLE nodes ADD COLUMN atime_ns INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE nodes ADD COLUMN mtime_ns INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE nodes ADD COLUMN ctime INTEGER;"
            "ALTER TABLE nodes ADD COLUMN ctime_ns INTEGER NOT NULL DEFAULT 0;");
    if (!error && revision < 4)
        error = exec_sql(volume,
            "INSERT OR IGNORE INTO nodes(path,mode) "
            "SELECT '/users/guest/picture',16832 FROM nodes "
            "WHERE path='/users/guest' AND (mode & 61440)=16384;"
            "PRAGMA user_version=4;");
    if (!error && revision < 5)
        error = update_bundled_app(volume, XJ_FILE_MANAGER, 777736,
            "138ece8eba6202b1f4a8f720ff38edd385289872454c28645379a0f3fa44ceff",
            bundle_files, (uintptr_t)bundle_files_end - (uintptr_t)bundle_files);
    if (!error && revision < 5)
        error = update_bundled_app(volume, XJ_TERMINAL, 768112,
            "fd8d3a529a167120b386d3c36db588ad3d559a0cc6a2fa761269d65f008cda0a",
            bundle_terminal, (uintptr_t)bundle_terminal_end - (uintptr_t)bundle_terminal);
    if (!error && revision < 5)
        error = exec_sql(volume, "PRAGMA user_version=5");
    return transaction_end(volume, error);
}

static int mkdir_host(const char *path)
{
    if (mkdir(path, 0700) == 0)
        return 0;
    if (errno != EEXIST)
        return -errno;
    struct stat st;
    if (stat(path, &st) == -1)
        return -errno;
    return S_ISDIR(st.st_mode) ? 0 : -ENOTDIR;
}

static int data_directory(char **path)
{
    const char *data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (!home || *home != '/') {
        struct passwd *user = getpwuid(getuid());
        home = user ? user->pw_dir : NULL;
    }

    if (data && *data == '/') {
        if (asprintf(path, "%s/xj380layer", data) < 0)
            return -ENOMEM;
    } else if (home && *home == '/') {
        if (asprintf(path, "%s/.local/share/xj380layer", home) < 0)
            return -ENOMEM;
    } else {
        return -ENOENT;
    }

    int error = 0;
    for (char *p = *path + 1; !error && (p = strchr(p, '/')); p++) {
        *p = 0;
        error = mkdir_host(*path);
        *p = '/';
    }
    if (!error)
        error = mkdir_host(*path);
    return error;
}

int volume_open(struct volume *volume)
{
    *volume = (struct volume){.lock = -1};
    char *dir = NULL;
    int error = data_directory(&dir);
    if (error) {
        free(dir);
        return error;
    }

    int parent = open(dir, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (parent == -1) {
        free(dir);
        return -errno;
    }
    struct stat st;
    if (fstat(parent, &st) == -1)
        error = -errno;
    else if (st.st_uid != getuid() || (st.st_mode & 0077))
        error = -EACCES;

    if (!error) {
        volume->lock = openat(parent, ".lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (volume->lock == -1)
            error = -errno;
    }
    if (!error) {
        int fd = openat(parent, "volume.sqlite3", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd == -1)
            error = -errno;
        else
            close(fd);
    }
    close(parent);

    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    bool exclusive = false;
    if (!error) {
        exclusive = fcntl(volume->lock, F_SETLK, &lock) == 0;
        if (!exclusive) {
            lock.l_type = F_RDLCK;
            int rc;
            do {
                rc = fcntl(volume->lock, F_SETLKW, &lock);
            } while (rc < 0 && errno == EINTR);
            if (rc < 0)
                error = -errno;
        }
    }

    if (!error && asprintf(&volume->path, "%s/volume.sqlite3", dir) < 0)
        error = -ENOMEM;
    free(dir);
    if (!error)
        error = volume_reconnect(volume, false);

    if (!error && exclusive) {
        error = exec_sql(volume,
            "BEGIN IMMEDIATE;"
            "CREATE TABLE IF NOT EXISTS nodes ("
            " id INTEGER PRIMARY KEY AUTOINCREMENT, path TEXT UNIQUE, mode INTEGER NOT NULL,"
            " mtime INTEGER NOT NULL DEFAULT (" NOW_SECONDS "), data BLOB NOT NULL DEFAULT X'');"
            "CREATE TABLE IF NOT EXISTS clipboard (id INTEGER PRIMARY KEY, text BLOB NOT NULL);"
            "CREATE TABLE IF NOT EXISTS tasks (pid INTEGER PRIMARY KEY, parent INTEGER, windows INTEGER, name TEXT);"
            "INSERT OR IGNORE INTO nodes(path,mode) VALUES"
            " ('/',16877),('/apps',16877),('/apps/system',16877),('/system',16877),"
            " ('/system/lib',16877),('/system/resources',16877),('/tmp',16895),"
            " ('/user',16832),('/users',16877),('/users/guest',16832),('/config',16877),"
            " ('/mnt',16877),('/dev',16877),('/proc',16877);"
            "DELETE FROM nodes WHERE path IS NULL;"
            "DELETE FROM tasks;"
            "COMMIT");
        lock.l_type = F_RDLCK;
        if (!error && fcntl(volume->lock, F_SETLK, &lock) == -1)
            error = -errno;
    }
    if (!error)
        error = exec_sql(volume, "CREATE TABLE IF NOT EXISTS clipboard_moves (revision INTEGER PRIMARY KEY);");
    if (!error && !exclusive)
        error = exec_sql(volume, "CREATE TABLE IF NOT EXISTS tasks (pid INTEGER PRIMARY KEY, parent INTEGER, windows INTEGER, name TEXT);");
    if (!error)
        error = seed_bundle(volume);
    if (!error)
        error = migrate_volume(volume);
    if (error)
        volume_close(volume);
    return error;
}

void volume_close(struct volume *volume)
{
    sqlite3_close(volume->db);
    if (volume->lock != -1)
        close(volume->lock);
    free(volume->path);
    *volume = (struct volume){.lock = -1};
}

int volume_disconnect(struct volume *volume)
{
    int error = sql_error(sqlite3_close(volume->db));
    if (!error)
        volume->db = NULL;
    return error;
}

int volume_reconnect(struct volume *volume, bool fork_child)
{
    if (fork_child) {
        struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_len = 1};
        int result;
        do {
            result = fcntl(volume->lock, F_SETLKW, &lock);
        } while (result < 0 && errno == EINTR);
        if (result < 0)
            return -errno;
    }
    int error = sql_error(sqlite3_open_v2(volume->path, &volume->db, SQLITE_OPEN_READWRITE, NULL));
    if (!error)
        error = sql_error(sqlite3_busy_timeout(volume->db, 8000));
    return error;
}

bool volume_task_alive(struct volume *volume, pid_t pid)
{
    if (pid == getpid())
        return true;
    // Byte zero protects the volume lifetime. Each guest process owns its
    // PID's byte exclusively, and the OS releases it even on abnormal exit.
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = pid, .l_len = 1};
    return pid > 0 && fcntl(volume->lock, F_GETLK, &lock) != -1 && lock.l_type != F_UNLCK &&
        lock.l_pid == pid;
}

int volume_task_set(struct volume *volume, const struct volume_task *task)
{
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = task->pid, .l_len = 1};
    if (fcntl(volume->lock, F_SETLK, &lock) == -1)
        return -errno;
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "INSERT INTO tasks VALUES (?,?,?,?)"
        " ON CONFLICT(pid) DO UPDATE SET parent=excluded.parent, windows=excluded.windows,"
        " name=excluded.name");
    if (!error) {
        sqlite3_bind_int(stmt, 1, task->pid);
        sqlite3_bind_int(stmt, 2, task->parent);
        sqlite3_bind_int(stmt, 3, task->windows);
        sqlite3_bind_text(stmt, 4, task->name, -1, SQLITE_STATIC);
        error = finish(stmt);
    }
    return error;
}

void volume_task_remove(struct volume *volume, pid_t pid)
{
    sqlite3_stmt *stmt;
    if (!prepare(volume, &stmt, "DELETE FROM tasks WHERE pid=?")) {
        sqlite3_bind_int(stmt, 1, pid);
        finish(stmt);
    }
}

int volume_tasks(struct volume *volume, size_t capacity, volume_task_entry entry, void *context)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "SELECT pid,parent,windows,name FROM tasks ORDER BY pid");
    if (error)
        return error;
    size_t used = 0;
    while (used < capacity) {
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE)
            break;
        if (rc != SQLITE_ROW) {
            error = sql_error(rc);
            break;
        }
        struct volume_task task = {
            .pid = sqlite3_column_int(stmt, 0),
            .parent = sqlite3_column_int(stmt, 1),
            .windows = sqlite3_column_int(stmt, 2),
        };
        const unsigned char *name = sqlite3_column_text(stmt, 3);
        if (!name || !volume_task_alive(volume, task.pid))
            continue;
        snprintf(task.name, sizeof(task.name), "%s", name);
        error = entry(context, &task);
        if (error)
            break;
        used++;
    }
    sqlite3_finalize(stmt);
    return error ? error : (int)used;
}

int volume_path(const char *cwd, const char *path, char out[XJ_PATH])
{
    if (!*path)
        return -ENOENT;

    size_t length = *path == '/' ? 1 : strlen(cwd);
    if (length == 1)
        out[0] = '/';
    else
        memcpy(out, cwd, length);

    while (*path) {
        path += strspn(path, "/");
        size_t part = strcspn(path, "/");
        if (!part)
            break;
        if (part == 2 && !memcmp(path, "..", 2)) {
            while (length > 1 && out[length - 1] != '/')
                length--;
            if (length > 1)
                length--;
        } else if (part != 1 || *path != '.') {
            if (part >= XJ_NAME || length + part + (length > 1) >= XJ_PATH)
                return -ENAMETOOLONG;
            if (length > 1)
                out[length++] = '/';
            memcpy(out + length, path, part);
            length += part;
        }
        path += part;
    }
    out[length] = 0;
    return 0;
}

static struct node read_node(sqlite3_stmt *stmt, int first)
{
    return (struct node){
        .id = sqlite3_column_int64(stmt, first),
        .size = sqlite3_column_int64(stmt, first + 1),
        .mode = (unsigned)sqlite3_column_int(stmt, first + 2),
        .access = {sqlite3_column_int64(stmt, first + 3), sqlite3_column_int(stmt, first + 4)},
        .modify = {sqlite3_column_int64(stmt, first + 5), sqlite3_column_int(stmt, first + 6)},
        .change = {sqlite3_column_int64(stmt, first + 7), sqlite3_column_int(stmt, first + 8)},
    };
}

static int stat_row(sqlite3_stmt *stmt, struct node *node)
{
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW)
        *node = read_node(stmt, 0);
    sqlite3_finalize(stmt);
    return rc == SQLITE_ROW ? 0 : (rc == SQLITE_DONE ? -ENOENT : sql_error(rc));
}

int volume_stat(struct volume *volume, const char *path, struct node *node)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "SELECT " NODE_COLUMNS " FROM nodes WHERE path=?");
    if (error)
        return error;
    bind_path(stmt, 1, path);
    return stat_row(stmt, node);
}

int volume_fstat(struct volume *volume, int64_t id, struct node *node)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "SELECT " NODE_COLUMNS " FROM nodes WHERE id=?");
    if (error)
        return error;
    sqlite3_bind_int64(stmt, 1, id);
    return stat_row(stmt, node);
}

int volume_fdpath(struct volume *volume, int64_t id, char out[XJ_PATH])
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "SELECT path FROM nodes WHERE id=? AND path IS NOT NULL");
    if (error)
        return error;
    sqlite3_bind_int64(stmt, 1, id);
    int rc = sqlite3_step(stmt);
    error = rc == SQLITE_DONE ? -ENOENT : sql_error(rc);
    if (rc == SQLITE_ROW) {
        size_t length = (size_t)sqlite3_column_bytes(stmt, 0);
        error = length < XJ_PATH ? 0 : -ENAMETOOLONG;
        if (!error)
            memcpy(out, sqlite3_column_text(stmt, 0), length + 1);
    }
    sqlite3_finalize(stmt);
    return error;
}

static int check_parent(struct volume *volume, const char *path)
{
    char parent[XJ_PATH];
    size_t length = strrchr(path, '/') - path;
    if (!length) {
        strcpy(parent, "/");
    } else {
        memcpy(parent, path, length);
        parent[length] = 0;
    }

    struct node node;
    int error = volume_stat(volume, parent, &node);
    if (!error && !S_ISDIR(node.mode))
        error = -ENOTDIR;
    return error;
}

static int insert_node(struct volume *volume, const char *path, unsigned mode)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "INSERT INTO nodes(path,mode) VALUES(?,?)");
    if (error)
        return error;
    bind_path(stmt, 1, path);
    sqlite3_bind_int(stmt, 2, mode);
    return finish(stmt);
}

static int find_or_create(struct volume *volume, const char *path, unsigned mode, bool exclusive,
                          struct node *node)
{
    int error = volume_stat(volume, path, node);
    if (error == -ENOENT) {
        error = check_parent(volume, path);
        if (!error)
            error = insert_node(volume, path, mode);
        if (!error)
            error = volume_fstat(volume, sqlite3_last_insert_rowid(volume->db), node);
    } else if (!error && exclusive) {
        error = -EEXIST;
    }
    return error;
}

int volume_create(struct volume *volume, const char *path, unsigned mode, bool exclusive,
                  struct node *node)
{
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    return transaction_end(volume, find_or_create(volume, path, mode, exclusive, node));
}

static int directory_empty(struct volume *volume, const char *path)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt,
        "SELECT 1 FROM nodes WHERE substr(path,1,length(?1)+1)=?1||'/' LIMIT 1");
    if (error)
        return error;
    bind_path(stmt, 1, path);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_ROW ? -ENOTEMPTY : sql_error(rc);
}

static int unlink_node(struct volume *volume, int64_t id)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "UPDATE nodes SET path=NULL," CHANGE_TIME " WHERE id=?");
    if (error)
        return error;
    sqlite3_bind_int64(stmt, 1, id);
    return finish(stmt);
}

int volume_remove(struct volume *volume, const char *path, bool directory)
{
    if (!strcmp(path, "/"))
        return -EBUSY;
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node node;
    error = volume_stat(volume, path, &node);
    if (!error && S_ISDIR(node.mode) != directory)
        error = directory ? -ENOTDIR : -EISDIR;
    if (!error && directory)
        error = directory_empty(volume, path);
    if (!error)
        error = unlink_node(volume, node.id);
    return transaction_end(volume, error);
}

int volume_rename(struct volume *volume, const char *from, const char *to)
{
    if (!strcmp(from, "/") || !strcmp(to, "/"))
        return -EBUSY;
    size_t length = strlen(from);
    if (!strncmp(to, from, length) && to[length] == '/')
        return -EINVAL;

    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node source, target;
    error = volume_stat(volume, from, &source);
    if (!error && !strcmp(from, to))
        return transaction_end(volume, 0);
    if (!error)
        error = check_parent(volume, to);
    if (!error) {
        int result = volume_stat(volume, to, &target);
        if (!result) {
            if (S_ISDIR(source.mode) != S_ISDIR(target.mode))
                error = S_ISDIR(target.mode) ? -EISDIR : -ENOTDIR;
            if (!error && S_ISDIR(target.mode))
                error = directory_empty(volume, to);
            if (!error)
                error = unlink_node(volume, target.id);
        } else if (result != -ENOENT) {
            error = result;
        }
    }

    sqlite3_stmt *stmt;
    if (!error)
        error = prepare(volume, &stmt,
            "SELECT 1 FROM nodes WHERE substr(path,1,length(?1)+1)=?1||'/'"
            " AND length(CAST(?2||substr(path,length(?1)+1) AS BLOB))>=1024 LIMIT 1");
    if (!error) {
        bind_path(stmt, 1, from);
        bind_path(stmt, 2, to);
        int rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW)
            error = -ENAMETOOLONG;
        else
            error = sql_error(rc);
        sqlite3_finalize(stmt);
    }
    if (!error)
        error = prepare(volume, &stmt,
            "UPDATE nodes SET path=?2||substr(path,length(?1)+1),"
            " ctime=CASE WHEN path=?1 THEN " NOW_SECONDS " ELSE ctime END,"
            " ctime_ns=CASE WHEN path=?1 THEN 0 ELSE ctime_ns END"
            " WHERE path=?1 OR substr(path,1,length(?1)+1)=?1||'/'");
    if (!error) {
        bind_path(stmt, 1, from);
        bind_path(stmt, 2, to);
        error = finish(stmt);
    }
    return transaction_end(volume, error);
}

int volume_mode(struct volume *volume, int64_t id, unsigned mode)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "UPDATE nodes SET mode=(mode & ~511)|?," CHANGE_TIME " WHERE id=?");
    if (error)
        return error;
    sqlite3_bind_int(stmt, 1, mode & 0777);
    sqlite3_bind_int64(stmt, 2, id);
    return finish(stmt);
}

int volume_set_times(struct volume *volume, int64_t id, const struct timespec times[2])
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) < 0)
        return -errno;
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt,
        "UPDATE nodes SET atime=coalesce(?1,atime,mtime),atime_ns=coalesce(?2,atime_ns),"
        " mtime=coalesce(?3,mtime),mtime_ns=coalesce(?4,mtime_ns),ctime=?5,ctime_ns=?6 WHERE id=?7");
    if (error)
        return error;
    for (int i = 0; i < 2; i++) {
        if (times[i].tv_nsec == UTIME_OMIT)
            continue;
        const struct timespec *value = times[i].tv_nsec == UTIME_NOW ? &now : &times[i];
        sqlite3_bind_int64(stmt, 2 * i + 1, value->tv_sec);
        sqlite3_bind_int(stmt, 2 * i + 2, (int)value->tv_nsec);
    }
    sqlite3_bind_int64(stmt, 5, now.tv_sec);
    sqlite3_bind_int(stmt, 6, (int)now.tv_nsec);
    sqlite3_bind_int64(stmt, 7, id);
    error = finish(stmt);
    return !error && !sqlite3_changes(volume->db) ? -ENOENT : error;
}

int volume_list(struct volume *volume, const char *path, volume_entry entry, void *ctx)
{
    struct node node;
    int error = volume_stat(volume, path, &node);
    if (error || !S_ISDIR(node.mode))
        return error ? error : -ENOTDIR;
    char prefix[XJ_PATH + 1];
    snprintf(prefix, sizeof(prefix), "%s%s", path, strcmp(path, "/") ? "/" : "");
    sqlite3_stmt *stmt;
    error = prepare(volume, &stmt,
        "SELECT substr(path,length(?1)+1)," NODE_COLUMNS " FROM nodes"
        " WHERE substr(path,1,length(?1))=?1 AND length(path)>length(?1)"
        " AND instr(substr(path,length(?1)+1),'/')=0 ORDER BY path");
    if (error)
        return error;
    bind_path(stmt, 1, prefix);
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        node = read_node(stmt, 1);
        error = entry(ctx, (const char *)sqlite3_column_text(stmt, 0), &node);
        if (error)
            break;
    }
    sqlite3_finalize(stmt);
    return rc == SQLITE_ROW ? error : sql_error(rc);
}

static int resize_node(struct volume *volume, int64_t id, int64_t size)
{
    if (size < 0 || size > XJ_FILE_LIMIT)
        return size < 0 ? -EINVAL : -EFBIG;
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt,
        "UPDATE nodes SET data=CASE WHEN ?1=0 THEN X'' WHEN length(data)>=?1 THEN substr(data,1,?1)"
        " ELSE CAST(data||zeroblob(?1-length(data)) AS BLOB) END," MODIFY_TIME " WHERE id=?2");
    if (error)
        return error;
    sqlite3_bind_int64(stmt, 1, size);
    sqlite3_bind_int64(stmt, 2, id);
    return finish(stmt);
}

int volume_resize(struct volume *volume, int64_t id, int64_t size)
{
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node node;
    error = volume_fstat(volume, id, &node);
    if (!error)
        error = S_ISREG(node.mode) ? resize_node(volume, id, size) : -EISDIR;
    return transaction_end(volume, error);
}

int volume_allocate(struct volume *volume, int64_t id, int64_t size)
{
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node node;
    error = volume_fstat(volume, id, &node);
    if (!error && !S_ISREG(node.mode))
        error = -ENODEV;
    if (!error && size > node.size)
        error = resize_node(volume, id, size);
    return transaction_end(volume, error);
}

ssize_t volume_read(struct volume *volume, int64_t id, void *data, size_t length, int64_t offset)
{
    if (offset < 0)
        return -EINVAL;
    if (offset >= XJ_FILE_LIMIT || !length)
        return 0;
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "SELECT mode,substr(data,?,?) FROM nodes WHERE id=?");
    if (error)
        return error;
    sqlite3_bind_int64(stmt, 1, offset + 1);
    sqlite3_bind_int64(stmt, 2, length > XJ_FILE_LIMIT ? XJ_FILE_LIMIT : (int64_t)length);
    sqlite3_bind_int64(stmt, 3, id);

    int rc = sqlite3_step(stmt);
    ssize_t result = rc == SQLITE_DONE ? -ENOENT : sql_error(rc);
    if (rc == SQLITE_ROW) {
        if (S_ISDIR(sqlite3_column_int(stmt, 0))) {
            result = -EISDIR;
        } else {
            result = sqlite3_column_bytes(stmt, 1);
            if (result)
                memcpy(data, sqlite3_column_blob(stmt, 1), (size_t)result);
        }
    }
    sqlite3_finalize(stmt);
    return result;
}

static int write_node(struct volume *volume, const struct node *node, const void *data,
                      size_t length, int64_t start)
{
    if (!S_ISREG(node->mode))
        return -EISDIR;
    if (start > XJ_FILE_LIMIT || length > (size_t)(XJ_FILE_LIMIT - start))
        return -EFBIG;

    int64_t id = node->id;
    int error = 0;
    if (start + (int64_t)length > node->size)
        error = resize_node(volume, id, start + (int64_t)length);
    sqlite3_blob *blob = NULL;
    if (!error)
        error = sql_error(sqlite3_blob_open(volume->db, "main", "nodes", "data", id, 1, &blob));
    if (!error)
        error = sql_error(sqlite3_blob_write(blob, data, (int)length, (int)start));
    int close_error = sql_error(sqlite3_blob_close(blob));
    if (!error)
        error = close_error;

    sqlite3_stmt *stmt;
    if (!error)
        error = prepare(volume, &stmt, "UPDATE nodes SET " MODIFY_TIME " WHERE id=?");
    if (!error) {
        sqlite3_bind_int64(stmt, 1, id);
        error = finish(stmt);
    }
    return error;
}

ssize_t volume_write(struct volume *volume, int64_t id, const void *data, size_t length,
                     int64_t *offset, bool append)
{
    if (*offset < 0)
        return -EINVAL;
    if (!length)
        return 0;
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node node;
    error = volume_fstat(volume, id, &node);
    int64_t start = *offset;
    if (!error) {
        if (append)
            start = node.size;
        error = write_node(volume, &node, data, length, start);
    }
    error = transaction_end(volume, error);
    if (error)
        return error;
    *offset = start + (int64_t)length;
    return (ssize_t)length;
}

ssize_t volume_write_path(struct volume *volume, const char *path, const void *data,
                          size_t length, int64_t offset)
{
    if (offset < 0)
        return -EINVAL;
    if (!length)
        return 0;
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node node;
    error = find_or_create(volume, path, S_IFREG | 0644, false, &node);
    if (!error)
        error = write_node(volume, &node, data, length, offset);
    error = transaction_end(volume, error);
    return error ? error : (ssize_t)length;
}

int volume_image_bounded(struct volume *volume, const char *path, void **image, size_t *size,
                         size_t limit)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt,
        "SELECT mode,length(data),CASE WHEN length(data)<=?2 THEN data END FROM nodes WHERE path=?1");
    if (error)
        return error;
    bind_path(stmt, 1, path);
    sqlite3_bind_int64(stmt, 2, limit);
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        if (!S_ISREG(sqlite3_column_int(stmt, 0))) {
            error = -EISDIR;
        } else if ((uint64_t)sqlite3_column_int64(stmt, 1) > limit) {
            error = -EFBIG;
        } else {
            *size = (size_t)sqlite3_column_bytes(stmt, 2);
            *image = malloc(*size ? *size : 1);
            if (!*image)
                error = -ENOMEM;
            else if (*size)
                memcpy(*image, sqlite3_column_blob(stmt, 2), *size);
        }
    } else {
        error = rc == SQLITE_DONE ? -ENOENT : sql_error(rc);
    }
    sqlite3_finalize(stmt);
    return error;
}

int volume_image(struct volume *volume, const char *path, void **image, size_t *size)
{
    return volume_image_bounded(volume, path, image, size, XJ_FILE_LIMIT);
}

int volume_replace(struct volume *volume, const char *path, const void *data, size_t size,
                   unsigned mode)
{
    if (size > XJ_FILE_LIMIT)
        return -EFBIG;
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    struct node node;
    error = volume_stat(volume, path, &node);
    if (error == -ENOENT) {
        error = check_parent(volume, path);
        if (!error)
            error = insert_node(volume, path, S_IFREG | (mode & 0777));
    } else if (!error && !S_ISREG(node.mode)) {
        error = -EISDIR;
    }

    sqlite3_stmt *stmt;
    if (!error)
        error = prepare(volume, &stmt, "UPDATE nodes SET data=?," MODIFY_TIME " WHERE path=?");
    if (!error) {
        sqlite3_bind_blob(stmt, 1, data, (int)size, SQLITE_STATIC);
        bind_path(stmt, 2, path);
        error = finish(stmt);
    }
    return transaction_end(volume, error);
}

int volume_clipboard(struct volume *volume, void **data, size_t *size, uint64_t *revision)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "SELECT id,text FROM clipboard WHERE id>0 LIMIT 1");
    if (error)
        return error;
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *size = (size_t)sqlite3_column_bytes(stmt, 1);
        *revision = sqlite3_column_int64(stmt, 0);
        *data = malloc(*size ? *size : 1);
        if (!*data) {
            error = -ENOMEM;
        } else if (*size) {
            memcpy(*data, sqlite3_column_blob(stmt, 1), *size);
        }
    } else {
        error = rc == SQLITE_DONE ? -ENODATA : sql_error(rc);
    }
    sqlite3_finalize(stmt);
    return error;
}

int64_t volume_set_clipboard(struct volume *volume, const void *data, size_t size)
{
    if (size > 65 * 1024 * 1024)
        return -EFBIG;
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    sqlite3_stmt *stmt;
    int64_t revision = 0;
    error = prepare(volume, &stmt, "SELECT COALESCE(MAX(abs(id)),0)+1 FROM clipboard");
    if (!error) {
        int result = sqlite3_step(stmt);
        if (result == SQLITE_ROW)
            revision = sqlite3_column_int64(stmt, 0);
        else
            error = sql_error(result);
        sqlite3_finalize(stmt);
        if (!error && (revision <= 0 || revision == INT64_MAX))
            error = -EOVERFLOW;
    }
    if (!error)
        error = exec_sql(volume, "DELETE FROM clipboard");
    if (!error)
        error = prepare(volume, &stmt, "INSERT INTO clipboard VALUES(?,?)");
    if (!error) {
        sqlite3_bind_int64(stmt, 1, revision);
        sqlite3_bind_blob(stmt, 2, data, (int)size, SQLITE_STATIC);
        error = finish(stmt);
    }
    error = transaction_end(volume, error);
    return error ? error : revision;
}

int volume_clear_clipboard(struct volume *volume, uint64_t revision)
{
    sqlite3_stmt *stmt;
    int error = prepare(volume, &stmt, "UPDATE clipboard SET id=-id,text=X'' WHERE id=?");
    if (error)
        return error;
    sqlite3_bind_int64(stmt, 1, revision);
    error = finish(stmt);
    return error ? error : sqlite3_changes(volume->db) == 1 ? 0 : -ESTALE;
}

static int clipboard_lock(struct volume *volume, uint64_t revision, short type)
{
    if (!revision || revision >= INT64_MAX)
        return -EINVAL;
    // Byte zero protects volume initialization. Revisions use individual locks.
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = revision, .l_len = 1};
    if (fcntl(volume->lock, F_SETLK, &lock) == 0)
        return 0;
    return errno == EACCES || errno == EAGAIN ? -EBUSY : -errno;
}

int volume_clipboard_claim(struct volume *volume, uint64_t revision)
{
    int error = clipboard_lock(volume, revision, F_WRLCK);
    if (error)
        return error;
    sqlite3_stmt *stmt;
    error = prepare(volume, &stmt, "SELECT 1 FROM clipboard_moves WHERE revision=?");
    if (!error) {
        sqlite3_bind_int64(stmt, 1, revision);
        int rc = sqlite3_step(stmt);
        error = rc == SQLITE_ROW ? -EBUSY : sql_error(rc);
        sqlite3_finalize(stmt);
    }
    if (error)
        volume_clipboard_release(volume, revision);
    return error;
}

int volume_clipboard_consume(struct volume *volume, uint64_t revision)
{
    int error = exec_sql(volume, "BEGIN IMMEDIATE");
    if (error)
        return error;
    sqlite3_stmt *stmt;
    error = prepare(volume, &stmt, "INSERT INTO clipboard_moves VALUES(?)");
    if (!error) {
        sqlite3_bind_int64(stmt, 1, revision);
        error = finish(stmt);
    }
    if (!error) {
        error = volume_clear_clipboard(volume, revision);
        if (error == -ESTALE)
            error = 0;
    }
    return transaction_end(volume, error);
}

void volume_clipboard_release(struct volume *volume, uint64_t revision)
{
    clipboard_lock(volume, revision, F_UNLCK);
}
