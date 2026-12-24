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
#define MAX_REQUEST         ((uint64_t)1 << 46)         /* 64 TiB: anything bigger is impossible */
#define HUGE_PAGE           (2ULL << 20)   /* 2 MiB giant sheet size */
/* Compiler hints:
 * - LIKELY / UNLIKELY tell the compiler which branch happens 99.99% of the time
 *   so it keeps the hot path straight and fast.
 * - COLD (noinline, cold) keeps the rare slow path out of ra_alloc() so the
 *   front-desk fast path stays tiny with no extra setup/cleanup overhead.
 */
#if defined(__GNUC__)
#  define LIKELY(x)   __builtin_expect(!!(x), 1)
#  define UNLIKELY(x) __builtin_expect(!!(x), 0)
#  define COLD        __attribute__((noinline, cold))
#else
#  define LIKELY(x)   (x)
#  define UNLIKELY(x) (x)
#  define COLD
#endif
#ifndef MADV_POPULATE_WRITE
#  define MADV_POPULATE_WRITE 23
#endif
#ifndef MADV_HUGEPAGE
#  define MADV_HUGEPAGE 14
#endif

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
     */
    uint8_t*    cur;
    uint8_t*    end;
    uint64_t    bytes_requested;
    ra_chunk_t* current;

    /* Back of the clipboard (rarely touched — only when switching notepads,
     * rewinding, or checking stats). `bytes_used` is gone because we compute
     * it on the spot from `used_before` instead.
     */
    ra_chunk_t* head;
    uint64_t    max_capacity;
    /* Before, `max_capacity == 0` meant "no budget limit", which forced us to
     * write `if (r->max_capacity != 0)` on every allocation.
     * Now, if there is no limit, we store `UINT64_MAX` (~18 quintillion bytes).
     * That way "no limit" is just a gigantic budget — no extra `if` needed.
     */
    uint64_t    next_chunk_size;
    uint64_t    peak_bytes_used;
    uint64_t    slow_path_count;
    uint64_t    chunk_count;
    uint64_t    bytes_reserved;
    uint32_t    page;
    uint32_t    flags;
};

#define CHUNK_HDR ((size_t)sizeof(ra_chunk_t))
#define HEAD_HDR  (((sizeof(ra_chunk_t) + sizeof(struct ra_region)) + CACHE_LINE - 1u) & ~(size_t)(CACHE_LINE - 1u))

_Static_assert(sizeof(ra_chunk_t) == CACHE_LINE, "chunk header should be one cache line");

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

static inline uint64_t bytes_used_now(const ra_region_t* r) {
    return r->current->used_before + (uint64_t)(r->cur - r->current->data);
}
/* Figures out `bytes_used` on the spot instead of counting it millions of times:
 * (bytes already used in earlier notepads) + (bytes written on this notepad).
 */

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
 */

static inline void update_peak(ra_region_t* r) {
    uint64_t used = bytes_used_now(r);
    if (used > r->peak_bytes_used) {
        r->peak_bytes_used = used;
    }
}
/* Saves our all-time high score right before usage drops.
 * Think of usage like a roller coaster: while allocating it only climbs up,
 * and it can ONLY drop when we call `ra_rewind` or `ra_reset`.
 * So we only check for a new record right before a rewind/reset (and when
 * someone asks for stats), instead of checking after every single allocation.
 */

static void enter_chunk(ra_region_t* r, ra_chunk_t* c, uint64_t used_before) {
    c->used_before = used_before;
    r->current = c;
    r->cur = c->data;
    r->end = fast_end(r, c);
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
/* Whenever we start writing at the top of notepad `c`:
 *   1. Write down how much paper was already used before this notepad.
 *   2. Point the clipboard at notepad `c`.
 *   3. Place the pen (`cur`) at the top edge of its writing space (`c->data`).
 *   4. Draw the red stop-line (`end`) using `fast_end`.
 */

static ra_chunk_t* chunk_create(size_t min_usable, size_t page, uint32_t flags) {
    if (min_usable > SIZE_MAX / 2) {
        return NULL;
    }
    size_t total = 0;
    void* mem = map_memory(CHUNK_HDR + min_usable, page, flags, &total);
    if (mem == NULL) {
        return NULL;
    }
    /* Pre-fault AFTER map_memory() so MADV_HUGEPAGE takes effect first */
    if (flags & RA_CFG_PREFAULT) {
        prefault_range(mem, total, page);
    }
    if (flags & RA_CFG_MLOCK) {
        (void)mlock(mem, total);
    }

    ra_chunk_t* c = (ra_chunk_t*)mem;
    c->next = NULL;
    c->data = (uint8_t*)mem + CHUNK_HDR;
    c->limit = (uint8_t*)mem + total;
    c->mmap_size = total;
    c->used_before = 0;
    return c;
}


/* ---- Identity ---------------------------------------------------------- */

const char* ra_name(void) {
    return "arenix_25117015";
}

uint32_t ra_api_version(void) {
    return RA_API_VERSION;
}

uint32_t ra_capabilities(void) {
    return RA_CAP_PREFAULT | RA_CAP_HUGEPAGES;
}

/* ---- Lifecycle --------------------------------------------------------- */

ra_region_t* ra_create(const ra_config_t* cfg) {
    uint64_t cap = DEFAULT_CAPACITY;
    uint64_t max_cap = 0;
    uint32_t flags = 0;

    if (cfg != NULL) {
        if (cfg->max_capacity != 0 && cfg->max_capacity < cfg->capacity) {
            return NULL;
        }
        max_cap = cfg->max_capacity;
        flags = cfg->flags;
        if (cfg->capacity != 0) {
            cap = cfg->capacity;
        } else if (max_cap != 0 && cap > max_cap) {
            cap = max_cap;
        }
    }

    long ps = sysconf(_SC_PAGESIZE);
    size_t page = (ps >= (long)RA_MAX_ALIGN) ? (size_t)ps : RA_MAX_ALIGN;

    if (cap > MAX_REQUEST || cap > (uint64_t)SIZE_MAX - HEAD_HDR - page) {
        return NULL;
    }

    /* One mmap holds: [chunk header][region struct][usable data ...] */
    size_t total = 0;
    void* mem = map_memory(HEAD_HDR + (size_t)cap, page, flags, &total);
    if (mem == NULL) {
        return NULL;
    }

    ra_chunk_t* head = (ra_chunk_t*)mem;
    head->next = NULL;
    head->data = (uint8_t*)mem + HEAD_HDR;
    head->limit = (uint8_t*)mem + total;
    head->mmap_size = total;
    head->used_before = 0;

    ra_region_t* r = (ra_region_t*)((uint8_t*)mem + CHUNK_HDR);
    memset(r, 0, sizeof(*r));
    r->head = head;
    r->max_capacity = (max_cap != 0) ? max_cap : UINT64_MAX;
    r->next_chunk_size = (cap >= MIN_GROW_CHUNK) ? cap : MIN_GROW_CHUNK;
    if (r->next_chunk_size > MAX_GROW_CHUNK) {
        r->next_chunk_size = MAX_GROW_CHUNK;
    }
    r->bytes_reserved = total;
    r->chunk_count = 1;
    r->page = (uint32_t)page;
    r->flags = flags;
    enter_chunk(r, head, 0);
    /* Store `UINT64_MAX` when no budget was given, then place the pen at the
     * top of notepad 1 and draw its red stop-line (`end`).
     */
    return r;
}

void ra_destroy(ra_region_t* r) {
    if (r == NULL) {
        return;
    }
    /* r lives inside head: read c->next BEFORE unmapping c, and don't touch r after */
    ra_chunk_t* c = r->head;
    while (c != NULL) {
        ra_chunk_t* next = c->next;
        munmap(c, c->mmap_size);
        c = next;
    }
}



void ra_warmup(ra_region_t* r) {
    if (r == NULL) {
        return;
    }
    for (ra_chunk_t* c = r->head; c != NULL; c = c->next) {
        if (r->flags & RA_CFG_PREFAULT) {
            prefault_range(c, c->mmap_size, r->page);
        }
        if (r->flags & RA_CFG_MLOCK) {
            (void)mlock(c, c->mmap_size);
        }
    }
}

/* ---- Allocation -------------------------------------------------------- */

/* Slow path — moved into its own separate COLD function so ra_alloc() stays tiny.
 * Only called when a request didn't fit before `r->end` (or was a huge/zero edge case).
 * `align` is already checked and >= 1 before we get here.
 */
static COLD void* alloc_slow(ra_region_t* r, size_t size, size_t align) {
    if (size == 0) {
        /* A 0-byte request got bumped past `end` by alignment. Hand back the
         * start of the current notepad — Linux always starts notepads on a
         * 4096-byte boundary, so it satisfies every valid alignment.
         */
        r->slow_path_count += 1;
        return (void*)r->current;
    }
    if (size > MAX_REQUEST) {
        /* Reject absurdly huge sizes immediately without changing any stats. */
        return NULL;
    }

    ra_chunk_t* c = r->current;
    uintptr_t mask = align - 1u;

    /* Leaving notepad `c` abandons whatever empty space is left at the bottom
     * of it, and the rules count that leftover tail as used.
     * Exception: if `r->cur == c->data`, we never wrote a single byte in `c`,
     * so skipping an untouched notepad costs 0 bytes.
     */
    uint64_t used_after_c = c->used_before +
        (r->cur == c->data ? 0 : (uint64_t)(c->limit - c->data));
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
    ra_chunk_t* next = c->next;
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
            next->next = c->next;
            c->next = next;
        }
    } else {
        /* New chunk base is page-aligned, so padding after CHUNK_HDR is known up front */
        size_t pad = ((size_t)0 - CHUNK_HDR) & mask;
        uint64_t need = (uint64_t)pad + size;
        if (need > rem_budget) {
            return NULL;
        }
        uint64_t want = (r->next_chunk_size > need) ? r->next_chunk_size : need;
        want = min_u64(want, rem_budget);   /* don't ask Linux for more than the budget allows */

        next = chunk_create((size_t)want, r->page, r->flags);
        if (next == NULL) {
            return NULL;
        }
        r->bytes_reserved += next->mmap_size;
        r->chunk_count += 1;
        if (r->next_chunk_size < MAX_GROW_CHUNK) {
            r->next_chunk_size *= 2;
            if (r->next_chunk_size > MAX_GROW_CHUNK) {
                r->next_chunk_size = MAX_GROW_CHUNK;
            }
        }
        /* Insert it without losing the chunks that come after */
        next->next = c->next;
        c->next = next;
        next_p = (uintptr_t)next->data + pad;
    }

    /* Everything succeeded: now open notepad `next` (stamping its `used_before`
     * and new stop-line), move the pen past our new block, and update counters.
     */
    r->slow_path_count += 1;
    enter_chunk(r, next, used_after_c);
    r->cur = (uint8_t*)(next_p + size);
    r->bytes_requested += size;
    return (void*)next_p;
}

void* ra_alloc(ra_region_t* r, size_t size, size_t align) {
    /* Turn align == 0 into 1 without an `if`, then reject bad alignments in one check. */
    align |= (align == 0);
    uintptr_t mask = align - 1u;
    if (UNLIKELY((align & mask) | (align > RA_MAX_ALIGN))) {
        return NULL;
    }

    /* Fast path (99.99% of calls): round `cur` up, check `end`, bump, return. */
    uintptr_t p   = ((uintptr_t)r->cur + mask) & ~mask;
    uintptr_t end = (uintptr_t)r->end;
    if (LIKELY(p <= end && size <= end - p)) {
        /* Note: if size == 0 fits before `end`, moving `cur` up to `p` counts
         * the alignment padding as used — allowed by the spec and saves a branch. */
        r->cur = (uint8_t*)(p + size);
        r->bytes_requested += size;
        return (void*)p;
    }
    return alloc_slow(r, size, align);
}
void* ra_alloc_ex(ra_region_t* r, const ra_request_t* req) {
    if (req == NULL) {
        return NULL;
    }
    return ra_alloc(r, (size_t)req->size, (size_t)req->align);
}

void ra_free(ra_region_t* r, void* p, size_t size) {
    (void)r;
    (void)p;
    (void)size;
}

/* ---- Bulk release ------------------------------------------------------ */

ra_marker_t ra_mark(ra_region_t* r) {
    ra_marker_t m;
    memset(&m, 0, sizeof(m));
    m.opaque[0] = (uint64_t)(uintptr_t)r->current;
    m.opaque[1] = (uint64_t)(uintptr_t)r->cur;
    m.opaque[2] = r->bytes_requested;
    m.opaque[3] = r->current->used_before;
    /* A bookmark saves the 4 numbers needed to jump back cleanly:
     *   [0] which notepad we were in
     *   [1] exact spot of the pen (`cur`)
     *   [2] `bytes_requested` so far
     *   [3] `used_before` on that notepad's cover so `bytes_used_now()` stays exact
     */
    return m;
}

void ra_rewind(ra_region_t* r, ra_marker_t m) {
    /* Save the roller-coaster high score FIRST because usage is about to drop,
     * then jump the pen and stop-line back to the saved bookmark.
     * Later notepads stay linked so we can reuse them without bothering Linux.
     */
    update_peak(r);
    ra_chunk_t* saved_chunk = (ra_chunk_t*)(uintptr_t)m.opaque[0];
    saved_chunk->used_before = m.opaque[3];
    r->current = saved_chunk;
    r->cur = (uint8_t*)(uintptr_t)m.opaque[1];
    r->end = fast_end(r, saved_chunk);
    r->bytes_requested = m.opaque[2];
}

void ra_reset(ra_region_t* r) {
    /* Save the high score FIRST, then jump the pen back to the top of notepad 1. */
    update_peak(r);
    enter_chunk(r, r->head, 0);
    r->bytes_requested = 0;
}

void ra_epoch_advance(ra_region_t* r) {
    (void)r;
}

/* ---- Introspection ----------------------------------------------------- */

void ra_get_stats(const ra_region_t* r, ra_stats_t* out) {
    /* Compute `bytes_used` right now from the pen position.
     * The true peak is either a high score we saved before an earlier rewind/reset,
     * OR `used` right now if we're currently at a new all-time high.
     */
    uint64_t used = bytes_used_now(r);
    out->bytes_requested = r->bytes_requested;
    out->bytes_used      = used;
    out->bytes_reserved  = r->bytes_reserved;
    out->peak_bytes_used = (used > r->peak_bytes_used) ? used : r->peak_bytes_used;
    out->slow_path_count = r->slow_path_count;
    out->chunk_count     = r->chunk_count;
    out->reserved[0]     = 0;
    out->reserved[1]     = 0;
}