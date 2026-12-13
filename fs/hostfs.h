#ifndef FS_HOSTFS_H
#define FS_HOSTFS_H

#include <stdbool.h>

#include "kernel/fs.h"

extern const struct fs_ops hostfs;

// Whether the guest's root filesystem is hostfs.
bool hostfs_is_root(void);
// Makes a path (and its parents) a directory of the root, to mount over.
int hostfs_mkdir_p(const char *path);

#endif
