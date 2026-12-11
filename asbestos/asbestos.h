#ifndef ASBESTOS_H
#define ASBESTOS_H
#include "misc.h"
#include "emu/mmu.h"
#include "util/list.h"
#include "util/sync.h"

#define FIBER_INITIAL_HASH_SIZE (1 << 10)
#define FIBER_CACHE_SIZE (1 << 12)  // 4096 entries
#define FIBER_PAGE_HASH_SIZE (1 << 10)
// Pages that have ever held a block, kept apart from the buckets above so
// that a store or a miss on any other page costs a block boundary no lock:
// an open-addressed set of page + 1, 0 meaning empty, never removed.
#define FIBER_PAGE_KEYS (1 << 18)

// Keep insertion, resize and lookup on the same bucket mapping. ARM64 PCs
// are four-byte aligned; raw address modulo a power-of-two table leaves
// three quarters of its buckets unused. Fold page bits too, so mappings at
// the same in-page offset do not all share a chain. Other guests keep their
// byte-address hash. This changes neither table capacity nor block lifetime.
static inline size_t fiber_block_hash(addr_t addr, size_t size) {
#ifdef GUEST_ARM64
    addr = (addr >> 2) ^ (addr >> PAGE_BITS);
#endif
    return addr % size;
}

struct asbestos {
    // there is one asbestos per address space
    struct mmu *mmu;
    size_t mem_used;
    size_t num_blocks;

    struct list *hash;
    size_t hash_size;

    // list of fiber_blocks that should be freed soon (at the next RCU grace
    // period, if we had such a thing)
    struct list jetsam;

    // A way to look up blocks in a page
    struct {
        struct list blocks[2];
    } *page_hash;

    // See FIBER_PAGE_KEYS; written under lock, read without it. Once the set
    // is full every page counts as one that holds code.
    _Atomic page_t *page_keys;
    bool page_keys_full;

    // Incremented on every block invalidation; used to invalidate persistent
    // per-thread block caches (which may hold pointers to jetsam'd blocks).
    // Atomic because readers check it without asbestos->lock in the hot JIT path.
    _Atomic unsigned invalidate_gen;

    // Number of threads whose execution TLB is listed on this address space,
    // so that may execute its code; kernel/task.c keeps it at attach and
    // detach. fiber_prechain_incoming_same_page mutates blocks that another
    // thread may be executing, so it runs for a single thread only.
    unsigned active_threads;

    // === RCU-like Optimization ===
    // Atomic counter: number of threads currently executing JIT code.
    // Jetsam cleanup waits until this reaches 0 before freeing blocks.
    // This avoids read lock overhead on every JIT enter/exit.
    _Atomic unsigned jit_active_threads;

    // Generation number for jetsam cleanup. Incremented when jetsam list
    // becomes non-empty. Threads check this to know when cleanup is needed.
    _Atomic unsigned jetsam_gen;

    // True while the jetsam list holds blocks to free. Every return from guest
    // execution reads it without the lock, so that path takes the lock, which
    // belongs to the whole address space, only when there is something to free.
    _Atomic bool jetsam_nonempty;

    lock_t lock;
#ifdef ISH_JIT
    void *jit_ctxs;
#endif
};

// this is roughly the average number of instructions in a basic block according to anonymous sources
// times 4, roughly the average number of gadgets/parameters in an instruction, according to anonymous sources
#define FIBER_BLOCK_INITIAL_CAPACITY 16

struct fiber_block {
    addr_t addr;
    addr_t end_addr;
    size_t used;

    // pointers to the ip values in the last gadget
    unsigned long *jump_ip[2];
    // original values of *jump_ip[]
    unsigned long old_jump_ip[2];
#ifdef GUEST_ARM64
    // True while jump_ip[i] still contains an ARM64 fake IP. Once patched to a
    // whole-block code pointer, the C dispatcher can skip lock-heavy chaining
    // attempts for that slot.
    bool jump_ip_is_fake[2];
#endif
    // blocks that jump to this block
    struct list jumps_from[2];

    // hashtable bucket links
    struct list chain;
    // list of blocks in a page
    struct list page[2];
    // links for jumps_from
    struct list jumps_from_links[2];
    // links for free list
    struct list jetsam;
    bool is_jetsam;

#ifdef ISH_JIT
    uint32_t *native_link[2];
    uint32_t native_link_orig[2];
    uint32_t *native_loop;
    uintptr_t native_entry;
    void *jit_ctx;
    unsigned jit_idx;
#endif
    unsigned long code[];
};

// High-bit tracing: detect emulation bugs that leave bits 32+ dirty in guest regs
extern volatile bool g_trace_highbits;

// Optional per-guest-PC trace hooks (used for targeted replay debugging).
extern volatile bool g_trace_guest_pc;
void asbestos_set_trace_pcs(const char *spec);
void asbestos_set_trace_gate(const char *pc_spec, const char *x4_spec, const char *budget_spec);
bool asbestos_should_trace_guest_pc(addr_t pc);

// Create a new asbestos
struct asbestos *asbestos_new(struct mmu *mmu);
void asbestos_free(struct asbestos *asbestos);

// Invalidate all fiber blocks in pages start (inclusive) to end (exclusive).
// Locks the asbestos. Should only be called by memory.c in conjunction with
// mem_changed.
void asbestos_invalidate_range(struct asbestos *asbestos, page_t start, page_t end);
void asbestos_invalidate_page(struct asbestos *asbestos, page_t page);
// Under asbestos->lock, before the first block of the page is linked.
void asbestos_page_note_code(struct asbestos *asbestos, page_t page);
void asbestos_invalidate_all(struct asbestos *asbestos);

#endif
