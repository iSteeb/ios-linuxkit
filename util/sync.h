#ifndef UTIL_SYNC_H
#define UTIL_SYNC_H

#include <stdatomic.h>
#include <pthread.h>
#include <stdbool.h>
#include <assert.h>
#include <setjmp.h>
#include <errno.h>
#include <sched.h>
#include <time.h>
#include <stdio.h>
#include "misc.h"
#include "debug.h"

// locks, implemented using pthread

#define LOCK_DEBUG 0

typedef struct {
    pthread_mutex_t m;
    pthread_t owner;
#if LOCK_DEBUG
    struct lock_debug {
        const char *file; // doubles as locked
        int line;
        int pid;
        bool initialized;
    } debug;
#endif
} lock_t;

static inline void lock_init(lock_t *lock) {
    pthread_mutex_init(&lock->m, NULL);
#if LOCK_DEBUG
    lock->debug = (struct lock_debug) {
        .initialized = true,
    };
#endif
}

#if LOCK_DEBUG
#define LOCK_INITIALIZER {PTHREAD_MUTEX_INITIALIZER, 0, { .initialized = true }}
#else
#define LOCK_INITIALIZER {PTHREAD_MUTEX_INITIALIZER, 0}
#endif
static inline void __lock(lock_t *lock, __attribute__((unused)) const char *file, __attribute__((unused)) int line) {
    pthread_mutex_lock(&lock->m);
    lock->owner = pthread_self();
#if LOCK_DEBUG
    assert(lock->debug.initialized);
    assert(!lock->debug.file && "Attempting to recursively lock");
    lock->debug.file = file;
    lock->debug.line = line;
    extern int current_pid(void);
    lock->debug.pid = current_pid();
#endif
}
#define lock(lock) __lock(lock, __FILE__, __LINE__)
static inline void unlock(lock_t *lock) {
#if LOCK_DEBUG
    assert(lock->debug.initialized);
    assert(lock->debug.file && "Attempting to unlock an unlocked lock");
    lock->debug = (struct lock_debug) { .initialized = true };
#endif
    lock->owner = zero_init(pthread_t);
    pthread_mutex_unlock(&lock->m);
}

static inline int trylock(lock_t *lock, __attribute__((unused)) const char *file, __attribute__((unused)) int line) {
    int status = pthread_mutex_trylock(&lock->m);
#if LOCK_DEBUG
    if (!status) {
        lock->debug.file = file;
        lock->debug.line = line;
        extern int current_pid(void);
        lock->debug.pid = current_pid();
    }
#endif
    return status;
}
#define trylock(lock) trylock(lock, __FILE__, __LINE__)

// conditions, implemented using pthread conditions but hacked so you can also
// be woken by a signal

typedef struct {
    pthread_cond_t cond;
} cond_t;
#define COND_INITIALIZER ((cond_t) {PTHREAD_COND_INITIALIZER})

// Must call before using the condition
void cond_init(cond_t *cond);
// Must call when finished with the condition (currently doesn't do much but might do something important eventually I guess)
void cond_destroy(cond_t *cond);
// Releases the lock, waits for the condition, and reacquires the lock.
// Returns _EINTR if waiting stopped because the thread received a signal,
// _ETIMEDOUT if waiting stopped because the timout expired, 0 otherwise.
// Will never return _ETIMEDOUT if timeout is NULL.
int must_check wait_for(cond_t *cond, lock_t *lock, struct timespec *timeout);
// Same as wait_for, except it will never return _EINTR
int wait_for_ignore_signals(cond_t *cond, lock_t *lock, struct timespec *timeout);
// Wake up all waiters.
void notify(cond_t *cond);
// Wake up one waiter.
void notify_once(cond_t *cond);

// this is a read-write lock that prefers writers, i.e. if there are any
// writers waiting a read lock will block.
// on darwin pthread_rwlock_t is already like this, on linux you can configure
// it to prefer writers. not worrying about anything else right now.
//
// Two kinds of reader. Kernel code takes the pthread rwlock for reading for
// the duration of an access. A thread executing guest code does not touch it:
// kernel/task.c sets the executing flag of the thread's TLB for the whole
// return to the dispatcher instead, which costs no shared write per kernel
// transition. `executors` names the mmu whose listed TLBs may carry the flag.
//
// `stop` is why such threads must come back to the kernel. One WRLOCK_WRITER
// is counted per writer that wants the lock and does not hold it yet,
// WRLOCK_HELD is set while a writer holds it and WRLOCK_COLLECTING while the
// jetsam collector needs the dispatcher empty. A writer or the collector
// brings executing threads back by poking them (mmu_wait_executing): the chain
// exits watch the poke byte on every transition for signals already, so the
// fast path carries no extra check. A waiting writer never queues on the
// pthread rwlock, which would stop every reader at its next acquisition (a
// collector waiting for threads to reach a safepoint then never saw them:
// claude-cli startup deadlocked). It announces itself, waits until no TLB
// executes, takes the lock and checks the flags again. Readers give it the
// gaps between their critical sections: a kernel-side reader yields for a
// lease (wrlock_reader_park) and an executing thread waits at its next
// transition (execution_enter), for a lease that stays under a share of the
// reader's time, so a writer that waits on other threads' guest progress
// still sees it. The waits are in emu/tlb.c (mmu_wait_executing).
// The writer count lives in bits 3 and up, so that one writer can subtract its own unit without touching another's (WRLOCK_HELD is cleared with a bit mask).
#define WRLOCK_COLLECTING 1u
#define WRLOCK_HELD 2u
#define WRLOCK_WRITER 8u
typedef struct {
    pthread_rwlock_t l;
    // 0: unlocked
    // -1: write-locked
    // >0: read-locked with this many readers
    atomic_int val;
    // WRLOCK_COLLECTING | WRLOCK_HELD | one WRLOCK_WRITER per waiting writer
    atomic_uint stop;
    // the mmu whose listed TLBs execute under this lock without holding it
    struct mmu *executors;
    const char *file;
    int line;
    int pid;
} wrlock_t;
static inline void wrlock_init(wrlock_t *lock) {
    pthread_rwlockattr_t *pattr = NULL;
#if defined(__GLIBC__)
    pthread_rwlockattr_t attr;
    pattr = &attr;
    pthread_rwlockattr_init(pattr);
    pthread_rwlockattr_setkind_np(pattr, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
#endif
    if (pthread_rwlock_init(&lock->l, pattr)) __builtin_trap();
    lock->val = lock->line = lock->pid = 0;
    lock->file = NULL;
    atomic_init(&lock->stop, 0);
    lock->executors = NULL;
}

extern int current_pid(void);
static inline void wrlock_destroy(wrlock_t *lock) {
    if (pthread_rwlock_destroy(&lock->l) != 0) __builtin_trap();
}

// True while the calling thread executes guest code under its address-space
// lock (kernel/task.c): its own TLB flag is what a writer waits for, so
// yielding to the writer would only stall it.
bool execution_in_progress(void);
// The TLB the calling thread executes guest code with, NULL in the kernel.
struct tlb;
struct tlb *current_execution_tlb(void);
// A writer of the address-space lock called from a TLB miss of the calling
// thread's own execution (util/sync.h) drops the flag while it waits, or the
// other writer would wait for this thread, and takes it back with the entry
// handshake once the lock is released.
void execution_suspend(void);
void execution_resume(wrlock_t *lock);

// A reader's lease for waiting on a writer: true, with the lease's end, while
// the reader has kept at least a fifth of its time for its own progress over
// the last 4 ms (see util/sync.c). The caller yields until the writer is gone
// or the lease ends, then reports the wait with wrlock_reader_lease_end. Past
// its share no lease is given, so a writer that waits for this thread's own
// guest progress is not waited for forever.
bool wrlock_reader_lease(uint64_t *start_ns, uint64_t *lease_end_ns);
void wrlock_reader_lease_end(uint64_t start_ns);

// A kernel-side reader gives waiting writers its gap; see wrlock_t.
void wrlock_reader_park(wrlock_t *lock);

// Whether any TLB listed on the mmu carries the executing flag, and wait
// until none does; the calling thread's own TLB does not count.
struct mmu;
bool mmu_any_executing(struct mmu *mmu);
void mmu_wait_executing(struct mmu *mmu);

static inline void read_wrlock(wrlock_t *lock) {
    if ((atomic_load_explicit(&lock->stop, memory_order_acquire) & WRLOCK_WRITER) != 0
            && !execution_in_progress())
        wrlock_reader_park(lock);
    if (pthread_rwlock_rdlock(&lock->l) != 0) __builtin_trap();
    assert(lock->val >= 0);
    lock->val++;
}
static inline bool read_wrtrylock(wrlock_t *lock) {
    int err = pthread_rwlock_tryrdlock(&lock->l);
    if (err == EBUSY || err == EAGAIN) return false;
    if (err != 0) __builtin_trap();
    assert(lock->val >= 0);
    lock->val++;
    return true;
}
static inline void read_wrunlock(wrlock_t *lock) {
    assert(lock->val > 0);
    lock->val--;
    if (pthread_rwlock_unlock(&lock->l) != 0) __builtin_trap();
}
// Queuing as a writer of a writer-preferring rwlock blocked every reader at
// its next read_wrlock, and task_run_current is such a reader at every kernel
// transition: a collector waiting for threads to reach a safepoint never saw
// them (claude-cli startup deadlocked). So the writer announces itself and
// tries instead; see wrlock_t. Never fall back to a blocking
// pthread_rwlock_wrlock().
#define WRLOCK_WRITER_YIELDS 200
static inline void __write_wrlock(wrlock_t *lock, const char *file, int line) {
    atomic_fetch_add_explicit(&lock->stop, WRLOCK_WRITER, memory_order_acq_rel);
    if (lock->executors != NULL)
        execution_suspend();
    unsigned yields = 0;
    long pause_ns = 1000;
    for (;;) {
        if (lock->executors != NULL)
            mmu_wait_executing(lock->executors);
        if (pthread_rwlock_trywrlock(&lock->l) == 0) {
            if (lock->executors == NULL)
                break;
            // A thread whose lease for this writer ran out may have started
            // executing since the wait. It sets its flag, then reads stop, so
            // it reads WRLOCK_HELD here, or this check sees its flag.
            atomic_fetch_or_explicit(&lock->stop, WRLOCK_HELD, memory_order_acq_rel);
            atomic_thread_fence(memory_order_seq_cst);
            if (mmu_any_executing(lock->executors)) {
                atomic_fetch_and_explicit(&lock->stop, ~WRLOCK_HELD, memory_order_acq_rel);
                if (pthread_rwlock_unlock(&lock->l) != 0) __builtin_trap();
            } else {
                break;
            }
        }
        if (yields++ < WRLOCK_WRITER_YIELDS) {
            sched_yield();
            continue;
        }
        const struct timespec pause = { .tv_sec = 0, .tv_nsec = pause_ns };
        nanosleep(&pause, NULL);
        if (pause_ns < 100000)
            pause_ns *= 2;
    }
    assert(lock->val == 0);
    lock->val = -1;
    lock->file = file;
    lock->line = line;
    lock->pid = current_pid();
}
#define write_wrlock(lock) __write_wrlock(lock, __FILE__, __LINE__)
// A lock with executing readers cannot be taken without waiting for them.
static inline bool write_wrtrylock(wrlock_t *lock) {
    if (lock->executors != NULL)
        return false;
    int err = pthread_rwlock_trywrlock(&lock->l);
    if (err == EBUSY) return false;
    if (err != 0) __builtin_trap();
    assert(lock->val == 0);
    lock->val = -1;
    return true;
}
static inline void write_wrunlock(wrlock_t *lock) {
    assert(lock->val == -1);
    lock->val = lock->line = lock->pid = 0;
    lock->file = NULL;
    if (pthread_rwlock_unlock(&lock->l) != 0) __builtin_trap();
    // Last, released: a reader that then reads stop without its bits sees the whole section.
    atomic_fetch_sub_explicit(&lock->stop, WRLOCK_WRITER, memory_order_acq_rel);
    atomic_fetch_and_explicit(&lock->stop, ~WRLOCK_HELD, memory_order_acq_rel);
    if (lock->executors != NULL)
        execution_resume(lock);
}

extern __thread sigjmp_buf unwind_buf;
extern __thread bool should_unwind;
static inline int sigunwind_start(void) {
    if (sigsetjmp(unwind_buf, 1)) {
        should_unwind = false;
        return 1;
    } else {
        should_unwind = true;
        return 0;
    }
}
static inline void sigunwind_end(void) {
    should_unwind = false;
}

#endif
