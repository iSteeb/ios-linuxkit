// The unsigned-immediate and pair load/store gadgets carry their own precise
// PC in the stream (gen_ldst_own_pc): no standalone PC-save gadget before
// them, one dispatch less per memory instruction. A refused access must still
// report the instruction's own address, retry it alone, and run it once.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "asbestos/gen.h"
#include "asbestos/frame.h"
#include "emu/interrupt.h"

extern int fiber_enter(struct fiber_block *, struct fiber_frame *, struct tlb *);
extern void gadget_set_jit_saved_pc(void);

enum { NONE = 31 };
enum { LOAD, STORE };
struct test {
    uint32_t insn;
    const char *text;
    int kind;
    int rt, rt2;     // register(s) written by a load or held by a store; NONE for XZR/WZR
    unsigned offset; // unsigned-immediate offset of the access
    unsigned size;   // bytes per register
    bool sx;         // 32-bit load sign-extended to 64
    bool standalone; // still preceded by the standalone PC-save gadget
};

// Encodings from clang's integrated assembler (aarch64).
#define T(insn_, text_, kind_, rt_, rt2_, off_, size_, sx_, standalone_) \
    { insn_, text_, kind_, rt_, rt2_, off_, size_, sx_, standalone_ }
static const struct test tests[] = {
    T(0xf94004a8, "ldr x8, [x5, #8]", LOAD, 8, NONE, 8, 8, false, false),
    T(0xf94007e8, "ldr x8, [sp, #8]", LOAD, 8, NONE, 8, 8, false, false),
    T(0xf94004bf, "ldr xzr, [x5, #8]", LOAD, NONE, NONE, 8, 8, false, false),
    T(0xb94004a8, "ldr w8, [x5, #4]", LOAD, 8, NONE, 4, 4, false, false),
    T(0xb94007e8, "ldr w8, [sp, #4]", LOAD, 8, NONE, 4, 4, false, false),
    T(0xb94004bf, "ldr wzr, [x5, #4]", LOAD, NONE, NONE, 4, 4, false, false),
    T(0xb98004a8, "ldrsw x8, [x5, #4]", LOAD, 8, NONE, 4, 4, true, false),
    T(0x39401ca8, "ldrb w8, [x5, #7]", LOAD, 8, NONE, 7, 1, false, false),
    T(0x39401fe8, "ldrb w8, [sp, #7]", LOAD, 8, NONE, 7, 1, false, false),
    T(0x79400ca8, "ldrh w8, [x5, #6]", LOAD, 8, NONE, 6, 2, false, false),
    T(0x79400fe8, "ldrh w8, [sp, #6]", LOAD, 8, NONE, 6, 2, false, false),
    T(0xf90004a8, "str x8, [x5, #8]", STORE, 8, NONE, 8, 8, false, false),
    T(0xf90007e8, "str x8, [sp, #8]", STORE, 8, NONE, 8, 8, false, false),
    T(0xf90004bf, "str xzr, [x5, #8]", STORE, NONE, NONE, 8, 8, false, false),
    T(0xb90004a8, "str w8, [x5, #4]", STORE, 8, NONE, 4, 4, false, false),
    T(0xb90007e8, "str w8, [sp, #4]", STORE, 8, NONE, 4, 4, false, false),
    T(0xb90004bf, "str wzr, [x5, #4]", STORE, NONE, NONE, 4, 4, false, false),
    T(0x39001ca8, "strb w8, [x5, #7]", STORE, 8, NONE, 7, 1, false, false),
    T(0x39001fe8, "strb w8, [sp, #7]", STORE, 8, NONE, 7, 1, false, false),
    T(0x79000ca8, "strh w8, [x5, #6]", STORE, 8, NONE, 6, 2, false, false),
    T(0x79000fe8, "strh w8, [sp, #6]", STORE, 8, NONE, 6, 2, false, false),
    T(0xa94124a8, "ldp x8, x9, [x5, #16]", LOAD, 8, 9, 16, 8, false, false),
    T(0xa94127e8, "ldp x8, x9, [sp, #16]", LOAD, 8, 9, 16, 8, false, false),
    T(0x294224a8, "ldp w8, w9, [x5, #16]", LOAD, 8, 9, 16, 4, false, false),
    T(0x294227e8, "ldp w8, w9, [sp, #16]", LOAD, 8, 9, 16, 4, false, false),
    T(0x694224a8, "ldpsw x8, x9, [x5, #16]", LOAD, 8, 9, 16, 4, true, false),
    T(0x694227e8, "ldpsw x8, x9, [sp, #16]", LOAD, 8, 9, 16, 4, true, false),
    T(0xa90124a8, "stp x8, x9, [x5, #16]", STORE, 8, 9, 16, 8, false, false),
    T(0xa90127e8, "stp x8, x9, [sp, #16]", STORE, 8, 9, 16, 8, false, false),
    T(0x290224a8, "stp w8, w9, [x5, #16]", STORE, 8, 9, 16, 4, false, false),
    T(0x290227e8, "stp w8, w9, [sp, #16]", STORE, 8, 9, 16, 4, false, false),
    // Register-offset forms with an unextended offset register.
    T(0x386768a8, "ldrb w8, [x5, x7]", LOAD, 8, NONE, 8, 1, false, false),
    T(0x786768a8, "ldrh w8, [x5, x7]", LOAD, 8, NONE, 8, 2, false, false),
    T(0xb86768a8, "ldr w8, [x5, x7]", LOAD, 8, NONE, 8, 4, false, false),
    T(0xb8a768a8, "ldrsw x8, [x5, x7]", LOAD, 8, NONE, 8, 4, true, false),
    T(0xf86768a8, "ldr x8, [x5, x7]", LOAD, 8, NONE, 8, 8, false, false),
    T(0x382768a8, "strb w8, [x5, x7]", STORE, 8, NONE, 8, 1, false, false),
    T(0x782768a8, "strh w8, [x5, x7]", STORE, 8, NONE, 8, 2, false, false),
    T(0xb82768a8, "str w8, [x5, x7]", STORE, 8, NONE, 8, 4, false, false),
    T(0xf82768a8, "str x8, [x5, x7]", STORE, 8, NONE, 8, 8, false, false),
    // Control: an unscaled load is still a 3-gadget sequence with the
    // standalone precise-PC save in front of it.
    T(0xf84080a8, "ldur x8, [x5, #8]", LOAD, 8, NONE, 8, 8, false, true),
};

static uint32_t instructions[PAGE_SIZE / 4] = {
    0xf90000c0, // str x0,[x6]: a preceding memory checkpoint
    0x91010063, // add x3,x3,#64: must not be replayed
    0x00000000, // the load or store under test (x5 or sp + offset, into page 5)
};
static unsigned char first[PAGE_SIZE], target[PAGE_SIZE];
static bool writable;
static unsigned faults;

static void *translate(struct mmu *mmu, addr_t addr, int type) {
    (void) mmu;
    (void) type;
    if (PAGE(addr) == 1) return (char *) instructions + PGOFFSET(addr);
    if (PAGE(addr) == 4) return first + PGOFFSET(addr);
    if (PAGE(addr) == 5) {
        if (!writable) { faults++; return NULL; }
        return target + PGOFFSET(addr);
    }
    return NULL;
}
static void *nofault(struct mmu *mmu, addr_t addr) {
    if (PAGE(addr) == 5 && !writable) return NULL;
    return translate(mmu, addr, MEM_WRITE);
}
static struct fiber_block *generate(addr_t pc, struct tlb *tlb, unsigned *words) {
    struct gen_state state;
    gen_start(pc, &state);
    while (state.ip < 0x100c) assert(gen_step(&state, tlb) == 1);
    gen_exit(&state);
    gen_end(&state);
    assert(!state.oom);
    *words = state.size;
    return state.block;
}

static const uint64_t r0 = 0x1122334455667788ull, r8 = 0xdeadbeefcafebabeull, r9 = 0x0123456789abcdefull;

static uint64_t loaded(const struct test *t) {
    uint64_t v = t->size == 8 ? 0xd5d5d5d5d5d5d5d5ull : t->size == 4 ? 0xd5d5d5d5ull
               : t->size == 2 ? 0xd5d5ull : 0xd5ull;
    if (t->sx) v = (uint64_t) (int64_t) (int32_t) v;
    return v;
}
static uint64_t stored(int rt, unsigned size) {
    uint64_t v = rt == NONE ? 0 : rt == 8 ? r8 : r9;
    return size == 8 ? v : size == 4 ? v & 0xffffffffull : size == 2 ? v & 0xffffull : v & 0xffull;
}
// What page 5 must hold after a store that passed: 0xd5 everywhere but the
// stored bytes, at the access offset.
static void put_expected(unsigned char *page, unsigned at, uint64_t v, unsigned size) {
    for (unsigned i = 0; i < size; i++) page[at + i] = (unsigned char) (v >> (8 * i));
}
static void reset(struct fiber_frame *frame) {
    memset(frame, 0, sizeof(*frame));
    frame->cpu.regs[0] = r0;
    frame->cpu.regs[3] = 0x1000;
    frame->cpu.regs[5] = 0x5000;
    frame->cpu.regs[6] = 0x4000;
    frame->cpu.regs[7] = 8;
    frame->cpu.regs[8] = r8;
    frame->cpu.regs[9] = r9;
    frame->cpu.sp = 0x5000;
    frame->cpu.nzcv = 0xa0000000;
    memset(first, 0x5a, sizeof(first));
    memset(target, 0xd5, sizeof(target));
    writable = false;
    faults = 0;
}
static void check_untouched(struct fiber_frame *frame) {
    assert(frame->cpu.regs[3] == 0x1040);
    assert(!memcmp(first, &frame->cpu.regs[0], 8));
    assert(frame->cpu.regs[8] == r8 && frame->cpu.regs[9] == r9 && frame->cpu.sp == 0x5000);
    for (unsigned i = 0; i < sizeof(target); i++) assert(target[i] == 0xd5);
}
static void check_result(struct fiber_frame *frame, const struct test *t) {
    assert(frame->cpu.regs[3] == 0x1040);
    assert(!memcmp(first, &frame->cpu.regs[0], 8));
    assert(frame->cpu.sp == 0x5000 && frame->cpu.nzcv == 0xa0000000);
    if (t->kind == STORE) {
        unsigned char expected[PAGE_SIZE];
        memset(expected, 0xd5, sizeof(expected));
        put_expected(expected, t->offset, stored(t->rt, t->size), t->size);
        if (t->rt2 != NONE)
            put_expected(expected, t->offset + t->size, stored(t->rt2, t->size), t->size);
        for (unsigned i = 0; i < sizeof(target); i++)
            assert(target[i] == expected[i]);
        assert(frame->cpu.regs[8] == r8 && frame->cpu.regs[9] == r9);
    } else if (t->rt != NONE) {
        uint64_t regs[32];
        memcpy(regs, frame->cpu.regs, sizeof(regs));
        assert(regs[t->rt] == loaded(t));
        if (t->rt2 != NONE) assert(regs[t->rt2] == loaded(t));
        if (t->rt != 8 && t->rt2 != 8) assert(regs[8] == r8);
        if (t->rt != 9 && t->rt2 != 9) assert(regs[9] == r9);
    } else {
        assert(frame->cpu.regs[8] == r8 && frame->cpu.regs[9] == r9);
    }
}

int main(void) {
    struct mmu_ops ops = { .translate = translate, .translate_write_nofault = nofault };
    struct mmu mmu = { .ops = &ops };
    struct tlb *tlb = calloc(1, sizeof(*tlb));
    assert(tlb);
    tlb_refresh(tlb, &mmu);

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        const struct test *t = &tests[i];
        instructions[2] = t->insn;
        struct fiber_frame frame;
        reset(&frame);
        tlb_flush(tlb);

        unsigned words;
        struct fiber_block *block = generate(0x1000, tlb, &words);
        // The optimisation itself: the standalone save is gone, or, for the
        // control, still there; the instruction's PC is in the stream either way.
        unsigned saves = 0, ips = 0;
        for (unsigned w = 0; w < words; w++) {
            saves += block->code[w] == (unsigned long) gadget_set_jit_saved_pc;
            ips += block->code[w] == 0x1008;
        }
        assert(ips >= 1);
        assert(t->standalone ? saves >= 1 : saves == 0);

        // Refused: the fault names the load or store itself, nothing before
        // it is replayed, and nothing of it has happened.
        assert(fiber_enter(block, &frame, tlb) == INT_GPF);
        assert(faults == 1 && frame.cpu.pc == 0x1008);
        assert(frame.jit_saved_pc == 0x1008);
        assert(frame.cpu.segfault_addr == 0x5000 + t->offset);
        assert(frame.cpu.segfault_was_write == (t->kind == STORE));
        check_untouched(&frame);
        free(block);

        // Allowed: the retried instruction runs once and does its work.
        writable = true;
        block = generate(frame.cpu.pc, tlb, &words);
        assert(fiber_enter(block, &frame, tlb) == INT_NONE);
        assert(frame.cpu.pc == 0x100c && faults == 1);
        check_result(&frame, t);
        free(block);
    }
    free(tlb);
    puts("own-pc-retry-ok");
}
