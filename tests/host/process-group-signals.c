// Process-group signal delivery fixtures (run inside the guest by
// tests/host/process-group-signals.py).
//
// A session leader forks a child in its own process group; the child catches
// SIGWINCH and reports it. The runner then sends SIGWINCH to the whole group
// and expects the child to report it. Modes:
//   f  fork()
//   v  vfork()                       (busybox login starts its shell this way)
//   e  vfork() + exec                (the shell exec'ing a program, e.g. tmux)
//   j  fork(), child setpgid(0,0) then setpgid(0, <leader's pgid>)
//                                    (shells rejoining their parent's group)
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void report(int sig) {
    (void) sig;
    ssize_t ignored = write(1, "CHILD-WINCH\n", 12);
    (void) ignored;
}

static void child_main(void) {
    signal(SIGWINCH, report);
    dprintf(1, "CHILD-READY pid=%d pgid=%d\n", getpid(), getpgrp());
    for (;;)
        pause();
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "child") == 0) {
        child_main();
        return 0;
    }
    int mode = argc > 1 ? argv[1][0] : 'f';
    pid_t leader = fork();
    if (leader == 0) {
        setsid();
        dprintf(1, "LEADER=%d MODE=%c\n", getpid(), mode);
        pid_t parent_group = getpgrp();
        pid_t p = (mode == 'v' || mode == 'e') ? vfork() : fork();
        if (p == 0) {
            if (mode == 'e') {
                execl(argv[0], argv[0], "child", (char *) NULL);
                _exit(127);
            }
            if (mode == 'j') {
                if (setpgid(0, 0) != 0)
                    if (write(2, "setpgid(0,0) failed\n", 20) < 0) _exit(97);
                if (setpgid(0, parent_group) != 0)
                    if (write(2, "setpgid(0,parent) failed\n", 25) < 0) _exit(98);
            }
            child_main();
            _exit(0);
        }
        waitpid(p, NULL, 0);
        _exit(0);
    }
    waitpid(leader, NULL, 0);
    return 0;
}
