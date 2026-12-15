#include <stdio.h>
#include <string.h>
#include <libgen.h>
#include "tools/hostfs-archive.h"

enum cmd {
    cmd_import,
    cmd_export,
};

int main(int argc, const char *argv[]) {
    enum cmd cmd = cmd_import;
    if (strcmp(basename((char *) argv[0]), "unhostfsify") == 0) {
        cmd = cmd_export;
    }
    if (argc != 3) {
        fprintf(stderr, "wrong number of arguments\n");
        switch (cmd) {
            case cmd_import:
                fprintf(stderr, "usage: %s <rootfs.tar.gz> <directory>\n", argv[0]);
                break;
            case cmd_export:
                fprintf(stderr, "usage: %s <directory> <rootfs.tar.gz>\n", argv[0]);
                break;
        }
        return 1;
    }
    struct hostfs_archive_error err;
    bool (*func)(const char *, const char *, struct hostfs_archive_error *, struct progress) =
        cmd == cmd_import ? hostfs_import : hostfs_export;
    if (!(*func)(argv[1], argv[2], &err, (struct progress) {})) {
        fprintf(stderr, "error!!1! %d %d %s\n", err.line, err.type, err.message);
        return 1;
    }
    return 0;
}
