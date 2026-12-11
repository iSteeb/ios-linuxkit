#include <errno.h>
#include <limits.h>
#include "kernel/task.h"
#include "util/sync.h"
#include "debug.h"
#include "kernel/errno.h"

void cond_init(cond_t *cond) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
#if __linux__
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&cond->cond, &attr);
}
void cond_destroy(cond_t *cond) {
    pthread_cond_destroy(&cond->cond);
}

static bool is_signal_pending(lock_t *lock) {
    if (!current)
        return false;
    if (lock != &current->sighand->lock)
        lock(&current->sighand->lock);
    bool pending = !!(current->pending & ~current->blocked);
    if (lock != &current->sighand->lock)
        unlock(&current->sighand->lock);
    return pending;
}

int wait_for(cond_t *cond, lock_t *lock, struct timespec *timeout) {
    if (is_signal_pending(lock))
        return _EINTR;
    int err = wait_for_ignore_signals(cond, lock, timeout);
    if (err < 0)
        return _ETIMEDOUT;
    if (is_signal_pending(lock))
        return _EINTR;
    return 0;
}

int wait_for_ignore_signals(cond_t *cond, lock_t *lock, struct timespec *timeout) {
    if (current) {
        lock(&current->waiting_cond_lock);
        current->waiting_cond = cond;
        current->waiting_lock = lock;
        unlock(&current->waiting_cond_lock);
    }
    int rc = 0;
#if LOCK_DEBUG
    struct lock_debug lock_tmp = lock->debug;
    lock->debug = (struct lock_debug) { .initialized = lock->debug.initialized };
#endif
    if (!timeout) {
        pthread_cond_wait(&cond->cond, &lock->m);
    } else {
#if __linux__
        struct timespec abs_timeout;
        clock_gettime(CLOCK_MONOTONIC, &abs_timeout);
        abs_timeout.tv_sec += timeout->tv_sec;
        abs_timeout.tv_nsec += timeout->tv_nsec;
        if (abs_timeout.tv_nsec >= 1000000000) {
            abs_timeout.tv_sec++;
            abs_timeout.tv_nsec -= 1000000000;
        }
        rc = pthread_cond_timedwait(&cond->cond, &lock->m, &abs_timeout);
#elif __APPLE__
        rc = pthread_cond_timedwait_relative_np(&cond->cond, &lock->m, timeout);
#else
#error Unimplemented pthread_cond_wait relative timeout.
#endif
    }
#if LOCK_DEBUG
    lock->debug = lock_tmp;
#endif

    if (current) {
        lock(&current->waiting_cond_lock);
        current->waiting_cond = NULL;
        current->waiting_lock = NULL;
        unlock(&current->waiting_cond_lock);
    }
    if (rc == ETIMEDOUT)
        return _ETIMEDOUT;
    return 0;
}

void notify(cond_t *cond) {
    pthread_cond_broadcast(&cond->cond);
}
void notify_once(cond_t *cond) {
    pthread_cond_signal(&cond->cond);
}

// A reader waits for a writer by yielding, never for more than the lease at a
// time, and never for more of its time than all but one part in
// WRLOCK_PARK_PROGRESS over WRLOCK_PARK_WINDOW_MS, so a writer that waits for
// this thread's own guest progress still sees it. Past that share the reader
// runs one block transition and comes back, and the writer, which polls
// without sleeping, has to find every reader in the kernel at the same
// instant: the larger the share, the rarer a long wait. Readers come back
// within one block transition of the announcement, so their leases overlap,
// whatever their number, and the writer finds the lock free.
// Yielding, not sleeping: a waiting reader must be back in its chain within
// about a microsecond of the writer's unlock, or every page fault of one
// thread would cost the others a futex round trip.
#define WRLOCK_PARK_LEASE_NS 50000
#define WRLOCK_PARK_WINDOW_NS (4000000ull)
#define WRLOCK_PARK_PROGRESS 5

static __thread struct {
    uint64_t window_start_ns;
    uint64_t waited_ns;
} park_state;

static uint64_t park_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

bool wrlock_reader_lease(uint64_t *start_ns, uint64_t *lease_end_ns) {
    uint64_t now = park_now_ns();
    if (now - park_state.window_start_ns > WRLOCK_PARK_WINDOW_NS) {
        park_state.window_start_ns = now;
        park_state.waited_ns = 0;
    }
    *start_ns = now;
    *lease_end_ns = now + WRLOCK_PARK_LEASE_NS;
    return park_state.waited_ns < WRLOCK_PARK_WINDOW_NS - WRLOCK_PARK_WINDOW_NS / WRLOCK_PARK_PROGRESS;
}

void wrlock_reader_lease_end(uint64_t start_ns) {
    park_state.waited_ns += park_now_ns() - start_ns;
}

void wrlock_reader_park(wrlock_t *lock) {
    uint64_t start, lease_end;
    if (!wrlock_reader_lease(&start, &lease_end))
        return;
    // Only waiting writers: a collector or a holding writer is not this reader's to wait for
    while ((atomic_load_explicit(&lock->stop, memory_order_acquire) & WRLOCK_WRITER) != 0) {
        if (park_now_ns() >= lease_end)
            break;
        sched_yield();
    }
    wrlock_reader_lease_end(start);
}

__thread sigjmp_buf unwind_buf;
__thread bool should_unwind = false;

void sigusr1_handler() {
    if (should_unwind) {
        should_unwind = false;
        siglongjmp(unwind_buf, 1);
    }
}

// This is how you would mitigate the unlock/wait race if the wait
// is async signal safe. wait_for *should* be safe from this race
// because of synchronization involving the waiting_cond_lock.
#if 0
    sigset_t sigusr1;
    sigemptyset(&sigusr1);
    sigaddset(&sigusr1, SIGUSR1);

    if (current) {
        if (sigsetjmp(unwind_buf, 1)) {
            return _EINTR;
        }
        should_unwind = true;
        sigprocmask(SIG_BLOCK, &sigusr1, NULL);
        if (lock != &current->sighand->lock)
            lock(&current->sighand->lock);
        bool pending = !!(current->pending & ~current->blocked);
        if (lock != &current->sighand->lock)
            unlock(&current->sighand->lock);
        sigprocmask(SIG_UNBLOCK, &sigusr1, NULL);
        if (pending) {
            should_unwind = false;
            return _EINTR;
        }
    }
#endif

