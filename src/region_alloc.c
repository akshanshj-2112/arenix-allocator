#define _GNU_SOURCE

#include "region_alloc.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CACHE_LINE          64u
#define DEFAULT_CAPACITY    (1024ULL * 1024ULL)         /* 1 MiB */
#define MIN_GROW_CHUNK      (64ULL * 1024ULL)           /* 64 KiB */
#define MAX_GROW_CHUNK      (16ULL * 1024ULL * 1024ULL) /* 16 MiB */
#define SIDE_MIN            (64ULL * 1024ULL)           /* COMMIT 3: HOT/COLD first notepad >= 64 KiB */
#define SIDE_MAX            (4ULL * 1024ULL * 1024ULL)  /* COMMIT 3: HOT/COLD first notepad <= 4 MiB  */
#define MAX_REQUEST         ((uint64_t)1 << 46)         /* 64 TiB: anything bigger is impossible */
#define MAX_EPOCHS          1024u                       /* COMMIT 5: refuse absurdly huge epoch rings */
#define HUGE_PAGE           (2ULL << 20)                /* 2 MiB giant sheet size */

/* COMMIT 4 (Groups): small objects (<= 256 B, align <= 64) with the same group
 * number share a 1 KiB strip ("run") of paper so they sit side by side in cache.
 */
#define GROUP_RUN           1024u           /* 1 KiB strip = 16 cache lines */
#define GROUP_MAX_OBJ       (GROUP_RUN / 4) /* objects > 256 B skip runs    */
#define GROUP_MAX_ALIGN     CACHE_LINE      /* runs are 64-byte aligned     */
#define GROUP_SLOTS         512u            /* max open strips tracked      */

/* COMMIT 3: Three independent pens (streams) inside one region:
 *   S_MAIN (0) = normal allocations (ra_alloc, RA_HINT_NONE, unknown hints)
 *   S_HOT  (1) = data read constantly (RA_HINT_HOT)
 *   S_COLD (2) = data rarely touched (RA_HINT_COLD)
 */
enum { S_MAIN = 0, S_HOT = 1, S_COLD = 2, NSTREAMS = 3 };

/* Compiler hints:
 * - LIKELY / UNLIKELY tell the compiler which branch happens 99.99% of the time
 *   so it keeps the hot path straight and fast.
 * - COLD (noinline, cold) keeps the rare slow path out of ra_alloc() so the
 *   front-desk fast path stays tiny with no extra setup/cleanup overhead.
 * - COMMIT 3 — INLINE (always_inline) tells the compiler to paste stream_alloc()
 *   directly into both ra_alloc() and ra_alloc_ex() so sharing the fast path
 *   costs zero extra function-call overhead.
 */
#if defined(__GNUC__)
#  define LIKELY(x)   __builtin_expect(!!(x), 1)
#  define UNLIKELY(x) __builtin_expect(!!(x), 0)
#  define COLD        __attribute__((noinline, cold))
#  define INLINE      static inline __attribute__((always_inline))
#else
#  define LIKELY(x)   (x)
#  define UNLIKELY(x) (x)
#  define COLD
#  define INLINE      static inline
#endif

#ifndef MADV_POPULATE_WRITE
#  define MADV_POPULATE_WRITE 23
#endif
#ifndef MADV_HUGEPAGE
#  define MADV_HUGEPAGE 14
#endif

/* COMMIT 3: Trick for an "empty" stream (a pen that has no notepad yet).
 * We set cur = 1 and end = 0. Then the normal fast-path check "p <= end"
 * automatically says FALSE and sends the call to the slow path, without
 * adding an extra "is this stream empty?" `if` to the fast path!
 */
#define EMPTY_CUR ((uint8_t*)(uintptr_t)1)

typedef struct ra_chunk {
    struct ra_chunk* next;
    uint8_t*         data;
    uint8_t*         limit;
    /* Before, each notepad stored its length (`usable_size`) and how far we
     * had written (`offset`), so we had to add/subtract them on every call.
     * Now we just store the bottom edge address (`limit`). `data` is the top
     * edge of the usable paper, and `limit` is the bottom edge.
     */
    size_t           mmap_size;
    uint64_t         used_before;
    /* Before, we updated a running `bytes_used` total after every single
     * allocation — like checking your odometer every 1 foot on a road trip.
     * Now, whenever we open a notepad, we just write ONE number on its cover:
     * how many bytes were already used in all earlier notepads.
     * Whenever someone actually asks for `bytes_used`, we simply compute:
     *     used_before + (how far the pen moved in THIS notepad).
     */
    uint64_t         pad_[3];   /* pad header to exactly 64 bytes */
} ra_chunk_t;

/* COMMIT 3: One `stream_t` bundles a single pen (`cur`), its red stop-line (`end`),
 * its `req` (`bytes_requested`), and its own stack of notepads (`current`, `head`,
 * `next_chunk_size`) into one neat 64-byte (1 cache line) package.
 * Stage 1 had just one pen sitting directly in `ra_region`; now `ra_region` holds
 * three of these packages side by side: MAIN, HOT, and COLD.
 */
typedef struct {
    uint8_t*    cur;
    uint8_t*    end;
    uint64_t    req;
    ra_chunk_t* current;
    ra_chunk_t* head;
    uint64_t    next_chunk_size;
    uint64_t    pad_[2];        /* pad stream to exactly 64 bytes */
} stream_t;

/* COMMIT 5: One slot on the epoch carousel = one complete set of 3 pens
 * (MAIN, HOT, COLD) with their own stacks of notepads.
 */
typedef struct {
    stream_t s[NSTREAMS];
} slot_t;

/* COMMIT 4: One slot in our 512-slot group index table. Tracks one open
 * 1 KiB strip of paper belonging to `(group, stream)` at revision `gen`.
 */
typedef struct {
    uint64_t gen;                 /* valid ONLY when equal to r->gen */
    uint32_t group;
    uint32_t stream;
    uint8_t* cur;                 /* pen inside this 1 KiB strip     */
    uint8_t* end;                 /* end of this 1 KiB strip         */
} grun_t;

struct ra_region {
    /* Front cover of our master clipboard (used on every single ra_alloc):
     * Before, the clipboard didn't know where our pen was — it only knew
     * which notepad we were in (`current`). So every allocation took 2 trips:
     * look at the clipboard, then flip over to the notepad's cover.
     *
     * Now we write the pen's exact spot (`cur`) and our red stop-line (`end`)
     * right on the front cover of the clipboard. One quick glance, zero
     * flipping pages. `bytes_requested` sits right next to them since we still
     * add `size` to it on every call.
     *
     * COMMIT 3: `s[S_MAIN]` sits right here at byte 0 of `struct ra_region`,
     * so `ra_alloc()` still finds MAIN's `cur`, `end`, and `req` at the exact
     * same offsets (0, 8, 16) as Stage 1 — zero slowdown for normal allocations!
     * `s[S_HOT]` and `s[S_COLD]` sit right next to it for hinted allocations.
     */
    stream_t    s[NSTREAMS];

    /* Back of the clipboard (rarely touched — only when switching notepads,
     * rewinding, or checking stats). `bytes_used` is gone because we compute
     * it on the spot from `used_before` instead.
     */
    ra_chunk_t* home;           /* COMMIT 3: notepad #1, which also holds this clipboard */
    uint64_t    max_capacity;
    uint64_t    gen;            /* COMMIT 4: bumped on rewind/reset to void old runs in O(1) */
    /* Before, `max_capacity == 0` meant "no budget limit", which forced us to
     * write `if (r->max_capacity != 0)` on every allocation.
     * Now, if there is no limit, we store `UINT64_MAX` (~18 quintillion bytes).
     * That way "no limit" is just a gigantic budget — no extra `if` needed.
     */
    uint64_t    capacity;       /* COMMIT 3: initial usable size of MAIN's first notepad */
    uint64_t    peak_bytes_used;
    uint64_t    slow_path_count;
    uint64_t    chunk_count;
    uint64_t    bytes_reserved;
    uint64_t    inactive_used;  /* COMMIT 5: bytes_used summed across all parked slots   */
    uint64_t    inactive_req;   /* COMMIT 5: bytes_requested summed across parked slots  */
    slot_t*     slots;          /* COMMIT 5: saved array of all N slots (NULL if N == 1) */
    uint32_t    nslots;         /* COMMIT 5: 1 = epochs off, N >= 2 = ring of N slots    */
    uint32_t    cur_slot;       /* COMMIT 5: which slot (0..nslots-1) is active in r->s  */
    uint32_t    page;
    uint32_t    flags;
    uint8_t     hint_map[3];    /* COMMIT 3: 3-slot table mapping NONE/HOT/COLD -> stream index */
    uint8_t     side_used;      /* COMMIT 3: 1 if HOT or COLD was touched since last reset */
    uint8_t     groups_on;      /* COMMIT 4: 1 when unbounded, 0 when max_capacity is set    */
    grun_t      runs[GROUP_SLOTS];/* COMMIT 4: 512-slot lookup table of open 1 KiB group runs  */
};

#define CHUNK_HDR ((size_t)sizeof(ra_chunk_t))

_Static_assert(sizeof(ra_chunk_t) == CACHE_LINE, "chunk header should be one cache line");
_Static_assert(sizeof(stream_t) == CACHE_LINE, "stream should be one cache line");
_Static_assert(offsetof(struct ra_region, s) == 0, "MAIN stream must be first");

static size_t round_up_page(size_t n, size_t page) {
    if (n == 0) {
        return page;
    }
    return (n + page - 1u) & ~(page - 1u);
}

/* ---- Small helpers for the pen, stop-line, and lazy stats -------------- */

static inline uint64_t min_u64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static inline uint64_t max_u64(uint64_t a, uint64_t b) {
    return a > b ? a : b;
}

static inline uint64_t clamp_u64(uint64_t v, uint64_t lo, uint64_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint64_t stream_used(const stream_t* s) {
    return s->current ? s->current->used_before + (uint64_t)(s->cur - s->current->data) : 0;
}
/* Figures out `bytes_used` on the spot instead of counting it millions of times:
 * (bytes already used in earlier notepads) + (bytes written on this notepad).
 * COMMIT 3: Now takes a `stream_t*` so we can ask any of the 3 pens (MAIN, HOT,
 * or COLD) how much paper it has used, returning 0 if that pen has no notepad yet.
 */

static inline uint64_t active_used(const ra_region_t* r) {
    return stream_used(&r->s[S_MAIN]) + stream_used(&r->s[S_HOT]) + stream_used(&r->s[S_COLD]);
}

static inline uint64_t active_req(const ra_region_t* r) {
    return r->s[S_MAIN].req + r->s[S_HOT].req + r->s[S_COLD].req;
}

static inline uint8_t* fast_end(const ra_region_t* r, const ra_chunk_t* c) {
    uint64_t room   = (uint64_t)(c->limit - c->data);
    uint64_t budget = r->max_capacity - c->used_before;
    return c->data + min_u64(room, budget);
}
/* Draws the red stop-line (`end`) on notepad `c`.
 * Example: suppose this notepad has 100 bytes of blank paper (`room = 100`),
 * but the user's spending cap only allows 60 more bytes (`budget = 60`).
 * We pick whichever wall is closer (60) and draw `end` right there.
 * Now `ra_alloc` only has to ask ONE question: "does this fit before `end`?"
 * If there's no spending cap, `budget` is ~18 quintillion, so `room` always
 * wins and `end` just sits at the bottom edge of the notepad (`c->limit`).
 * COMMIT 3: When a spending cap (`max_capacity`) is set, `hint_map` routes
 * everything to MAIN, so this single stop-line still enforces the whole budget!
 */

static inline void update_peak(ra_region_t* r) {
    uint64_t used = r->inactive_used + (r->side_used ? active_used(r) : stream_used(&r->s[S_MAIN]));
    if (used > r->peak_bytes_used) {
        r->peak_bytes_used = used;
    }
}
/* Saves our all-time high score right before usage drops.
 * Think of usage like a roller coaster: while allocating it only climbs up,
 * and it can ONLY drop when we call `ra_rewind`, `ra_reset`, or `ra_epoch_advance`.
 * So we only check for a new record right before a drop (and when
 * someone asks for stats), instead of checking after every single allocation.
 * COMMIT 3: If `side_used` is 0 (HOT and COLD were never touched), we skip
 * reading them and only check MAIN — keeps B3 mark/rewind fast!
 * COMMIT 5: Add `r->inactive_used` so parked epoch slots count toward the peak too.
 */

static void enter_chunk(const ra_region_t* r, stream_t* s, ra_chunk_t* c, uint64_t used_before) {
    c->used_before = used_before;
    s->current = c;
    s->cur = c->data;
    s->end = fast_end(r, c);
}
/* Whenever we start writing at the top of notepad `c` (on stream `s`):
 *   1. Write down how much paper was already used before this notepad.
 *   2. Point stream `s` at notepad `c`.
 *   3. Place the pen (`cur`) at the top edge of its writing space (`c->data`).
 *   4. Draw the red stop-line (`end`) using `fast_end`.
 */

/* COMMIT 3: Put a stream into the empty state (cur=1, end=0 forces slow path). */
static void stream_set_empty(stream_t* s) {
    s->current = NULL;
    s->cur = EMPTY_CUR;
    s->end = NULL;
}

/* COMMIT 3: Move one stream's pen back to the top of its first notepad. */
static void stream_reset(const ra_region_t* r, stream_t* s) {
    if (s->head != NULL) {
        enter_chunk(r, s, s->head, 0);
    } else {
        stream_set_empty(s);
    }
    s->req = 0;
}

/* Make every page of [p, p+len) resident and writable, keeping its contents. */
static void prefault_range(void* p, size_t len, size_t page) {
    if (madvise(p, len, MADV_POPULATE_WRITE) == 0) {
        return;
    }
    volatile uint8_t* v = (volatile uint8_t*)p;
    for (size_t i = 0; i < len; i += page) {
        v[i] = v[i];
    }
}

/* Ask Linux for at least `bytes` of fresh paper, and store the real mapped
 * size in `*out`.
 *
 * When the user ticked RA_CFG_HUGEPAGES and the notepad is at least 1 MiB:
 *   1. Round the size up to a multiple of 2 MiB.
 *   2. Ask Linux for 2 MiB EXTRA, because mmap only guarantees a 4 KiB
 *      starting line, not a 2 MiB one.
 *   3. Find the first clean 2 MiB boundary inside, return the leftover front
 *      and back strips with munmap, and tell Linux (MADV_HUGEPAGE) to back
 *      this aligned middle with 2 MiB huge pages if the kernel allows it.
 * Small notepads (< 1 MiB) skip this so we don't waste most of a 2 MiB sheet.
 */
static void* map_memory(size_t bytes, size_t page, uint32_t flags, size_t* out) {
    size_t total = round_up_page(bytes, page);
    if ((flags & RA_CFG_HUGEPAGES) && total >= HUGE_PAGE / 2) {
        total = round_up_page(total, HUGE_PAGE);
        uint8_t* raw = mmap(NULL, total + HUGE_PAGE, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw != MAP_FAILED) {
            uint8_t* aligned = (uint8_t*)round_up_page((uintptr_t)raw, HUGE_PAGE);
            size_t front = (size_t)(aligned - raw);
            size_t back  = HUGE_PAGE - front;
            if (front) munmap(raw, front);
            if (back)  munmap(aligned + total, back);
            (void)madvise(aligned, total, MADV_HUGEPAGE);   /* best effort */
            *out = total;
            return aligned;
        }
        total = round_up_page(bytes, page);   /* fall back to normal pages */
    }
    void* mem = mmap(NULL, total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return NULL;
    }
    *out = total;
    return mem;
}

/* COMMIT 3: Upgraded `chunk_create` -> `chunk_new`.
 * Works just like before, except it also updates `r->chunk_count` and
 * `r->bytes_reserved` right here, and takes a `prefault` flag:
 *   - `prefault == 0` during ra_create (ra_warmup will pre-fault everything once)
 *   - `prefault == 1` on the slow path after warm-up (so new pads don't fault later)
 */
static ra_chunk_t* chunk_new(ra_region_t* r, size_t min_usable, int prefault) {
    if (min_usable > SIZE_MAX / 2) {
        return NULL;
    }
    size_t total = 0;
    void* mem = map_memory(CHUNK_HDR + min_usable, r->page, r->flags, &total);
    if (mem == NULL) {
        return NULL;
    }
    /* Pre-fault AFTER map_memory() so MADV_HUGEPAGE takes effect first */
    if (prefault && (r->flags & RA_CFG_PREFAULT)) {
        prefault_range(mem, total, r->page);
    }
    if (r->flags & RA_CFG_MLOCK) {
        (void)mlock(mem, total);
    }

    ra_chunk_t* c = (ra_chunk_t*)mem;
    c->next = NULL;
    c->data = (uint8_t*)mem + CHUNK_HDR;
    c->limit = (uint8_t*)mem + total;
    c->mmap_size = total;
    c->used_before = 0;
    r->chunk_count += 1;
    r->bytes_reserved += total;
    return c;
}

/* COMMIT 3: Give stream `s` its very first notepad inside ra_create().
 * - For MAIN, `given` is the home notepad we already mapped.
 * - For HOT/COLD when unbounded, `given` is NULL so we map their starter pad now.
 * - When `first_size == 0` (bounded region), leave HOT/COLD empty.
 */
static int stream_init(ra_region_t* r, stream_t* s, uint64_t first_size, ra_chunk_t* given) {
    memset(s, 0, sizeof(*s));
    stream_set_empty(s);
    s->next_chunk_size = clamp_u64(first_size, MIN_GROW_CHUNK, MAX_GROW_CHUNK);
    if (first_size == 0) {
        return 1;
    }
    ra_chunk_t* c = given ? given : chunk_new(r, (size_t)first_size, 0);
    if (c == NULL) {
        return 0;
    }
    s->head = c;
    enter_chunk(r, s, c, 0);
    return 1;
}

/* COMMIT 5: Visit every stream across every slot (both the active slot in `r->s`
 * and all parked slots in `r->slots`). When epochs are off (`nslots == 1`),
 * this simply visits the 3 streams in `r->s`.
 */
#define FOR_EACH_STREAM(r, s, BODY)                                         \
    do {                                                                    \
        for (uint32_t k_ = 0; k_ < (r)->nslots; k_++) {                     \
            for (int i_ = 0; i_ < NSTREAMS; i_++) {                         \
                stream_t* s = (k_ == (r)->cur_slot || !(r)->slots)          \
                              ? &(r)->s[i_] : &(r)->slots[k_].s[i_];        \
                BODY                                                        \
            }                                                               \
        }                                                                   \
    } while (0)

/* ---- Identity ---------------------------------------------------------- */

const char* ra_name(void) {
    return "arenix_25117015";
}

uint32_t ra_api_version(void) {
    return RA_API_VERSION;
}

uint32_t ra_capabilities(void) {
    return RA_CAP_PREFAULT | RA_CAP_HUGEPAGES | RA_CAP_HINTS | RA_CAP_GROUPS | RA_CAP_EPOCHS;
}

/* ---- Lifecycle --------------------------------------------------------- */

ra_region_t* ra_create(const ra_config_t* cfg) {
    uint64_t cap = DEFAULT_CAPACITY;
    uint64_t max_cap = 0;
    uint32_t flags = 0;
    uint32_t epochs = 0;

    if (cfg != NULL) {
        if (cfg->max_capacity != 0 && cfg->max_capacity < cfg->capacity) {
            return NULL;
        }
        max_cap = cfg->max_capacity;
        flags = cfg->flags;
        epochs = cfg->epochs;
        if (cfg->capacity != 0) {
            cap = cfg->capacity;
        } else if (max_cap != 0 && cap > max_cap) {
            cap = max_cap;
        }
    }
    if (epochs > MAX_EPOCHS) {
        return NULL;
    }
    /* COMMIT 5: epochs < 2 means epochs are off (1 slot); epochs >= 2 builds a ring of N slots. */
    uint32_t nslots = (epochs >= 2) ? epochs : 1;
    int bounded = (max_cap != 0);

    long ps = sysconf(_SC_PAGESIZE);
    size_t page = (ps >= (long)RA_MAX_ALIGN) ? (size_t)ps : RA_MAX_ALIGN;

    /* One mmap holds: [chunk header][region struct][slot array if N>=2][usable data ...] */
    size_t slots_bytes = (nslots >= 2) ? (size_t)nslots * sizeof(slot_t) : 0;
    size_t hdr = round_up_page(CHUNK_HDR + sizeof(struct ra_region) + slots_bytes, CACHE_LINE);
    if (cap > MAX_REQUEST || cap > (uint64_t)SIZE_MAX - hdr - page) {
        return NULL;
    }

    size_t total = 0;
    void* mem = map_memory(hdr + (size_t)cap, page, flags, &total);
    if (mem == NULL) {
        return NULL;
    }

    ra_chunk_t* home = (ra_chunk_t*)mem;
    home->next = NULL;
    home->data = (uint8_t*)mem + hdr;
    home->limit = (uint8_t*)mem + total;
    home->mmap_size = total;
    home->used_before = 0;

    ra_region_t* r = (ra_region_t*)((uint8_t*)mem + CHUNK_HDR);
    memset(r, 0, sizeof(*r));
    r->home = home;
    r->max_capacity = bounded ? max_cap : UINT64_MAX;
    r->capacity = cap;
    r->bytes_reserved = total;
    r->chunk_count = 1;
    r->page = (uint32_t)page;
    r->flags = flags;
    r->nslots = nslots;
    r->slots = (nslots >= 2) ? (slot_t*)((uint8_t*)mem + CHUNK_HDR + sizeof(struct ra_region)) : NULL;

    /* Store `UINT64_MAX` when no budget was given, then place the pen at the
     * top of notepad 1 and draw its red stop-line (`end`).
     *
     * COMMIT 3: Set up the 3-entry routing table (`hint_map`):
     *   - If the region has a hard budget (`bounded`), send EVERYTHING to MAIN
     *     so our single stop-line enforces the budget exactly (and fills >= 90%).
     *   - If unbounded, give HOT and COLD their own starter notepads right now
     *     (capacity / 8, clamped to 64 KiB..4 MiB) so the first hinted call
     *     after warm-up never makes a surprise mmap syscall or takes page faults!
     */
    r->hint_map[RA_HINT_NONE] = S_MAIN;
    r->hint_map[RA_HINT_HOT]  = bounded ? S_MAIN : S_HOT;
    r->hint_map[RA_HINT_COLD] = bounded ? S_MAIN : S_COLD;
    r->gen = 1;                  /* COMMIT 4: start at revision 1 (0 in memset table = invalid) */
    r->groups_on = !bounded;     /* COMMIT 4: turn groups off when max_capacity is set          */

    /* COMMIT 5: Build every slot up front so ra_epoch_advance() never calls mmap.
     * Slot 0 lives directly in `r->s` (using `home` as its MAIN notepad);
     * Slots 1..N-1 live parked in `r->slots[k].s`.
     */
    uint64_t side = bounded ? 0 : clamp_u64(cap / 8, SIDE_MIN, SIDE_MAX);
    for (uint32_t k = 0; k < nslots; k++) {
        stream_t* st = (k == 0) ? r->s : r->slots[k].s;
        int ok = stream_init(r, &st[S_MAIN], cap, (k == 0) ? home : NULL) &&
                 stream_init(r, &st[S_HOT], side, NULL) &&
                 stream_init(r, &st[S_COLD], side, NULL);
        if (!ok) {
            ra_destroy(r);
            return NULL;
        }
    }
    return r;
}

/* COMMIT 3: Helper to unmap a chain of notepads, skipping `keep` (`home`). */
static void unmap_list(ra_chunk_t* c, const ra_chunk_t* keep) {
    while (c != NULL) {
        ra_chunk_t* next = c->next;
        if (c != keep) {
            munmap(c, c->mmap_size);
        }
        c = next;
    }
}

void ra_destroy(ra_region_t* r) {
    if (r == NULL) {
        return;
    }
    /* r lives inside head: read c->next BEFORE unmapping c, and don't touch r after.
     * COMMIT 3: Now we have 3 notepad chains (MAIN, HOT, COLD). We free every
     * other notepad across all 3 streams first, and unmap `home` VERY LAST
     * because `r` itself lives inside `home`!
     * COMMIT 5: Walk all N slots (both active and parked) before unmapping `home`,
     * since the slot array also lives inside `home`.
     */
    ra_chunk_t* home = r->home;
    FOR_EACH_STREAM(r, s, { unmap_list(s->head, home); });
    munmap(home, home->mmap_size);
}

void ra_warmup(ra_region_t* r) {
    if (r == NULL) {
        return;
    }
    /* COMMIT 3: Warm up every notepad in all 3 streams (MAIN, HOT, COLD).
     * COMMIT 5: Extended to every notepad in every stream across all epoch slots.
     */
    FOR_EACH_STREAM(r, s, {
        for (ra_chunk_t* c = s->head; c != NULL; c = c->next) {
            if (r->flags & RA_CFG_PREFAULT) {
                prefault_range(c, c->mmap_size, r->page);
            }
            if (r->flags & RA_CFG_MLOCK) {
                (void)mlock(c, c->mmap_size);
            }
        }
    });
}

/* ---- Allocation -------------------------------------------------------- */

/* Slow path — moved into its own separate COLD function so ra_alloc() stays tiny.
 * Only called when a request didn't fit before `s->end` (or was a huge/zero edge case).
 * `align` is already checked and >= 1 before we get here.
 * COMMIT 3: Now takes `stream_t* s` so the exact same slow path works for MAIN, HOT, or COLD!
 */
static COLD void* alloc_slow(ra_region_t* r, stream_t* s, size_t size, size_t align) {
    ra_chunk_t* c = s->current;   /* may be NULL if this stream has no notepad yet */
    if (size == 0) {
        /* A 0-byte request got bumped past `end` by alignment. Hand back the
         * start of the current notepad — Linux always starts notepads on a
         * 4096-byte boundary, so it satisfies every valid alignment.
         */
        r->slow_path_count += 1;
        return c ? (void*)c : (void*)r->home;
    }
    if (size > MAX_REQUEST) {
        /* Reject absurdly huge sizes immediately without changing any stats. */
        return NULL;
    }

    uintptr_t mask = align - 1u;

    /* Leaving notepad `c` abandons whatever empty space is left at the bottom
     * of it, and the rules count that leftover tail as used.
     * Exception: if `s->cur == c->data`, we never wrote a single byte in `c`,
     * so skipping an untouched notepad costs 0 bytes.
     */
    uint64_t used_after_c = 0;
    if (c != NULL) {
        used_after_c = c->used_before +
            (s->cur == c->data ? 0 : (uint64_t)(c->limit - c->data));
    }
    if (used_after_c > r->max_capacity) {
        return NULL;
    }
    uint64_t rem_budget = r->max_capacity - used_after_c;

    /* Reuse an idle chunk ahead if the request fits in it:
     * - For example if chunks (small parts of allocators) are connected then instead of clearing up the chunks keep them as it is, 1->2->3->4.
     * - If we have these and chunks fill in that order, and we want to reuse it, we keep the regions 1->2->3->4, we erase 1,
     * - then move on to 2, erase 2, fill 2, this pattern.
     */
    ra_chunk_t* prev = c;
    ra_chunk_t* next = c ? c->next : s->head;
    uintptr_t next_p = 0;
    while (next != NULL) {
        next_p = ((uintptr_t)next->data + mask) & ~mask;
        if (next_p <= (uintptr_t)next->limit && size <= (uintptr_t)next->limit - next_p) {
            break;
        }
        prev = next;
        next = next->next;
    }

    if (next != NULL) {
        /* Found a reusable notepad; verify its padding + size stays within budget */
        if ((uint64_t)(next_p - (uintptr_t)next->data) + size > rem_budget) {
            return NULL;
        }
        if (prev != c) {
            /* Move the fitting chunk up to sit right after c */
            prev->next = next->next;
            if (c != NULL) {
                next->next = c->next;
                c->next = next;
            } else {
                next->next = s->head;
                s->head = next;
            }
        }
    } else {
        /* New chunk base is page-aligned, so padding after CHUNK_HDR is known up front */
        size_t pad = ((size_t)0 - CHUNK_HDR) & mask;
        uint64_t need = (uint64_t)pad + size;
        if (need > rem_budget) {
            return NULL;
        }
        uint64_t want = min_u64(max_u64(s->next_chunk_size, need), rem_budget); /* don't ask Linux for more than the budget allows */

        next = chunk_new(r, (size_t)want, 1);
        if (next == NULL) {
            return NULL;
        }
        if (s->next_chunk_size < MAX_GROW_CHUNK) {
            s->next_chunk_size = min_u64(s->next_chunk_size * 2, MAX_GROW_CHUNK);
        }
        /* Insert it without losing the chunks that come after */
        if (c != NULL) {
            next->next = c->next;
            c->next = next;
        } else {
            next->next = s->head;
            s->head = next;
        }
        next_p = (uintptr_t)next->data + pad;
    }

    /* Everything succeeded: now open notepad `next` (stamping its `used_before`
     * and new stop-line), move the pen past our new block, and update counters.
     */
    r->slow_path_count += 1;
    enter_chunk(r, s, next, used_after_c);
    s->cur = (uint8_t*)(next_p + size);
    s->req += size;
    return (void*)next_p;
}

/* COMMIT 3: The exact Stage 1 fast path, now working on whichever stream `s` we hand it. */
INLINE void* stream_alloc(ra_region_t* r, stream_t* s, size_t size, size_t align) {
    /* Turn align == 0 into 1 without an `if`, then reject bad alignments in one check. */
    align |= (align == 0);
    uintptr_t mask = align - 1u;
    if (UNLIKELY((align & mask) | (align > RA_MAX_ALIGN))) {
        return NULL;
    }

    /* Fast path (99.99% of calls): round `cur` up, check `end`, bump, return. */
    uintptr_t p   = ((uintptr_t)s->cur + mask) & ~mask;
    uintptr_t end = (uintptr_t)s->end;
    if (LIKELY(p <= end && size <= end - p)) {
        /* Note: if size == 0 fits before `end`, moving `cur` up to `p` counts
         * the alignment padding as used — allowed by the spec and saves a branch. */
        s->cur = (uint8_t*)(p + size);
        s->req += size;
        return (void*)p;
    }
    return alloc_slow(r, s, size, align);
}

void* ra_alloc(ra_region_t* r, size_t size, size_t align) {
    /* Plain ra_alloc always writes with the MAIN pen (at offset 0 of `r`). */
    return stream_alloc(r, &r->s[S_MAIN], size, align);
}

/* COMMIT 4: Place a small grouped object inside a 1 KiB strip ("run") carved
 * from stream `si`. Objects with the same group number pack back-to-back inside
 * their strip, even when unrelated allocations happen in between.
 */
static void* group_alloc(ra_region_t* r, uint32_t si, uint32_t group, size_t size, size_t align) {
    stream_t* s = &r->s[si];
    /* Quick hash mapping (group, stream) to one of our 512 table slots (0..511) */
    uint32_t h = (group * 2654435761u + si * 40503u) >> 23;
    grun_t* g = &r->runs[h];

    /* If this slot already holds an active strip for our exact (group, stream)
     * at the current revision `r->gen`, try to bump-allocate straight inside it!
     */
    if (g->gen == r->gen && g->group == group && g->stream == si) {
        uintptr_t mask = align - 1u;
        uintptr_t p = ((uintptr_t)g->cur + mask) & ~mask;
        if (p <= (uintptr_t)g->end && size <= (uintptr_t)g->end - p) {
            g->cur = (uint8_t*)(p + size);
            s->req += size;
            return (void*)p;
        }
    }

    /* Otherwise, carve a fresh 1 KiB strip (64-byte aligned) from stream `s`.
     * Subtract GROUP_RUN from `s->req` because the empty strip itself is NOT
     * a user request — only the `size` we hand back counts toward bytes_requested.
     */
    uint8_t* run = stream_alloc(r, s, GROUP_RUN, CACHE_LINE);
    if (run == NULL) {
        return stream_alloc(r, s, size, align);
    }
    s->req -= GROUP_RUN;
    g->gen = r->gen;
    g->group = group;
    g->stream = si;
    g->cur = run + size;   /* run is 64-byte aligned and align <= 64, so 0 pad */
    g->end = run + GROUP_RUN;
    s->req += size;
    return run;
}

void* ra_alloc_ex(ra_region_t* r, const ra_request_t* req) {
    if (req == NULL) {
        return NULL;
    }
    /* COMMIT 3: Route the request to MAIN, HOT, or COLD using `hint_map`.
     * Any unknown hint number (>= 3) safely falls back to RA_HINT_NONE (MAIN).
     * If HOT or COLD is used, flip `side_used = 1` so bookmarks know to save them.
     */
    uint32_t hint = req->hint < 3 ? req->hint : RA_HINT_NONE;
    uint32_t si = r->hint_map[hint];
    if (si != S_MAIN) {
        r->side_used = 1;
    }
    size_t size = (size_t)req->size;
    size_t align = (size_t)req->align;

    /* COMMIT 4: If a group number is given and the object is small enough
     * (<= 256 B, valid alignment <= 64), route it through group_alloc().
     * Invalid alignments fall through to stream_alloc(), which returns NULL.
     */
    if (req->group != 0 && r->groups_on && size != 0 && size <= GROUP_MAX_OBJ) {
        size_t a = align ? align : 1;
        if (a <= GROUP_MAX_ALIGN && (a & (a - 1u)) == 0) {
            return group_alloc(r, si, req->group, size, a);
        }
    }
    return stream_alloc(r, &r->s[si], size, align);
}

void ra_free(ra_region_t* r, void* p, size_t size) {
    (void)r;
    (void)p;
    (void)size;
}

/* ---- Bulk release ------------------------------------------------------ */

/* COMMIT 3: Helpers to save/restore one stream's 4 numbers inside a marker.
 * `M_SIDE` (slot 15 of the 16-slot marker) records whether HOT & COLD were
 * saved (1) or were still untouched/fresh when the bookmark was placed (0).
 */
#define M_SIDE 15

static void save_stream(const stream_t* s, uint64_t* o) {
    o[0] = (uint64_t)(uintptr_t)s->current;
    o[1] = (uint64_t)(uintptr_t)s->cur;
    o[2] = s->req;
    o[3] = s->current ? s->current->used_before : 0;
}

static void load_stream(const ra_region_t* r, stream_t* s, const uint64_t* o) {
    ra_chunk_t* saved_chunk = (ra_chunk_t*)(uintptr_t)o[0];
    s->req = o[2];
    if (saved_chunk != NULL) {
        saved_chunk->used_before = o[3];
        s->current = saved_chunk;
        s->cur = (uint8_t*)(uintptr_t)o[1];
        s->end = fast_end(r, saved_chunk);
    } else {
        stream_set_empty(s);
    }
}

ra_marker_t ra_mark(ra_region_t* r) {
    ra_marker_t m;
    memset(&m, 0, sizeof(m));
    save_stream(&r->s[S_MAIN], &m.opaque[0]);
    if (r->side_used) {
        save_stream(&r->s[S_HOT], &m.opaque[4]);
        save_stream(&r->s[S_COLD], &m.opaque[8]);
        m.opaque[M_SIDE] = 1;
    }
    /* A bookmark saves the 4 numbers needed to jump back cleanly:
     *   [0] which notepad we were in
     *   [1] exact spot of the pen (`cur`)
     *   [2] `bytes_requested` so far
     *   [3] `used_before` on that notepad's cover so `bytes_used_now()` stays exact
     * COMMIT 3: MAIN always goes in [0..3]. If HOT/COLD were used (`side_used`),
     * we also save HOT in [4..7] and COLD in [8..11]. If they were never touched,
     * we skip them completely so programs that don't use hints pay 0 extra cost!
     */
    return m;
}

void ra_rewind(ra_region_t* r, ra_marker_t m) {
    /* Save the roller-coaster high score FIRST because usage is about to drop,
     * then jump the pen and stop-line back to the saved bookmark.
     * Later notepads stay linked so we can reuse them without bothering Linux.
     * COMMIT 3: If HOT/COLD were saved in the marker, restore them. If they were
     * fresh at mark time (`M_SIDE == 0`) but got used afterwards (`side_used`),
     * just reset HOT/COLD back to fresh and clear `side_used`.
     */
    update_peak(r);
    load_stream(r, &r->s[S_MAIN], &m.opaque[0]);
    if (m.opaque[M_SIDE]) {
        load_stream(r, &r->s[S_HOT], &m.opaque[4]);
        load_stream(r, &r->s[S_COLD], &m.opaque[8]);
    } else if (r->side_used) {
        stream_reset(r, &r->s[S_HOT]);
        stream_reset(r, &r->s[S_COLD]);
        r->side_used = 0;
    }
    r->gen += 1;   /* COMMIT 4: void all open group runs in O(1) — they may lie in freed paper */
}

void ra_reset(ra_region_t* r) {
    /* Save the high score FIRST, then jump the pen back to the top of notepad 1.
     * COMMIT 3: Reset all 3 pens (MAIN, HOT, COLD) back to the start of their
     * first notepads, and mark HOT/COLD as fresh (`side_used = 0`).
     * COMMIT 5: Reset every stream across all epoch slots and clear parked totals.
     */
    update_peak(r);
    FOR_EACH_STREAM(r, s, { stream_reset(r, s); });
    r->inactive_used = 0;
    r->inactive_req = 0;
    r->side_used = 0;
    r->gen += 1;   /* COMMIT 4: void all open group runs in O(1) — they may lie in freed paper */
}

void ra_epoch_advance(ra_region_t* r) {
    /* COMMIT 5: Spin the epoch carousel forward by one slot in O(1) (0 syscalls):
     *   1. If epochs aren't enabled (`nslots < 2`), do nothing.
     *   2. Record peak usage before the oldest epoch's memory is recycled.
     *   3. Park the current slot into `r->slots[cur_slot]` and add it to inactive totals.
     *   4. Move `cur_slot` to the next (oldest) slot and copy it into `r->s`.
     *   5. Subtract that oldest slot's old usage from inactive totals and reset its 3 pens.
     *   6. Clear `side_used` and bump `gen` so old group strips can't be reused.
     */
    if (r->nslots < 2) {
        return;
    }
    update_peak(r);
    r->inactive_used += active_used(r);
    r->inactive_req  += active_req(r);
    memcpy(r->slots[r->cur_slot].s, r->s, sizeof(r->s));

    r->cur_slot = (r->cur_slot + 1u) % r->nslots;
    memcpy(r->s, r->slots[r->cur_slot].s, sizeof(r->s));
    r->inactive_used -= active_used(r);
    r->inactive_req  -= active_req(r);
    for (int i = 0; i < NSTREAMS; i++) {
        stream_reset(r, &r->s[i]);
    }
    r->side_used = 0;
    r->gen += 1;
}

/* ---- Introspection ----------------------------------------------------- */

void ra_get_stats(const ra_region_t* r, ra_stats_t* out) {
    /* Compute `bytes_used` right now from the pen position.
     * The true peak is either a high score we saved before an earlier rewind/reset,
     * OR `used` right now if we're currently at a new all-time high.
     * COMMIT 3: Totals now sum across all 3 pens (MAIN + HOT + COLD).
     * COMMIT 5: Also add parked epoch slots (`inactive_used` / `inactive_req`).
     */
    uint64_t used = r->inactive_used + active_used(r);
    out->bytes_requested = r->inactive_req + active_req(r);
    out->bytes_used      = used;
    out->bytes_reserved  = r->bytes_reserved;
    out->peak_bytes_used = max_u64(used, r->peak_bytes_used);
    out->slow_path_count = r->slow_path_count;
    out->chunk_count     = r->chunk_count;
    out->reserved[0]     = 0;
    out->reserved[1]     = 0;
}