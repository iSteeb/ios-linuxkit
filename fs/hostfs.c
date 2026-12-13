//
// hostfs: a Linux filesystem that lives directly on the host filesystem.
//
// Directories, symlinks, FIFOs and regular files are the host's own objects,
// so content I/O is host I/O and concurrent processes scale the way the host
// filesystem scales. What the host cannot represent is stored per inode in
// one extended attribute:
//
//   - ownership: the host only knows the app's own user;
//   - setuid and setgid on files, and setuid on directories (a directory's
//     sticky bit means the same on both sides and stays on the host);
//   - device nodes and socket files, which are empty regular files here.
//
// A getxattr costs about five stat calls, so the common case never reads one:
// the host mode says whether the attribute exists. A regular file or FIFO that
// has it carries the host sticky bit, a directory that has it carries the host
// setuid bit; neither means anything to the host for such an object.
//
// APFS (iOS) is case-insensitive and UTF-8-only. Lookups are exact anyway: the
// stored name is compared with the requested one, and a name the volume would
// conflate with another is reported as a collision instead of silently
// resolving to the other file. Names the volume cannot hold are stored
// percent-encoded behind a '%'.
//
// Host paths are limited to PATH_MAX bytes; a longer guest path is resolved
// relative to a directory fd opened on the way down.
//
// The tree keeps real modes, which is what lets the Files app show it as it
// is. The host then holds the app, and with it guest root, to those bits;
// fakefs never had the problem because it keeps modes in its database only.
// So when the host refuses something guest root may do (write a 0444 file,
// list a 0600 directory, create in a 0555 one), the missing bit is lent to
// the object for the duration of that call and taken back afterwards.
//

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/attr.h>
#endif

#include "debug.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/hostfs.h"
#include "fs/real.h"
#include "platform/platform.h"
#include "util/fchdir.h"

#include "fs/hostfs-format.h"

// The name exists, spelled another way (case-insensitive volume).
#define HOSTFS_COLLISION 1

struct hostfs_mount {
    char root_path[PATH_MAX];
};

// The host process's umask: it decides whether a file the host has just made
// with a mode already has the right one. Read once, at mount.
static mode_t hostfs_host_umask = 022;
#define HOSTFS_NOT_CREATED ((mode_t) -1)

// What the host knows about an object, in host terms.
struct hostfs_query {
    mode_t mode;
    uint32_t access;
    uint64_t inode;
    uint32_t nlink;
    off_t size;
    uint32_t blksize;
    off_t alloc;
    dev_t dev;
    dev_t rdev;
    struct timespec atime;
    struct timespec mtime;
    struct timespec ctime;
    char name[NAME_MAX * 3 + 1];
};

// A guest path resolved for the host: spelled as the host spells it, relative
// to a directory fd.
struct hostfs_ref {
    int dirfd;
    int owned_fd; // -1 unless a directory was opened for a long path
    const char *path;
    const char *name;
    bool is_root;
    char *encoded;
    struct hostfs_query *query; // scratch for hostfs_lookup_op
};

static struct fd_ops hostfs_fdops;

static struct mount *g_hostfs_mount; // the root, once mounted

// The format's 0 / 1 / -1 results as kernel errnos: 0 read, 1 none, negative on failure.
// APFS refuses the attribute of an object the owner cannot read; stat must
// work on those too, so the read bit is lent for the call.
static int hostfs_meta_read_path(const char *path, struct hostfs_meta *meta) {
    int r = hostfs_meta_get_path(path, meta);
    if (r < 0 && errno == EACCES)
        r = hostfs_meta_get_lending(-1, path, meta);
    return r < 0 ? errno_map() : r;
}
static int hostfs_meta_read_fd(int fd, struct hostfs_meta *meta) {
    int r = hostfs_meta_get_fd(fd, meta);
    if (r < 0 && errno == EACCES)
        r = hostfs_meta_get_lending(fd, NULL, meta);
    return r < 0 ? errno_map() : r;
}

// Path resolution -----------------------------------------------------------

static void hostfs_ref_done(struct hostfs_ref *ref) {
    if (ref->owned_fd >= 0)
        close(ref->owned_fd);
    free(ref->encoded);
}

static int hostfs_ref_init(struct mount *mount, const char *path, struct hostfs_ref *ref) {
    memset(ref, 0, sizeof *ref);
    ref->dirfd = mount->root_fd;
    ref->owned_fd = -1;

    while (*path == '/')
        path++;
    ref->is_root = *path == '\0';
    if (ref->is_root) {
        ref->path = ".";
        ref->name = ".";
        return 0;
    }

    // Spell components the volume cannot hold as they are percent-encoded.
    const char *host = path;
    if (!hostfs_path_is_plain(path)) {
        // Every byte becomes at most three characters, every component adds one.
        ref->encoded = malloc(strlen(path) * 4 + 2);
        if (ref->encoded == NULL)
            return _ENOMEM;
        hostfs_encode_path(path, ref->encoded);
        host = ref->encoded;
    }

    // The host cannot take a path of any length: when what is left is too
    // long, descend along directory fds. The last component stays put.
    char part[PATH_MAX];
    const char *rest = host;
    while (strlen(rest) >= sizeof part - NAME_MAX - 2) {
        size_t n = 0;
        for (const char *p = rest; *p != '\0'; p = *p == '/' ? p + 1 : p) {
            const char *e = p;
            while (*e != '\0' && *e != '/')
                e++;
            if (*e == '\0')
                break;
            size_t added = (size_t) (e - rest) + 1;
            if (added >= sizeof part - NAME_MAX - 2)
                break;
            n = added;
            p = e;
        }
        if (n == 0) {
            hostfs_ref_done(ref);
            return _ENAMETOOLONG;
        }
        memcpy(part, rest, n - 1);
        part[n - 1] = '\0';
        int fd = openat(ref->dirfd, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            int err = errno_map();
            hostfs_ref_done(ref);
            return err;
        }
        if (ref->owned_fd >= 0)
            close(ref->owned_fd);
        ref->dirfd = fd;
        ref->owned_fd = fd;
        rest += n;
    }
    ref->path = rest;
    const char *slash = strrchr(rest, '/');
    ref->name = slash != NULL ? slash + 1 : rest;
    return 0;
}

// The absolute host path of ref, when it fits in PATH_MAX.
static int hostfs_abspath(struct mount *mount, const struct hostfs_ref *ref, char buf[PATH_MAX]) {
    char base[PATH_MAX];
    const char *dir;
    if (ref->dirfd == mount->root_fd) {
        dir = ((struct hostfs_mount *) mount->data)->root_path;
    } else {
        if (platform_fd_get_path(ref->dirfd, base, sizeof base) < 0)
            return _ENAMETOOLONG;
        dir = base;
    }
    if (dir[0] == '\0')
        return _ENAMETOOLONG;
    int n = ref->is_root ? snprintf(buf, PATH_MAX, "%s", dir)
                         : snprintf(buf, PATH_MAX, "%s/%s", dir, ref->path);
    return n > 0 && n < PATH_MAX ? 0 : _ENAMETOOLONG;
}

// Lending permissions to guest root -------------------------------------------

struct hostfs_loan {
    int dirfd; // a duplicate, so it outlives the caller's reference
    char *path;
    mode_t mode; // what to give back
    struct hostfs_loan *next;
};

static int hostfs_loan_add(struct hostfs_loan **loans, int dirfd, const char *path, mode_t mode) {
    struct hostfs_loan *loan = malloc(sizeof *loan);
    if (loan == NULL)
        return _ENOMEM;
    loan->dirfd = dup(dirfd);
    loan->path = strdup(path);
    if (loan->dirfd < 0 || loan->path == NULL) {
        int err = loan->dirfd < 0 ? errno_map() : _ENOMEM;
        if (loan->dirfd >= 0)
            close(loan->dirfd);
        free(loan->path);
        free(loan);
        return err;
    }
    loan->mode = mode;
    loan->next = *loans;
    *loans = loan;
    return 0;
}

static void hostfs_loans_restore(struct hostfs_loan **loans) {
    while (*loans != NULL) {
        struct hostfs_loan *loan = *loans;
        *loans = loan->next;
        fchmodat(loan->dirfd, loan->path, loan->mode, 0);
        close(loan->dirfd);
        free(loan->path);
        free(loan);
    }
}

// Lends what is missing: the directories along ref->path their owner's search
// bit, the last of them the write bit when parent_write, and the object itself
// the bits of access (AC_R, AC_W). Only bits the object lacks are lent.
static int hostfs_lend(const struct hostfs_ref *ref, int access, bool parent_write,
                       struct hostfs_loan **loans) {
    struct stat st;
    char prefix[PATH_MAX];
    const char *p = ref->path;
    for (const char *slash = strchr(p, '/'); slash != NULL; slash = strchr(p, '/')) {
        memcpy(prefix, ref->path, (size_t) (slash - ref->path));
        prefix[slash - ref->path] = '\0';
        p = slash + 1;
        // A directory that is not there is for the operation itself to report.
        if (fstatat(ref->dirfd, prefix, &st, AT_SYMLINK_NOFOLLOW) < 0 || !S_ISDIR(st.st_mode))
            continue;
        mode_t need = S_IXUSR;
        if (parent_write && strchr(p, '/') == NULL)
            need |= S_IWUSR;
        if ((st.st_mode & need) == need)
            continue;
        if (fchmodat(ref->dirfd, prefix, st.st_mode | need, 0) < 0)
            return errno_map();
        int err = hostfs_loan_add(loans, ref->dirfd, prefix, st.st_mode & 07777);
        if (err < 0)
            return err;
    }
    if (access == 0)
        return 0;
    if (fstatat(ref->dirfd, ref->path, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return 0;
    mode_t need = (access & AC_R ? S_IRUSR : 0) | (access & AC_W ? S_IWUSR : 0);
    if ((st.st_mode & need) == need)
        return 0;
    if (fchmodat(ref->dirfd, ref->path, st.st_mode | need, 0) < 0)
        return errno_map();
    return hostfs_loan_add(loans, ref->dirfd, ref->path, st.st_mode & 07777);
}

// Runs op(arg). When the host refuses it with EACCES and the caller is guest
// root, who is not held to the bits, lends what is missing and runs it again.
static int hostfs_as_root(const struct hostfs_ref *ref, int access, bool parent_write,
                          int (*op)(void *), void *arg) {
    int err = op(arg);
    if (err != _EACCES || !superuser())
        return err;
    struct hostfs_loan *loans = NULL;
    err = hostfs_lend(ref, access, parent_write, &loans);
    if (err == 0)
        err = op(arg);
    hostfs_loans_restore(&loans);
    return err;
}

// The same for an operation between two paths.
static int hostfs_as_root2(const struct hostfs_ref *from, bool from_parent_write,
                           const struct hostfs_ref *to, bool to_parent_write,
                           int (*op)(void *), void *arg) {
    int err = op(arg);
    if (err != _EACCES || !superuser())
        return err;
    struct hostfs_loan *loans = NULL;
    err = hostfs_lend(from, 0, from_parent_write, &loans);
    if (err == 0)
        err = hostfs_lend(to, 0, to_parent_write, &loans);
    if (err == 0)
        err = op(arg);
    hostfs_loans_restore(&loans);
    return err;
}

// Querying ------------------------------------------------------------------

// Directories report two links and one block, as XFS and btrfs do; the host's
// own directory link count counts regular entries.
static void hostfs_query_from_stat(const struct stat *st, struct hostfs_query *q) {
    memset(q, 0, sizeof *q);
    q->mode = st->st_mode;
    q->access = st->st_mode & 07777;
    q->inode = st->st_ino;
    q->nlink = st->st_nlink;
    q->size = st->st_size;
    q->blksize = st->st_blksize;
    q->alloc = (off_t) st->st_blocks * 512;
    q->dev = st->st_dev;
    q->rdev = st->st_rdev;
    q->atime.tv_sec = (time_t) platform_stat_atime_sec(st);
    q->atime.tv_nsec = (long) platform_stat_atime_nsec(st);
    q->mtime.tv_sec = (time_t) platform_stat_mtime_sec(st);
    q->mtime.tv_nsec = (long) platform_stat_mtime_nsec(st);
    q->ctime.tv_sec = (time_t) platform_stat_ctime_sec(st);
    q->ctime.tv_nsec = (long) platform_stat_ctime_nsec(st);
    if (S_ISDIR(st->st_mode)) {
        q->nlink = 2;
        q->size = 4096;
        q->alloc = 4096;
    }
}

#ifdef __APPLE__
// One getattrlistat(2) call gives the stored name as well as everything stat
// does. Fields come back in bit order within each group, with no padding.
struct __attribute__((aligned(8))) hostfs_attrbuf {
    char bytes[1024];
};

// Fills q for path relative to dirfd. When expected is not NULL and the name
// is stored differently, the result is HOSTFS_COLLISION.
static int hostfs_query(int dirfd, const char *path, const char *expected, struct hostfs_query *q) {
    struct attrlist al;
    memset(&al, 0, sizeof al);
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_NAME | ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_DEVID | ATTR_CMN_MODTIME
                  | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_ACCESSMASK | ATTR_CMN_FILEID;
    al.dirattr = ATTR_DIR_IOBLOCKSIZE;
    al.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE | ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DEVTYPE
                | ATTR_FILE_DATALENGTH;
    struct hostfs_attrbuf ab;
    if (getattrlistat(dirfd, path, &al, ab.bytes, sizeof ab.bytes, FSOPT_NOFOLLOW | FSOPT_REPORT_FULLSIZE) < 0)
        return errno_map();

    const char *b = ab.bytes;
    uint32_t len;
    memcpy(&len, b, 4);
    attribute_set_t returned;
    memcpy(&returned, b + 4, sizeof returned);
    const attrgroup_t wanted = ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME
                             | ATTR_CMN_ACCTIME | ATTR_CMN_ACCESSMASK | ATTR_CMN_FILEID;
    if (len > sizeof ab.bytes || len < 4 + sizeof returned || (returned.commonattr & wanted) != wanted)
        return _EIO;

    memset(q, 0, sizeof *q);
    size_t off = 4 + sizeof returned;
    attrreference_t name;
    memcpy(&name, b + off, sizeof name);
    off += sizeof name;
    if (name.attr_length == 0 || name.attr_length > sizeof q->name
            || (size_t) name.attr_dataoffset + name.attr_length > len - off + sizeof name)
        return _EIO;
    memcpy(q->name, b + off - sizeof name + name.attr_dataoffset, name.attr_length);

    memcpy(&q->dev, b + off, sizeof q->dev);
    off += sizeof q->dev;
    memcpy(&q->mtime, b + off, sizeof q->mtime);
    off += sizeof q->mtime;
    memcpy(&q->ctime, b + off, sizeof q->ctime);
    off += sizeof q->ctime;
    memcpy(&q->atime, b + off, sizeof q->atime);
    off += sizeof q->atime;
    memcpy(&q->access, b + off, sizeof q->access);
    off += sizeof q->access;
    memcpy(&q->inode, b + off, sizeof q->inode);
    off += sizeof q->inode;
    q->mode = (mode_t) (q->access | (q->access & S_IFMT));

    if (returned.fileattr & ATTR_FILE_LINKCOUNT) {
        memcpy(&q->nlink, b + off, sizeof q->nlink);
        off += sizeof q->nlink;
        memcpy(&q->alloc, b + off, sizeof q->alloc);
        off += sizeof q->alloc;
        memcpy(&q->blksize, b + off, sizeof q->blksize);
        off += sizeof q->blksize;
        memcpy(&q->rdev, b + off, sizeof q->rdev);
        off += sizeof q->rdev;
        memcpy(&q->size, b + off, sizeof q->size);
        off += sizeof q->size;
    } else {
        // Directories and symlinks come back without file attributes.
        q->nlink = 1;
        if (S_ISDIR(q->mode)) {
            if (!(returned.dirattr & ATTR_DIR_IOBLOCKSIZE))
                return _EIO;
            memcpy(&q->blksize, b + off, sizeof q->blksize);
            off += sizeof q->blksize;
            q->nlink = 2;
            q->size = 4096;
            q->alloc = 4096;
        } else {
            q->size = -1;
        }
    }

    if (expected != NULL && strcmp(q->name, expected) != 0)
        return HOSTFS_COLLISION;
    return 0;
}
#else
// A case-sensitive host: stat is exact as it is.
static int hostfs_query(int dirfd, const char *path, const char *expected, struct hostfs_query *q) {
    (void) expected;
    struct stat st;
    if (fstatat(dirfd, path, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return errno_map();
    hostfs_query_from_stat(&st, q);
    return 0;
}
#endif

static int hostfs_lookup_op(void *arg) {
    struct hostfs_ref *ref = arg;
    struct hostfs_query *q = (struct hostfs_query *) ref->query;
    int err = hostfs_query(ref->dirfd, ref->path, ref->is_root ? NULL : ref->name, q);
    return err == HOSTFS_COLLISION ? _ENOENT : err;
}

// Fills q for the object at ref, which must exist under exactly that name.
static int hostfs_lookup(struct hostfs_ref *ref, struct hostfs_query *q) {
    struct hostfs_query *saved = ref->query;
    ref->query = q;
    int err = hostfs_as_root(ref, 0, false, hostfs_lookup_op, ref);
    ref->query = saved;
    if (err != 0)
        return err;
    if (q->size < 0) {
        // The size of a symlink is the length of its target.
        char target[PATH_MAX];
        ssize_t n = readlinkat(ref->dirfd, ref->path, target, sizeof target);
        if (n < 0)
            return errno_map();
        q->size = n;
    }
    return 0;
}

static int hostfs_meta_read(struct mount *mount, struct hostfs_ref *ref, struct hostfs_meta *meta) {
    int fd = -1;
    char abs[PATH_MAX];
    if (hostfs_abspath(mount, ref, abs) == 0)
        return hostfs_meta_read_path(abs, meta);
    fd = openat(ref->dirfd, ref->path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno_map();
    int err = hostfs_meta_read_fd(fd, meta);
    close(fd);
    return err;
}

static void hostfs_fill_stat(struct statbuf *sb, const struct hostfs_query *q, const struct hostfs_meta *meta) {
    memset(sb, 0, sizeof *sb);
    sb->dev = dev_fake_from_real(q->dev);
    sb->inode = q->inode;
    sb->nlink = q->nlink;
    sb->size = q->size;
    sb->blksize = q->blksize;
    sb->blocks = q->alloc / 512;
    sb->rdev = dev_fake_from_real(q->rdev);
    sb->atime = q->atime.tv_sec;
    sb->atime_nsec = q->atime.tv_nsec;
    sb->mtime = q->mtime.tv_sec;
    sb->mtime_nsec = q->mtime.tv_nsec;
    sb->ctime = q->ctime.tv_sec;
    sb->ctime_nsec = q->ctime.tv_nsec;
    if (meta != NULL) {
        sb->mode = meta->mode;
        sb->uid = meta->uid;
        sb->gid = meta->gid;
        sb->rdev = meta->rdev;
    } else {
        sb->mode = (q->mode & S_IFMT) | (q->access & 07777);
        if ((q->mode & S_IFMT) == S_IFLNK)
            sb->mode = S_IFLNK | 0777;
        sb->uid = 0;
        sb->gid = 0;
    }
}

// One attempt at stat_at: lookup, then the metadata if the marker says so.
static int hostfs_stat_at_once(struct mount *mount, struct hostfs_ref *ref, struct statbuf *sb, bool *had_meta) {
    struct hostfs_query q;
    int err = hostfs_lookup(ref, &q);
    if (err < 0)
        return err;
    struct hostfs_meta meta;
    const struct hostfs_meta *found = NULL;
    if (hostfs_has_marker(q.mode)) {
        err = hostfs_meta_read(mount, ref, &meta);
        if (err < 0)
            return err;
        if (err == 0)
            found = &meta;
    }
    if (had_meta != NULL)
        *had_meta = found != NULL;
    hostfs_fill_stat(sb, &q, found);
    return 0;
}

struct hostfs_stat_args {
    struct mount *mount;
    struct hostfs_ref *ref;
    struct statbuf *sb;
    bool had_meta;
};

static int hostfs_stat_op(void *arg) {
    struct hostfs_stat_args *a = arg;
    a->had_meta = false;
    return hostfs_stat_at_once(a->mount, a->ref, a->sb, &a->had_meta);
}

// had_meta, when not NULL through args, says whether the object carries Linux
// metadata.
static int hostfs_stat_at(struct mount *mount, struct hostfs_ref *ref, struct statbuf *sb, bool *had_meta) {
    struct hostfs_stat_args args = { mount, ref, sb, false };
    int err = hostfs_as_root(ref, AC_R, false, hostfs_stat_op, &args);
    if (err == 0 && had_meta != NULL)
        *had_meta = args.had_meta;
    return err;
}

static int hostfs_stat(struct mount *mount, const char *path, struct statbuf *sb) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    err = hostfs_stat_at(mount, &ref, sb, NULL);
    hostfs_ref_done(&ref);
    return err;
}

// had_meta, when not NULL, says whether the object carries Linux metadata.
static int hostfs_fstat_at(struct fd *fd, struct statbuf *sb, bool *had_meta) {
    struct stat st;
    if (fstat(fd->real_fd, &st) < 0)
        return errno_map();
    struct hostfs_query q;
    hostfs_query_from_stat(&st, &q);
    struct hostfs_meta meta;
    const struct hostfs_meta *found = NULL;
    if (hostfs_has_marker(st.st_mode)) {
        int err = hostfs_meta_read_fd(fd->real_fd, &meta);
        if (err < 0)
            return err;
        if (err == 0)
            found = &meta;
    }
    if (had_meta != NULL)
        *had_meta = found != NULL;
    hostfs_fill_stat(sb, &q, found);
    return 0;
}

static int hostfs_fstat(struct fd *fd, struct statbuf *sb) {
    return hostfs_fstat_at(fd, sb, NULL);
}

// Storing -------------------------------------------------------------------

// Gives an object its Linux metadata, or none. Uses abs_path, or else fd.
static int hostfs_store(const char *abs_path, int fd, bool need, bool had_meta,
                        const struct hostfs_meta *meta, mode_t host_mode) {
    (void) had_meta;
    bool ok = hostfs_meta_put(fd, abs_path, need ? meta : NULL, host_mode) == 0;
    return ok ? 0 : errno_map();
}

// Makes the object at ref (open as fd when fd >= 0) have this Linux metadata.
// had_meta says whether it has some now. created_mode is the mode the host has
// just made it with, or HOSTFS_NOT_CREATED for an object that was already there.
static int hostfs_commit(struct mount *mount, const struct hostfs_ref *ref, int fd,
                         mode_t_ mode, uid_t_ uid, uid_t_ gid, dev_t_ rdev,
                         bool had_meta, mode_t created_mode) {
    bool need = hostfs_needs_meta(mode, uid, gid);
    mode_t host_mode = hostfs_host_mode(mode, need);
    // An object the host has just made needs nothing when it carries no
    // metadata, asked for no mode bit beyond the permission bits, and got
    // exactly those from the host despite its umask.
    if (!need && !had_meta && created_mode != HOSTFS_NOT_CREATED
            && (host_mode & ~0777) == 0 && (host_mode & 0777) == created_mode
            && (created_mode & ~hostfs_host_umask) == created_mode)
        return 0;
    struct hostfs_meta meta = {
        .magic = HOSTFS_META_MAGIC,
        .version = HOSTFS_META_VERSION,
        .mode = mode,
        .uid = uid,
        .gid = gid,
        .rdev = rdev,
    };
    if (fd >= 0)
        return hostfs_store(NULL, fd, need, had_meta, &meta, host_mode);

    char abs[PATH_MAX];
    if (hostfs_abspath(mount, ref, abs) == 0)
        return hostfs_store(abs, -1, need, had_meta, &meta, host_mode);

    // Only a path the host cannot take ends up here: open it in pieces.
    int ofd = openat(ref->dirfd, ref->path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (ofd < 0)
        return errno_map();
    int err = hostfs_store(NULL, ofd, need, had_meta, &meta, host_mode);
    close(ofd);
    return err;
}

// The Linux metadata of st once attr is applied to it.
static int hostfs_attr_apply(const struct statbuf *st, struct attr attr,
                             mode_t_ *mode, uid_t_ *uid, uid_t_ *gid) {
    *mode = st->mode;
    *uid = st->uid;
    *gid = st->gid;
    bool dir = (*mode & S_IFMT) == S_IFDIR;
    switch (attr.type) {
        case attr_uid:
            // Linux drops the set-id bits when ownership of an executable changes.
            *uid = attr.uid;
            if (!dir)
                *mode &= ~S_ISUID;
            break;
        case attr_gid:
            *gid = attr.gid;
            if (!dir && (*mode & 0110))
                *mode &= ~S_ISGID;
            break;
        case attr_mode:
            *mode = (st->mode & S_IFMT) | (attr.mode & 07777);
            break;
        default:
            return _EINVAL;
    }
    return 0;
}

// Operations ----------------------------------------------------------------

struct hostfs_open_args {
    struct hostfs_ref *ref;
    int flags; // as the guest asked
    int real_flags;
    mode_t mode;
    int fd_no;
    bool created;
};

// One attempt: the name has to be exact, so it is looked at before the open.
static int hostfs_open_op(void *arg) {
    struct hostfs_open_args *a = arg;
    struct hostfs_query q;
    const char *expected = a->ref->is_root ? NULL : a->ref->name;
    if (a->flags & O_CREAT_) {
        a->fd_no = openat(a->ref->dirfd, a->ref->path, (a->real_flags | O_CREAT | O_EXCL) & ~O_TRUNC, a->mode & 0777);
        if (a->fd_no >= 0) {
            a->created = true;
            return 0;
        }
        if (errno != EEXIST)
            return errno_map();
        // The name is taken, or spelled another way: it has to be exact.
        int found = hostfs_query(a->ref->dirfd, a->ref->path, expected, &q);
        if (found == HOSTFS_COLLISION || (a->flags & O_EXCL_))
            return _EEXIST;
        if (found < 0)
            return found;
    } else {
        int found = hostfs_query(a->ref->dirfd, a->ref->path, expected, &q);
        if (found == HOSTFS_COLLISION)
            return _ENOENT;
        if (found < 0)
            return found;
    }
    a->fd_no = openat(a->ref->dirfd, a->ref->path, a->real_flags & ~(O_CREAT | O_EXCL), 0);
    return a->fd_no < 0 ? errno_map() : 0;
}

static struct fd *hostfs_open(struct mount *mount, const char *path, int flags, int mode) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return ERR_PTR(err);

    int access = AC_R;
    if ((flags & O_ACCMODE_) == O_WRONLY_)
        access = AC_W;
    else if ((flags & O_ACCMODE_) == O_RDWR_)
        access = AC_R | AC_W;
    struct hostfs_open_args args = { &ref, flags, realfs_open_flags(flags), (mode_t) mode, -1, false };
    err = hostfs_as_root(&ref, access, flags & O_CREAT_, hostfs_open_op, &args);

    if (err == 0 && args.created) {
        err = hostfs_commit(mount, &ref, args.fd_no, S_IFREG | (mode & 07777),
                            current->euid, current->egid, 0, false, mode & 0777);
        if (err < 0) {
            close(args.fd_no);
            args.fd_no = -1;
            unlinkat(ref.dirfd, ref.path, 0);
        }
    }
    hostfs_ref_done(&ref);

    if (args.fd_no < 0)
        return ERR_PTR(err);
    struct fd *fd = fd_create(&hostfs_fdops);
    if (fd == NULL) {
        close(args.fd_no);
        if (args.created) {
            if (hostfs_ref_init(mount, path, &ref) == 0) {
                unlinkat(ref.dirfd, ref.path, 0);
                hostfs_ref_done(&ref);
            }
        }
        return ERR_PTR(_ENOMEM);
    }
    fd->real_fd = args.fd_no;
    fd->dir = NULL;
    return fd;
}

// Directory entries need the exact type and inode, which readdir(3) only
// approximates: a device node is a regular file to the host.
static int hostfs_readdir(struct fd *fd, struct dir_entry *entry) {
    for (;;) {
        int res = realfs_readdir(fd, entry);
        if (res <= 0)
            return res;
        if (entry->type == DT_REG || entry->type == DT_UNKNOWN) {
            struct stat st;
            if (fstatat(fd->real_fd, entry->name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
                if (errno == ENOENT)
                    continue; // it went away between the two calls
                // A directory without search permission for its owner: the
                // entry is still listed, with what readdir(3) knows about it.
                if (errno == EACCES && superuser())
                    goto listed;
                return errno_map();
            }
            entry->inode = st.st_ino;
            entry->type = dirent_type_from_mode((mode_t_) (st.st_mode & S_IFMT));
            if (hostfs_has_marker(st.st_mode)) {
                int efd = openat(fd->real_fd, entry->name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
                if (efd >= 0) {
                    struct hostfs_meta meta;
                    if (hostfs_meta_get_fd(efd, &meta) == 0)
                        entry->type = dirent_type_from_mode(meta.mode);
                    close(efd);
                }
            }
        }
listed:
        ;
        char linux_name[NAME_MAX + 1];
        if (hostfs_decode_name(entry->name, linux_name, NAME_MAX))
            memcpy(entry->name, linux_name, strlen(linux_name) + 1);
        return res;
    }
}

static ssize_t hostfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    ssize_t size = readlinkat(ref.dirfd, ref.path, buf, bufsize);
    if (size < 0) {
        err = errno_map();
    } else {
        struct hostfs_query q;
        err = hostfs_query(ref.dirfd, ref.path, ref.name, &q);
        if (err == HOSTFS_COLLISION)
            err = _ENOENT;
    }
    hostfs_ref_done(&ref);
    if (err != 0)
        return err;
    return size;
}

static int hostfs_mkfifo(struct mount *mount, struct hostfs_ref *ref, mode_t perm);

// The host calls that change the tree, as callbacks for hostfs_as_root: a
// second attempt must tolerate what the first one already made.
struct hostfs_path_op {
    struct mount *mount;
    struct hostfs_ref *ref;
    mode_t mode;
    dev_t_ dev;
    int fd; // what a creating call opened
};

static int hostfs_op_mkdir(void *arg) {
    struct hostfs_path_op *a = arg;
    if (mkdirat(a->ref->dirfd, a->ref->path, a->mode) < 0 && errno != EEXIST)
        return errno_map();
    return hostfs_commit(a->mount, a->ref, -1, S_IFDIR | (a->mode & 07777),
                         current->euid, current->egid, 0, false, a->mode);
}

static int hostfs_op_mknod(void *arg) {
    struct hostfs_path_op *a = arg;
    mode_t_ type = a->mode & S_IFMT;
    if (type == S_IFIFO) {
        int err = hostfs_mkfifo(a->mount, a->ref, a->mode & 0777);
        if (err < 0 && err != _EEXIST)
            return err;
        // Opened for the metadata, so that setting it needs no path.
        a->fd = openat(a->ref->dirfd, a->ref->path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (a->fd < 0)
            return errno_map();
    } else {
        // Devices and sockets are empty placeholders: the guest opens the device.
        a->fd = openat(a->ref->dirfd, a->ref->path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC,
                       type == S_IFREG ? a->mode & 0777 : 0600);
        if (a->fd < 0 && errno != EEXIST)
            return errno_map();
        if (a->fd < 0) {
            a->fd = openat(a->ref->dirfd, a->ref->path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
            if (a->fd < 0)
                return errno_map();
        }
    }
    return hostfs_commit(a->mount, a->ref, a->fd, a->mode, current->euid, current->egid, a->dev, false,
                         type == S_IFREG ? a->mode & 0777 : HOSTFS_NOT_CREATED);
}

// Removes the entry at ref, which has to exist under exactly that name: on
// the case-insensitive volume the host would otherwise remove the other file.
static int hostfs_op_unlink(void *arg) {
    struct hostfs_path_op *a = arg;
    struct hostfs_query q;
    int err = hostfs_lookup((struct hostfs_ref *) a->ref, &q);
    if (err < 0)
        return err;
    return unlinkat(a->ref->dirfd, a->ref->path, (int) a->mode) < 0 ? errno_map() : 0;
}

static int hostfs_op_open_write(void *arg) {
    struct hostfs_path_op *a = arg;
    a->fd = openat(a->ref->dirfd, a->ref->path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
    return a->fd < 0 ? errno_map() : 0;
}

struct hostfs_two_op {
    struct hostfs_ref *from;
    struct hostfs_ref *to;
};

static int hostfs_op_link(void *arg) {
    struct hostfs_two_op *a = arg;
    return linkat(a->from->dirfd, a->from->path, a->to->dirfd, a->to->path, 0) < 0 ? errno_map() : 0;
}

static int hostfs_op_rename(void *arg) {
    struct hostfs_two_op *a = arg;
    struct hostfs_query qs, qd;
    int err = hostfs_lookup(a->from, &qs);
    if (err < 0)
        return err;
    int found = hostfs_query(a->to->dirfd, a->to->path, a->to->is_root ? NULL : a->to->name, &qd);
    if (found == HOSTFS_COLLISION) {
        // "a" -> "A" renames the same object; anything else would replace the other file.
        if (qd.inode != qs.inode)
            return _EEXIST;
    } else if (found < 0 && found != _ENOENT) {
        return found;
    }
    return renameat(a->from->dirfd, a->from->path, a->to->dirfd, a->to->path) < 0 ? errno_map() : 0;
}

// The object must not be there; EEXIST if it is.
static int hostfs_expect_missing(struct hostfs_ref *ref) {
    struct hostfs_query q;
    int err = hostfs_lookup(ref, &q);
    return err == _ENOENT ? 0 : err < 0 ? err : _EEXIST;
}

static int hostfs_link(struct mount *mount, const char *src, const char *dst) {
    struct hostfs_ref from, to;
    int err = hostfs_ref_init(mount, src, &from);
    if (err < 0)
        return err;
    err = hostfs_ref_init(mount, dst, &to);
    if (err < 0) {
        hostfs_ref_done(&from);
        return err;
    }
    struct hostfs_two_op op = { &from, &to };
    err = hostfs_expect_missing(&to);
    if (err == 0)
        err = hostfs_as_root2(&from, false, &to, true, hostfs_op_link, &op);
    hostfs_ref_done(&from);
    hostfs_ref_done(&to);
    return err;
}

static int hostfs_unlink(struct mount *mount, const char *path) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    struct hostfs_path_op op = { mount, &ref, 0, 0, -1 };
    err = hostfs_as_root(&ref, 0, true, hostfs_op_unlink, &op);
#ifdef __APPLE__
    // Darwin reports EPERM for a directory where Linux says EISDIR.
    if (err == _EPERM) {
        struct stat st;
        if (fstatat(ref.dirfd, ref.path, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
            err = _EISDIR;
    }
#endif
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_rmdir(struct mount *mount, const char *path) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    struct hostfs_path_op op = { mount, &ref, (mode_t) AT_REMOVEDIR, 0, -1 };
    err = hostfs_as_root(&ref, 0, true, hostfs_op_unlink, &op);
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_rename(struct mount *mount, const char *src, const char *dst) {
    struct hostfs_ref from, to;
    int err = hostfs_ref_init(mount, src, &from);
    if (err < 0)
        return err;
    err = hostfs_ref_init(mount, dst, &to);
    if (err < 0) {
        hostfs_ref_done(&from);
        return err;
    }
    struct hostfs_two_op op = { &from, &to };
    err = hostfs_as_root2(&from, true, &to, true, hostfs_op_rename, &op);
    hostfs_ref_done(&from);
    hostfs_ref_done(&to);
    return err;
}

struct hostfs_symlink_op {
    struct hostfs_ref *ref;
    const char *target;
};

static int hostfs_op_symlinkat(void *arg) {
    struct hostfs_symlink_op *a = arg;
    return symlinkat(a->target, a->ref->dirfd, a->ref->path) < 0 ? errno_map() : 0;
}

static int hostfs_symlink(struct mount *mount, const char *target, const char *link) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, link, &ref);
    if (err < 0)
        return err;
    struct hostfs_symlink_op op = { &ref, target };
    err = hostfs_expect_missing(&ref);
    if (err == 0)
        err = hostfs_as_root(&ref, 0, true, hostfs_op_symlinkat, &op);
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_mkfifo(struct mount *mount, struct hostfs_ref *ref, mode_t perm) {
    char abs[PATH_MAX];
    if (hostfs_abspath(mount, ref, abs) == 0) {
        if (mkfifo(abs, perm) < 0)
            return errno_map();
        return 0;
    }
    lock_fchdir(ref->dirfd);
    int err = mkfifo(ref->path, perm) < 0 ? errno_map() : 0;
    unlock_fchdir();
    return err;
}

static int hostfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    mode_t_ type = mode & S_IFMT;
    if (type != S_IFIFO && type != S_IFREG && type != S_IFCHR && type != S_IFBLK && type != S_IFSOCK)
        return _EINVAL;
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    struct hostfs_path_op op = { mount, &ref, (mode_t) mode, dev, -1 };
    err = hostfs_expect_missing(&ref);
    if (err == 0)
        err = hostfs_as_root(&ref, AC_W, true, hostfs_op_mknod, &op);
    if (op.fd >= 0)
        close(op.fd);
    // Only what this call made may be removed again if its metadata cannot be set.
    if (err < 0 && op.fd >= 0)
        unlinkat(ref.dirfd, ref.path, 0);
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    struct hostfs_path_op op = { mount, &ref, mode & 0777, 0, -1 };
    err = hostfs_expect_missing(&ref);
    if (err == 0)
        err = hostfs_as_root(&ref, 0, true, hostfs_op_mkdir, &op);
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    struct statbuf st;
    bool had_meta;
    err = hostfs_stat_at(mount, &ref, &st, &had_meta);
    if (err < 0)
        goto out;
    if (attr.type == attr_size) {
        // Linux truncates regular files only.
        if (!S_ISREG(st.mode)) {
            err = _EINVAL;
            goto out;
        }
        struct hostfs_path_op op = { mount, &ref, 0, 0, -1 };
        err = hostfs_as_root(&ref, AC_W, false, hostfs_op_open_write, &op);
        if (err == 0) {
            err = ftruncate(op.fd, attr.size) < 0 ? errno_map() : 0;
            close(op.fd);
        }
        goto out;
    }
    // A symlink has no owner or mode to keep.
    if ((st.mode & S_IFMT) == S_IFLNK)
        goto out;
    mode_t_ mode;
    uid_t_ uid;
    uid_t_ gid;
    err = hostfs_attr_apply(&st, attr, &mode, &uid, &gid);
    if (err < 0)
        goto out;
    err = hostfs_commit(mount, &ref, -1, mode, uid, gid, st.rdev, had_meta, HOSTFS_NOT_CREATED);
out:
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_fsetattr(struct fd *fd, struct attr attr) {
    if (attr.type == attr_size)
        return ftruncate(fd->real_fd, attr.size) < 0 ? errno_map() : 0;
    struct statbuf st;
    bool had_meta;
    int err = hostfs_fstat_at(fd, &st, &had_meta);
    if (err < 0)
        return err;
    mode_t_ mode;
    uid_t_ uid;
    uid_t_ gid;
    err = hostfs_attr_apply(&st, attr, &mode, &uid, &gid);
    if (err < 0)
        return err;
    return hostfs_commit(NULL, NULL, fd->real_fd, mode, uid, gid, st.rdev, had_meta, HOSTFS_NOT_CREATED);
}

static int hostfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct hostfs_ref ref;
    int err = hostfs_ref_init(mount, path, &ref);
    if (err < 0)
        return err;
    // Symlinks were already followed, or not, by the caller.
    struct timespec times[2] = {atime, mtime};
    err = realfs_utimensat(ref.dirfd, ref.path, times, AT_SYMLINK_NOFOLLOW);
    hostfs_ref_done(&ref);
    return err;
}

// The path relative to the mount point, with a leading slash; "" for the mount
// root itself.
static int hostfs_getpath(struct fd *fd, char *buf) {
    int err = platform_fd_get_path(fd->real_fd, buf, MAX_PATH);
    if (err < 0)
        return err;
    const char *root = ((struct hostfs_mount *) fd->mount->data)->root_path;
    size_t n = strlen(root);
    if (strncmp(buf, root, n) != 0 || (buf[n] != '/' && buf[n] != '\0')) {
        buf[0] = '\0';
        return 0;
    }
    memmove(buf, buf + n, strlen(buf + n) + 1);
    return 0;
}

static int hostfs_mount(struct mount *mount) {
    int err = realfs_mount(mount);
    if (err < 0)
        return err;
    struct hostfs_mount *hm = calloc(1, sizeof *hm);
    if (hm == NULL) {
        close(mount->root_fd);
        return _ENOMEM;
    }
    if (platform_fd_get_path(mount->root_fd, hm->root_path, sizeof hm->root_path) < 0)
        hm->root_path[0] = '\0';
    hostfs_host_umask = umask(0);
    umask(hostfs_host_umask);
    mount->data = hm;
    g_hostfs_mount = mount;
    return 0;
}

bool hostfs_is_root(void) {
    return g_hostfs_mount != NULL && g_hostfs_mount->point[0] == '\0';
}

// Makes path, and every directory above it, a directory of the root
// filesystem, so that another filesystem can be mounted there.
int hostfs_mkdir_p(const char *path) {
    if (!hostfs_is_root())
        return _ENODEV;
    struct hostfs_ref ref;
    int err = hostfs_ref_init(g_hostfs_mount, path, &ref);
    if (err < 0)
        return err;
    for (const char *slash = strchr(ref.path, '/');; slash = strchr(slash + 1, '/')) {
        char *directory = strndup(ref.path, slash != NULL ? (size_t) (slash - ref.path) : strlen(ref.path));
        int r = mkdirat(ref.dirfd, directory, 0755);
        free(directory);
        if (r < 0 && errno != EEXIST) {
            err = errno_map();
            break;
        }
        if (slash == NULL)
            break;
    }
    hostfs_ref_done(&ref);
    return err;
}

static int hostfs_umount(struct mount *mount) {
    free(mount->data);
    mount->data = NULL;
    return close(mount->root_fd) < 0 ? errno_map() : 0;
}

const struct fs_ops hostfs = {
    .name = "host", .magic = 0x686f7374,
    .mount = hostfs_mount,
    .umount = hostfs_umount,
    .statfs = realfs_statfs,

    .open = hostfs_open,
    .readlink = hostfs_readlink,
    .link = hostfs_link,
    .unlink = hostfs_unlink,
    .rmdir = hostfs_rmdir,
    .rename = hostfs_rename,
    .symlink = hostfs_symlink,
    .mknod = hostfs_mknod,

    .close = realfs_close,
    .stat = hostfs_stat,
    .fstat = hostfs_fstat,
    .setattr = hostfs_setattr,
    .fsetattr = hostfs_fsetattr,
    .utime = hostfs_utime,
    .getpath = hostfs_getpath,
    // No flock: sys_flock keeps those in the kernel.

    .mkdir = hostfs_mkdir,
};

static void __attribute__((constructor)) init_host_fdops(void) {
    hostfs_fdops = realfs_fdops;
    hostfs_fdops.readdir = hostfs_readdir;
}
