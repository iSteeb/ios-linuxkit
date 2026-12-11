// Address-space write-lock starvation fixture (run inside the guest by
// tests/host/writer-starvation.py).
//
// One thread executes guest code continuously. The kernel holds the
// address-space lock for reading across each of its execution quanta and
// re-takes it at every quantum boundary. The main thread then does what every
// mmap, munmap, mprotect, brk and copy-on-write fault does, take that lock for
// writing: it maps, touches and unmaps 1 MiB, then creates one more thread
// (musl mprotects the new stack). Both must finish while the first thread is
// still running, within argv[1] microseconds (default 50000). A writer that
// only wins when every reader is between quanta at the same instant waits for
// the whole of the first thread instead.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

// The spinner stops on its own after this long, so a starved kernel fails the
// fixture instead of hanging it.
#define SPINNER_CAP_US 3000000ull
#define WORK_ITERATIONS 1000000ull

static atomic_int running;
static atomic_int stop;
static uint64_t spinner_deadline_us;

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000;
}

static void work(void) {
    uint64_t x = 88172645463325252ull;
    for (uint64_t i = 0; i < WORK_ITERATIONS; i++)
        x = (x ^ (x >> 31)) * 6364136223846793005ull + 1442695040888963407ull;
    if (x == 42)
        atomic_store(&stop, 1);
}

static void *spinner(void *unused) {
    (void)unused;
    atomic_store_explicit(&running, 1, memory_order_release);
    while (!atomic_load_explicit(&stop, memory_order_relaxed) && now_us() < spinner_deadline_us)
        work();
    atomic_store_explicit(&running, 0, memory_order_release);
    return NULL;
}

static void *nop(void *unused) {
    (void)unused;
    return NULL;
}

int main(int argc, char **argv) {
    long limit_us = argc > 1 ? strtol(argv[1], NULL, 10) : 50000;
    spinner_deadline_us = now_us() + SPINNER_CAP_US;

    pthread_t first;
    if (pthread_create(&first, NULL, spinner, NULL) != 0) {
        perror("pthread_create");
        return 2;
    }
    while (!atomic_load_explicit(&running, memory_order_acquire))
        sched_yield();

    uint64_t t0 = now_us();
    void *p = mmap(NULL, 1u << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    *(volatile char *)p = 1;
    if (munmap(p, 1u << 20) != 0) {
        perror("munmap");
        return 2;
    }
    uint64_t t1 = now_us();

    pthread_t second;
    if (pthread_create(&second, NULL, nop, NULL) != 0) {
        perror("pthread_create 2");
        return 2;
    }
    uint64_t t2 = now_us();
    pthread_join(second, NULL);
    int was_running = atomic_load_explicit(&running, memory_order_acquire);
    atomic_store_explicit(&stop, 1, memory_order_relaxed);
    pthread_join(first, NULL);

    printf("STARVATION mmap_us=%llu create_us=%llu spinner_running=%d limit_us=%ld\n",
           (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1), was_running, limit_us);
    if (!was_running) {
        printf("RESULT FAIL: the write lock was granted only after the first thread finished\n");
        return 1;
    }
    if (t1 - t0 > (uint64_t)limit_us || t2 - t1 > (uint64_t)limit_us) {
        printf("RESULT FAIL: a writer waited longer than %ld us for a reading thread\n", limit_us);
        return 1;
    }
    printf("RESULT PASS\n");
    return 0;
}
