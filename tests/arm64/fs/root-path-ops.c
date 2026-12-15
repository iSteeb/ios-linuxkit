#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Operations that create, remove or rename an entry cannot take the root as
// that entry. The normalized root is the empty path inside the kernel, which
// used to be dereferenced as if it named a parent directory (a host crash on
// `mkdir -p /tmp`, `mktemp -d`, `install -d`). Runs natively as the oracle and
// under iSH with identical bytes.

static int failures;

static void expect_errno(int result, int want, const char *name) {
    if (result >= 0) {
        fprintf(stderr, "FAIL: %s: expected errno %d, got success\n", name, want);
        if (result != 0 && result != 1 && result != 2)
            close(result);
        failures++;
        return;
    }
    if (errno != want) {
        fprintf(stderr, "FAIL: %s: expected errno %d, got %d\n", name, want, errno);
        failures++;
    }
}

int main(void) {
    expect_errno(mkdir("/", 0755), EEXIST, "mkdir /");
    expect_errno(rmdir("/"), EBUSY, "rmdir /");
    expect_errno(unlink("/"), EISDIR, "unlink /");
    expect_errno(symlink("x", "/"), EEXIST, "symlink /");
    expect_errno(mknod("/", S_IFIFO | 0600, 0), EEXIST, "mknod /");
    expect_errno(open("/", O_WRONLY | O_CREAT | O_TRUNC, 0600), EISDIR, "creat /");
    expect_errno(link("/", "/tmp/root-link"), EPERM, "link / to a name");
    expect_errno(link("/etc/hostname", "/"), EEXIST, "link a file to /");
    expect_errno(rename("/", "/tmp/root"), EBUSY, "rename /");

    int dir = open("/", O_RDONLY | O_DIRECTORY);
    if (dir < 0) {
        perror("open /");
        failures++;
    } else {
        close(dir);
    }

    // The same through a symlink to the root: the walk ends at the empty path.
    unlink("/tmp/root-link");
    if (symlink("/", "/tmp/root-link") < 0) {
        perror("symlink /tmp/root-link");
        return 2;
    }
    expect_errno(mkdir("/tmp/root-link", 0755), EEXIST, "mkdir through a symlink to /");
    unlink("/tmp/root-link");

    if (failures > 0) {
        fprintf(stderr, "root-path-ops: %d failure(s)\n", failures);
        return 1;
    }
    puts("root-path-ops-ok");
    return 0;
}
