#ifndef FS_FAKEFSIFY_H
#define FS_FAKEFSIFY_H
#include <stdbool.h>

struct fakefsify_error {
    int line;
    enum {
        ERR_ARCHIVE,
        ERR_SQLITE,
        ERR_POSIX,
        ERR_CANCELLED,
    } type;
    int code;
    char *message;
};

struct progress {
    void *cookie;
    void (*callback)(void *cookie, double progress, const char *message, bool *cancel_out);
};

bool fakefs_import(const char *archive_path, const char *fs, struct fakefsify_error *err_out, struct progress progress);
bool fakefs_export(const char *fs, const char *archive_path, struct fakefsify_error *err_out, struct progress progress);

// Filesystems that keep their tree directly on the host (fs/hostfs.c): fs is
// the Linux root directory itself.
bool hostfs_import(const char *archive_path, const char *fs, struct fakefsify_error *err_out, struct progress progress);
bool hostfs_export(const char *fs, const char *archive_path, struct fakefsify_error *err_out, struct progress progress);

struct hostfs_upgrade_report {
    int entries;      // paths in the database that have an object
    int metadata;     // objects that had their Linux metadata written
    int symlinks;     // symlinks turned from files into real symlinks
    int placeholders; // device nodes and sockets created
    int skipped;      // paths that could not be converted and were left alone
};

// Converts the data/ directory of a fakefs root (data/ and meta.db) in place
// into what hostfs expects. Nothing on disk changes until the database has
// been read completely, and running it again after an interruption is safe.
bool hostfs_upgrade_from_fakefs(const char *root_dir, struct hostfs_upgrade_report *report,
                                struct fakefsify_error *err_out);

#endif
