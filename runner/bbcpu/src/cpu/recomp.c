/* bbcpu: recompiled game functions (bloodborne-recomp's docs/RECOMPILATION.md). BB_RECOMP_LIB names a library of C
 * written by tools/recomp/bbrecomp.c from the player's own eboot (src/recomp/rc.h): its functions
 * replace the translated ones. A call of one reaches the dispatcher (the JIT leaves its first
 * instruction untranslated) and bbcpu_step runs it. BB_RECOMP_OFF=OFFSET,... leaves chosen ones to
 * the translator (to find a wrong one by bisection). */
#define _GNU_SOURCE
#include <setjmp.h>
#include <Zydis/Zydis.h>
#include <string.h>
#include "trace.h"
#include "../recomp/rc.h"
#ifndef __SWITCH__
#include <dlfcn.h>
#else
/* No dynamic loading on Horizon. The generated library is linked into the NRO
 * (libbbrecomp-switch.a); without it the weak symbol is null and the interpreter runs everything. */
extern const RcFunction *bb_recomp_init(const RcApi *api, size_t *count) __attribute__((weak));
/* newlib's setjmp/longjmp save no signal mask, like the BSD _setjmp/_longjmp used below. */
#define _setjmp setjmp
#define _longjmp longjmp
#endif
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* The recompiled functions by address: open addressing with linear probing, at most half full
 * (every indirect call looks one up; chained buckets of 241,000 functions cost a cache miss per
 * link). Filled once by bbcpu_recomp_load before guest code runs; address 0 is an empty slot. */
typedef RcEntry Recomp;
static Recomp *table;
static uint64_t table_mask;
static int table_shift;
int bbcpu_recomp_count;
uint64_t bbcpu_recomp_calls;

static uint64_t slot_of(uint64_t address) { return (address * 0x9e3779b97f4a7c15ull) >> table_shift; }

/* Recording which recompiled functions run (sdmc:/switch/bloodborne-ounce/dev/record-functions
 * turns it on, and direct calls between recompiled functions off so every call is looked up
 * here). The list goes to sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-used.txt every 10 s, for a library of only
 * those (the full one costs ~355 MiB of the memory the GPU driver needs). */
static uint8_t *used_marks;
static size_t used_count;
/* Every address looked up but not recompiled (an interpreted block, or a call
 * from recompiled code into one), always on with the library: the functions the trimmed library
 * lacks, for the next one. Function starts are picked out offline (functions.tsv). Saved to
 * sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-missed.txt every 30 s when it grew. */
enum { MISSED_BITS = 21 };
static uint64_t *missed_set;
static size_t missed_count, missed_saved;
static void note_missed(uint64_t address) {
    uint64_t i = (address * 0x9e3779b97f4a7c15ull) >> (64 - MISSED_BITS);
    for (unsigned probe = 0; probe < 64; ++probe, i = (i + 1) & ((UINT64_C(1) << MISSED_BITS) - 1)) {
        uint64_t seen = __atomic_load_n(&missed_set[i], __ATOMIC_RELAXED);
        if (seen == address) return;
        if (!seen) {
            if (__atomic_compare_exchange_n(&missed_set[i], &seen, address, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                __atomic_add_fetch(&missed_count, 1, __ATOMIC_RELAXED);
                return;
            }
            if (seen == address) return;
        }
    }
}

/* The lookup without recording a miss, for the decoder, which asks at every instruction of
 * every block it decodes (those would crowd out the real misses). */
RcFn bbcpu_recomp_peek(uint64_t address) {
    if (!table) return NULL;
    for (uint64_t i = slot_of(address);; i = (i + 1) & table_mask) {
        if (table[i].address == address) return table[i].fn;
        if (!table[i].address) return NULL;
    }
}

/* A cache of each thread's recent lookups in front of the table (direct-mapped, 1024 entries,
 * 16 KiB of thread-local storage): the table is 8 MiB, so a lookup usually misses the CPU's
 * caches. Results with no function are kept too (their miss was noted the first time). Cheats
 * switched in game change the
 * table (bbcpu_recomp_release/restore): they bump recomp_generation, and each thread empties its
 * cache at its next lookup. Off while recording which functions run (every lookup marks one). */
enum { LOOKUP_BITS = 10 };
typedef struct { uint64_t address; RcFn fn; uint64_t slot, host; } Lookup;
/* One thread-local block, so the thread pointer is read once per lookup. */
static _Thread_local struct { uint32_t generation, icall_misses; Lookup entries[1u << LOOKUP_BITS]; } lookups;
static uint32_t recomp_generation = 1;
static void table_changed(void) { __atomic_add_fetch(&recomp_generation, 1, __ATOMIC_ACQ_REL); }

enum { FAST_HOST_SLOTS = 256 };
static uint64_t fast_hosts[FAST_HOST_SLOTS];
static uint8_t fast_kinds[FAST_HOST_SLOTS];
static int fast_host_count;
static const int gate_open;
static const int *fast_gate = &gate_open;
static RcApi api; /* file scope: a gate set after the load reaches the library's RC_XCALL sites */
static uint32_t fast_slot(uint64_t fn) { return (uint32_t)((fn * 0x9e3779b97f4a7c15ull) >> 56); }
void bbcpu_mark_fast_host_kind(const void *fn, int kind) {
    const uint64_t f = (uint64_t)(uintptr_t)fn;
    if (!f || kind < 0 || kind > 7) return;
    for (uint32_t i = fast_slot(f), n = 0; n < FAST_HOST_SLOTS; ++n, i = (i + 1) % FAST_HOST_SLOTS) {
        uint64_t seen = __atomic_load_n(&fast_hosts[i], __ATOMIC_ACQUIRE);
        if (seen == f) return;
        if (seen) continue;
        __atomic_store_n(&fast_kinds[i], (uint8_t)kind, __ATOMIC_RELAXED);
        if (__atomic_compare_exchange_n(&fast_hosts[i], &seen, f, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            __atomic_add_fetch(&fast_host_count, 1, __ATOMIC_RELEASE);
            return;
        }
        if (seen == f) return;
    }
}
void bbcpu_mark_fast_host(const void *fn) { bbcpu_mark_fast_host_kind(fn, BB_FAST_INT); }
void bbcpu_set_fast_host_gate(const int *gate) {
    fast_gate = gate ? gate : &gate_open;
    api.fast_gate = fast_gate;
}
/* Its kind, or -1. */
static int fast_host_kind(uint64_t f) {
    for (uint32_t i = fast_slot(f), n = 0; n < FAST_HOST_SLOTS; ++n, i = (i + 1) % FAST_HOST_SLOTS) {
        const uint64_t v = __atomic_load_n(&fast_hosts[i], __ATOMIC_ACQUIRE);
        if (v == f) return __atomic_load_n(&fast_kinds[i], __ATOMIC_RELAXED);
        if (!v) return -1;
    }
    return -1;
}
/* The kind rides in the slot address's low bits (slots are 8-byte aligned). */
static void find_fast_import(Lookup *entry, uint64_t target) {
    if (!__atomic_load_n(&fast_host_count, __ATOMIC_ACQUIRE) || !bbcpu_is_guest_code(target)) return;
    const uint8_t *code = (const uint8_t *)(uintptr_t)target;
    if (code[0] != 0xff || code[1] != 0x25) return;
    int32_t disp;
    memcpy(&disp, code + 2, 4);
    const uint64_t slot = target + 6 + (uint64_t)(int64_t)disp;
    if (slot & 7) return;
    const uint64_t host = bb_load(slot, 8);
    const int kind = host ? fast_host_kind(host) : -1;
    if (kind >= 0) {
        entry->slot = slot | (uint64_t)kind;
        entry->host = host;
    }
}

/* A native (bbcpu_set_native; all take integers and return rax) as a fast host call, so
 * recompiled callers skip the import path, the host-call hooks and the shared native counter. */
static void find_fast_native(Lookup *entry, uint64_t target) {
    if (!bbcpu_native_count || bbcpu_record_armed) return;
    const void *const *slot = bbcpu_native_slot(target);
    if (!slot || ((uintptr_t)slot & 7)) return;
    entry->slot = (uint64_t)(uintptr_t)slot | BB_FAST_INT;
    entry->host = (uint64_t)(uintptr_t)*slot;
}

static RcFn table_lookup(uint64_t address);
static inline Lookup *lookup_entry(uint64_t address) {
    const uint32_t generation = __atomic_load_n(&recomp_generation, __ATOMIC_ACQUIRE);
    __typeof__(lookups) *mine = &lookups;
    __asm__("" : "+r"(mine)); /* one thread-pointer read (a call with -mtp=soft), not three */
    if (__builtin_expect(mine->generation != generation, 0)) {
        memset(mine->entries, 0, sizeof(mine->entries));
        mine->generation = generation;
    }
    Lookup *entry = &mine->entries[(address * 0x9e3779b97f4a7c15ull) >> (64 - LOOKUP_BITS)];
    if (__builtin_expect(entry->address == address && address, 1)) return entry;
    entry->fn = table_lookup(address);
    entry->slot = entry->host = 0;
    if (!entry->fn) find_fast_import(entry, address);
    if (!entry->fn && !entry->host) find_fast_native(entry, address);
    entry->address = address;
    return entry;
}
RcFn bbcpu_recomp_at(uint64_t address) {
    if (!table) return NULL;
    if (__builtin_expect(used_marks != NULL, 0)) return table_lookup(address);
    return lookup_entry(address)->fn;
}

static RcFn table_lookup(uint64_t address) {
    for (uint64_t i = slot_of(address);; i = (i + 1) & table_mask) {
        if (table[i].address == address) {
            if (__builtin_expect(used_marks != NULL, 0) && !used_marks[i]) {
                used_marks[i] = 1;
                __atomic_add_fetch(&used_count, 1, __ATOMIC_RELAXED);
            }
            return table[i].fn;
        }
        if (!table[i].address) {
            if (missed_set) note_missed(address);
            return NULL;
        }
    }
}

static uint64_t recomp_image_base_for_dump;

/* Per-function profile of one thread. sdmc:/switch/bloodborne-ounce/dev/profile-thread holds a
 * thread-name substring (empty: "FMOD mixer"); direct calls are turned off for the run so every
 * recompiled call is timed here. Each function's own time (its time less its callees') and calls
 * are reported every 10 s, the top 40, to find the loops worth making native. */
int bbcpu_recomp_profiling;
/* Comma-separated thread-name substrings; up to PROF_THREADS matching threads are timed,
 * each in a table of its own (the sound mixer, the loading workers, the main thread). */
static char prof_names[160] = "FMOD mixer,PostProcessor,main";
enum { PROF_THREADS = 6, PROF_SLOTS = 16384, PROF_DEPTH = 1024 };
typedef struct { uint64_t addr, self, calls; } ProfSlot;
typedef struct { char label[48]; uint64_t window_start; ProfSlot slots[PROF_SLOTS]; } ProfTable;
static ProfTable *prof_tables[PROF_THREADS];
static int prof_count;
static _Thread_local int prof_here = -1;     /* -1 unknown, 0 no, 1 this thread is profiled */
static _Thread_local ProfTable *prof_mine;
static _Thread_local uint64_t prof_child[PROF_DEPTH];
static _Thread_local int prof_depth;
static inline uint64_t prof_now(void) {
    uint64_t t;
#ifdef __SWITCH__
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
#elif defined(__aarch64__)
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    t = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
    return t;
}
static int prof_name_matches(const char *label) {
    char names[sizeof(prof_names)];
    snprintf(names, sizeof(names), "%s", prof_names);
    for (char *save = NULL, *name = strtok_r(names, ",", &save); name; name = strtok_r(NULL, ",", &save)) {
        while (*name == ' ') ++name;
        if (*name && strstr(label, name)) return 1;
    }
    return 0;
}
static int prof_this_thread(void) {
    if (prof_here < 0) {
        const char *label = bbcpu_get_thread_label();
        prof_here = 0;
        if (label && prof_name_matches(label)) {
            const int slot = __atomic_fetch_add(&prof_count, 1, __ATOMIC_ACQ_REL);
            ProfTable *t = slot < PROF_THREADS ? calloc(1, sizeof(ProfTable)) : NULL;
            if (t) {
                snprintf(t->label, sizeof(t->label), "%s", label);
                prof_mine = t;
                __atomic_store_n(&prof_tables[slot], t, __ATOMIC_RELEASE);
                prof_here = 1;
                printf("Profile: timing every recompiled function on thread \"%s\"\n", label);
            }
        }
    }
    return prof_here;
}
void bbcpu_recomp_profiled(BbCpu *cpu, RcFn fn, uint64_t target) {
    if (!prof_this_thread() || prof_depth >= PROF_DEPTH) {
        fn(cpu);
        return;
    }
    const int depth = prof_depth++;
    prof_child[depth] = 0;
    const uint64_t t0 = prof_now();
    fn(cpu);
    const uint64_t spent = prof_now() - t0;
    prof_depth = depth; /* also repairs the depth after a longjmp past inner frames */
    const uint64_t own = spent > prof_child[depth] ? spent - prof_child[depth] : 0;
    if (depth) prof_child[depth - 1] += spent;
    ProfSlot *slots = prof_mine->slots;
    uint64_t i = (target * 0x9e3779b97f4a7c15ull) >> (64 - 14);
    for (unsigned k = 0; k < PROF_SLOTS; ++k, i = (i + 1) & (PROF_SLOTS - 1)) {
        if (slots[i].addr == target || !slots[i].addr) {
            slots[i].addr = target;
            slots[i].self += own;
            ++slots[i].calls;
            return;
        }
    }
}
static void prof_report(void) {
    if (!bbcpu_recomp_profiling) return;
    uint64_t hz;
#ifdef __aarch64__
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
#else
    hz = 1000000000u;
#endif
    for (int n = 0; n < PROF_THREADS; ++n) {
        ProfTable *t = __atomic_load_n(&prof_tables[n], __ATOMIC_ACQUIRE);
        if (!t) continue;
        const uint64_t now = prof_now();
        const double window_ms = t->window_start ? (double)(now - t->window_start) * 1000.0 / (double)hz : 0;
        t->window_start = now;
        uint64_t total = 0;
        for (unsigned i = 0; i < PROF_SLOTS; ++i) total += t->slots[i].self;
        printf("Profile \"%s\": %.0f ms of recompiled code in the last %.0f ms; top by own time:\n",
               t->label, (double)total * 1000.0 / (double)hz, window_ms);
        for (int k = 0; k < 30; ++k) {
            int best = -1;
            for (unsigned i = 0; i < PROF_SLOTS; ++i)
                if (t->slots[i].addr && t->slots[i].self && (best < 0 || t->slots[i].self > t->slots[best].self))
                    best = (int)i;
            if (best < 0) break;
            printf("Profile \"%s\":   0x%llx %.1f ms %.1f%% %llu calls\n", t->label,
                   (unsigned long long)(t->slots[best].addr - recomp_image_base_for_dump),
                   (double)t->slots[best].self * 1000.0 / (double)hz,
                   total ? 100.0 * (double)t->slots[best].self / (double)total : 0.0,
                   (unsigned long long)t->slots[best].calls);
            t->slots[best].self = 0; /* taken for this report */
        }
        memset(t->slots, 0, sizeof(t->slots));
    }
}
static void dump_used(void) {
    if (!used_marks) return;
    FILE *f = fopen("sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-used.tmp", "w");
    if (!f) return;
    size_t written = 0;
    for (uint64_t i = 0; i <= table_mask; ++i)
        if (used_marks[i] && table[i].address) {
            fprintf(f, "0x%llx\n", (unsigned long long)(table[i].address - recomp_image_base_for_dump));
            ++written;
        }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    remove("sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-used.txt");
    rename("sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-used.tmp", "sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-used.txt");
    printf("Recompiled: %zu functions used so far (saved to sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-used.txt)\n", written);
}
static void dump_missed(void) {
    static unsigned tick;
    const size_t count = __atomic_load_n(&missed_count, __ATOMIC_RELAXED);
    if (!missed_set || ++tick % 3 || count == missed_saved) return;
    FILE *f = fopen("sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-missed.tmp", "w");
    if (!f) return;
    for (uint64_t i = 0; i < (UINT64_C(1) << MISSED_BITS); ++i) {
        const uint64_t a = __atomic_load_n(&missed_set[i], __ATOMIC_RELAXED);
        if (a && a >= recomp_image_base_for_dump)
            fprintf(f, "0x%llx\n", (unsigned long long)(a - recomp_image_base_for_dump));
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    remove("sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-missed.txt");
    rename("sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-missed.tmp", "sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-missed.txt");
    missed_saved = count;
    printf("Recompiled: %zu addresses run outside the library so far (saved to "
           "sdmc:/switch/bloodborne-ounce/logs/bloodborne-recomp-missed.txt)\n", count);
}

static void reserve(size_t count) {
    int bits = 10;
    while ((UINT64_C(1) << bits) < 2 * (uint64_t)count) ++bits;
    table = calloc(UINT64_C(1) << bits, sizeof(*table));
    if (!table) abort();
#ifdef __SWITCH__
    missed_set = calloc(UINT64_C(1) << MISSED_BITS, sizeof(*missed_set)); /* 16 MiB */
    FILE *toggle = fopen("sdmc:/switch/bloodborne-ounce/dev/record-functions", "rb");
    if (toggle) {
        fclose(toggle);
        used_marks = calloc(UINT64_C(1) << bits, 1);
        printf("Recompiled: recording which functions run (direct calls off for this run)\n");
    }
#endif
    table_mask = (UINT64_C(1) << bits) - 1;
    table_shift = 64 - bits;
}

static void add(uint64_t address, RcFn fn) {
    uint64_t i = slot_of(address);
    while (table[i].address && table[i].address != address) i = (i + 1) & table_mask;
    if (!table[i].address) ++bbcpu_recomp_count;
    table[i] = (Recomp){address, fn};
}

int bbcpu_is_tcb_load(const BbInsn *in) {
    if (in->mnemonic != ZYDIS_MNEMONIC_MOV || in->count != 2) return 0;
    const BbOp *d = &in->op[0], *s = &in->op[1];
    return d->type == OP_REG && d->kind == RK_GPR && d->size == 8 && s->type == OP_MEM && s->size == 8 &&
           s->base == 0xff && s->index == 0xff && ((s->segment == 1 && s->disp == 0) || s->segment == 2);
}

static uint64_t hash_more(uint64_t h, uint64_t start, uint64_t size) {
#define MIX(byte) (h = (h ^ (uint8_t)(byte)) * 0x100000001b3ull)
    for (uint64_t at = start; at < start + size;) {
        BbBlock *block = bbcpu_block_uncached(at);
        if (!block->count) { free(block); break; }
        for (uint32_t i = 0; i < block->count && at < start + size; ++i) {
            const BbInsn *in = &block->insn[i];
            if (bbcpu_is_tcb_load(in)) {
                MIX(0xf5);
                MIX(in->op[0].reg);
            } else {
                for (int b = 0; b < in->length; ++b) MIX(((const uint8_t *)at)[b]);
            }
            at += in->length;
        }
        free(block);
    }
#undef MIX
    return h;
}

uint64_t bbcpu_recomp_hash(uint64_t start, uint64_t size) { return hash_more(0xcbf29ce484222325ull, start, size); }

/* Functions whose entry the runtime hooked (bloodborne-runtime's guest code hooks): the entry
 * jumps to a stub `int3; the replaced instructions; jmp [rip + 0] back`. Such a function stays
 * recompiled when its code with the replaced instructions put back is the generated one: a
 * wrapper of its own runs the trap handlers, as the int3 would, then the recompiled function (or
 * returns at once when a handler sent the guest back to the caller). Without it a hooked function
 * ran in the translator, as did everything it called that a translated caller reaches. */
#define HOOKED_MAX 64
typedef struct { uint64_t entry, trap; RcFn fn; } Hooked;
static Hooked hooked[HOOKED_MAX];
static int hooked_count;

static void run_hooked(BbCpu *cpu, int i) {
    const Hooked *h = &hooked[i];
    BbGuestRegs regs;
    memcpy(regs.r, cpu->r, sizeof(regs.r));
    regs.rip = h->trap + 1;
    if (!bbcpu_trap(cpu, &regs)) {
        fprintf(stderr, "bbcpu: a hooked function's trap at %#llx not handled\n", (unsigned long long)h->trap);
        abort();
    }
    memcpy(cpu->r, regs.r, sizeof(regs.r));
    if (regs.rip != h->trap + 1) { /* the handler returned from the function (rsp past the return address) */
        cpu->rip = regs.rip;
        return;
    }
    cpu->rip = h->entry;
    h->fn(cpu);
}
#define HOOKED(a, b) static void hooked_##a##b(BbCpu *c) { run_hooked(c, (a) * 8 + (b)); }
#define HOOKED8(a) HOOKED(a, 0) HOOKED(a, 1) HOOKED(a, 2) HOOKED(a, 3) HOOKED(a, 4) HOOKED(a, 5) HOOKED(a, 6) HOOKED(a, 7)
HOOKED8(0) HOOKED8(1) HOOKED8(2) HOOKED8(3) HOOKED8(4) HOOKED8(5) HOOKED8(6) HOOKED8(7)
#define HOOKED_NAMES(a) hooked_##a##0, hooked_##a##1, hooked_##a##2, hooked_##a##3, hooked_##a##4, hooked_##a##5, hooked_##a##6, hooked_##a##7
static const RcFn hooked_fns[HOOKED_MAX] = {HOOKED_NAMES(0), HOOKED_NAMES(1), HOOKED_NAMES(2), HOOKED_NAMES(3),
                                            HOOKED_NAMES(4), HOOKED_NAMES(5), HOOKED_NAMES(6), HOOKED_NAMES(7)};

/* The wrapper for a function at `entry` whose code differs from the generated one only by such a
 * hook, or NULL. Every byte of the shape is checked. */
static RcFn hooked_entry(uint64_t entry, uint64_t size, uint64_t hash, RcFn fn) {
    const uint8_t *site = (const uint8_t *)(uintptr_t)entry;
    if (hooked_count == HOOKED_MAX || size < 5 || site[0] != 0xe9) return NULL;
    int32_t rel;
    memcpy(&rel, site + 1, 4);
    const uint64_t trap = entry + 5 + (uint64_t)(int64_t)rel;
    if (!bbcpu_is_guest_code(trap)) return NULL;
    const uint8_t *stub = (const uint8_t *)(uintptr_t)trap;
    if (stub[0] != 0xcc) return NULL;
    static const uint8_t jmp_rip[] = {0xff, 0x25, 0, 0, 0, 0};
    for (uint64_t n = 5; n <= 32 && n <= size; ++n) { /* n: the replaced instructions' length */
        if (memcmp(stub + 1 + n, jmp_rip, sizeof(jmp_rip)) != 0) continue;
        uint64_t back;
        memcpy(&back, stub + 1 + n + sizeof(jmp_rip), 8);
        if (back != entry + n) continue;
        for (uint64_t k = 5; k < n; ++k)
            if (site[k] != 0x90) return NULL;
        const uint64_t h = hash_more(hash_more(0xcbf29ce484222325ull, trap + 1, n), entry + n, size - n);
        if (h != hash) return NULL;
        hooked[hooked_count] = (Hooked){entry, trap, fn};
        return hooked_fns[hooked_count++];
    }
    return NULL;
}

/* BB_RECOMP_THREADS / BB_RECOMP_NOT_THREADS=NAME,... (diagnostics): recompiled functions only on
 * the threads whose name contains one of the first, and none of the second (host thread names). */
static int name_matches(const char *list, const char *name) {
    if (!list) return 0;
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", list);
    for (char *part = strtok(copy, ","); part; part = strtok(NULL, ","))
        if (*part && strstr(name, part)) return 1;
    return 0;
}
int bbcpu_recomp_threads_filtered;
int bbcpu_recomp_thread_named(void) {
    static _Thread_local int ok = -1;
    if (ok < 0) {
        const char *only = getenv("BB_RECOMP_THREADS"), *not = getenv("BB_RECOMP_NOT_THREADS");
        if (!only && !not) {
            ok = 1;
        } else {
            char name[64] = "";
#ifndef __SWITCH__
            pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
            ok = (!only || name_matches(only, name)) && !name_matches(not, name);
        }
    }
    return ok;
}

/* ---- the runtime the generated code calls (RcApi) ---- */

/* Calls the runtime makes in the translator get a return address of their own, never guest code
 * (FRAME_BASE + 16 * depth): bbcpu_run stops there. A longjmp (or an exception) in the guest can
 * leave several such frames at once: the guest then returns to an outer frame's address, and
 * return_hook goes back to that frame on the host too (the C frames between are left: recompiled
 * code holds nothing). One address for all of them returned into the innermost frame instead. */
#define FRAME_BASE UINT64_C(0x0000700100000000)
/* `back`: the guest return address the frame's own one replaced on the guest stack, for code that
 * reads the caller from there (bbcpu_guest_return). */
typedef struct { jmp_buf jump; uint64_t back; } Frame; /* _setjmp: no signal mask */
static _Thread_local Frame *frames;
static _Thread_local uint32_t frame_depth, frame_capacity;

/* Statistics for the report: calls into the translator, longjmps to an outer frame, deepest. */
static uint64_t translated_runs, frame_jumps, deepest_frame, recomp_image_base, host_calls;
/* Adds to a shared counter in batches of 4096 per thread, as bbcpu_recomp_counted does: every
 * thread adding one at a time to the same line costs as much as a short call. */
static void count_batched(uint64_t *total, uint32_t *pending) {
    if (++*pending >= 4096) {
        __atomic_add_fetch(total, *pending, __ATOMIC_RELAXED);
        *pending = 0;
    }
}
static _Thread_local uint32_t pending_runs;
/* BB_RECOMP_TARGETS=1: the targets of calls into the translator, and the host functions the
 * import stubs reach, counted (sampled 1 in 64). */
enum { TARGET_SLOTS = 4096 };
typedef struct { uint64_t rip, count; } Target;
static Target targets[TARGET_SLOTS], host_targets[TARGET_SLOTS];
static int count_targets(void) {
    static int value = -1;
    if (value < 0) value = getenv("BB_RECOMP_TARGETS") && getenv("BB_RECOMP_TARGETS")[0] == '1';
    return value;
}
static void note_target_in(Target *table, uint64_t rip) {
    for (uint32_t i = 0, h = (uint32_t)((rip * 0x9e3779b97f4a7c15ull) >> 52); i < 16; ++i) {
        uint64_t *slot = &table[(h + i) % TARGET_SLOTS].rip, expected = 0;
        if (__atomic_load_n(slot, __ATOMIC_RELAXED) == rip ||
            __atomic_compare_exchange_n(slot, &expected, rip, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            __atomic_add_fetch(&table[(h + i) % TARGET_SLOTS].count, 1, __ATOMIC_RELAXED);
            return;
        }
    }
}
static void note_target(uint64_t rip) {
    static _Thread_local uint32_t tick;
    if ((++tick & 63) || !count_targets()) return;
    note_target_in(targets, rip);
}
static void note_host_target(uint64_t host) {
    static _Thread_local uint32_t tick;
    if ((++tick & 63) || !count_targets()) return;
    note_target_in(host_targets, host);
}
/* The ten busiest entries of a table, counts taken (each sample stands for 64). */
static void take_best(Target *table, uint64_t best[10][2]) {
    memset(best, 0, 10 * 2 * sizeof(uint64_t));
    for (int i = 0; i < TARGET_SLOTS; ++i) {
        const uint64_t c = __atomic_exchange_n(&table[i].count, 0, __ATOMIC_RELAXED);
        for (int k = 0; k < 10; ++k)
            if (c > best[k][1]) { memmove(best[k + 1], best[k], (size_t)(9 - k) * sizeof(best[0])); best[k][0] = table[i].rip; best[k][1] = c; break; }
    }
}

uint64_t bbcpu_guest_return(uint64_t value) {
    if (value < FRAME_BASE || value >= FRAME_BASE + (uint64_t)frame_depth * 16 || (value & 15)) return value;
    return frames[(value - FRAME_BASE) / 16].back;
}

static void return_hook(BbCpu *cpu) {
    const uint64_t rip = cpu->rip;
    if (rip < FRAME_BASE || rip >= FRAME_BASE + (uint64_t)frame_depth * 16 || (rip & 15)) return;
    __atomic_add_fetch(&frame_jumps, 1, __ATOMIC_RELAXED);
    _longjmp(frames[(rip - FRAME_BASE) / 16].jump, 1);
}

/* The translator from cpu->rip until the guest returns through `slot` (the return address the
 * caller left there, replaced by this frame's). */
static void run_translated(BbCpu *cpu, uint64_t slot) {
    if (frame_depth == frame_capacity) {
        frame_capacity = frame_capacity ? frame_capacity * 2 : 64;
        frames = realloc(frames, frame_capacity * sizeof(*frames));
        if (!frames) abort();
    }
    const volatile uint32_t depth = frame_depth++;
    count_batched(&translated_runs, &pending_runs);
    note_target(cpu->rip);
    if (depth + 1 > __atomic_load_n(&deepest_frame, __ATOMIC_RELAXED)) __atomic_store_n(&deepest_frame, depth + 1, __ATOMIC_RELAXED);
    const uint64_t stop = FRAME_BASE + (uint64_t)depth * 16;
    frames[depth].back = bb_load(slot, 8);
    bb_store(slot, 8, stop);
    if (_setjmp(frames[depth].jump) == 0) bbcpu_run(cpu, stop);
    frame_depth = depth;
}

/* BB_RECOMP_TARGETS=1 also counts the instructions generated code leaves to the interpreter
 * (rc->step), by mnemonic. */
enum { STEP_MNEMONICS = 2048 };
static uint64_t step_counts[STEP_MNEMONICS];
static uint64_t rc_step(BbCpu *cpu) {
    const BbBlock *block = bbcpu_block(cpu->rip);
    if (count_targets() && block->count && (unsigned)block->insn[0].mnemonic < STEP_MNEMONICS)
        __atomic_add_fetch(&step_counts[block->insn[0].mnemonic], 1, __ATOMIC_RELAXED);
    return bbcpu_step_insn(cpu, &block->insn[0]);
}

/* BB_RECOMP_NODIRECT=1 (diagnostics): calls and tail calls between recompiled functions go
 * through the translator's dispatcher instead of being made directly. */
static int no_direct(void) {
    static int value = -1;
    if (value < 0) {
        const char *env = getenv("BB_RECOMP_NODIRECT");
        value = env && env[0] == '1';
    }
    return value;
}

/* An import stub (jmp [rip+slot]) whose slot holds a host function (the runtime's libraries):
 * that function at once, with the return address on top of the guest stack, without the
 * translator (a _setjmp and its dispatch loop). 1: done, cpu->rip is where it returned to. */
static int call_import(BbCpu *cpu, uint64_t target) {
    if (!bbcpu_is_guest_code(target)) return 0;
    const uint8_t *code = (const uint8_t *)(uintptr_t)target;
    if (code[0] != 0xff || code[1] != 0x25) return 0;
    int32_t disp;
    memcpy(&disp, code + 2, 4);
    const uint64_t host = bb_load(target + 6 + (uint64_t)(int64_t)disp, 8);
    if (!host || bbcpu_is_guest_code(host)) return 0;
    count_batched(&host_calls, &cpu->host_pending);
    note_host_target(host);
    cpu->rip = host;
    bbcpu_call_host_at_rip(cpu); /* pops the return address into rip */
    return 1;
}

/* A native version of a game function (native.c), the same way: no translator in between (the
 * game's mutex on iOS, about 130,000 calls a second in play). 1: done, as for call_import. */
static int call_native(BbCpu *cpu, uint64_t target) {
    if (!bbcpu_native_count || bbcpu_record_armed) return 0;
    const void *fn = bbcpu_native_at(target);
    if (!fn) return 0;
    __atomic_add_fetch(&bbcpu_native_calls, 1, __ATOMIC_RELAXED);
    cpu->rip = (uint64_t)(uintptr_t)fn;
    bbcpu_call_host_at_rip(cpu);
    return 1;
}

/* The rest of rc_call and rc_tail, out of line: their recompiled path then needs no stack frame. */
static __attribute__((noinline)) void call_other(BbCpu *cpu, uint64_t target, uint64_t next) {
    if (call_import(cpu, target) || call_native(cpu, target)) return;
    /* The translator (and natives, imports: bbcpu_run calls them). */
    cpu->rip = target;
    run_translated(cpu, cpu->r[RSP]);
    cpu->rip = next;
}
static __attribute__((noinline)) void tail_other(BbCpu *cpu) {
    if (call_import(cpu, cpu->rip) || call_native(cpu, cpu->rip)) return; /* it returns for us */
    const uint64_t back = bb_load(cpu->r[RSP], 8);
    run_translated(cpu, cpu->r[RSP]);
    cpu->rip = back;
}

typedef uint64_t (*FastHost)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static inline int fast_gate_closed(void) { return __atomic_load_n(fast_gate, __ATOMIC_RELAXED); }
/* A float or double result in xmm0: the rest of its low 16 bytes zero, as the host bridge leaves them. */
static inline void fast_f0(BbCpu *cpu, float value) {
    memset(cpu->v[0].b, 0, 16);
    cpu->v[0].f[0] = value;
}
static inline void fast_d0(BbCpu *cpu, double value) {
    memset(cpu->v[0].b, 0, 16);
    cpu->v[0].fd[0] = value;
}
static inline int call_fast(BbCpu *cpu, const Lookup *entry) {
    if (!entry || !entry->host || fast_gate_closed() || bb_load(entry->slot & ~7ull, 8) != entry->host) return 0;
    const uintptr_t h = (uintptr_t)entry->host;
    switch (entry->slot & 7) {
    case BB_FAST_F_F: fast_f0(cpu, ((float (*)(float))h)(cpu->v[0].f[0])); break;
    case BB_FAST_F_FF: fast_f0(cpu, ((float (*)(float, float))h)(cpu->v[0].f[0], cpu->v[1].f[0])); break;
    case BB_FAST_F_FP:
        fast_f0(cpu, ((float (*)(float, void *))h)(cpu->v[0].f[0], (void *)(uintptr_t)cpu->r[RDI]));
        break;
    case BB_FAST_F_FI: fast_f0(cpu, ((float (*)(float, uint64_t))h)(cpu->v[0].f[0], cpu->r[RDI])); break;
    case BB_FAST_LDIV: {
        const ldiv_t q = ((ldiv_t (*)(long, long))h)((long)cpu->r[RDI], (long)cpu->r[RSI]);
        cpu->r[RAX] = (uint64_t)q.quot;
        cpu->r[RDX] = (uint64_t)q.rem;
        break;
    }
    case BB_FAST_D_DD: fast_d0(cpu, ((double (*)(double, double))h)(cpu->v[0].fd[0], cpu->v[1].fd[0])); break;
    case BB_FAST_D_DI: fast_d0(cpu, ((double (*)(double, uint64_t))h)(cpu->v[0].fd[0], cpu->r[RDI])); break;
    default:
        cpu->r[RAX] = ((FastHost)h)(cpu->r[RDI], cpu->r[RSI], cpu->r[RDX], cpu->r[RCX], cpu->r[R8], cpu->r[R9]);
        break;
    }
    count_batched(&host_calls, &cpu->host_pending);
    if (__builtin_expect(fast_gate_closed(), 0)) bbcpu_host_boundary(entry->host, cpu->rip, cpu->r[RSP]);
    return 1;
}

static void rc_call(BbCpu *cpu, uint64_t target, uint64_t next) {
    const Lookup *entry = table && !used_marks ? lookup_entry(target) : NULL;
    const RcFn fn = entry ? entry->fn : bbcpu_recomp_at(target);
    if (!fn && call_fast(cpu, entry)) {
        cpu->rip = next;
        return;
    }
    cpu->r[RSP] -= 8;
    /* The return address as the generated code pushes it (rc_stf): no write watch on a stack. */
    __atomic_store_n((uint64_t *)(uintptr_t)cpu->r[RSP], next, __ATOMIC_RELAXED);
    if (!fn) {
        call_other(cpu, target, next);
        return;
    }
    bbcpu_recomp_counted(cpu);
    cpu->rip = target;
    bbcpu_recomp_run(cpu, fn, target);
}

static void rc_tail(BbCpu *cpu) {
    const Lookup *entry = table && !used_marks ? lookup_entry(cpu->rip) : NULL;
    const RcFn fn = entry ? entry->fn : bbcpu_recomp_at(cpu->rip);
    if (!fn) {
        if (call_fast(cpu, entry)) {
            cpu->rip = bb_load(cpu->r[RSP], 8);
            cpu->r[RSP] += 8;
            return;
        }
        tail_other(cpu);
        return;
    }
    bbcpu_recomp_counted(cpu);
    bbcpu_recomp_run(cpu, fn, cpu->rip);
}

static Recomp *slot_at(uint64_t address);
/* RcApi.icall. A site's first call, then one in 256 of each thread's misses, points the site
 * at its target's table entry (or at none, a target outside the table). */
static const RcEntry no_entry;
static void rc_icall(BbCpu *cpu, uint64_t target, uint64_t next, RcSite *site) {
    const RcEntry *seen = __atomic_load_n(&site->entry, __ATOMIC_RELAXED);
    if (__builtin_expect(table != NULL, 1) && (!seen || !(++lookups.icall_misses & 255))) {
        const Recomp *slot = slot_at(target);
        const RcEntry *entry = slot->address == target ? slot : &no_entry;
        if (entry != seen) __atomic_store_n(&site->entry, entry, __ATOMIC_RELAXED);
    }
    rc_call(cpu, target, next);
}

/* RcApi.xcall. Fills the site with the host function its target resolves to when that takes
 * integers (a fast import or a native), then calls as rc_call does. */
static void rc_xcall(BbCpu *cpu, uint64_t target, uint64_t next, RcHostSite *site) {
    if (__builtin_expect(table != NULL && !used_marks, 1)) {
        const Lookup *entry = lookup_entry(target);
        if (!entry->fn && entry->host && (entry->slot & 7) == BB_FAST_INT &&
            __atomic_load_n(&site->host, __ATOMIC_RELAXED) != entry->host) {
            __atomic_store_n(&site->host, entry->host, __ATOMIC_RELAXED);
            __atomic_store_n(&site->slot, entry->slot, __ATOMIC_RELEASE);
        }
    }
    rc_call(cpu, target, next);
}

/* rc_call and rc_tail with BB_RECOMP_NODIRECT or a thread filter: bbcpu_recomp_load gives these
 * to the library only then, so the calls of a normal run (millions a second) check neither. */
static int recomp_here(void) {
    return !no_direct() && bbcpu_recomp_thread_ok();
}
static void rc_call_checked(BbCpu *cpu, uint64_t target, uint64_t next) {
    if (recomp_here()) {
        rc_call(cpu, target, next);
        return;
    }
    cpu->r[RSP] -= 8;
    bb_store(cpu->r[RSP], 8, next);
    call_other(cpu, target, next);
}
static void rc_tail_checked(BbCpu *cpu) {
    if (recomp_here()) rc_tail(cpu);
    else tail_other(cpu);
}
static void rc_icall_checked(BbCpu *cpu, uint64_t target, uint64_t next, RcSite *site) {
    (void)site;
    rc_call_checked(cpu, target, next);
}
static void rc_xcall_checked(BbCpu *cpu, uint64_t target, uint64_t next, RcHostSite *site) {
    (void)site;
    rc_call_checked(cpu, target, next);
}

static void rc_bail(BbCpu *cpu, uint64_t entry_rsp) {
    const uint64_t back = bb_load(entry_rsp, 8);
    run_translated(cpu, entry_rsp);
    cpu->rip = back;
}

/* An import whose code only passes the call on to a recompiled game function (libc's
 * operator new and delete to the game's malloc and free), called as that function while its
 * guards (guest pointers and the values they hold) hold; otherwise the import's own code runs. */
enum { FORWARDS = 4, FORWARD_GUARDS = 4 };
typedef struct {
    uint64_t to, own;
    int kind, guard_count;
    uint64_t guards[FORWARD_GUARDS][2];
    Recomp *slot;
} Forward;
static Forward forwards[FORWARDS];
static int forward_count;
static void forward_run(BbCpu *cpu, const Forward *f) {
    const uint64_t back = bb_load(cpu->r[RSP], 8);
    const RcFn fn = __atomic_load_n(&f->slot->fn, __ATOMIC_ACQUIRE);
    int holds = fn != NULL;
    for (int i = 0; holds && i < f->guard_count; ++i) holds = bb_load(f->guards[i][0], 8) == f->guards[i][1];
    if (holds) {
        const uint64_t size = cpu->r[RDI];
        if (f->kind == BB_FORWARD_DELETE && !size) {
            cpu->rip = back;
            cpu->r[RSP] += 8;
            return;
        }
        if (f->kind == BB_FORWARD_NEW && !size) cpu->r[RDI] = 1;
        cpu->rip = f->to;
        bbcpu_recomp_run(cpu, fn, f->to);
        if (f->kind != BB_FORWARD_NEW || cpu->r[RAX]) return;
        cpu->r[RDI] = size; /* out of memory: operator new's own handler and bad_alloc */
        cpu->r[RSP] -= 8;
        bb_store(cpu->r[RSP], 8, back);
    }
    cpu->rip = f->own;
    run_translated(cpu, cpu->r[RSP]);
    cpu->rip = back;
}
static void forward_0(BbCpu *cpu) { forward_run(cpu, &forwards[0]); }
static void forward_1(BbCpu *cpu) { forward_run(cpu, &forwards[1]); }
static void forward_2(BbCpu *cpu) { forward_run(cpu, &forwards[2]); }
static void forward_3(BbCpu *cpu) { forward_run(cpu, &forwards[3]); }
static const RcFn forward_fns[FORWARDS] = {forward_0, forward_1, forward_2, forward_3};

int bbcpu_recomp_forward(uint64_t stub, uint64_t to, int kind, const uint64_t (*guards)[2], int guard_count) {
    if (!table || used_marks || forward_count == FORWARDS || guard_count < 0 || guard_count >= FORWARD_GUARDS ||
        !bbcpu_is_guest_code(stub))
        return 0;
    const uint8_t *code = (const uint8_t *)(uintptr_t)stub;
    if (code[0] != 0xff || code[1] != 0x25) return 0;
    int32_t disp;
    memcpy(&disp, code + 2, 4);
    const uint64_t pointer = stub + 6 + (uint64_t)(int64_t)disp;
    const uint64_t own = bb_load(pointer, 8);
    Recomp *const slot = slot_at(to);
    if (!own || !bbcpu_is_guest_code(own) || slot->address != to || !slot->fn || slot_at(stub)->address == stub)
        return 0;
    Forward *const f = &forwards[forward_count];
    *f = (Forward){.to = to, .own = own, .kind = kind, .guard_count = 1 + guard_count, .slot = slot};
    f->guards[0][0] = pointer;
    f->guards[0][1] = own;
    for (int i = 0; i < guard_count; ++i) {
        f->guards[1 + i][0] = guards[i][0];
        f->guards[1 + i][1] = guards[i][1];
    }
    add(stub, forward_fns[forward_count++]);
    table_changed();
    return 1;
}

/* Calls of recompiled functions per second, every 10 s while there are any; stopped before the
 * port relaunches itself for the launcher. */
static int report_stop, report_running;
void bbcpu_recomp_stop_report(void) {
    __atomic_store_n(&report_stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 100 && __atomic_load_n(&report_running, __ATOMIC_ACQUIRE); ++i) usleep(10000);
}

static void *report(void *unused) {
    (void)unused;
    for (uint64_t last = 0;;) {
        for (int i = 0; i < 100 && !__atomic_load_n(&report_stop, __ATOMIC_ACQUIRE); ++i) usleep(100000);
        if (__atomic_load_n(&report_stop, __ATOMIC_ACQUIRE)) break;
        dump_used();
        dump_missed();
        prof_report();
        const uint64_t now = __atomic_load_n(&bbcpu_recomp_calls, __ATOMIC_RELAXED);
        static uint64_t last_runs;
        const uint64_t runs = __atomic_load_n(&translated_runs, __ATOMIC_RELAXED);
        if (now != last)
            printf("Recompiled: %.0f calls/s; %.0f/s into the translator, %.0f/s straight to host imports, "
                   "%llu longjmps to outer frames, frames up to %llu deep\n", (double)(now - last) / 10.0,
                   (double)(runs - last_runs) / 10.0, (double)(__atomic_exchange_n(&host_calls, 0, __ATOMIC_RELAXED)) / 10.0,
                   (unsigned long long)__atomic_load_n(&frame_jumps, __ATOMIC_RELAXED),
                   (unsigned long long)__atomic_load_n(&deepest_frame, __ATOMIC_RELAXED));
        last = now;
        last_runs = runs;
        bbcpu_probe_report();
        if (count_targets()) {
            uint64_t best[10][2];
            take_best(targets, best);
            {
                uint64_t top[15][2] = {{0}};
                for (int m = 0; m < STEP_MNEMONICS; ++m) {
                    const uint64_t c = __atomic_exchange_n(&step_counts[m], 0, __ATOMIC_RELAXED);
                    for (int k = 0; k < 15; ++k)
                        if (c > top[k][1]) { memmove(top[k + 1], top[k], (size_t)(14 - k) * sizeof(top[0])); top[k][0] = (uint64_t)m; top[k][1] = c; break; }
                }
                printf("Recompiled: interpreted instructions per second:");
                for (int k = 0; k < 15 && top[k][1]; ++k)
                    printf(" %s:%.0f", ZydisMnemonicGetString((ZydisMnemonic)top[k][0]), (double)top[k][1] / 10.0);
                printf("\n");
            }
            printf("Recompiled: calls into the translator by target (x64 samples):");
            for (int k = 0; k < 10 && best[k][1]; ++k)
                printf(" %#llx:%llu", (unsigned long long)(best[k][0] - recomp_image_base), (unsigned long long)best[k][1] * 64);
            printf("\n");
            /* The host functions behind the import stubs: image+offset (atos resolves a static
             * function; dladdr names only exported ones, given when exact). */
            take_best(host_targets, best);
            printf("Recompiled: host imports by function (x64 samples):");
            for (int k = 0; k < 10 && best[k][1]; ++k) {
#ifndef __SWITCH__
                Dl_info info;
                if (dladdr((void *)(uintptr_t)best[k][0], &info) && info.dli_fname) {
                    const char *file = strrchr(info.dli_fname, '/');
                    printf(" %s+%#llx", file ? file + 1 : info.dli_fname,
                           (unsigned long long)(best[k][0] - (uintptr_t)info.dli_fbase));
                    if (info.dli_sname && (uintptr_t)info.dli_saddr == best[k][0]) printf("(%s)", info.dli_sname);
                } else {
                    printf(" %#llx", (unsigned long long)best[k][0]);
                }
#else
                printf(" %#llx", (unsigned long long)best[k][0]); /* no dladdr */
#endif
                printf(":%llu", (unsigned long long)best[k][1] * 64);
            }
            printf("\n");
        }
    }
    __atomic_store_n(&report_running, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* A set of image offsets from an environment variable: "OFFSET,OFFSET..." or "@FILE" (offsets
 * separated by commas, spaces or lines). */
typedef struct { uint64_t *v; size_t n; int given; } OffsetSet;
static int by_value(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static OffsetSet offset_set(const char *name) {
    OffsetSet set = {0};
    const char *value = getenv(name);
    if (!value || !*value) return set;
    set.given = 1;
    char *text = NULL;
    if (value[0] == '@') {
        FILE *f = fopen(value + 1, "r");
        if (!f) { fprintf(stderr, "Recompiled: %s: cannot read %s\n", name, value + 1); return set; }
        fseek(f, 0, SEEK_END);
        const long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        text = calloc((size_t)size + 1, 1);
        if (text && fread(text, 1, (size_t)size, f) != (size_t)size) text[0] = 0;
        fclose(f);
    } else {
        text = strdup(value);
    }
    size_t capacity = 0;
    for (char *p = text; p && *p;) {
        char *end;
        const uint64_t v = strtoull(p, &end, 0);
        if (end == p) { ++p; continue; }
        if (set.n == capacity) { capacity = capacity ? capacity * 2 : 256; set.v = realloc(set.v, capacity * sizeof(*set.v)); }
        set.v[set.n++] = v;
        p = end;
    }
    free(text);
    if (set.n) qsort(set.v, set.n, sizeof(*set.v), by_value);
    return set;
}
static OffsetSet loaded_off, loaded_only; /* see `loaded` */
static int in_set(const OffsetSet *set, uint64_t offset) {
    return set->n && bsearch(&offset, set->v, set->n, sizeof(*set->v), by_value) != NULL;
}

static size_t recomp_used;
/* The library's functions and the load's BB_RECOMP_OFF / BB_RECOMP_ONLY sets,
 * kept for bbcpu_recomp_release / bbcpu_recomp_restore (cheats switched while the game runs). */
static const RcFunction *loaded;
static size_t loaded_count;

/* Code the runtime rewrites while the game runs (live switches): the functions that hold it stay
 * with the translator, whose blocks bbcpu_invalidate drops. */
enum { MAX_EXCLUDED = 64 };
static struct { uint64_t start, end; } excluded[MAX_EXCLUDED];
static int excluded_count;
void bbcpu_recomp_exclude(uint64_t address, size_t size) {
    if (excluded_count == MAX_EXCLUDED) {
        fputs("Recompiled: too many excluded ranges\n", stderr);
        abort();
    }
    excluded[excluded_count].start = address;
    excluded[excluded_count].end = address + size;
    ++excluded_count;
}
static int is_excluded(uint64_t start, uint64_t size) {
    for (int i = 0; i < excluded_count; ++i)
        if (excluded[i].start < start + size && start < excluded[i].end) return 1;
    return 0;
}

size_t bbcpu_recomp_functions(void) {
    return recomp_used;
}

void bbcpu_recomp_load(uint64_t image_base) {
    recomp_image_base = image_base;
    recomp_image_base_for_dump = image_base;
#ifdef __SWITCH__
    {   /* profiling named threads (see prof_names) */
        FILE *toggle = fopen("sdmc:/switch/bloodborne-ounce/dev/profile-thread", "rb");
        if (toggle) {
            char name[160] = "";
            if (fgets(name, sizeof(name), toggle)) {
                name[strcspn(name, "\r\n")] = 0;
                if (name[0]) snprintf(prof_names, sizeof(prof_names), "%s", name);
            }
            fclose(toggle);
            setenv("BB_RECOMP_NODIRECT", "1", 1);
            bbcpu_recomp_profiling = 1;
        }
    }
    {   /* recording mode needs every call looked up (see used_marks) */
        FILE *toggle = fopen("sdmc:/switch/bloodborne-ounce/dev/record-functions", "rb");
        if (toggle) {
            fclose(toggle);
            setenv("BB_RECOMP_NODIRECT", "1", 1);
        }
    }
#endif
#ifdef __SWITCH__
    /* The library is linked in; BB_RECOMP_LIB=0 turns it off. */
    const char *path = "linked";
    const char *off_switch = getenv("BB_RECOMP_LIB");
    const RcInit init = (off_switch && off_switch[0] == '0') ? NULL : bb_recomp_init;
    if (!init) {
        puts("CPU: recompiled module absent or off; running with the interpreter");
        return;
    }
#else
    const char *path = getenv("BB_RECOMP_LIB");
    if (!path || !*path) return;
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    const RcInit init = library ? (RcInit)dlsym(library, BB_RECOMP_INIT) : NULL;
    if (!init) {
        fprintf(stderr, "Recompiled: %s: %s\n", path, dlerror());
        return;
    }
#endif
    bbcpu_return_hook = return_hook;
    bbcpu_recomp_threads_filtered = getenv("BB_RECOMP_THREADS") || getenv("BB_RECOMP_NOT_THREADS");
    const int checked = no_direct() || bbcpu_recomp_threads_filtered;
    api = (RcApi){.version = BB_RECOMP_API_VERSION, .image_base = image_base, .step = rc_step,
                  .call = checked ? rc_call_checked : rc_call, .tail = checked ? rc_tail_checked : rc_tail,
                  .bail = rc_bail, .icall = checked ? rc_icall_checked : rc_icall,
                  .xcall = checked ? rc_xcall_checked : rc_xcall, .fast_gate = fast_gate,
                  .host_boundary = bbcpu_host_boundary};
    size_t count = 0;
    const RcFunction *functions = init(&api, &count);
    reserve(count);
    /* BB_RECOMP_OFF: these not; BB_RECOMP_ONLY: only these (bisecting). */
    const OffsetSet off = offset_set("BB_RECOMP_OFF"), only = offset_set("BB_RECOMP_ONLY");
    size_t used = 0, changed = 0, kept = 0;
    for (size_t i = 0; i < count; ++i) {
        if (in_set(&off, functions[i].offset) || (only.given && !in_set(&only, functions[i].offset))) continue;
        if (is_excluded(image_base + functions[i].offset, functions[i].size)) {
            ++kept;
            continue;
        }
        RcFn fn = functions[i].fn;
        if (bbcpu_recomp_hash(image_base + functions[i].offset, functions[i].size) != functions[i].hash) {
            fn = hooked_entry(image_base + functions[i].offset, functions[i].size, functions[i].hash, fn);
            if (!fn) {
                ++changed; /* patched since (game patches, hooks elsewhere): the translator runs it */
                continue;
            }
        }
        add(image_base + functions[i].offset, fn);
        if (functions[i].direct && !no_direct()) *functions[i].direct = fn;
        ++used;
    }
    recomp_used = used;
    loaded_off = off;
    loaded_only = only;
    loaded_count = count;
    __atomic_store_n(&loaded, functions, __ATOMIC_RELEASE);
    table_changed(); /* nothing looked up during the load stays cached */
    printf("Recompiled: %zu of %zu game functions replaced (%d with a hook at the entry), %zu changed by "
           "patches, %zu rewritten live (%s)\n", used, count, hooked_count, changed, kept, path);
    pthread_t thread;
    __atomic_store_n(&report_running, 1, __ATOMIC_RELEASE);
    if (used && pthread_create(&thread, NULL, report, NULL) == 0) pthread_detach(thread);
    else __atomic_store_n(&report_running, 0, __ATOMIC_RELEASE);
}

/* Cheats switched while the game runs (runner/boot/bb_user_mods.c). Release: the
 * recompiled functions over [address, address + size) are no longer used. The table answers NULL
 * for them and the library's own direct calls of them go through RcApi.call (generated code reads
 * the slot at each call), so each new call runs the translator, which decodes the bytes as they
 * are then; a call already inside one finishes the code it started. Restore: each one whose bytes
 * hash as it was generated again (the cheat taken out) is used again, as the load would have.
 * Both return how many functions changed. Not for the JIT: its blocks keep the callee they found
 * (it is off on the console). */
static Recomp *slot_at(uint64_t address) {
    for (uint64_t i = slot_of(address);; i = (i + 1) & table_mask) {
        if (table[i].address == address || !table[i].address) return &table[i];
    }
}

size_t bbcpu_recomp_release(uint64_t address, size_t size) {
    const RcFunction *functions = __atomic_load_n(&loaded, __ATOMIC_ACQUIRE);
    if (!functions || !table || !size) return 0;
    size_t changed = 0;
    for (size_t i = 0; i < loaded_count; ++i) {
        const uint64_t start = recomp_image_base + functions[i].offset;
        if (!(start < address + size && address < start + functions[i].size)) continue;
        if (functions[i].direct) __atomic_store_n(functions[i].direct, (RcFn)NULL, __ATOMIC_RELEASE);
        Recomp *slot = slot_at(start);
        if (slot->address == start && __atomic_load_n(&slot->fn, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&slot->fn, (RcFn)NULL, __ATOMIC_RELEASE);
            ++changed;
        }
    }
    if (changed) table_changed();
    return changed;
}

size_t bbcpu_recomp_restore(uint64_t address, size_t size) {
    const RcFunction *functions = __atomic_load_n(&loaded, __ATOMIC_ACQUIRE);
    if (!functions || !table || !size) return 0;
    size_t changed = 0;
    for (size_t i = 0; i < loaded_count; ++i) {
        const uint64_t start = recomp_image_base + functions[i].offset;
        if (!(start < address + size && address < start + functions[i].size)) continue;
        if (in_set(&loaded_off, functions[i].offset) || (loaded_only.given && !in_set(&loaded_only, functions[i].offset)) ||
            is_excluded(start, functions[i].size))
            continue;
        Recomp *slot = slot_at(start);
        if (slot->address == start && __atomic_load_n(&slot->fn, __ATOMIC_ACQUIRE)) continue; /* in use */
        RcFn fn = functions[i].fn;
        if (bbcpu_recomp_hash(start, functions[i].size) != functions[i].hash) {
            fn = hooked_entry(start, functions[i].size, functions[i].hash, fn);
            if (!fn) continue; /* still changed (another cheat, a patch) */
        }
        /* A function the boot's hash check left out has no slot yet: the function first, then the
         * address, so a lookup that finds the address finds the function too. The table has room:
         * it holds at least twice the library's functions (reserve). */
        if (slot->address != start) {
            __atomic_store_n(&slot->fn, fn, __ATOMIC_RELEASE);
            __atomic_store_n(&slot->address, start, __ATOMIC_RELEASE);
            __atomic_add_fetch(&bbcpu_recomp_count, 1, __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&slot->fn, fn, __ATOMIC_RELEASE);
        }
        if (functions[i].direct && !no_direct()) __atomic_store_n(functions[i].direct, fn, __ATOMIC_RELEASE);
        ++changed;
    }
    if (changed) table_changed();
    return changed;
}
