#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <archive.h>
#include <archive_entry.h>
#include <fts.h>

#define ISH_INTERNAL
#include "fs/fake-db.h"
#include "fs/hostfs-format.h"
#include "fs/sqlutil.h"
#include "tools/fakefs.h"
#include "util/fchdir.h"
#include "misc.h"

#ifndef MAX_PATH
#define MAX_PATH 4096
#endif

// I have a weird way of error handling
#define FILL_ERR(_type, _code, _message) do { \
    err_out->line = __LINE__; \
    err_out->type = _type; \
    err_out->code = _code; \
    err_out->message = strdup(_message); \
    return false; \
} while (0)
#define ARCHIVE_ERR(archive) FILL_ERR(ERR_ARCHIVE, archive_errno(archive), archive_error_string(archive))
#define POSIX_ERR() FILL_ERR(ERR_POSIX, errno, strerror(errno))
#define POSIX_ERR_WITH(_message) do { \
    err_out->line = __LINE__; \
    err_out->type = ERR_POSIX; \
    err_out->code = errno; \
    err_out->message = strdup(_message); \
    return false; \
} while (0)
#undef HANDLE_ERR // for sqlite
#define HANDLE_ERR(db) FILL_ERR(ERR_SQLITE, sqlite3_extended_errcode(db), sqlite3_errmsg(db))
#define CANCEL() FILL_ERR(ERR_CANCELLED, 0, "");

static bool progress_update(struct progress *p, double progress, const char *message) {
    bool cancelled = false;
    if (p && p->callback)
        p->callback(p->cookie, progress, message, &cancelled);
    return !cancelled;
}

// This isn't linked with ish which is why there's so much copy/pasted code

// I hate this code
static bool path_normalize(const char *path, char *out) {
#define ends_path(c) (c == '\0' || c == '/')
    // normalized format:
    // ( '/' path-component ) *
    while (path[0] != '\0') {
        while (path[0] == '/')
            path++;
        if (path[0] == '\0')
            break; // if the path ends with a slash
        // path points to the start of a path component
        if (path[0] == '.' && path[1] == '.' && ends_path(path[2]))
            return false; // no dotdot allowed!
        if (path[0] == '.' && ends_path(path[1])) {
            path++;
        } else {
            *out++ = '/';
            while (path[0] != '/' && path[0] != '\0')
                *out++ = *path++;
        }
    }
    *out = '\0';
    return true;
}

static const char *schema = Q(
    create table meta (id integer unique default 0, db_inode integer);
    insert into meta (db_inode) values (0);
    create table stats (inode integer primary key, stat blob);
    create table paths (path blob primary key, inode integer references stats(inode));
    create index inode_to_path on paths (inode, path);
    // no index is needed on stats, because the rows are ordered by the primary key
    pragma user_version=3;
);

bool fakefs_import(const char *archive_path, const char *fs, struct fakefsify_error *err_out, struct progress p) {
    int err = mkdir(fs, 0777);
    if (err < 0)
        POSIX_ERR();

    // make the data root dir
    char path_tmp[PATH_MAX];
    snprintf(path_tmp, sizeof(path_tmp), "%s/data", fs);
    err = mkdir(path_tmp, 0777);
    int root_fd = open(path_tmp, O_RDONLY);
    if (root_fd < 0)
        POSIX_ERR();

    // open the database
    snprintf(path_tmp, sizeof(path_tmp), "%s/meta.db", fs);
    sqlite3 *db;
    err = sqlite3_open_v2(path_tmp, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    CHECK_ERR();
    EXEC("pragma journal_mode=wal")
    EXEC("begin");
    EXEC(schema);

    // open the archive
    struct archive *archive = archive_read_new();
    if (archive == NULL)
        ARCHIVE_ERR(archive);
    archive_read_support_filter_gzip(archive);
    archive_read_support_format_tar(archive);
    if (archive_read_open_filename(archive, archive_path, 65536) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);

    struct stat real_stat;
    if (stat(archive_path, &real_stat) < 0)
        POSIX_ERR();
    size_t archive_bytes = real_stat.st_size;

    sqlite3_stmt *insert_stat = PREPARE("insert into stats (stat) values (?)");
    sqlite3_stmt *insert_path = PREPARE("insert or replace into paths values (?, ?)");
    sqlite3_stmt *insert_hardlink = PREPARE("insert or replace into paths values (?, (select inode from paths where path = ? limit 1))");

    bool archive_has_root = false;

    // do actual shit
    struct archive_entry *entry;
    while ((err = archive_read_next_header(archive, &entry)) == ARCHIVE_OK) {
        char entry_path[MAX_PATH];
        if (!path_normalize(archive_entry_pathname(entry), entry_path)) {
            // Avoid pwnage
            fprintf(stderr, "warning: skipped possible path traversal %s\n", archive_entry_pathname(entry));
            continue;
        }
        if (!progress_update(&p, (double) archive_filter_bytes(archive, -1) / archive_bytes, entry_path))
            CANCEL();
        if (strcmp(entry_path, "") == 0)
            archive_has_root = true;

        const char *hardlink = archive_entry_hardlink(entry);
        if (hardlink) {
            char hardlink_path[MAX_PATH];
            if (!path_normalize(hardlink, hardlink_path)) {
                fprintf(stderr, "warning: almost pwned by hardlink %s\n", hardlink);
                continue;
            }
            if (linkat(root_fd, fix_path(hardlink_path), root_fd, fix_path(entry_path), 0) < 0)
                POSIX_ERR();
            sqlite3_bind_blob64(insert_hardlink, 1, entry_path, strlen(entry_path), SQLITE_TRANSIENT);
            sqlite3_bind_blob64(insert_hardlink, 2, hardlink_path, strlen(hardlink_path), SQLITE_TRANSIENT);
            STEP_RESET(insert_hardlink);
            continue;
        }

        // mkdir -p
        char *entry_path_copy = strdup(entry_path);
        char *slash = entry_path_copy;
        while ((slash = strchr(*slash ? slash + 1 : slash, '/')) != NULL) {
            *slash = '\0';
            int err = mkdirat(root_fd, fix_path(entry_path_copy), 0777);
            *slash = '/';
            if (err < 0) {
                if (errno == EEXIST) continue;
                POSIX_ERR();
            }
        }
        free(entry_path_copy);

        int fd = -1;
        // first, create node
        switch (archive_entry_filetype(entry)) {
            case AE_IFREG:
            case AE_IFLNK:
            case AE_IFBLK:
            case AE_IFCHR:
            case AE_IFSOCK:
                fd = openat(root_fd, fix_path(entry_path), O_WRONLY | O_CREAT | O_TRUNC, 0666);
                if (fd < 0) {
                    if (errno == EISDIR) continue; // assuming it's case insensitivity
                    POSIX_ERR();
                }
                break;

            case AE_IFDIR:
                err = mkdirat(root_fd, fix_path(entry_path), 0777);
                if (err < 0 && errno != EEXIST)
                    POSIX_ERR();
                break;

            case AE_IFIFO:
                lock_fchdir(root_fd);
                err = mkfifo(fix_path(entry_path), 0666);
                unlock_fchdir();
                break;
        }
        // second, fill in contents, if needed
        switch (archive_entry_filetype(entry)) {
            case AE_IFREG:
                if (archive_read_data_into_fd(archive, fd) != ARCHIVE_OK)
                    ARCHIVE_ERR(archive);
                break;

            case AE_IFLNK:
                err = (int) write(fd, archive_entry_symlink(entry), strlen(archive_entry_symlink(entry)));
                if (err < 0)
                    POSIX_ERR();
                break;

            case AE_IFDIR:
            case AE_IFBLK:
            case AE_IFCHR:
            case AE_IFSOCK:
            case AE_IFIFO:
                break;
        }
        if (fd != -1)
            close(fd);

        struct timespec times[2] = {
            // for utimes, atime is first, mtime is second
            {.tv_sec = archive_entry_atime(entry), .tv_nsec = archive_entry_atime_nsec(entry)},
            {.tv_sec = archive_entry_mtime(entry), .tv_nsec = archive_entry_mtime_nsec(entry)},
            // utimes cannot set ctime
        };
        if (!archive_entry_atime_is_set(entry))
            times[0].tv_nsec = UTIME_OMIT;
        if (!archive_entry_mtime_is_set(entry))
            times[1].tv_nsec = UTIME_OMIT;
        err = utimensat(root_fd, fix_path(entry_path), times, 0);
        if (err < 0)
            POSIX_ERR();

        struct ish_stat stat = {
            .mode = (uint32_t) archive_entry_mode(entry),
            .uid = (uint32_t) archive_entry_uid(entry),
            .gid = (uint32_t) archive_entry_gid(entry),
            .rdev = (uint32_t) archive_entry_rdev(entry),
        };
        sqlite3_bind_blob64(insert_stat, 1, &stat, sizeof(stat), SQLITE_TRANSIENT);
        STEP_RESET(insert_stat);
        sqlite3_bind_blob64(insert_path, 1, entry_path, strlen(entry_path), SQLITE_TRANSIENT);
        sqlite3_bind_int64(insert_path, 2, sqlite3_last_insert_rowid(db));
        STEP_RESET(insert_path);
    }
    if (err != ARCHIVE_EOF)
        ARCHIVE_ERR(archive);

    // Add a path entry for the root if it's missing
    if (!archive_has_root) {
        struct ish_stat stat = {.mode = S_IFDIR | 0755};
        sqlite3_bind_blob64(insert_stat, 1, &stat, sizeof(stat), SQLITE_TRANSIENT);
        STEP_RESET(insert_stat);
        sqlite3_bind_blob64(insert_path, 1, "", 0, SQLITE_TRANSIENT);
        sqlite3_bind_int64(insert_path, 2, sqlite3_last_insert_rowid(db));
        STEP_RESET(insert_path);
    }

    FINALIZE(insert_stat);
    FINALIZE(insert_path);
    FINALIZE(insert_hardlink);
    EXEC("commit");
    sqlite3_close(db);
    close(root_fd);

    if (archive_read_free(archive) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);
    return true;
}

bool fakefs_export(const char *fs, const char *archive_path, struct fakefsify_error *err_out, struct progress p) {
    // open the archive
    struct archive *archive = archive_write_new();
    if (archive == NULL)
        ARCHIVE_ERR(archive);
    archive_write_add_filter_gzip(archive);
    archive_write_set_format_pax(archive);
    if (archive_write_open_filename(archive, archive_path) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);

    // open the data root dir
    char path_tmp[PATH_MAX];
    snprintf(path_tmp, sizeof(path_tmp), "%s/data", fs);
    int root_fd = open(path_tmp, O_RDONLY);
    if (root_fd < 0)
        POSIX_ERR();

    // open the database
    snprintf(path_tmp, sizeof(path_tmp), "%s/meta.db", fs);
    sqlite3 *db;
    int err = sqlite3_open_v2(path_tmp, &db, SQLITE_OPEN_READONLY, NULL);
    CHECK_ERR();
    EXEC("begin");

    sqlite3_stmt *count_stmt = PREPARE("select count(path) from paths");
    STEP(count_stmt);
    int64_t paths_total = sqlite3_column_int64(count_stmt, 0);
    FINALIZE(count_stmt);
    int64_t paths_done = 0;

    struct archive_entry_linkresolver *linkresolver = archive_entry_linkresolver_new();
    archive_entry_linkresolver_set_strategy(linkresolver, ARCHIVE_FORMAT_TAR_PAX_INTERCHANGE);

    sqlite3_stmt *query = PREPARE("select path, inode, stat from paths, stats using (inode)");
    while (STEP(query)) {
        struct archive_entry *entry = archive_entry_new();

        const char *path_in_db = sqlite3_column_blob(query, 0);
        size_t path_len = sqlite3_column_bytes(query, 0);
        char *path = malloc(path_len + 2);
        path[0] = '.';
        memcpy(path + 1, path_in_db, path_len);
        path[path_len + 1] = '\0';
        archive_entry_set_pathname(entry, path);

        if (!progress_update(&p, (double) paths_done / paths_total, path))
            CANCEL();

        archive_entry_set_ino64(entry, sqlite3_column_int64(query, 1));
        struct ish_stat stat = *(struct ish_stat *) sqlite3_column_blob(query, 2);
        archive_entry_set_mode(entry, stat.mode);
        archive_entry_set_uid(entry, stat.uid);
        archive_entry_set_gid(entry, stat.gid);
        archive_entry_set_rdev(entry, stat.rdev);

        struct stat real_stat;
        if (fstatat(root_fd, path, &real_stat, 0) < 0) {
            if (errno == ENOENT) {
                printf("skipping %s\n", path);
                goto skip;
            }
            POSIX_ERR();
        }
        archive_entry_set_size(entry, real_stat.st_size);
#if __APPLE__
#define TIMESPEC(x) st_##x##timespec
#elif __linux__
#define TIMESPEC(x) st_##x##tim
#endif
        archive_entry_set_atime(entry, real_stat.st_atime, real_stat.TIMESPEC(a).tv_nsec);
        archive_entry_set_mtime(entry, real_stat.st_mtime, real_stat.TIMESPEC(m).tv_nsec);
        archive_entry_set_ctime(entry, real_stat.st_ctime, real_stat.TIMESPEC(c).tv_nsec);

        int fd = -1;
        S_IFMT;
        if (S_ISREG(stat.mode) || S_ISLNK(stat.mode))
            fd = openat(root_fd, path, O_RDONLY);
        if (S_ISLNK(stat.mode)) {
            char buf[MAX_PATH+1];
            ssize_t len = read(fd, buf, sizeof(buf)-1);
            if (len < 0)
                POSIX_ERR();
            buf[len] = '\0';
            archive_entry_set_symlink(entry, buf);
        }

        struct archive_entry *sparse;
        archive_entry_linkify(linkresolver, &entry, &sparse);
        if (entry != NULL)
            archive_write_header(archive, entry);
        if (sparse != NULL)
            archive_write_header(archive, sparse);

        if (S_ISREG(stat.mode) && archive_entry_size(entry) != 0) {
            char buf[8192];
            ssize_t len;
            while ((len = read(fd, buf, sizeof(buf))) > 0) {
                ssize_t written = archive_write_data(archive, buf, len);
                if (written < 0)
                    ARCHIVE_ERR(archive);
                if (written != len)
                    printf("uh oh\n");
            }
            if (len < 0)
                POSIX_ERR();
        }
        if (fd != -1)
            close(fd);

    skip:
        paths_done++;
        free(path);
        archive_entry_free(entry);
    }

    FINALIZE(query);
    archive_entry_linkresolver_free(linkresolver);
    sqlite3_close(db);
    close(root_fd);
    if (archive_write_close(archive) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);
    archive_write_free(archive);
    return true;
}

// ---- hostfs: the Linux tree is the directory itself -------------------------

// Gives the object at rel (relative to root_fd) its Linux ownership and mode,
// as hostfs keeps them. Symlinks have neither to keep.
static int hostfs_apply_meta_at(int root_fd, const char *rel, uint32_t mode, uint32_t uid,
                                uint32_t gid, uint32_t rdev) {
    if (S_ISLNK(mode))
        return 0;
    bool need = hostfs_needs_meta(mode, uid, gid);
    mode_t host_mode = hostfs_host_mode(mode, need);
    if (!need)
        return fchmodat(root_fd, rel, host_mode, 0);
    struct hostfs_meta meta = {
        .magic = HOSTFS_META_MAGIC,
        .version = HOSTFS_META_VERSION,
        .mode = mode,
        .uid = uid,
        .gid = gid,
        .rdev = rdev,
    };
    return hostfs_meta_put_at(root_fd, rel, &meta, host_mode);
}

// Makes rel and everything above it a directory.
static int mkdir_parents_at(int root_fd, char *rel) {
    for (char *slash = rel; (slash = strchr(*slash ? slash + 1 : slash, '/')) != NULL;) {
        *slash = '\0';
        int err = mkdirat(root_fd, rel, 0755);
        *slash = '/';
        if (err < 0 && errno != EEXIST)
            return -1;
    }
    return 0;
}

bool hostfs_import(const char *archive_path, const char *fs, struct fakefsify_error *err_out, struct progress p) {
    if (mkdir(fs, 0755) < 0)
        POSIX_ERR();
    int root_fd = open(fs, O_RDONLY | O_DIRECTORY);
    if (root_fd < 0)
        POSIX_ERR();

    struct archive *archive = archive_read_new();
    if (archive == NULL)
        ARCHIVE_ERR(archive);
    archive_read_support_filter_gzip(archive);
    archive_read_support_format_tar(archive);
    if (archive_read_open_filename(archive, archive_path, 65536) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);

    struct stat real_stat;
    if (stat(archive_path, &real_stat) < 0)
        POSIX_ERR();
    size_t archive_bytes = real_stat.st_size;

    struct archive_entry *entry;
    int err;
    while ((err = archive_read_next_header(archive, &entry)) == ARCHIVE_OK) {
        char entry_path[MAX_PATH];
        if (!path_normalize(archive_entry_pathname(entry), entry_path)) {
            fprintf(stderr, "warning: skipped possible path traversal %s\n", archive_entry_pathname(entry));
            continue;
        }
        if (!progress_update(&p, (double) archive_filter_bytes(archive, -1) / archive_bytes, entry_path))
            CANCEL();

        // Components the volume cannot hold are stored percent-encoded.
        char rel[MAX_PATH * 4 + 2];
        hostfs_encode_path(fix_path(entry_path), rel);
#define ENTRY_ERR() do { \
            char message[MAX_PATH + 64]; \
            snprintf(message, sizeof message, "%s: %s", entry_path, strerror(errno)); \
            POSIX_ERR_WITH(message); \
        } while (0)

        const char *hardlink = archive_entry_hardlink(entry);
        if (hardlink != NULL) {
            char hardlink_path[MAX_PATH], hardlink_rel[MAX_PATH * 4 + 2];
            if (!path_normalize(hardlink, hardlink_path)) {
                fprintf(stderr, "warning: almost pwned by hardlink %s\n", hardlink);
                continue;
            }
            hostfs_encode_path(fix_path(hardlink_path), hardlink_rel);
            if (linkat(root_fd, hardlink_rel, root_fd, rel, 0) < 0)
                ENTRY_ERR();
            continue;
        }

        if (mkdir_parents_at(root_fd, rel) < 0)
            ENTRY_ERR();

        uint32_t mode = (uint32_t) archive_entry_mode(entry);
        int fd = -1;
        switch (archive_entry_filetype(entry)) {
            case AE_IFREG:
            case AE_IFCHR:
            case AE_IFBLK:
            case AE_IFSOCK:
                // Devices and sockets are empty placeholders: the guest opens the device.
                fd = openat(root_fd, rel, O_WRONLY | O_CREAT | O_EXCL | O_TRUNC, 0600);
                if (fd < 0) {
                    if (errno == EEXIST) {
                        // A name that differs only in case from one already imported: the
                        // volume cannot hold both, and overwriting would hit the other file.
                        fprintf(stderr, "warning: skipped %s, already present in another spelling\n", entry_path);
                        continue;
                    }
                    ENTRY_ERR();
                }
                break;

            case AE_IFLNK:
                err = symlinkat(archive_entry_symlink(entry), root_fd, rel);
                if (err < 0) {
                    if (errno == EEXIST || errno == ENAMETOOLONG) {
                        fprintf(stderr, "warning: skipped symlink %s (%s)\n", entry_path, strerror(errno));
                        continue;
                    }
                    ENTRY_ERR();
                }
                break;

            case AE_IFDIR:
                err = mkdirat(root_fd, rel, 0755);
                if (err < 0 && errno != EEXIST)
                    ENTRY_ERR();
                break;

            case AE_IFIFO:
                lock_fchdir(root_fd);
                err = mkfifo(rel, 0600);
                unlock_fchdir();
                if (err < 0 && errno != EEXIST)
                    ENTRY_ERR();
                break;

            default:
                continue;
        }
        if (archive_entry_filetype(entry) == AE_IFREG) {
            if (archive_read_data_into_fd(archive, fd) != ARCHIVE_OK)
                ARCHIVE_ERR(archive);
        }

        struct timespec times[2] = {
            // for utimes, atime is first, mtime is second
            {.tv_sec = archive_entry_atime(entry), .tv_nsec = archive_entry_atime_nsec(entry)},
            {.tv_sec = archive_entry_mtime(entry), .tv_nsec = archive_entry_mtime_nsec(entry)},
        };
        if (!archive_entry_atime_is_set(entry))
            times[0].tv_nsec = UTIME_OMIT;
        if (!archive_entry_mtime_is_set(entry))
            times[1].tv_nsec = UTIME_OMIT;
        // A time the volume cannot hold is not worth failing the import over.
        if (utimensat(root_fd, rel, times, AT_SYMLINK_NOFOLLOW) < 0 && errno != EINVAL)
            ENTRY_ERR();

        bool need = hostfs_needs_meta(mode, (uint32_t) archive_entry_uid(entry), (uint32_t) archive_entry_gid(entry));
        struct hostfs_meta meta = {
            .magic = HOSTFS_META_MAGIC,
            .version = HOSTFS_META_VERSION,
            .mode = mode,
            .uid = (uint32_t) archive_entry_uid(entry),
            .gid = (uint32_t) archive_entry_gid(entry),
            .rdev = (uint32_t) archive_entry_rdev(entry),
        };
        if (fd >= 0) {
            mode_t host_mode = hostfs_host_mode(mode, need);
            int r = need ? hostfs_meta_put(fd, NULL, &meta, host_mode) : (fchmod(fd, host_mode) < 0 ? -1 : 0);
            int close_err = close(fd);
            if (r < 0)
                ENTRY_ERR();
            if (close_err < 0)
                ENTRY_ERR();
        } else if (hostfs_apply_meta_at(root_fd, rel, mode, meta.uid, meta.gid, meta.rdev) < 0) {
            ENTRY_ERR();
        }
    }
    if (err != ARCHIVE_EOF)
        ARCHIVE_ERR(archive);

    close(root_fd);
    if (archive_read_free(archive) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);
    return true;
}

// The Linux device number for a host one, in the kernel's encoding.
static uint32_t linux_dev_of(dev_t dev) {
    unsigned major_ = (unsigned) major(dev), minor_ = (unsigned) minor(dev);
    return ((minor_ & 0xfff00) << 12) | (major_ << 8) | (minor_ & 0xff);
}

static int count_entries(const char *fs) {
    char *paths[] = {(char *) fs, NULL};
    FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (fts == NULL)
        return -1;
    int n = 0;
    while (fts_read(fts) != NULL)
        n++;
    fts_close(fts);
    return n;
}

bool hostfs_export(const char *fs, const char *archive_path, struct fakefsify_error *err_out, struct progress p) {
    struct archive *archive = archive_write_new();
    if (archive == NULL)
        ARCHIVE_ERR(archive);
    archive_write_add_filter_gzip(archive);
    archive_write_set_format_pax(archive);
    if (archive_write_open_filename(archive, archive_path) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);

    int root_fd = open(fs, O_RDONLY | O_DIRECTORY);
    if (root_fd < 0)
        POSIX_ERR();
    int64_t entries_total = count_entries(fs);
    if (entries_total < 0)
        POSIX_ERR();

    struct archive_entry_linkresolver *linkresolver = archive_entry_linkresolver_new();
    archive_entry_linkresolver_set_strategy(linkresolver, ARCHIVE_FORMAT_TAR_PAX_INTERCHANGE);

    char *paths[] = {(char *) fs, NULL};
    FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if (fts == NULL)
        POSIX_ERR();
    size_t root_len = strlen(fs);
    int64_t entries_done = 0;
    FTSENT *f;
    while ((f = fts_read(fts)) != NULL) {
        entries_done++;
        // fts_path starts with fs; what follows is the path inside the Linux root.
        const char *rel = f->fts_path + root_len;
        if (*rel == '/')
            rel++;

        // FTS_DP is a directory seen for the second time, on the way back up.
        if (f->fts_info == FTS_DP)
            continue;
        if (f->fts_info != FTS_D && f->fts_info != FTS_F && f->fts_info != FTS_SL && f->fts_info != FTS_DEFAULT) {
            fprintf(stderr, "warning: skipped %s/%s while exporting (%s)\n", fs, rel, strerror(f->fts_errno));
            continue;
        }
        char entry_path[MAX_PATH * 4 + 2];
        snprintf(entry_path, sizeof entry_path, ".%s%s", *rel ? "/" : "", rel);
        if (!progress_update(&p, entries_total ? (double) entries_done / entries_total : 1, entry_path))
            CANCEL();

        const struct stat *st = f->fts_statp;
        struct hostfs_meta meta;
        bool have_meta = false;
        if (hostfs_has_marker(st->st_mode)) {
            char meta_rel[HOSTFS_ENCODED_NAME_MAX + 1];
            snprintf(meta_rel, sizeof meta_rel, "%s", *rel ? rel : ".");
            int r = hostfs_meta_get_at(root_fd, meta_rel, &meta);
            if (r < 0)
                POSIX_ERR();
            have_meta = r == 0;
        }

        uint32_t mode;
        if (have_meta)
            mode = meta.mode;
        else if (S_ISLNK(st->st_mode))
            mode = S_IFLNK | 0777;
        else
            mode = (uint32_t) (st->st_mode & (S_IFMT | 07777));

        struct archive_entry *entry = archive_entry_new();
        archive_entry_set_pathname(entry, entry_path);
        archive_entry_set_mode(entry, mode);
        archive_entry_set_uid(entry, have_meta ? meta.uid : 0);
        archive_entry_set_gid(entry, have_meta ? meta.gid : 0);
        archive_entry_set_rdev(entry, have_meta ? meta.rdev : linux_dev_of(st->st_rdev));
        archive_entry_set_size(entry, S_ISREG(mode) ? st->st_size : 0);
        archive_entry_set_ino64(entry, st->st_ino);
        archive_entry_set_dev(entry, st->st_dev);
#if __APPLE__
#define TIMESPEC(x) st_##x##timespec
#else
#define TIMESPEC(x) st_##x##tim
#endif
        archive_entry_set_atime(entry, st->st_atime, st->TIMESPEC(a).tv_nsec);
        archive_entry_set_mtime(entry, st->st_mtime, st->TIMESPEC(m).tv_nsec);
        archive_entry_set_ctime(entry, st->st_ctime, st->TIMESPEC(c).tv_nsec);

        if (S_ISLNK(mode)) {
            char buf[MAX_PATH + 1];
            ssize_t len = readlink(f->fts_accpath, buf, sizeof buf - 1);
            if (len < 0)
                POSIX_ERR();
            buf[len] = '\0';
            archive_entry_set_symlink(entry, buf);
        }

        struct archive_entry *sparse;
        archive_entry_linkify(linkresolver, &entry, &sparse);
        if (entry != NULL)
            archive_write_header(archive, entry);
        if (sparse != NULL)
            archive_write_header(archive, sparse);

        if (S_ISREG(mode) && archive_entry_size(entry) != 0) {
            int fd = open(f->fts_accpath, O_RDONLY);
            if (fd < 0)
                POSIX_ERR();
            char buf[65536];
            ssize_t len;
            while ((len = read(fd, buf, sizeof buf)) > 0) {
                ssize_t written = archive_write_data(archive, buf, len);
                if (written < 0)
                    ARCHIVE_ERR(archive);
            }
            if (len < 0)
                POSIX_ERR();
            close(fd);
        }
        archive_entry_free(entry);
    }
    fts_close(fts);
    archive_entry_linkresolver_free(linkresolver);
    close(root_fd);
    if (archive_write_close(archive) != ARCHIVE_OK)
        ARCHIVE_ERR(archive);
    archive_write_free(archive);
    return true;
}

// One row of the fakefs database: a path and the Linux stat it stands for.
struct fakefs_row {
    char *path; // "" for the root, then "/a/b"
    struct ish_stat stat;
};

bool hostfs_upgrade_from_fakefs(const char *root_dir, struct hostfs_upgrade_report *report,
                                struct fakefsify_error *err_out) {
    memset(report, 0, sizeof *report);
    char path_tmp[PATH_MAX];
    snprintf(path_tmp, sizeof path_tmp, "%s/data", root_dir);
    int root_fd = open(path_tmp, O_RDONLY | O_DIRECTORY);
    if (root_fd < 0)
        POSIX_ERR();

    // Read the whole database before touching anything: a failure here leaves
    // the root exactly as it was.
    snprintf(path_tmp, sizeof path_tmp, "%s/meta.db", root_dir);
    sqlite3 *db;
    int err = sqlite3_open_v2(path_tmp, &db, SQLITE_OPEN_READWRITE, NULL);
    CHECK_ERR();
    sqlite3_stmt *query = PREPARE("select path, stat from paths, stats using (inode)");
    struct fakefs_row *rows = NULL;
    size_t rows_count = 0, rows_cap = 0;
    while (STEP(query)) {
        if (sqlite3_column_bytes(query, 1) != sizeof(struct ish_stat))
            continue;
        if (rows_count == rows_cap) {
            rows_cap = rows_cap ? rows_cap * 2 : 1024;
            rows = realloc(rows, rows_cap * sizeof *rows);
            if (rows == NULL)
                FILL_ERR(ERR_POSIX, ENOMEM, "out of memory");
        }
        size_t len = (size_t) sqlite3_column_bytes(query, 0);
        char *row_path = malloc(len + 1);
        if (row_path == NULL)
            FILL_ERR(ERR_POSIX, ENOMEM, "out of memory");
        memcpy(row_path, sqlite3_column_blob(query, 0), len);
        row_path[len] = '\0';
        rows[rows_count].path = row_path;
        rows[rows_count].stat = *(struct ish_stat *) sqlite3_column_blob(query, 1);
        rows_count++;
    }
    FINALIZE(query);
    sqlite3_close(db);

    // From here on an error in one entry is logged and that entry is left
    // alone: stopping halfway would be no better than going on.
    for (size_t i = 0; i < rows_count; i++) {
        const char *linux_path = rows[i].path;
        uint32_t mode = rows[i].stat.mode;
        uint32_t type = mode & S_IFMT;
        char rel[MAX_PATH * 4 + 2];
        hostfs_encode_path(fix_path(linux_path), rel);
        report->entries++;

        struct stat st;
        if (fstatat(root_fd, rel, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno != ENOENT || (type != S_IFCHR && type != S_IFBLK && type != S_IFSOCK))
                continue; // a path without an object, a leftover or a bind-mount point
            int fd = openat(root_fd, rel, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd < 0) {
                fprintf(stderr, "hostfs conversion: cannot create %s (%s), skipped\n", linux_path, strerror(errno));
                report->skipped++;
                continue;
            }
            close(fd);
            report->placeholders++;
        } else if (type == S_IFCHR || type == S_IFBLK || type == S_IFSOCK) {
            if (!S_ISREG(st.st_mode)) {
                report->skipped++;
                continue;
            }
        }

        if (type == S_IFCHR || type == S_IFBLK || type == S_IFSOCK) {
            // An empty regular file that the database calls a device: the
            // attribute is what makes it one.
            if (hostfs_apply_meta_at(root_fd, rel, mode, rows[i].stat.uid, rows[i].stat.gid, rows[i].stat.rdev) < 0) {
                fprintf(stderr, "hostfs conversion: device node %s could not be written (%s)\n", linux_path, strerror(errno));
                report->skipped++;
                continue;
            }
            report->metadata++;
            continue;
        }

        if (type == S_IFLNK) {
            if (S_ISLNK(st.st_mode))
                continue; // converted by an earlier run
            // fakefs keeps a symlink as a file that holds its target.
            char target[MAX_PATH + 1];
            int fd = openat(root_fd, rel, O_RDONLY | O_NOFOLLOW);
            ssize_t len = fd >= 0 ? read(fd, target, sizeof target - 1) : -1;
            if (fd >= 0)
                close(fd);
            if (len <= 0 || memchr(target, '\0', (size_t) len) != NULL) {
                fprintf(stderr, "hostfs conversion: symlink %s has no target, left as it is\n", linux_path);
                report->skipped++;
                continue;
            }
            target[len] = '\0';
            if (unlinkat(root_fd, rel, 0) < 0 || symlinkat(target, root_fd, rel) < 0) {
                fprintf(stderr, "hostfs conversion: symlink %s could not be made (%s)\n", linux_path, strerror(errno));
                report->skipped++;
                continue;
            }
            report->symlinks++;
            continue;
        }

        if ((st.st_mode & S_IFMT) != type) {
            fprintf(stderr, "hostfs conversion: %s is not what the database says, left as it is\n", linux_path);
            report->skipped++;
            continue;
        }
        if (!hostfs_needs_meta(mode, rows[i].stat.uid, rows[i].stat.gid)
                && (st.st_mode & 07777) == (mode & 07777))
            continue; // the host already has it right
        if (hostfs_has_marker(st.st_mode)) {
            // Converted by an earlier run: only touch it if something differs.
            struct hostfs_meta have;
            if (hostfs_meta_get_at(root_fd, rel, &have) == 0
                    && have.mode == mode && have.uid == rows[i].stat.uid && have.gid == rows[i].stat.gid
                    && have.rdev == rows[i].stat.rdev
                    && (st.st_mode & 07777) == (hostfs_host_mode(mode, true) & 07777))
                continue;
        }
        if (hostfs_apply_meta_at(root_fd, rel, mode, rows[i].stat.uid, rows[i].stat.gid, rows[i].stat.rdev) < 0) {
            fprintf(stderr, "hostfs conversion: metadata of %s could not be written (%s)\n", linux_path, strerror(errno));
            report->skipped++;
            continue;
        }
        report->metadata++;
    }

    for (size_t i = 0; i < rows_count; i++)
        free(rows[i].path);
    free(rows);
    close(root_fd);
    return true;
}
