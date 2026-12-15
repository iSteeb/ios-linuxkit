// Linux filesystem semantics of a hostfs root, checked from inside the guest.
//
// Built as a static musl binary and run as the only program on a fresh hostfs
// root (see tests/host/hostfs.py). Each CHECK prints "ok <name>" or
// "FAIL <name> ..."; the exit status is the number of failures.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(name, cond) do { \
    if (cond) { \
        printf("ok %s\n", name); \
    } else { \
        failures++; \
        printf("FAIL %s (line %d: %s)\n", name, __LINE__, strerror(errno)); \
    } \
} while (0)

#define EXPECT_ERRNO(name, call, err) do { \
    errno = 0; \
    long _r = (long) (call); \
    CHECK(name, _r == -1 && errno == err); \
} while (0)

// True when the object at path has exactly this type and mode bits.
static int mode_is(const char *path, mode_t want) {
    struct stat st;
    if (lstat(path, &st) < 0)
        return 0;
    return st.st_mode == want;
}

static int write_all(int fd, const char *s) {
    size_t len = strlen(s);
    return write(fd, s, len) == (ssize_t) len ? 0 : -1;
}

static int file_is(const char *path, const char *want) {
    char buf[512];
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    return n >= (ssize_t) strlen(want) && memcmp(buf, want, strlen(want)) == 0;
}

// ---- flock: two processes, each with its own open file description ---------

// The parent signals a turn and waits for it to be acknowledged; the child
// waits for its turn, does its work, and only then acknowledges it.
static void ack(int to_other) {
    char c = 1;
    if (write(to_other, &c, 1) != 1)
        _exit(99);
}

static void wait_turn(int from_other) {
    char c = 1;
    if (read(from_other, &c, 1) != 1)
        _exit(98);
}

static int flock_parent(int fd, int to_child, int from_child) {
    int bad = 0;
    if (flock(fd, LOCK_EX) != 0) bad |= 1;
    ack(to_child);
    wait_turn(from_child);
    errno = 0;
    if (flock(fd, LOCK_UN) != 0) {
        printf("  (unlock refused with %d: %s)\n", errno, strerror(errno));
        bad |= 2;
    }
    ack(to_child);
    wait_turn(from_child);
    // The child converted its lock to shared, so a shared one fits beside it.
    if (flock(fd, LOCK_SH | LOCK_NB) != 0) bad |= 4;
    errno = 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != -1 || errno != EWOULDBLOCK) bad |= 8;
    // Unlocking a lock this descriptor does not hold is not an error.
    if (flock(fd, LOCK_UN) != 0) bad |= 64;
    ack(to_child);
    wait_turn(from_child);
    // The child closed one descriptor; its duplicate still holds the lock.
    errno = 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != -1 || errno != EWOULDBLOCK) bad |= 16;
    ack(to_child);
    wait_turn(from_child);
    // Both are closed now.
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) bad |= 32;
    return bad;
}

static int flock_child(const char *path, int from_parent, int to_parent) {
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return 64;
    int bad = 0;
    wait_turn(from_parent);
    errno = 0;
    if (flock(fd, LOCK_EX | LOCK_NB) != -1 || errno != EWOULDBLOCK) bad |= 1;
    errno = 0;
    if (flock(fd, LOCK_SH | LOCK_NB) != -1 || errno != EWOULDBLOCK) bad |= 2;
    ack(to_parent);
    wait_turn(from_parent);
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) bad |= 4;
    int dup_fd = dup(fd);
    // A duplicate shares the open file description, so this converts the lock.
    if (flock(dup_fd, LOCK_SH | LOCK_NB) != 0) bad |= 8;
    ack(to_parent);
    wait_turn(from_parent);
    close(fd);
    ack(to_parent);
    wait_turn(from_parent);
    close(dup_fd);
    ack(to_parent);
    return bad;
}

static int flock_checks(const char *path) {
    int p2c[2], c2p[2];
    if (pipe(p2c) < 0 || pipe(c2p) < 0)
        return 1;
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return 1;
    pid_t child = fork();
    if (child == 0) {
        close(p2c[1]);
        close(c2p[0]);
        int bad = flock_child(path, p2c[0], c2p[1]);
        _exit(bad);
    }
    close(p2c[0]);
    close(c2p[1]);
    int bad = flock_parent(fd, p2c[1], c2p[0]);
    int status = 0;
    waitpid(child, &status, 0);
    close(p2c[1]);
    close(c2p[0]);
    close(fd);
    if (!WIFEXITED(status))
        return 1;
    return bad | WEXITSTATUS(status);
}

// ---- permissions of someone who is not root --------------------------------

static int nobody_checks(void) {
    int bad = 0;
    errno = 0;
    if (open("/t/secret", O_RDONLY) >= 0 || errno != EACCES) bad |= 1;
    errno = 0;
    if (open("/t/secret", O_WRONLY) >= 0 || errno != EACCES) bad |= 2;
    int fd = open("/t/public", O_RDONLY);
    if (fd < 0) {
        bad |= 4;
    } else {
        errno = 0;
        // A descriptor opened read-only refuses to write, whoever owns the file.
        if (write(fd, "x", 1) >= 0 || errno != EBADF) bad |= 8;
        close(fd);
    }
    errno = 0;
    if (access("/t/secret", R_OK) == 0 || errno != EACCES) bad |= 16;
    if (access("/t/public", R_OK) != 0) bad |= 32;
    // A directory root owns with 0755 is closed to everyone else.
    errno = 0;
    if (creat("/t/rootdir/f", 0644) >= 0 || errno != EACCES) bad |= 64;
    errno = 0;
    if (unlink("/t/public") == 0 || errno != EACCES) bad |= 128;
    return bad;
}

static int nobody_status(void) {
    pid_t child = fork();
    if (child == 0) {
        if (setgroups(0, NULL) < 0 || setgid(65534) < 0 || setuid(65534) < 0)
            _exit(255);
        _exit(nobody_checks());
    }
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

// ---- directory entries -------------------------------------------------------

static int entry_of(const char *dir, const char *name, unsigned char *type, ino_t *ino) {
    DIR *d = opendir(dir);
    if (d == NULL)
        return -1;
    struct dirent *e;
    int found = -1;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, name) == 0) {
            if (type != NULL)
                *type = e->d_type;
            if (ino != NULL)
                *ino = e->d_ino;
            found = 0;
        }
    }
    closedir(d);
    return found;
}

static int entry_inode_matches(const char *dir, const char *name) {
    ino_t ino = 0;
    char path[1024];
    struct stat st;
    if (entry_of(dir, name, NULL, &ino) < 0)
        return 0;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    if (lstat(path, &st) < 0)
        return 0;
    return ino == st.st_ino;
}

static int count_entries(const char *dir) {
    DIR *d = opendir(dir);
    if (d == NULL)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            n++;
    closedir(d);
    return n;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char buf[4096];
    struct stat st, st2;
    int fd, fd2;
    struct timespec ts[2];

    if (mkdir("/t", 0755) < 0 && errno != EEXIST) {
        printf("FAIL mkdir /t (%s)\n", strerror(errno));
        return 1;
    }

    // Creation, ownership and mode
    fd = open("/t/a", O_CREAT | O_EXCL | O_WRONLY | O_TRUNC, 0640);
    CHECK("create 0640", fd >= 0);
    if (fd >= 0)
        close(fd);
    CHECK("create: regular 0640 root:root, one link", mode_is("/t/a", S_IFREG | 0640)
          && lstat("/t/a", &st) == 0 && st.st_uid == 0 && st.st_gid == 0 && st.st_nlink == 1
          && st.st_size == 0 && st.st_blksize > 0);
    fd = open("/t/a", O_RDWR);
    CHECK("fstat matches stat", fd >= 0 && fstat(fd, &st) == 0 && lstat("/t/a", &st2) == 0
          && st.st_ino == st2.st_ino && st.st_mode == st2.st_mode && st.st_uid == st2.st_uid);

    umask(0077);
    fd = open("/t/u1", O_CREAT | O_WRONLY, 0666);
    if (fd >= 0)
        close(fd);
    CHECK("umask 077 makes 0600", mode_is("/t/u1", S_IFREG | 0600));
    umask(0);
    fd = open("/t/u2", O_CREAT | O_WRONLY | O_EXCL, 0666);
    if (fd >= 0)
        close(fd);
    CHECK("umask 0 keeps 0666", mode_is("/t/u2", S_IFREG | 0666));
    fd = open("/t/u3", O_CREAT | O_WRONLY | O_EXCL, 0666);
    CHECK("umask 0 keeps 0666 on the open descriptor", fd >= 0 && fstat(fd, &st) == 0
          && st.st_mode == (S_IFREG | 0666));
    if (fd >= 0)
        close(fd);
    umask(022);

    CHECK("chmod 4755", chmod("/t/a", 04755) == 0 && mode_is("/t/a", S_IFREG | 04755));
    CHECK("chmod 2755", chmod("/t/a", 02755) == 0 && mode_is("/t/a", S_IFREG | 02755));
    CHECK("chmod 0755", chmod("/t/a", 0755) == 0 && mode_is("/t/a", S_IFREG | 0755));
    CHECK("fchmod 0640", (fd = open("/t/a", O_RDONLY)) >= 0 && fchmod(fd, 0640) == 0
          && mode_is("/t/a", S_IFREG | 0640));
    if (fd >= 0)
        close(fd);
    CHECK("chown 1000.200", chown("/t/a", 1000, 200) == 0 && lstat("/t/a", &st) == 0
          && st.st_uid == 1000 && st.st_gid == 200 && st.st_mode == (S_IFREG | 0640));
    CHECK("root can still chmod a chowned file", chmod("/t/a", 0644) == 0 && mode_is("/t/a", S_IFREG | 0644)
          && lstat("/t/a", &st) == 0 && st.st_uid == 1000);
    CHECK("chown back to root", chown("/t/a", 0, 0) == 0 && lstat("/t/a", &st) == 0 && st.st_uid == 0);
    CHECK("chown clears setuid of an executable", chmod("/t/a", 04755) == 0 && chown("/t/a", 1000, 0) == 0
          && mode_is("/t/a", S_IFREG | 0755));

    // Objects the owner cannot write or read still take and give their metadata.
    fd = open("/t/ro", O_CREAT | O_WRONLY | O_EXCL, 0444);
    if (fd >= 0)
        close(fd);
    CHECK("chown of a 0444 file", chown("/t/ro", 1000, 1000) == 0 && lstat("/t/ro", &st) == 0
          && st.st_uid == 1000 && st.st_mode == (S_IFREG | 0444));
    CHECK("setuid on a 0444 file", chmod("/t/ro", 04744) == 0 && mode_is("/t/ro", S_IFREG | 04744));
    CHECK("chmod back removes what is not needed", chmod("/t/ro", 0444) == 0 && chown("/t/ro", 0, 0) == 0
          && mode_is("/t/ro", S_IFREG | 0444));
    fd = open("/t/secret2", O_CREAT | O_WRONLY | O_EXCL, 0600);
    if (fd >= 0)
        close(fd);
    CHECK("a file nobody can read, owned by someone else", chown("/t/secret2", 1000, 1000) == 0
          && chmod("/t/secret2", 0000) == 0);
    CHECK("stat of it still works", lstat("/t/secret2", &st) == 0 && st.st_mode == (S_IFREG | 0000) && st.st_uid == 1000);
    // Guest root is not held to permission bits, as before.
    fd = open("/t/secret2", O_RDONLY);
    CHECK("root reads a file nobody can read", fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 1000
          && st.st_mode == (S_IFREG | 0000));
    if (fd >= 0)
        close(fd);
    errno = 0;
    fd = open("/t/secret2", O_RDONLY);
    CHECK("and its mode is unchanged afterwards", fd >= 0 && lstat("/t/secret2", &st) == 0 && st.st_mode == (S_IFREG | 0000));
    if (fd >= 0)
        close(fd);
    fd = open("/t/ro", O_WRONLY | O_APPEND);
    CHECK("root writes a read-only file", fd >= 0 && write_all(fd, "root") == 0);
    if (fd >= 0)
        close(fd);
    CHECK("which is still read-only and still owned", mode_is("/t/ro", S_IFREG | 0444)
          && lstat("/t/ro", &st) == 0 && st.st_uid == 0 && file_is("/t/ro", "root"));
    CHECK("root truncates it", truncate("/t/ro", 0) == 0 && lstat("/t/ro", &st) == 0 && st.st_size == 0
          && st.st_mode == (S_IFREG | 0444));
    CHECK("mkdir 0555", mkdir("/t/closed", 0555) == 0);
    fd = open("/t/closed/f", O_CREAT | O_WRONLY | O_EXCL, 0644);
    CHECK("root creates inside a read-only directory", fd >= 0);
    if (fd >= 0)
        close(fd);
    {
        unsigned char type = 0;
        CHECK("root lists it", entry_of("/t/closed", "f", &type, NULL) == 0 && type == DT_REG
              && lstat("/t/closed/f", &st) == 0 && st.st_mode == (S_IFREG | 0644));
    }
    CHECK("root renames inside it", rename("/t/closed/f", "/t/closed/g") == 0 && access("/t/closed/g", F_OK) == 0);
    CHECK("root removes inside it", unlink("/t/closed/g") == 0 && rmdir("/t/closed") == 0);
    CHECK("mkdir 0300", mkdir("/t/dark", 0300) == 0 && (fd = open("/t/closed", O_CREAT | O_WRONLY, 0644)) >= 0);
    if (fd >= 0)
        close(fd);
    CHECK("the directory keeps its mode", mode_is("/t/dark", S_IFDIR | 0300));
    unlink("/t/closed");
    CHECK("rmdir of it", rmdir("/t/dark") == 0);
    unlink("/t/secret2");
    unlink("/t/ro");
    unlink("/t/secret2");
    unlink("/t/ro");

    // Content
    fd = open("/t/a", O_WRONLY | O_TRUNC);
    CHECK("write", fd >= 0 && write_all(fd, "hello") == 0);
    if (fd >= 0)
        close(fd);
    CHECK("read back", file_is("/t/a", "hello"));
    fd = open("/t/a", O_WRONLY | O_APPEND);
    CHECK("O_APPEND", fd >= 0 && write_all(fd, " world") == 0);
    if (fd >= 0)
        close(fd);
    CHECK("O_APPEND wrote at the end", file_is("/t/a", "hello world"));
    fd = open("/t/a", O_RDWR);
    CHECK("pwrite past the end makes a sparse file", fd >= 0 && pwrite(fd, "x", 1, 99999) == 1
          && fstat(fd, &st) == 0 && st.st_size == 100000
          && (unsigned long long) st.st_blocks * 512 < 100000);
    CHECK("pread", pread(fd, buf, 5, 0) == 5 && memcmp(buf, "hello", 5) == 0);
    CHECK("lseek", lseek(fd, 6, SEEK_SET) == 6 && read(fd, buf, 5) == 5 && memcmp(buf, "world", 5) == 0);
    if (fd >= 0)
        close(fd);
    fd = open("/t/a", O_RDONLY);
    CHECK("O_TRUNC on reopen truncates", (fd2 = open("/t/a", O_WRONLY | O_TRUNC)) >= 0 && fstat(fd2, &st) == 0
          && st.st_size == 0);
    if (fd2 >= 0)
        close(fd2);
    if (fd >= 0)
        close(fd);
    fd = open("/t/a", O_WRONLY);
    CHECK("ftruncate", fd >= 0 && ftruncate(fd, 12345) == 0 && fstat(fd, &st) == 0 && st.st_size == 12345);
    CHECK("fsync", fsync(fd) == 0);
    if (fd >= 0)
        close(fd);

    // A file made on the host, outside the guest: default ownership.
    CHECK("host-made file is root:root with its host mode", lstat("/hostfile", &st) == 0
          && S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_gid == 0 && (st.st_mode & 0777) == 0640
          && file_is("/hostfile", "from the host"));

    // Timestamps
    fd = open("/t/a", O_RDWR);
    ts[0].tv_sec = 1000000000; ts[0].tv_nsec = UTIME_OMIT;
    ts[1].tv_sec = 1000000000; ts[1].tv_nsec = 123456789;
    CHECK("utimensat keeps nanoseconds", fd >= 0 && futimens(fd, ts) == 0 && fstat(fd, &st) == 0
          && st.st_mtim.tv_sec == 1000000000 && st.st_mtim.tv_nsec == 123456789);
    ts[0].tv_sec = 1000000000; ts[0].tv_nsec = 1;
    ts[1].tv_sec = UTIME_OMIT; ts[1].tv_nsec = UTIME_OMIT;
    CHECK("utimensat with UTIME_OMIT", futimens(fd, ts) == 0 && fstat(fd, &st) == 0
          && st.st_atim.tv_nsec == 1 && st.st_mtim.tv_nsec == 123456789);
    if (fd >= 0) {
        write(fd, "y", 1);
        fstat(fd, &st);
    }
    CHECK("a write moves mtime", fd >= 0 && (st.st_mtim.tv_sec != 1000000000 || st.st_mtim.tv_nsec != 123456789));
    if (fd >= 0)
        close(fd);

    // Memory mapping
    fd = open("/t/a", O_RDWR);
    void *map = fd >= 0 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (map != MAP_FAILED)
        strcpy(map, "mapped");
    if (map != MAP_FAILED)
        munmap(map, 4096);
    CHECK("shared mapping reaches the file", fd >= 0 && file_is("/t/a", "mapped"));
    if (fd >= 0)
        close(fd);

    // Device nodes, created without a umask so the modes are exact
    umask(0);
    CHECK("mknod char 1:3", mknod("/t/null", S_IFCHR | 0666, makedev(1, 3)) == 0 && lstat("/t/null", &st) == 0
          && S_ISCHR(st.st_mode) && (st.st_mode & 0777) == 0666 && st.st_rdev == makedev(1, 3)
          && st.st_nlink == 1 && st.st_size == 0);
    fd = open("/t/null", O_WRONLY);
    CHECK("a char device opens and swallows writes", fd >= 0 && fstat(fd, &st) == 0 && S_ISCHR(st.st_mode)
          && st.st_rdev == makedev(1, 3) && write(fd, "abc", 3) == 3);
    if (fd >= 0)
        close(fd);
    fd = open("/t/null", O_RDONLY);
    CHECK("reading /dev/null gives EOF", fd >= 0 && read(fd, buf, 16) == 0);
    if (fd >= 0)
        close(fd);
    CHECK("mknod block 8:0", mknod("/t/blk", S_IFBLK | 0660, makedev(8, 0)) == 0 && lstat("/t/blk", &st) == 0
          && S_ISBLK(st.st_mode) && (st.st_mode & 0777) == 0660 && st.st_rdev == makedev(8, 0));
    CHECK("mknod socket", mknod("/t/sock", S_IFSOCK | 0777, 0) == 0 && mode_is("/t/sock", S_IFSOCK | 0777));
    CHECK("mknod regular file", mknod("/t/reg", S_IFREG | 0644, 0) == 0 && mode_is("/t/reg", S_IFREG | 0644));
    CHECK("mknod rejects anything else", mknod("/t/what", 0, 0) == -1 && (errno == EINVAL || errno == EPERM));
    // A name that is taken stays as it is.
    fd = open("/t/taken", O_CREAT | O_WRONLY | O_EXCL, 0644);
    if (fd >= 0) {
        write_all(fd, "keep me");
        close(fd);
    }
    EXPECT_ERRNO("mknod over an existing file", mknod("/t/taken", S_IFCHR | 0666, makedev(1, 3)), EEXIST);
    CHECK("and the file is still there", mode_is("/t/taken", S_IFREG | 0644) && file_is("/t/taken", "keep me"));
    EXPECT_ERRNO("mknod over an existing device node", mknod("/t/null", S_IFCHR | 0666, makedev(1, 3)), EEXIST);
    CHECK("and the device node is still there", lstat("/t/null", &st) == 0 && S_ISCHR(st.st_mode));
    EXPECT_ERRNO("mkfifo over an existing file", mknod("/t/taken", S_IFIFO | 0600, 0), EEXIST);
    CHECK("still there after the FIFO attempt", file_is("/t/taken", "keep me"));

    umask(022);

    // FIFO
    CHECK("mknod fifo", mknod("/t/pipe", S_IFIFO | 0640, 0) == 0 && mode_is("/t/pipe", S_IFIFO | 0640));
    fd = open("/t/pipe", O_RDONLY | O_NONBLOCK);
    fd2 = open("/t/pipe", O_WRONLY | O_NONBLOCK);
    CHECK("fifo carries bytes", fd >= 0 && fd2 >= 0 && write(fd2, "pq", 2) == 2 && read(fd, buf, 2) == 2
          && memcmp(buf, "pq", 2) == 0);
    if (fd2 >= 0)
        close(fd2);
    if (fd >= 0)
        close(fd);

    // Symlinks
    CHECK("symlink", symlink("/t/a", "/t/lnk") == 0 && lstat("/t/lnk", &st) == 0 && S_ISLNK(st.st_mode)
          && (st.st_mode & 0777) == 0777 && st.st_size == (off_t) strlen("/t/a") && st.st_nlink == 1);
    CHECK("readlink", readlink("/t/lnk", buf, sizeof buf) == 4 && memcmp(buf, "/t/a", 4) == 0);
    CHECK("stat follows, lstat does not", stat("/t/lnk", &st) == 0 && lstat("/t/a", &st2) == 0
          && st.st_ino == st2.st_ino && !S_ISLNK(st.st_mode));
    EXPECT_ERRNO("O_NOFOLLOW refuses a symlink", open("/t/lnk", O_RDONLY | O_NOFOLLOW), ELOOP);
    fd = open("/t/lnk", O_RDONLY);
    CHECK("open follows symlinks", fd >= 0);
    if (fd >= 0)
        close(fd);

    // Hard links
    CHECK("link", link("/t/a", "/t/b") == 0 && lstat("/t/a", &st) == 0 && lstat("/t/b", &st2) == 0
          && st.st_ino == st2.st_ino && st.st_nlink == 2 && st2.st_nlink == 2);
    CHECK("hard link shows the same content", file_is("/t/b", "mapped"));
    CHECK("chmod through one name shows through the other", chmod("/t/b", 0600) == 0 && mode_is("/t/a", S_IFREG | 0600)
          && lstat("/t/b", &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK("chown through one name shows through the other", chown("/t/b", 1000, 1000) == 0 && lstat("/t/a", &st) == 0
          && st.st_uid == 1000 && st.st_gid == 1000);
    CHECK("rename keeps the metadata", rename("/t/a", "/t/c") == 0 && lstat("/t/c", &st) == 0 && st.st_uid == 1000
          && st.st_nlink == 2 && file_is("/t/c", "mapped"));
    CHECK("unlink", unlink("/t/b") == 0 && lstat("/t/c", &st) == 0 && st.st_nlink == 1);

    // Case: on APFS the volume is case-insensitive and Linux is not; on a Linux
    // host the volume is case-sensitive too, and hostfs then simply is Linux.
    fd = open("/t/Caseprobe", O_CREAT | O_EXCL | O_WRONLY, 0644);
    int fd_case = fd >= 0 ? open("/t/caseprobe", O_CREAT | O_EXCL | O_WRONLY, 0644) : -1;
    int case_insensitive = fd >= 0 && fd_case < 0 && errno == EEXIST;
    if (fd >= 0)
        close(fd);
    if (fd_case >= 0)
        close(fd_case);
    unlink("/t/Caseprobe");
    unlink("/t/caseprobe");

    fd = open("/t/Makefile", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("creat Makefile", fd >= 0 && mode_is("/t/Makefile", S_IFREG | 0644));
    if (case_insensitive) {
        EXPECT_ERRNO("creat makefile next to Makefile", open("/t/makefile", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
    } else {
        fd = open("/t/makefile", O_CREAT | O_EXCL | O_WRONLY, 0644);
        CHECK("creat makefile next to Makefile on a case-sensitive volume", fd >= 0);
        if (fd >= 0)
            close(fd);
        CHECK("both spellings are listed", entry_of("/t", "Makefile", NULL, NULL) == 0
              && entry_of("/t", "makefile", NULL, NULL) == 0);
        unlink("/t/makefile");
    }
    EXPECT_ERRNO("stat MAKEFILE", stat("/t/MAKEFILE", &st), ENOENT);
    EXPECT_ERRNO("open MAKEFILE", open("/t/MAKEFILE", O_RDONLY), ENOENT);
    CHECK("access Makefile", access("/t/Makefile", R_OK) == 0);
    {
        unsigned char type = 0;
        CHECK("readdir spells it Makefile", entry_of("/t", "Makefile", &type, NULL) == 0 && type == DT_REG);
        if (case_insensitive)
            CHECK("readdir has no other spelling", entry_of("/t", "makefile", NULL, NULL) < 0
                  && entry_of("/t", "MAKEFILE", NULL, NULL) < 0);
    }
    CHECK("rename to the same name in another case", rename("/t/Makefile", "/t/MAKEFILE") == 0
          && mode_is("/t/MAKEFILE", S_IFREG | 0644));
    EXPECT_ERRNO("the old spelling is gone", stat("/t/Makefile", &st), ENOENT);
    fd = open("/t/X1", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    fd = open("/t/x2", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    if (case_insensitive) {
        EXPECT_ERRNO("rename X1 -> X2 does not replace x2", rename("/t/X1", "/t/X2"), EEXIST);
        CHECK("both survive the refused rename", mode_is("/t/X1", S_IFREG | 0644) && mode_is("/t/x2", S_IFREG | 0644));
    } else {
        CHECK("rename X1 -> X2 on a case-sensitive volume", rename("/t/X1", "/t/X2") == 0
              && access("/t/X1", F_OK) < 0 && mode_is("/t/X2", S_IFREG | 0644));
        unlink("/t/X2");
    }
    CHECK("mkdir Dir", mkdir("/t/Dir", 0755) == 0 && (fd = open("/t/Dir/File", O_CREAT | O_WRONLY, 0644)) >= 0);
    if (fd >= 0)
        close(fd);
    EXPECT_ERRNO("wrong case in the directory", stat("/t/dir/File", &st), ENOENT);
    EXPECT_ERRNO("mkdir over an existing directory", mkdir("/t/Dir", 0755), EEXIST);
    CHECK("and the directory kept its content", access("/t/Dir/File", F_OK) == 0);
    EXPECT_ERRNO("wrong case in the file", stat("/t/Dir/file", &st), ENOENT);
    EXPECT_ERRNO("unlink with the wrong case", unlink("/t/Dir/FILE"), ENOENT);

    // Names
    fd = open("/t/bad\xffname", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("a name that is not UTF-8", fd >= 0 && mode_is("/t/bad\xffname", S_IFREG | 0644)
          && entry_of("/t", "bad\xffname", NULL, NULL) == 0);
    CHECK("and can be removed", unlink("/t/bad\xffname") == 0);
    fd = open("/t/100%.txt", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("a name with a percent sign", fd >= 0 && entry_of("/t", "100%.txt", NULL, NULL) == 0
          && unlink("/t/100%.txt") == 0);
    fd = open("/t/caf\xc3\xa9-\xe4\xb8\xad\xe6\x96\x87.txt", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("a name outside ASCII", fd >= 0 && entry_of("/t", "caf\xc3\xa9-\xe4\xb8\xad\xe6\x96\x87.txt", NULL, NULL) == 0
          && unlink("/t/caf\xc3\xa9-\xe4\xb8\xad\xe6\x96\x87.txt") == 0);
    fd = open("/t/a:b.", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("a name with a colon and a trailing dot", fd >= 0 && unlink("/t/a:b.") == 0);

    // rename and removal
    fd = open("/t/r1", O_CREAT | O_WRONLY | O_EXCL, 0644);
    if (fd >= 0) {
        write_all(fd, "one");
        close(fd);
    }
    fd = open("/t/r2", O_CREAT | O_WRONLY | O_EXCL, 0600);
    if (fd >= 0) {
        write_all(fd, "two");
        close(fd);
    }
    lstat("/t/r1", &st);
    CHECK("rename replaces an existing file", rename("/t/r1", "/t/r2") == 0 && lstat("/t/r2", &st2) == 0
          && st2.st_ino == st.st_ino && (st2.st_mode & 0777) == 0644 && file_is("/t/r2", "one"));
    EXPECT_ERRNO("the source is gone after rename", stat("/t/r1", &st), ENOENT);
    CHECK("mkdir 0750", mkdir("/t/d1", 0750) == 0 && mode_is("/t/d1", S_IFDIR | 0750)
          && lstat("/t/d1", &st) == 0 && st.st_uid == 0 && st.st_nlink == 2 && st.st_size == 4096);
    CHECK("chmod 2775 on a directory", chmod("/t/d1", 02775) == 0 && mode_is("/t/d1", S_IFDIR | 02775));
    CHECK("chmod 1777 on a directory", chmod("/t/d1", 01777) == 0 && mode_is("/t/d1", S_IFDIR | 01777));
    CHECK("chown on a directory", chown("/t/d1", 1000, 1000) == 0 && lstat("/t/d1", &st) == 0 && st.st_uid == 1000
          && st.st_gid == 1000 && st.st_mode == (S_IFDIR | 01777));
    fd = open("/t/d1/f", O_CREAT | O_WRONLY | O_EXCL, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("rename a directory", rename("/t/d1", "/t/d2") == 0 && access("/t/d2/f", F_OK) == 0
          && lstat("/t/d2", &st) == 0 && st.st_uid == 1000);
    chmod("/t/d2", 0755);
    EXPECT_ERRNO("rmdir of a non-empty directory", rmdir("/t/d2"), ENOTEMPTY);
    EXPECT_ERRNO("unlink of a directory", unlink("/t/d2"), EISDIR);
    EXPECT_ERRNO("rmdir of a file", rmdir("/t/d2/f"), ENOTDIR);
    CHECK("rmdir", unlink("/t/d2/f") == 0 && rmdir("/t/d2") == 0 && stat("/t/d2", &st) < 0);
    EXPECT_ERRNO("open for writing a directory", open("/t", O_WRONLY), EISDIR);
    EXPECT_ERRNO("O_DIRECTORY on a file", open("/t/r2", O_RDONLY | O_DIRECTORY), ENOTDIR);
    EXPECT_ERRNO("O_CREAT|O_EXCL on an existing file", open("/t/r2", O_CREAT | O_EXCL | O_WRONLY, 0644), EEXIST);
    EXPECT_ERRNO("open without O_CREAT a missing file", open("/t/missing", O_RDONLY), ENOENT);
    fd = open("/t", O_RDONLY);
    errno = 0;
    CHECK("read of a directory fails", fd >= 0 && read(fd, buf, 16) == -1 && errno == EISDIR);
    if (fd >= 0)
        close(fd);

    // Directory entries carry the exact type and inode
    {
        unsigned char type = 0;
        ino_t ino = 0;
        struct {
            const char *name;
            unsigned char type;
        } want[] = {
            { "c", DT_REG }, { "Dir", DT_DIR }, { "lnk", DT_LNK }, { "pipe", DT_FIFO },
            { "null", DT_CHR }, { "blk", DT_BLK }, { "sock", DT_SOCK },
        };
        for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
            char name[64];
            snprintf(name, sizeof name, "readdir type of %s", want[i].name);
            CHECK(name, entry_of("/t", want[i].name, &type, &ino) == 0 && type == want[i].type);
        }
    }
    CHECK("readdir inode of c matches stat", entry_inode_matches("/t", "c"));
    CHECK("readdir inode of Dir matches stat", entry_inode_matches("/t", "Dir"));
    CHECK("readdir inode of null matches stat", entry_inode_matches("/t", "null"));
    if (mkdir("/t/many", 0755) == 0) {
        for (int i = 0; i < 500; i++) {
            snprintf(buf, sizeof buf, "/t/many/f%03d", i);
            fd = open(buf, O_CREAT | O_EXCL | O_WRONLY, 0644);
            if (fd < 0)
                break;
            close(fd);
        }
        CHECK("500 entries come back, once each", count_entries("/t/many") == 500);
    } else {
        CHECK("500 entries come back, once each", 0);
    }

    // The current directory
    CHECK("chdir and getcwd", mkdir("/t/cwd", 0755) == 0 && mkdir("/t/cwd/sub", 0755) == 0
          && chdir("/t/cwd/sub") == 0 && getcwd(buf, sizeof buf) != NULL && strcmp(buf, "/t/cwd/sub") == 0);
    CHECK("chdir through a symlink resolves", symlink("/t/cwd/sub", "/t/clink") == 0 && chdir("/t/clink") == 0
          && getcwd(buf, sizeof buf) != NULL && strcmp(buf, "/t/cwd/sub") == 0);
    fd = open("../../many/f000", O_RDONLY);
    CHECK("relative lookup through ..", fd >= 0);
    if (fd >= 0)
        close(fd);
    CHECK("back to the root", chdir("/") == 0 && getcwd(buf, sizeof buf) != NULL && strcmp(buf, "/") == 0);

    // Paths longer than the host can spell
    strcpy(buf, "/t/deep");
    int deep_ok = mkdir(buf, 0755) == 0;
    for (int i = 0; i < 40 && deep_ok; i++) {
        strcat(buf, "/dabcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789");
        deep_ok = mkdir(buf, 0755) == 0;
    }
    strcat(buf, "/leaf");
    fd = deep_ok ? open(buf, O_CREAT | O_WRONLY | O_EXCL, 0644) : -1;
    CHECK("a path of 2600 bytes", fd >= 0 && write_all(fd, "deep") == 0 && fstat(fd, &st) == 0 && st.st_size == 4);
    if (fd >= 0)
        close(fd);
    CHECK("stat at the end of a long path", lstat(buf, &st) == 0 && st.st_size == 4);
    CHECK("unlink at the end of a long path", unlink(buf) == 0);

    // flock
    {
        int bad = flock_checks("/t/lock");
        CHECK("flock: exclusive, shared, dup, release on last close", bad == 0);
        if (bad != 0)
            printf("  (flock bits 0x%x)\n", bad);
    }

    // Permissions for someone who is not root
    fd = open("/t/secret", O_CREAT | O_WRONLY | O_EXCL, 0600);
    if (fd >= 0)
        close(fd);
    fd = open("/t/public", O_CREAT | O_WRONLY | O_EXCL, 0644);
    if (fd >= 0)
        close(fd);
    CHECK("mkdir rootdir", mkdir("/t/rootdir", 0755) == 0);
    {
        int bad = nobody_status();
        CHECK("a non-root user is refused what the mode forbids", bad == 0);
        if (bad != 0)
            printf("  (non-root bits 0x%x)\n", bad);
    }

    printf("%d failures\n", failures);
    return failures > 100 ? 100 : failures;
}
