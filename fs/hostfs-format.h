//
// hostfs-format.h: how hostfs spells Linux metadata on the host filesystem.
//
// Shared by fs/hostfs.c (the filesystem) and by the import and export code
// in tools/hostfs-archive.c, which is built into the hostfsify tool without
// the kernel. Everything here is self-contained.
//
// An object's host mode says whether it has Linux metadata at all: a regular
// file or FIFO that has it carries the host sticky bit, a directory that has
// it carries the host setuid bit. Neither means anything to the host for such
// an object, and reading an extended attribute costs about five stat calls.
//

#ifndef FS_HOSTFS_FORMAT_H
#define FS_HOSTFS_FORMAT_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

#define HOSTFS_META_XATTR "ish.linux"
#ifdef __APPLE__
#else
// Linux filesystems only take attributes in a namespace; user.* is the one
// an unprivileged owner may set.
#undef HOSTFS_META_XATTR
#define HOSTFS_META_XATTR "user.ish.linux"
#endif
#define HOSTFS_META_MAGIC 0x494c4e58 // "ILNX"
#define HOSTFS_META_VERSION 1

// The most a name can take once encoded: '%' plus three characters a byte.
#define HOSTFS_ENCODED_NAME_MAX (255 * 3 + 2)

struct hostfs_meta {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t rdev;
};

static inline bool hostfs_has_marker(mode_t host_mode) {
    return (host_mode & S_IFMT) == S_IFDIR ? (host_mode & S_ISUID) != 0
                                           : (host_mode & S_ISVTX) != 0;
}

// Whether an object with this Linux metadata needs the attribute at all.
static inline bool hostfs_needs_meta(uint32_t mode, uint32_t uid, uint32_t gid) {
    uint32_t type = mode & S_IFMT;
    if (type == S_IFCHR || type == S_IFBLK || type == S_IFSOCK || uid != 0 || gid != 0)
        return true;
    if (type == S_IFDIR)
        return (mode & (S_ISUID | S_ISGID)) != 0;
    return (mode & (S_ISUID | S_ISGID | S_ISVTX)) != 0;
}

// The host mode for an object with this Linux mode. A placeholder keeps 0600
// whatever Linux says: the guest opens the device, never this file.
static inline mode_t hostfs_host_mode(uint32_t mode, bool need_meta) {
    uint32_t type = mode & S_IFMT;
    if (type == S_IFCHR || type == S_IFBLK || type == S_IFSOCK)
        return 0600 | S_ISVTX;
    mode_t host = mode & 0777;
    if (type == S_IFDIR && (mode & S_ISVTX))
        host |= S_ISVTX;
    if (need_meta)
        host |= type == S_IFDIR ? S_ISUID : S_ISVTX;
    return host;
}

// Metadata I/O. Reads return 0 when the attribute was read, 1 when the object
// has none, and -1 when they failed (errno is set). Writes return 0 or -1.

static inline int hostfs_meta_check(struct hostfs_meta *meta, ssize_t size) {
    if (size != sizeof *meta || meta->magic != HOSTFS_META_MAGIC
            || meta->version != HOSTFS_META_VERSION) {
        errno = EIO;
        return -1;
    }
    return 0;
}

#ifdef __APPLE__
#define HOSTFS_XATTR_ABSENT ENOATTR
#define HOSTFS_XATTR_NOFOLLOW_ XATTR_NOFOLLOW
#else
#define HOSTFS_XATTR_ABSENT ENODATA
#define HOSTFS_XATTR_NOFOLLOW_ 0
#endif

static inline int hostfs_meta_get_fd(int fd, struct hostfs_meta *meta) {
#ifdef __APPLE__
    ssize_t n = fgetxattr(fd, HOSTFS_META_XATTR, meta, sizeof *meta, 0, 0);
#else
    ssize_t n = fgetxattr(fd, HOSTFS_META_XATTR, meta, sizeof *meta);
#endif
    if (n < 0)
        return errno == HOSTFS_XATTR_ABSENT ? 1 : -1;
    return hostfs_meta_check(meta, n);
}

static inline int hostfs_meta_get_path(const char *path, struct hostfs_meta *meta) {
#ifdef __APPLE__
    ssize_t n = getxattr(path, HOSTFS_META_XATTR, meta, sizeof *meta, 0, XATTR_NOFOLLOW);
#else
    ssize_t n = lgetxattr(path, HOSTFS_META_XATTR, meta, sizeof *meta);
#endif
    if (n < 0)
        return errno == HOSTFS_XATTR_ABSENT ? 1 : -1;
    return hostfs_meta_check(meta, n);
}

#ifdef __APPLE__
#define HOSTFS_REMOVE_META_FD(fd) fremovexattr(fd, HOSTFS_META_XATTR, 0)
#define HOSTFS_REMOVE_META_PATH(path) removexattr(path, HOSTFS_META_XATTR, XATTR_NOFOLLOW)
#else
#define HOSTFS_REMOVE_META_FD(fd) fremovexattr(fd, HOSTFS_META_XATTR)
#define HOSTFS_REMOVE_META_PATH(path) lremovexattr(path, HOSTFS_META_XATTR)
#endif

#ifdef __APPLE__
static inline int hostfs_set_meta_fd(int fd, const struct hostfs_meta *meta) {
    return fsetxattr(fd, HOSTFS_META_XATTR, meta, sizeof *meta, 0, 0);
}
static inline int hostfs_set_meta_path(const char *path, const struct hostfs_meta *meta) {
    return setxattr(path, HOSTFS_META_XATTR, meta, sizeof *meta, 0, XATTR_NOFOLLOW);
}
#else
static inline int hostfs_set_meta_fd(int fd, const struct hostfs_meta *meta) {
    return fsetxattr(fd, HOSTFS_META_XATTR, meta, sizeof *meta, 0);
}
static inline int hostfs_set_meta_path(const char *path, const struct hostfs_meta *meta) {
    return lsetxattr(path, HOSTFS_META_XATTR, meta, sizeof *meta, 0);
}
#endif

// APFS lets the owner at an attribute only when the mode lets the owner read,
// or write, the object. The owner can always change the mode, so a missing bit
// is lent for the moment and taken back afterwards. It costs the object a new
// ctime, and only objects whose Linux mode lacks the bit ever get here.
static inline int hostfs_lend_bit(int fd, const char *path, mode_t bit) {
    struct stat st;
    if (fd >= 0) {
        if (fstat(fd, &st) < 0)
            return -1;
        return fchmod(fd, st.st_mode | bit);
    }
    if (stat(path, &st) < 0)
        return -1;
    return chmod(path, st.st_mode | bit);
}

// The current mode of the object, to be restored by the caller.
static inline int hostfs_mode_of(int fd, const char *path, mode_t *mode) {
    struct stat st;
    if ((fd >= 0 ? fstat(fd, &st) : stat(path, &st)) < 0)
        return -1;
    *mode = st.st_mode & 07777;
    return 0;
}

// Reads the metadata of an object the owner cannot read as it is.
static inline int hostfs_meta_get_lending(int fd, const char *path, struct hostfs_meta *meta) {
    mode_t mode;
    if (hostfs_mode_of(fd, path, &mode) < 0)
        return -1;
    if ((mode & S_IRUSR) == 0 && hostfs_lend_bit(fd, path, S_IRUSR) < 0)
        return -1;
#ifdef __APPLE__
    int r = fd >= 0 ? fgetxattr(fd, HOSTFS_META_XATTR, meta, sizeof *meta, 0, 0)
                    : getxattr(path, HOSTFS_META_XATTR, meta, sizeof *meta, 0, XATTR_NOFOLLOW);
#else
    int r = fd >= 0 ? fgetxattr(fd, HOSTFS_META_XATTR, meta, sizeof *meta)
                    : lgetxattr(path, HOSTFS_META_XATTR, meta, sizeof *meta);
#endif
    if (r < 0)
        return -1;
    r = hostfs_meta_check(meta, r);
    if ((mode & S_IRUSR) == 0 && (fd >= 0 ? fchmod(fd, mode) : chmod(path, mode)) < 0)
        return -1;
    return r;
}

// Gives the object its Linux metadata and host mode, or none when meta is
// NULL. Uses fd when it is not negative, else path.
static inline int hostfs_meta_put(int fd, const char *path, const struct hostfs_meta *meta,
                                  mode_t host_mode) {
    int r;
    if (meta != NULL) {
#define HOSTFS_SET_META() \
        (fd >= 0 \
            ? hostfs_set_meta_fd(fd, meta) \
            : hostfs_set_meta_path(path, meta))
        r = HOSTFS_SET_META();
        if (r < 0 && (errno == EACCES || errno == EPERM)) {
            // APFS refuses an attribute on an object its owner cannot write to
            // (a 0444 file, a 0555 directory). The owner can always lend itself
            // the write bit; host_mode below takes it back.
            if (hostfs_lend_bit(fd, path, S_IWUSR) < 0)
                return -1;
            r = HOSTFS_SET_META();
        }
#undef HOSTFS_SET_META
        if (r < 0)
            return -1;
    } else {
#define HOSTFS_REMOVE_META() \
        (fd >= 0 \
            ? HOSTFS_REMOVE_META_FD(fd) \
            : HOSTFS_REMOVE_META_PATH(path))
        r = HOSTFS_REMOVE_META();
        if (r < 0 && errno == EACCES) {
            // Taking the attribute needs the write bit just like giving it does.
            if (hostfs_lend_bit(fd, path, S_IWUSR) < 0)
                return -1;
            r = HOSTFS_REMOVE_META();
        }
#undef HOSTFS_REMOVE_META
#ifndef __APPLE__
        if (r < 0 && errno == EPERM) {
            // Linux keeps user.* to files and directories, so anything else it
            // is asked about has never had the attribute. (APFS answers ENOATTR.)
            struct stat st;
            if ((fd >= 0 ? fstat(fd, &st) : lstat(path, &st)) == 0 && !S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
                r = 0;
        }
#endif
        if (r < 0 && errno != HOSTFS_XATTR_ABSENT)
            return -1;
    }
    return (fd >= 0 ? fchmod(fd, host_mode) : chmod(path, host_mode)) < 0 ? -1 : 0;
}

// The same for the object at path relative to dirfd. The object must open
// read-only, which everything hostfs makes does.
// Opens the object for its metadata. When the mode does not let the owner
// read it, *lent gets the mode to give back afterwards (UINT32_MAX if none).
static inline int hostfs_open_meta_at(int dirfd, const char *path, uint32_t *lent) {
    *lent = UINT32_MAX;
    int fd = openat(dirfd, path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0)
        return fd;
    if (errno != EACCES)
        return -1;
    struct stat st;
    if (fstatat(dirfd, path, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    if ((st.st_mode & S_IRUSR) == 0) {
        if (fchmodat(dirfd, path, st.st_mode | S_IRUSR, 0) < 0)
            return -1;
        *lent = st.st_mode & 07777;
    }
    fd = openat(dirfd, path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && *lent != UINT32_MAX) {
        fchmodat(dirfd, path, *lent, 0);
        *lent = UINT32_MAX;
    }
    return fd;
}

static inline int hostfs_meta_put_at(int dirfd, const char *path, const struct hostfs_meta *meta,
                                     mode_t host_mode) {
    uint32_t lent;
    int fd = hostfs_open_meta_at(dirfd, path, &lent);
    if (fd < 0)
        return -1;
    // The put ends with the host mode the caller wants, so a lent bit is gone.
    int r = hostfs_meta_put(fd, NULL, meta, host_mode);
    close(fd);
    (void) lent;
    return r;
}

static inline int hostfs_meta_get_at(int dirfd, const char *path, struct hostfs_meta *meta) {
    uint32_t lent;
    int fd = hostfs_open_meta_at(dirfd, path, &lent);
    if (fd < 0)
        return -1;
    int r = hostfs_meta_get_fd(fd, meta);
    if (lent != UINT32_MAX) {
        // The mode goes back whatever happened; failing to put it back is the error to report.
        if (fchmod(fd, (mode_t) lent) < 0)
            r = -1;
    }
    close(fd);
    return r;
}

// Names ---------------------------------------------------------------------

// A name the volume holds as it is: valid UTF-8, and not starting with '%'
// (which marks an encoded name). APFS rejects names that are not UTF-8 and
// is case-insensitive; see hostfs_encode_name.
static inline bool hostfs_name_is_plain(const char *name, size_t len) {
    if (len == 0 || name[0] == '%')
        return false;
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char) name[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        unsigned n, cp;
        if ((c & 0xe0) == 0xc0) {
            n = 2;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0) {
            n = 3;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0) {
            n = 4;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + n > len)
            return false;
        for (unsigned k = 1; k < n; k++) {
            if (((unsigned char) name[i + k] & 0xc0) != 0x80)
                return false;
            cp = (cp << 6) | ((unsigned char) name[i + k] & 0x3f);
        }
        i += n;
        unsigned min = n == 2 ? 0x80 : n == 3 ? 0x800 : 0x10000;
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return false;
    }
    return true;
}

static inline int hostfs_hexval(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

// Writes the host spelling of name (len bytes) to out, which holds
// len * 3 + 2 bytes, and returns its length.
static inline size_t hostfs_encode_name(const char *name, size_t len, char *out) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    out[o++] = '%';
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                || c == '.' || c == '_' || c == '-') {
            out[o++] = c;
        } else {
            out[o++] = '%';
            out[o++] = hex[((unsigned char) c) >> 4];
            out[o++] = hex[((unsigned char) c) & 15];
        }
    }
    out[o] = '\0';
    return o;
}

// The Linux name behind a host name. False when the host name is not one of
// ours, in which case it is the Linux name.
static inline bool hostfs_decode_name(const char *host, char *out, size_t out_max) {
    if (host[0] != '%')
        return false;
    size_t o = 0;
    for (size_t i = 1; host[i] != '\0';) {
        char c = host[i];
        if (c == '%') {
            int hi = hostfs_hexval(host[i + 1]), lo = hostfs_hexval(host[i + 2]);
            if (hi < 0 || lo < 0)
                return false;
            out[o++] = (char) (hi << 4 | lo);
            i += 3;
        } else {
            if (c != '.' && c != '_' && c != '-' && !(c >= '0' && c <= '9')
                    && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z'))
                return false;
            out[o++] = c;
            i++;
        }
        if (o > out_max)
            return false;
    }
    out[o] = '\0';
    return o > 0;
}

// Whether a Linux path needs encoding before the host can hold it. Paths are
// "/" followed by components; "" names the root.
static inline bool hostfs_path_is_plain(const char *path) {
    for (const char *p = path; *p != '\0'; p = *p == '/' ? p + 1 : p) {
        const char *e = p;
        while (*e != '\0' && *e != '/')
            e++;
        if (!hostfs_name_is_plain(p, (size_t) (e - p)))
            return false;
        p = e;
    }
    return true;
}

// Spells a Linux path for the host into out, which must hold
// strlen(path) * 4 + 2 bytes (every byte three characters, every component
// one), and returns its length.
static inline size_t hostfs_encode_path(const char *path, char *out) {
    char *o = out;
    for (const char *p = path; *p != '\0'; p = *p == '/' ? p + 1 : p) {
        const char *e = p;
        while (*e != '\0' && *e != '/')
            e++;
        if (!hostfs_name_is_plain(p, (size_t) (e - p))) {
            o += hostfs_encode_name(p, (size_t) (e - p), o);
        } else {
            memcpy(o, p, (size_t) (e - p));
            o += e - p;
            *o = '\0';
        }
        p = e;
        if (*p == '/')
            *o++ = '/';
    }
    *o = '\0';
    return (size_t) (o - out);
}

#endif