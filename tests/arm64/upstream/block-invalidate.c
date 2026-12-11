// A store or a miss on a data page drops no translated block but its own.
// The page buckets are shared (FIBER_PAGE_HASH_SIZE for the whole address
// space) and the pre-check before them once took any non-empty bucket as
// "this page has code": every store then took the lock and dropped the blocks
// of every page sharing the bucket, so a large program retranslated its code
// endlessly (one Go compiler run compiled 15 million blocks for 4 MB of code).
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include "asbestos/asbestos.h"
#include "util/sync.h"

static const addr_t PAGE_STRIDE = FIBER_PAGE_HASH_SIZE * 0x1000;

// As the insertion path does, under the lock.
static struct fiber_block *put(struct asbestos *a, addr_t addr) {
    struct fiber_block *b = calloc(1, sizeof(*b));
    assert(b);
    b->addr = addr;
    b->end_addr = addr + 3;
    b->used = 16;
    list_init(&b->jumps_from[0]);
    list_init(&b->jumps_from[1]);
    lock(&a->lock);
    list_init_add(&a->hash[fiber_block_hash(b->addr, a->hash_size)], &b->chain);
    asbestos_page_note_code(a, PAGE(b->addr));
    list_init_add(&a->page_hash[PAGE(b->addr) % FIBER_PAGE_HASH_SIZE].blocks[0], &b->page[0]);
    a->num_blocks++;
    a->mem_used += b->used;
    unlock(&a->lock);
    return b;
}

int main(void) {
    struct asbestos *a = asbestos_new(NULL);
    assert(a);
    const addr_t code = (addr_t) 0x40000000;
    // Same bucket, different page.
    const addr_t neighbour = code + PAGE_STRIDE;
    const addr_t data = code + 5 * PAGE_STRIDE;
    struct fiber_block *on_code = put(a, code);
    struct fiber_block *on_neighbour = put(a, neighbour);

    // A data page that shares their bucket and never held code: nothing drops.
    asbestos_invalidate_page(a, PAGE(data));
    assert(a->num_blocks == 2);
    assert(!on_code->is_jetsam && !on_neighbour->is_jetsam);
    assert(atomic_load(&a->invalidate_gen) == 0);

    // The code page itself: only its own block goes.
    asbestos_invalidate_page(a, PAGE(code));
    assert(a->num_blocks == 1 && a->mem_used == 16);
    assert(on_code->is_jetsam && !on_neighbour->is_jetsam);
    assert(atomic_load(&a->invalidate_gen) == 1);

    // A range that contains the neighbour: that one goes too, and nothing else.
    asbestos_invalidate_range(a, PAGE(neighbour) - 1, PAGE(neighbour) + 2);
    assert(a->num_blocks == 0 && a->mem_used == 0);
    assert(on_neighbour->is_jetsam);
    assert(atomic_load(&a->invalidate_gen) == 2);
    for (size_t i = 0; i < a->hash_size; i++) assert(list_empty(&a->hash[i]));

    asbestos_free(a);
    puts("block-invalidate-ok");
}
