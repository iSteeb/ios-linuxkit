#ifndef TOOLS_HOSTFS_ARCHIVE_H
#define TOOLS_HOSTFS_ARCHIVE_H
#include <stdbool.h>

struct hostfs_archive_error {
    int line;
    enum {
        ERR_ARCHIVE,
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

// A filesystem that keeps its tree directly on the host (fs/hostfs.c): fs is
// the Linux root directory itself. The import needs a directory that does not
// exist yet.
bool hostfs_import(const char *archive_path, const char *fs, struct hostfs_archive_error *err_out, struct progress progress);
bool hostfs_export(const char *fs, const char *archive_path, struct hostfs_archive_error *err_out, struct progress progress);

#endif
