#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "kernel/native_offload.h"
#include "emu/tlb.h"
#include "platform/platform.h"
#include "fs/fd.h"
#include "asbestos/asbestos.h"

__thread struct task *current;

static struct pid pids[MAX_PID + 1] = {};
lock_t pids_lock = LOCK_INITIALIZER;

static bool pid_empty(struct pid *pid) {
    return pid->task == NULL && list_empty(&pid->session) && list_empty(&pid->pgroup);
}

struct pid *pid_get(dword_t id) {
    if (id > sizeof(pids)/sizeof(pids[0]))
        return NULL;
    struct pid *pid = &pids[id];
    if (pid_empty(pid))
        return NULL;
    return pid;
}

struct task *pid_get_task_zombie(dword_t id) {
    struct pid *pid = pid_get(id);
    if (pid == NULL)
        return NULL;
    struct task *task = pid->task;
    return task;
}

struct task *pid_get_task(dword_t id) {
    struct task *task = pid_get_task_zombie(id);
    if (task != NULL && task->zombie)
        return NULL;
    return task;
}

struct task *task_create_(struct task *parent) {
    lock(&pids_lock);
    static int cur_pid = 0;
    do {
        cur_pid++;
        if (cur_pid > MAX_PID) cur_pid = 1;
    } while (!pid_empty(&pids[cur_pid]));
    struct pid *pid = &pids[cur_pid];
    pid->id = cur_pid;
    list_init(&pid->session);
    list_init(&pid->pgroup);

    struct task *task = malloc(sizeof(struct task));
    if (task == NULL) {
        // Release pids_lock before bailing out. Returning while still holding
        // it wedged the whole kernel: every later task_create_, pid_get_task
        // and signal delivery blocks on this lock forever, so an allocation
        // failure turned into a total freeze instead of one failed fork.
        // Also roll back the pid slot claimed above, which would otherwise be
        // permanently reserved for a task that was never created.
        pid->id = 0;
        pid->task = NULL;
        unlock(&pids_lock);
        return NULL;
    }
    *task = (struct task) {};
    if (parent != NULL)
        *task = *parent;
    task->pid = pid->id;
    pid->task = task;
    // Offload state belongs to one execution, never a copied/forked child.
    task->native_pid = 0;
    task->is_native_proxy = false;
    task->native_cancel = NULL;

#ifdef GUEST_ARM64
    // Invalidate exclusive monitor after copying parent state.
    // Child must not inherit parent's reservation, as any context switch or
    // interrupt (including fork/clone) invalidates exclusive state.
    task->cpu.excl_addr = UINT64_MAX;
    task->cpu.excl_pair_addr = UINT64_MAX;
    task->cpu.excl_pair_size = 0;
#endif

    // The poke flag must not be inherited: poked_ptr would alias the parent's
    // _poked byte (cross-task pokes), and a copied _poked=true seeds a
    // permanent one-interrupt-per-block storm in the child.
    task->cpu.poked_ptr = &task->cpu._poked;
    task->cpu._poked = false;

    // Initialize blocking state for deadlock detection.
    task->blocking = false;
    {
        struct timespec _ts;
        clock_gettime(CLOCK_MONOTONIC, &_ts);
        task->last_unblocked_ns = (uint64_t)_ts.tv_sec * 1000000000ULL + _ts.tv_nsec;
    }
    list_init(&task->children);
    list_init(&task->siblings);
    if (parent != NULL) {
        task->parent = parent;
        list_add(&parent->children, &task->siblings);
    }
    unlock(&pids_lock);

    task->pending = 0;
    list_init(&task->queue);
    task->clear_tid = 0;
    task->robust_list = 0;
    task->rseq_addr = 0;
    task->rseq_len = 0;
    task->rseq_sig = 0;
    task->rseq_registered = false;
    task->futex_pipe[0] = -1;
    task->futex_pipe[1] = -1;
    task->did_exec = false;
    lock_init(&task->general_lock);

    task->sockrestart = (struct task_sockrestart) {};
    list_init(&task->sockrestart.listen);

    task->waiting_cond = NULL;
    task->waiting_lock = NULL;
    lock_init(&task->waiting_cond_lock);
    cond_init(&task->pause);

    lock_init(&task->ptrace.lock);
    cond_init(&task->ptrace.cond);
    return task;
}

// Deferred-free list for task structs.
// When a task is destroyed, its struct is not immediately freed — instead it's
// placed on this list. The NEXT call to task_destroy will free previously
// deferred structs. This gives leaked/exiting pthreads time to finish accessing
// `current` before the memory is recycled by malloc, preventing use-after-free
// heap corruption.
#define DEFERRED_FREE_MAX 64
static struct task *deferred_free_list[DEFERRED_FREE_MAX];
static int deferred_free_count = 0;
// Must be called with pids_lock held (task_destroy already requires this).
static void flush_deferred_frees(void) {
    for (int i = 0; i < deferred_free_count; i++) {
        free(deferred_free_list[i]);
        deferred_free_list[i] = NULL;
    }
    deferred_free_count = 0;
}

void task_destroy(struct task *task) {
    list_remove(&task->siblings);
    pid_get(task->pid)->task = NULL;

    // Flush old deferred frees first — they've had time to quiesce.
    flush_deferred_frees();

    // Zero the struct to poison stale `current` references, then defer the
    // actual free. This way if a leaked pthread is still running, it will
    // hit zeroed fields (NULL group, NULL mem) and crash cleanly rather than
    // silently corrupting a newly-allocated task at the same address.
    memset(task, 0, sizeof(struct task));

    if (deferred_free_count < DEFERRED_FREE_MAX) {
        deferred_free_list[deferred_free_count++] = task;
    } else {
        // Overflow — free immediately (rare, only with 64+ concurrent exits)
        free(task);
    }
}

#ifdef GUEST_ARM64
// The execution TLB stays listed on its address space for as long as the
// thread runs it (see tlb_attach), so re-entry and shootdowns take no lock on
// the kernel-transition path. The listing needs the mm to outlive the thread's
// own reference: do_exit and exec release that before the cleanup handler
// runs, so this thread holds one more from attach to detach.
static __thread struct mm *execution_mm;

static void execution_tlb_attach(struct tlb *tlb, struct mm *mm) {
    if (mm == execution_mm) {
        tlb_attach(tlb, &mm->mem.mmu);
        return;
    }
    mm_retain(mm);
    struct mm *previous = execution_mm;
    execution_mm = mm;
    // Counts the threads that may execute this address space (see struct asbestos).
    __atomic_add_fetch(&mm->mem.mmu.asbestos->active_threads, 1, __ATOMIC_RELAXED);
    tlb_attach(tlb, &mm->mem.mmu);
    if (previous != NULL) {
        __atomic_sub_fetch(&previous->mem.mmu.asbestos->active_threads, 1, __ATOMIC_RELAXED);
        mm_release(previous);
    }
}

// The TLB this thread executes guest code with, while it does; NULL in the kernel.
static __thread struct tlb *execution_tlb;

struct tlb *current_execution_tlb(void) {
    return execution_tlb;
}

bool execution_in_progress(void) {
    return execution_tlb != NULL;
}

static uint64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

// Take the executing flag, the reader side of the address-space lock for
// executing guest code (see wrlock_t in util/sync.h): the flag first, then a
// full fence, then the stop word. A writer or collector that announced before
// the word was read is seen here and the thread waits; one that announced
// after sees the flag and waits for it. A collector, or a writer that holds
// the lock, is waited for without term. A waiting writer gets the reader's
// lease; once it is spent the thread returns with the flag set while only
// writers wait: they see the flag, and the chain exits bring the thread back
// at its next transition.
static void execution_take_flag(struct tlb *tlb, wrlock_t *lock) {
    bool spent = false;
    for (;;) {
        atomic_store_explicit(&tlb->executing, 1, memory_order_relaxed);
        atomic_thread_fence(memory_order_seq_cst);
        unsigned stop = atomic_load_explicit(&lock->stop, memory_order_acquire);
        if (stop == 0)
            return;
        if ((stop & (WRLOCK_COLLECTING | WRLOCK_HELD)) == 0 && spent)
            return;
        atomic_store_explicit(&tlb->executing, 0, memory_order_relaxed);

        uint64_t start = 0, lease_end = 0;
        bool granted = !spent && wrlock_reader_lease(&start, &lease_end);
        for (;;) {
            stop = atomic_load_explicit(&lock->stop, memory_order_acquire);
            bool without_term = (stop & (WRLOCK_COLLECTING | WRLOCK_HELD)) == 0;
            if (stop == 0 || (without_term && (!granted || monotonic_ns() >= lease_end)))
                break;
            sched_yield();
        }
        if (granted)
            wrlock_reader_lease_end(start);
        if (stop != 0)
            spent = true;
    }
}

static void execution_enter(struct tlb *tlb, struct mem *mem) {
    execution_take_flag(tlb, &mem->lock);
    // A writer that ran while this thread waited may have marked the TLB stale
    // after tlb_attach cleared it. The stop word was read after that writer
    // finished, so clearing it again is sound; tlb_refresh then sees its generation.
    __atomic_store_n(&tlb->stale, 0, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    execution_tlb = tlb;
}

void execution_suspend(void) {
    if (execution_tlb != NULL)
        atomic_store_explicit(&execution_tlb->executing, 0, memory_order_release);
}

// A writer of the address-space lock that came from a TLB miss of this
// thread's own execution has released it and returns to the gadget that
// faulted: take the flag back. A writer that ran meanwhile marked the TLB
// stale, and its hits then go through the miss path, which re-translates.
void execution_resume(wrlock_t *lock) {
    if (execution_tlb != NULL)
        execution_take_flag(execution_tlb, lock);
}

static void execution_leave(struct tlb *tlb) {
    execution_tlb = NULL;
    atomic_store_explicit(&tlb->executing, 0, memory_order_release);
}
#endif

static void task_run_tlb_cleanup(void *arg) {
#ifdef GUEST_ARM64
    // Detach before freeing the TLB or releasing the mm it kept alive.
    tlb_detach((struct tlb *)arg);
    if (execution_mm != NULL) {
        __atomic_sub_fetch(&execution_mm->mem.mmu.asbestos->active_threads, 1, __ATOMIC_RELAXED);
        mm_release(execution_mm);
        execution_mm = NULL;
    }
#endif
    tlb_free((struct tlb *)arg);
    // [T-ish-mm-leak-refcount-handoff] If the do_exit_group safety valve
    // orphaned this thread (stuck in an uninterruptible host syscall) it
    // deferred the mm_release to here — this runs only when the host pthread
    // actually terminates, i.e. AFTER the thread has left the read_wrlock
    // critical section, so releasing now can't UAF the mem lock. This reclaims
    // the whole guest address space instead of leaking it forever. `current`
    // is a __thread TLS pointer, still valid inside pthread cleanup.
    struct task *self = current;
    if (self != NULL && self->mm_release_deferred && self->mm != NULL) {
        self->mm_release_deferred = false;
        mm_release(self->mm);
        self->mm = NULL;
        self->mem = NULL;
    }
}

void task_run_current() {
    native_offload_freeze_registry();
    struct cpu_state *cpu = &current->cpu;
    struct tlb *tlb = calloc(1, sizeof(struct tlb));
    if (!tlb) die("could not allocate TLB");

    // Register cleanup so the TLB (and its fiber_frame) is freed even when
    // the thread exits via pthread_exit() from deep in handle_interrupt()
    // (e.g. do_exit() after a native-offloaded execve, or SIGKILL path).
    // Without this, every guest process leaks ~304KB of TLB + ~48KB of
    // fiber_frame, dominating app memory after repeated ffmpeg invocations.
    pthread_cleanup_push(task_run_tlb_cleanup, tlb);

    while (true) {
        // Check for group exit before entering JIT — this catches threads
        // returning from blocking host syscalls (futex, nanosleep, etc.)
        // that were interrupted by SIGUSR1 from do_exit_group.
        // Also bail if our task struct was destroyed (current zeroed or NULLed).
        struct task *self = current;
        if (self == NULL || self->group == NULL) {
            // Task struct was destroyed under us (leaked thread).
            // Exit the host thread silently; cleanup handler frees tlb.
            pthread_exit(NULL);
        }
        if (self->group->doing_group_exit) {
            do_exit(self->group->group_exit_code);
        }
        if (self->mem == NULL) {
            pthread_exit(NULL);
        }
        struct mem *mem = self->mem;
#ifdef GUEST_ARM64
        execution_tlb_attach(tlb, container_of(mem, struct mm, mem));
        // What a writer or the jetsam collector pokes to bring this thread back (emu/tlb.c).
        tlb->poked_ptr = cpu->poked_ptr;
        execution_enter(tlb, mem);
#else
        read_wrlock(&mem->lock);
#endif
        tlb_refresh(tlb, &mem->mmu);
        int interrupt = cpu_run_to_interrupt(cpu, tlb);
#ifdef GUEST_ARM64
        execution_leave(tlb);
#else
        read_wrunlock(&mem->lock);
#endif
        handle_interrupt(interrupt);
    }

    // Never reached in practice (loop only exits via pthread_exit/do_exit),
    // but the pop is required for pthread_cleanup_push/pop balance.
    pthread_cleanup_pop(1);
}

static void *task_thread(void *vtask) {
    current = vtask;
    update_thread_name();
    task_run_current();
    die("task_thread returned"); // above function call should never return
}

static pthread_attr_t task_thread_attr;
__attribute__((constructor)) static void create_attr() {
    pthread_attr_init(&task_thread_attr);
    pthread_attr_setdetachstate(&task_thread_attr, PTHREAD_CREATE_DETACHED);
}

// Dispose of a fully initialised task for which task_start failed. Unlike
// task_destroy (the final PID/struct teardown), this drops all owned resources.
// The task has never run, so there are no children or per-thread futex pipes.
void task_discard_unstarted(struct task *task) {
    lock(&pids_lock);
    lock(&task->general_lock);
    struct mm *mm = task->mm;
    struct fdtable *files = task->files;
    struct fs_info *fs = task->fs;
    task->mm = NULL;
    task->mem = NULL;
    task->files = NULL;
    task->fs = NULL;
    unlock(&task->general_lock);
    unlock(&pids_lock);
    // Resource destructors may take other locks and need a live current/group.
    mm_release(mm);
    fdtable_release(files);
    fs_info_release(fs);
    lock(&pids_lock);
    sighand_release(task->sighand);
    struct sigqueue *entry, *tmp;
    list_for_each_entry_safe(&task->queue, entry, tmp, queue) {
        list_remove(&entry->queue);
        free(entry);
    }
    struct tgroup *group = task->group;
    list_remove(&task->group_links);
    if (list_empty(&group->threads)) {
        task_leave_session(task);
        list_remove(&group->pgroup);
        cond_destroy(&group->child_exit);
        cond_destroy(&group->stopped_cond);
        pthread_mutex_destroy(&group->lock.m);
        free(group);
    }
    cond_destroy(&task->pause);
    cond_destroy(&task->ptrace.cond);
    pthread_mutex_destroy(&task->ptrace.lock.m);
    pthread_mutex_destroy(&task->waiting_cond_lock.m);
    pthread_mutex_destroy(&task->general_lock.m);
    task_destroy(task);
    unlock(&pids_lock);
}

int task_start(struct task *task) {
    native_offload_freeze_registry();
    int err = pthread_create(&task->thread, &task_thread_attr, task_thread, task);
    if (err != 0)
        return err == EAGAIN ? _EAGAIN : _ENOMEM;
    return 0;
}

int_t sys_sched_yield() {
    STRACE("sched_yield()");
    sched_yield();
    return 0;
}

void update_thread_name() {
    char name[16]; // As long as Linux will let us make this
    snprintf(name, sizeof(name), "-%d", current->pid);
    size_t pid_width = strlen(name);
    size_t name_width = snprintf(name, sizeof(name), "%s", current->comm);
    sprintf(name + (name_width < sizeof(name) - 1 - pid_width ? name_width : sizeof(name) - 1 - pid_width), "-%d", current->pid);
    platform_set_thread_name(name);
}
