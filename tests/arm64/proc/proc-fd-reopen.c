#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// open() on /proc/<pid>/fd/<n> (and its /dev/fd, /dev/stdin aliases) is a
// magic link on Linux: it gives a new description of the referenced file,
// which for a pipe end is the only way to get at it. Runs natively as the
// oracle and under iSH with identical bytes.

static int failures;

#define CHECK(cond, name) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (errno=%d %s)\n", name, errno, strerror(errno)); \
        failures++; \
    } \
} while (0)

static void expect_errno(int fd, int want, const char *name) {
    if (fd >= 0) {
        fprintf(stderr, "FAIL: %s: expected errno %d, got fd %d\n", name, want, fd);
        close(fd);
        failures++;
        return;
    }
    if (errno != want) {
        fprintf(stderr, "FAIL: %s: expected errno %d, got %d\n", name, want, errno);
        failures++;
    }
}

static void check_pipe_ends(const char *prefix) {
    int p[2];
    char link[128], path[128];
    CHECK(pipe(p) == 0, "pipe");
    snprintf(link, sizeof(link), "%s/%d", prefix, p[0]);
    snprintf(path, sizeof(path), "%s/%d", prefix, p[1]);
    expect_errno(open(link, O_RDONLY | O_NOFOLLOW), ELOOP, "O_NOFOLLOW on a pipe end");
    expect_errno(open(link, O_RDONLY | O_DIRECTORY), ENOTDIR, "O_DIRECTORY on a pipe end");
    CHECK(readlink(link, (char[4096]) {}, 4096) >= 0, "readlink pipe end");
    int r = open(link, O_RDONLY);
    CHECK(r >= 0, "reopen pipe read end");
    int w = open(path, O_WRONLY);
    CHECK(w >= 0, "reopen pipe write end");

    // The original ends go away: the reopened ones must keep the pipe alive.
    CHECK(write(w, "hi", 2) == 2, "write through reopened write end");
    close(w);
    close(p[1]);
    close(p[0]);
    char buf[8];
    CHECK(read(r, buf, sizeof(buf)) == 2 && memcmp(buf, "hi", 2) == 0, "read through reopened read end");
    CHECK(read(r, buf, sizeof(buf)) == 0, "EOF once every write end is closed");
    close(r);
}

static void check_regular_file(void) {
    const char *path = "/tmp/proc-fd-reopen.file";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0, "create regular file");
    CHECK(write(fd, "ab", 2) == 2, "write regular file");
    CHECK(lseek(fd, 0, SEEK_SET) == 0, "rewind");
    CHECK(read(fd, (char[1]) {}, 1) == 1, "advance offset");
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    int copy = open(link, O_RDONLY);
    CHECK(copy >= 0, "reopen regular file by path");
    char buf[4];
    // A new description starts at its own offset, as on Linux.
    CHECK(read(copy, buf, sizeof(buf)) == 2 && memcmp(buf, "ab", 2) == 0, "reopened file has a fresh offset");
    close(copy);
    close(fd);
    unlink(path);
}

static void check_directory(void) {
    int dir = open("/tmp", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 0, "open /tmp");
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", dir);
    int copy = open(link, O_RDONLY | O_DIRECTORY);
    CHECK(copy >= 0, "reopen directory by path");
    close(copy);
    close(dir);
}

static void check_socket(void) {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", sv[0]);
    expect_errno(open(link, O_RDONLY), ENXIO, "socket has no file to reopen");
    close(sv[0]);
    close(sv[1]);
}

static void check_stdin_alias(void) {
    int fd = open("/dev/stdin", O_RDONLY);
    CHECK(fd >= 0, "open /dev/stdin");
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    CHECK(n > 0, "read /dev/stdin");
    if (n > 0) {
        buf[n] = '\0';
        CHECK(strstr(buf, "piped-to-stdin") != NULL, "/dev/stdin carries the pipe's data");
    }
    close(fd);
}

int main(void) {
    expect_errno(open("/proc/self/fd/900", O_RDONLY), ENOENT, "closed fd");
    check_pipe_ends("/proc/self/fd");
    check_pipe_ends("/dev/fd");
    check_regular_file();
    check_directory();
    check_socket();
    check_stdin_alias();

    if (failures > 0) {
        fprintf(stderr, "proc-fd-reopen: %d failure(s)\n", failures);
        return 1;
    }
    puts("proc-fd-reopen-ok");
    return 0;
}
