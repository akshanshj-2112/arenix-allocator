/*
 * ra_test.c - conformance tests for region_alloc.h (API version 1).
 *
 * Uses only the public API. Every test runs in its own forked process, so a
 * crash or hang in one test cannot hide the results of the others.
 *
 *   ra_test [--team NAME] [--build LABEL] [--csv FILE] [--only T01,T07]
 *           [--no-fork] [--list] [--seed N]
 *
 * Exit status: 0 if no test failed, 1 otherwise.
 *
 * Build modes:
 *   -DRA_HOOKS       link with ra_hooks.c; enables hygiene and leak tests
 *   -DRA_SANITIZER   sanitizer build; skips tests that measure page faults
 */
#define _GNU_SOURCE
#include "region_alloc.h"
#include "ra_hooks.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

/* ===================================================================== */
/* Framework                                                              */
/* ===================================================================== */

enum { R_PASS = 0, R_FAIL = 1, R_SKIP = 2 };
static const char* RESULT_NAME[] = {"PASS", "FAIL", "SKIP"};

static char g_msg[1024];
static uint64_t g_seed = 0x5EED1234ABCDULL;

#define FAILF(...) do { snprintf(g_msg, sizeof g_msg, __VA_ARGS__); return R_FAIL; } while (0)
#define CHECK(c, ...) do { if (!(c)) FAILF(__VA_ARGS__); } while (0)
#define SKIPF(...) do { snprintf(g_msg, sizeof g_msg, __VA_ARGS__); return R_SKIP; } while (0)
#define TRY(expr) do { int rc_ = (expr); if (rc_ != R_PASS) return rc_; } while (0)

#define KiB ((uint64_t)1 << 10)
#define MiB ((uint64_t)1 << 20)

/* xorshift64* */
static uint64_t rng_next(uint64_t* s) {
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_range(uint64_t* s, uint64_t lo, uint64_t hi) {  /* inclusive */
    return lo + rng_next(s) % (hi - lo + 1);
}
static size_t rng_align(uint64_t* s, unsigned max_log2) {
    return (size_t)1 << rng_range(s, 0, max_log2);
}

static int is_aligned(const void* p, size_t align) {
    if (align == 0) align = 1;
    return ((uintptr_t)p & (align - 1)) == 0;
}

static ra_region_t* make_region(uint64_t cap, uint64_t maxcap, uint32_t flags, uint32_t epochs) {
    ra_config_t c;
    memset(&c, 0, sizeof c);
    c.capacity = cap;
    c.max_capacity = maxcap;
    c.flags = flags;
    c.epochs = epochs;
    return ra_create(&c);
}

static ra_stats_t stats_of(ra_region_t* r) {
    ra_stats_t s;
    memset(&s, 0xA5, sizeof s);       /* catch fields that are not written */
    ra_get_stats(r, &s);
    return s;
}

/* Invariants that hold for every region at every point. */
static int check_stats_invariants(const ra_stats_t* s, int freed_any, const char* where) {
    CHECK(s->reserved[0] == 0 && s->reserved[1] == 0,
          "%s: ra_stats_t.reserved[] not set to 0", where);
    CHECK(s->peak_bytes_used >= s->bytes_used,
          "%s: peak_bytes_used (%llu) < bytes_used (%llu)", where,
          (unsigned long long)s->peak_bytes_used, (unsigned long long)s->bytes_used);
    CHECK(s->bytes_reserved >= s->bytes_used,
          "%s: bytes_reserved (%llu) < bytes_used (%llu)", where,
          (unsigned long long)s->bytes_reserved, (unsigned long long)s->bytes_used);
    if (!freed_any)
        CHECK(s->bytes_used >= s->bytes_requested,
              "%s: bytes_used (%llu) < bytes_requested (%llu) with no ra_free calls", where,
              (unsigned long long)s->bytes_used, (unsigned long long)s->bytes_requested);
    return R_PASS;
}

/* ---- block tracking --------------------------------------------------- */

typedef struct {
    uint8_t* p;
    uint64_t size;
    uint64_t seq;
    uint32_t id;
    uint32_t epoch;
    uint8_t  live;
} blk_t;

typedef struct {
    blk_t* v;
    size_t n, cap;
} blist_t;

static void bl_init(blist_t* b, size_t cap) {
    b->v = (blk_t*)calloc(cap ? cap : 1, sizeof(blk_t));
    b->n = 0;
    b->cap = cap ? cap : 1;
}
static void bl_free(blist_t* b) { free(b->v); b->v = NULL; b->n = b->cap = 0; }
static blk_t* bl_push(blist_t* b) {
    if (b->n == b->cap) {
        b->cap *= 2;
        b->v = (blk_t*)realloc(b->v, b->cap * sizeof(blk_t));
    }
    blk_t* x = &b->v[b->n++];
    memset(x, 0, sizeof *x);
    return x;
}

static inline uint8_t pat(uint32_t id, uint64_t i) {
    return (uint8_t)((id * 0x9Du) ^ (uint32_t)(i * 0x3Bu) ^ (uint32_t)(i >> 8) ^ 0x5Au);
}
static void fill(blk_t* b) {
    for (uint64_t i = 0; i < b->size; i++) b->p[i] = pat(b->id, i);
}
static int verify_blk(const blk_t* b) {
    for (uint64_t i = 0; i < b->size; i++)
        if (b->p[i] != pat(b->id, i))
            FAILF("data corruption: block #%u (%p, size %llu) differs at byte %llu",
                  b->id, (void*)b->p, (unsigned long long)b->size, (unsigned long long)i);
    return R_PASS;
}
static int verify_live(const blist_t* b) {
    for (size_t i = 0; i < b->n; i++)
        if (b->v[i].live) TRY(verify_blk(&b->v[i]));
    return R_PASS;
}

static int cmp_blk_ptr(const void* a, const void* b) {
    const blk_t* x = *(const blk_t* const*)a;
    const blk_t* y = *(const blk_t* const*)b;
    return (x->p > y->p) - (x->p < y->p);
}
static int check_no_overlap(const blist_t* b) {
    size_t n = 0;
    const blk_t** v = (const blk_t**)malloc((b->n ? b->n : 1) * sizeof *v);
    for (size_t i = 0; i < b->n; i++)
        if (b->v[i].live && b->v[i].size) v[n++] = &b->v[i];
    qsort(v, n, sizeof *v, cmp_blk_ptr);
    for (size_t i = 1; i < n; i++) {
        if (v[i - 1]->p + v[i - 1]->size > v[i]->p) {
            snprintf(g_msg, sizeof g_msg,
                     "overlap: block #%u [%p, +%llu) overlaps block #%u at %p",
                     v[i - 1]->id, (void*)v[i - 1]->p, (unsigned long long)v[i - 1]->size,
                     v[i]->id, (void*)v[i]->p);
            free(v);
            return R_FAIL;
        }
    }
    free(v);
    return R_PASS;
}

static uint32_t g_next_id = 1;

/* Allocate, check alignment, record and fill. NULL result is a failure. */
static int alloc_track(ra_region_t* r, blist_t* bl, size_t size, size_t align,
                       int use_ex, uint32_t hint, uint32_t group, blk_t** out) {
    void* p;
    if (use_ex) {
        ra_request_t q = {size, align, hint, group};
        p = ra_alloc_ex(r, &q);
    } else {
        p = ra_alloc(r, size, align);
    }
    CHECK(p != NULL, "%s(size=%zu, align=%zu, hint=%u, group=%u) returned NULL",
          use_ex ? "ra_alloc_ex" : "ra_alloc", size, align, hint, group);
    CHECK(is_aligned(p, align), "%s(size=%zu, align=%zu) returned misaligned %p",
          use_ex ? "ra_alloc_ex" : "ra_alloc", size, align, p);
    blk_t* b = bl_push(bl);
    b->p = (uint8_t*)p;
    b->size = size;
    b->id = g_next_id++;
    b->live = 1;
    fill(b);
    if (out) *out = b;
    return R_PASS;
}

/* ===================================================================== */
/* Tests                                                                  */
/* ===================================================================== */

/* T01 ---------------------------------------------------------------- */
static int t_identity(void) {
    CHECK(ra_api_version() == RA_API_VERSION, "ra_api_version() = %u, expected %u",
          ra_api_version(), RA_API_VERSION);
    const char* n = ra_name();
    CHECK(n != NULL, "ra_name() returned NULL");
    size_t len = strlen(n);
    CHECK(len >= 1 && len <= 32, "ra_name() length %zu not in 1..32", len);
    for (size_t i = 0; i < len; i++) {
        char c = n[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-';
        CHECK(ok, "ra_name() contains invalid character 0x%02x", (unsigned char)c);
    }
    CHECK(strcmp(n, ra_name()) == 0, "ra_name() not stable across calls");
    uint32_t caps = ra_capabilities();
    CHECK((caps & ~RA_CAP_ALL_V1) == 0, "ra_capabilities() sets undefined bits 0x%x",
          caps & ~RA_CAP_ALL_V1);
    CHECK(caps == ra_capabilities(), "ra_capabilities() not stable across calls");
    snprintf(g_msg, sizeof g_msg, "name=%s caps=0x%02x", n, caps);
    return R_PASS;
}

/* T02 ---------------------------------------------------------------- */
static int t_lifecycle(void) {
    ra_region_t* r = ra_create(NULL);
    CHECK(r, "ra_create(NULL) returned NULL");
    CHECK(ra_alloc(r, 64, 8), "allocation from ra_create(NULL) region failed");
    ra_destroy(r);

    ra_config_t c;
    memset(&c, 0, sizeof c);
    r = ra_create(&c);
    CHECK(r, "ra_create(all-zero config) returned NULL");
    CHECK(ra_alloc(r, 64, 8), "allocation from all-zero-config region failed");
    ra_destroy(r);

    r = make_region(1 * MiB, 512 * KiB, 0, 0);
    CHECK(r == NULL, "ra_create must fail when 0 < max_capacity < capacity");

    r = make_region(1 * MiB, 1 * MiB, 0, 0);
    CHECK(r, "ra_create(capacity == max_capacity) returned NULL");
    ra_destroy(r);

    r = make_region(1, 0, 0, 0);
    CHECK(r, "ra_create(capacity = 1) returned NULL");
    CHECK(ra_alloc(r, 100 * KiB, 16), "growth beyond a 1-byte capacity failed");
    ra_destroy(r);

    memset(&c, 0, sizeof c);
    c.capacity = 1 * MiB;
    c.flags = RA_CFG_HUGEPAGES | RA_CFG_PREFAULT | RA_CFG_MLOCK | 0xF0000000u;
    r = ra_create(&c);
    CHECK(r, "ra_create must succeed with every flag and unknown flag bits");
    ra_warmup(r);
    CHECK(ra_alloc(r, 4096, 4096), "allocation failed with all flags set");
    ra_destroy(r);

    ra_destroy(NULL);

    /* warmup: idempotent, keeps data and accounting */
    r = make_region(1 * MiB, 0, RA_CFG_PREFAULT, 0);
    CHECK(r, "ra_create failed");
    blist_t bl; bl_init(&bl, 64);
    for (int i = 0; i < 50; i++) TRY(alloc_track(r, &bl, 100 + i, 8, 0, 0, 0, NULL));
    ra_stats_t s1 = stats_of(r);
    ra_warmup(r);
    ra_warmup(r);
    ra_stats_t s2 = stats_of(r);
    CHECK(s1.bytes_requested == s2.bytes_requested && s1.bytes_used == s2.bytes_used &&
          s1.peak_bytes_used == s2.peak_bytes_used,
          "ra_warmup changed bytes_requested/bytes_used/peak_bytes_used");
    TRY(verify_live(&bl));
    TRY(check_stats_invariants(&s2, 0, "after warmup"));
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T03 ---------------------------------------------------------------- */
static int t_alignment(void) {
    static const size_t sizes[] = {1, 2, 3, 7, 8, 13, 16, 31, 64, 100, 255, 1000, 4095, 4096, 5000, 70000};
    ra_region_t* r = make_region(1 * MiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t bl; bl_init(&bl, 4096);
    for (size_t align = 0; align <= RA_MAX_ALIGN; align = align ? align * 2 : 1) {
        for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
            TRY(alloc_track(r, &bl, sizes[i], align, 0, 0, 0, NULL));
            for (uint32_t h = 0; h <= 2; h++)
                TRY(alloc_track(r, &bl, sizes[i], align, 1, h, h * 3, NULL));
        }
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    ra_stats_t s = stats_of(r);
    TRY(check_stats_invariants(&s, 0, "after alignment sweep"));
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T04 ---------------------------------------------------------------- */
static int t_invalid_args(void) {
    static const size_t bad_align[] = {3, 5, 6, 12, 24, 48, 100, 4097, 8192, 65536,
                                       (size_t)1 << 40, SIZE_MAX};
    static const size_t huge_size[] = {SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - 4095, SIZE_MAX / 2,
                                       (size_t)1 << 62, (size_t)1 << 50};
    ra_region_t* r = make_region(1 * MiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    ra_stats_t s0 = stats_of(r);

    for (size_t i = 0; i < sizeof bad_align / sizeof *bad_align; i++) {
        CHECK(ra_alloc(r, 16, bad_align[i]) == NULL,
              "ra_alloc(16, align=%zu) must return NULL for an invalid alignment", bad_align[i]);
        ra_request_t q = {16, bad_align[i], RA_HINT_NONE, 0};
        CHECK(ra_alloc_ex(r, &q) == NULL,
              "ra_alloc_ex(16, align=%zu) must return NULL for an invalid alignment", bad_align[i]);
    }
    static const size_t aligns[] = {1, 8, 4096};
    for (size_t i = 0; i < sizeof huge_size / sizeof *huge_size; i++) {
        for (size_t j = 0; j < 3; j++) {
            CHECK(ra_alloc(r, huge_size[i], aligns[j]) == NULL,
                  "ra_alloc(size=%zu, align=%zu) must return NULL (size overflow/impossible)",
                  huge_size[i], aligns[j]);
            ra_request_t q = {huge_size[i], aligns[j], RA_HINT_HOT, 1};
            CHECK(ra_alloc_ex(r, &q) == NULL,
                  "ra_alloc_ex(size=%zu, align=%zu) must return NULL", huge_size[i], aligns[j]);
        }
    }
    ra_stats_t s1 = stats_of(r);
    CHECK(s1.bytes_requested == s0.bytes_requested,
          "failed allocations changed bytes_requested (%llu -> %llu)",
          (unsigned long long)s0.bytes_requested, (unsigned long long)s1.bytes_requested);
    CHECK(s1.bytes_used == s0.bytes_used, "failed allocations changed bytes_used");

    blist_t bl; bl_init(&bl, 16);
    TRY(alloc_track(r, &bl, 128, 16, 0, 0, 0, NULL));
    TRY(verify_live(&bl));
    bl_free(&bl);
    ra_destroy(r);

    r = make_region(1 * MiB, 1 * MiB, 0, 0);
    CHECK(r, "ra_create failed");
    CHECK(ra_alloc(r, 2 * MiB, 8) == NULL, "request larger than max_capacity must return NULL");
    CHECK(ra_alloc(r, 64, 8) != NULL, "region unusable after a rejected request");
    ra_destroy(r);
    return R_PASS;
}

/* T05 ---------------------------------------------------------------- */
static int t_zero_size(void) {
    ra_region_t* r = make_region(1 * MiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t bl; bl_init(&bl, 64);
    for (size_t a = 0; a <= RA_MAX_ALIGN; a = a ? a * 2 : 1) {
        ra_stats_t s0 = stats_of(r);
        void* p = ra_alloc(r, 0, a);
        CHECK(p != NULL, "ra_alloc(0, align=%zu) returned NULL", a);
        CHECK(is_aligned(p, a), "ra_alloc(0, align=%zu) misaligned", a);
        ra_request_t q = {0, a, RA_HINT_COLD, 2};
        void* p2 = ra_alloc_ex(r, &q);
        CHECK(p2 != NULL && is_aligned(p2, a), "ra_alloc_ex(0, align=%zu) NULL or misaligned", a);
        ra_stats_t s1 = stats_of(r);
        CHECK(s1.bytes_requested == s0.bytes_requested,
              "zero-size allocation changed bytes_requested");
        TRY(alloc_track(r, &bl, 24, 8, 0, 0, 0, NULL));
    }
    TRY(verify_live(&bl));
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T06 ---------------------------------------------------------------- */
static int t_integrity_overlap(void) {
    uint64_t rs = g_seed ^ 0x06;
    ra_region_t* r = make_region(256 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    const int N = 100000;
    blist_t bl; bl_init(&bl, N);
    for (int i = 0; i < N; i++) {
        uint64_t k = rng_range(&rs, 0, 99);
        size_t size = k < 70 ? rng_range(&rs, 1, 128)
                    : k < 98 ? rng_range(&rs, 129, 4096)
                             : rng_range(&rs, 4097, 65536);
        size_t align = rng_range(&rs, 0, 49) == 0 ? rng_align(&rs, 12) : rng_align(&rs, 6);
        TRY(alloc_track(r, &bl, size, align, 0, 0, 0, NULL));
        if ((i + 1) % 20000 == 0) TRY(verify_live(&bl));
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    ra_stats_t s = stats_of(r);
    TRY(check_stats_invariants(&s, 0, "after 100k allocations"));
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T07 ---------------------------------------------------------------- */
static int t_growth_large(void) {
    uint64_t rs = g_seed ^ 0x07;
    ra_region_t* r = make_region(64 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t bl; bl_init(&bl, 1 << 16);
    uint64_t total = 0;
    while (total < 32 * MiB) {
        size_t size = rng_range(&rs, 64, 1024);
        TRY(alloc_track(r, &bl, size, 16, 0, 0, 0, NULL));
        total += size;
    }
    TRY(alloc_track(r, &bl, 8 * MiB, 4096, 0, 0, 0, NULL));     /* larger than a chunk */
    TRY(alloc_track(r, &bl, 48 * MiB, 64, 0, 0, 0, NULL));
    TRY(alloc_track(r, &bl, 3 * MiB, 8, 1, RA_HINT_HOT, 0, NULL));
    TRY(alloc_track(r, &bl, 3 * MiB, 8, 1, RA_HINT_COLD, 9, NULL));
    for (int i = 0; i < 1000; i++) TRY(alloc_track(r, &bl, 48, 8, 0, 0, 0, NULL));
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    ra_stats_t s = stats_of(r);
    TRY(check_stats_invariants(&s, 0, "after growth"));
    CHECK(s.chunk_count >= 1, "chunk_count is 0 while memory is in use");
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T08 ---------------------------------------------------------------- */
static int fill_to_limit(ra_region_t* r, uint64_t maxcap, uint64_t* rs, int mixed, const char* what) {
    blist_t bl; bl_init(&bl, 1 << 14);
    int got_null = 0;
    for (int i = 0; i < 1000000; i++) {
        size_t size = mixed ? rng_range(rs, 1, 4096) : 64;
        size_t align = mixed ? rng_align(rs, 4) : 8;
        uint32_t hint = mixed ? (uint32_t)rng_range(rs, 0, 2) : 0;
        ra_stats_t before = stats_of(r);
        ra_request_t q = {size, align, hint, 0};
        void* p = mixed ? ra_alloc_ex(r, &q) : ra_alloc(r, size, align);
        ra_stats_t after = stats_of(r);
        CHECK(after.bytes_used <= maxcap, "%s: bytes_used %llu exceeds max_capacity %llu", what,
              (unsigned long long)after.bytes_used, (unsigned long long)maxcap);
        if (!p) {
            CHECK(before.bytes_used * 10 >= maxcap * 9,
                  "%s: NULL for a %zu-byte request at bytes_used=%llu (< 90%% of max_capacity %llu)",
                  what, size, (unsigned long long)before.bytes_used, (unsigned long long)maxcap);
            got_null = 1;
            break;
        }
        CHECK(is_aligned(p, align), "%s: misaligned pointer", what);
        blk_t* b = bl_push(&bl);
        b->p = (uint8_t*)p; b->size = size; b->id = g_next_id++; b->live = 1;
        fill(b);
    }
    CHECK(got_null, "%s: never returned NULL although max_capacity was reached", what);
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    /* further requests: NULL or valid, never above the limit */
    for (int i = 0; i < 100; i++) {
        size_t size = (size_t)1 << rng_range(rs, 0, 21);
        (void)ra_alloc(r, size, 8);
        ra_stats_t s = stats_of(r);
        CHECK(s.bytes_used <= maxcap, "%s: bytes_used exceeds max_capacity after extra requests", what);
    }
    TRY(verify_live(&bl));
    bl_free(&bl);
    return R_PASS;
}

static int t_max_capacity(void) {
    uint64_t rs = g_seed ^ 0x08;
    ra_region_t* r = make_region(1 * MiB, 1 * MiB, 0, 0);
    CHECK(r, "ra_create failed");
    TRY(fill_to_limit(r, 1 * MiB, &rs, 0, "cap=max=1MiB, 64B"));
    ra_reset(r);
    ra_stats_t s = stats_of(r);
    CHECK(s.bytes_used == 0 && s.bytes_requested == 0, "reset did not clear bytes_used/requested");
    TRY(fill_to_limit(r, 1 * MiB, &rs, 0, "after reset"));
    ra_destroy(r);

    r = make_region(1 * MiB, 4 * MiB, 0, 0);
    CHECK(r, "ra_create failed");
    TRY(fill_to_limit(r, 4 * MiB, &rs, 0, "cap=1MiB max=4MiB, 64B"));
    ra_destroy(r);

    r = make_region(1 * MiB, 4 * MiB, 0, 0);
    CHECK(r, "ra_create failed");
    TRY(fill_to_limit(r, 4 * MiB, &rs, 1, "cap=1MiB max=4MiB, mixed sizes and hints"));
    ra_destroy(r);
    return R_PASS;
}

/* T09 ---------------------------------------------------------------- */
static int same_accounting(const ra_stats_t* a, const ra_stats_t* b) {
    return a->bytes_requested == b->bytes_requested && a->bytes_used == b->bytes_used;
}

static int t_markers_basic(void) {
    uint64_t rs = g_seed ^ 0x09;
    ra_region_t* r = make_region(64 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t A, B, C; bl_init(&A, 256); bl_init(&B, 256); bl_init(&C, 256);

    for (int i = 0; i < 100; i++) TRY(alloc_track(r, &A, rng_range(&rs, 1, 300), 8, 0, 0, 0, NULL));
    ra_stats_t s0 = stats_of(r);
    ra_marker_t m1 = ra_mark(r);
    for (int i = 0; i < 200; i++) TRY(alloc_track(r, &B, rng_range(&rs, 1, 2000), 16, 0, 0, 0, NULL));
    ra_stats_t s1 = stats_of(r);
    ra_marker_t m2 = ra_mark(r);
    for (int i = 0; i < 200; i++) TRY(alloc_track(r, &C, rng_range(&rs, 1, 2000), 16, 0, 0, 0, NULL));

    ra_rewind(r, m2);
    ra_stats_t t = stats_of(r);
    CHECK(same_accounting(&t, &s1), "rewind(m2): bytes_requested/used %llu/%llu, expected %llu/%llu",
          (unsigned long long)t.bytes_requested, (unsigned long long)t.bytes_used,
          (unsigned long long)s1.bytes_requested, (unsigned long long)s1.bytes_used);
    TRY(verify_live(&A));
    TRY(verify_live(&B));
    for (size_t i = 0; i < C.n; i++) C.v[i].live = 0;

    /* rewinding to the same marker twice is allowed */
    for (int i = 0; i < 50; i++) TRY(alloc_track(r, &C, 512, 8, 0, 0, 0, NULL));
    ra_rewind(r, m2);
    for (size_t i = 0; i < C.n; i++) C.v[i].live = 0;
    t = stats_of(r);
    CHECK(same_accounting(&t, &s1), "second rewind(m2) did not restore accounting");

    /* new allocations must not overlap A or B */
    blist_t all; bl_init(&all, 1024);
    for (int i = 0; i < 200; i++) TRY(alloc_track(r, &C, rng_range(&rs, 1, 2000), 16, 0, 0, 0, NULL));
    for (size_t i = 0; i < A.n; i++) *bl_push(&all) = A.v[i];
    for (size_t i = 0; i < B.n; i++) *bl_push(&all) = B.v[i];
    for (size_t i = 0; i < C.n; i++) *bl_push(&all) = C.v[i];
    TRY(check_no_overlap(&all));
    TRY(verify_live(&all));

    ra_rewind(r, m1);
    t = stats_of(r);
    CHECK(same_accounting(&t, &s0), "rewind(m1) did not restore accounting to the m1 state");
    TRY(verify_live(&A));
    ra_stats_t inv = stats_of(r);
    TRY(check_stats_invariants(&inv, 0, "after rewinds"));
    CHECK(inv.peak_bytes_used >= s1.bytes_used, "rewind lowered peak_bytes_used");

    bl_free(&A); bl_free(&B); bl_free(&C); bl_free(&all);
    ra_destroy(r);
    return R_PASS;
}

/* T10 ---------------------------------------------------------------- */
static int t_markers_nested(void) {
    uint64_t rs = g_seed ^ 0x10;
    ra_region_t* r = make_region(32 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    enum { D = RA_MAX_MARK_DEPTH };
    ra_marker_t m[D];
    ra_stats_t s[D];
    size_t start[D];
    blist_t bl; bl_init(&bl, 8192);

    for (int round = 0; round < 3; round++) {
        size_t base = bl.n;
        for (int d = 0; d < (int)D; d++) {
            s[d] = stats_of(r);
            m[d] = ra_mark(r);
            start[d] = bl.n;
            int k = (int)rng_range(&rs, 0, 40);
            for (int i = 0; i < k; i++) {
                uint32_t hint = (uint32_t)rng_range(&rs, 0, 2);
                TRY(alloc_track(r, &bl, rng_range(&rs, 1, 3000), rng_align(&rs, 7), 1, hint,
                                (uint32_t)rng_range(&rs, 0, 3), NULL));
            }
        }
        if (round == 0) {
            /* unwind one level at a time */
            for (int d = (int)D - 1; d >= 0; d--) {
                ra_rewind(r, m[d]);
                for (size_t i = start[d]; i < bl.n; i++) bl.v[i].live = 0;
                ra_stats_t t = stats_of(r);
                CHECK(same_accounting(&t, &s[d]), "nested rewind to depth %d: accounting not restored", d);
                TRY(verify_live(&bl));
            }
        } else if (round == 1) {
            /* skip levels: go straight to depth 10, then 0 */
            ra_rewind(r, m[10]);
            for (size_t i = start[10]; i < bl.n; i++) bl.v[i].live = 0;
            ra_stats_t t = stats_of(r);
            CHECK(same_accounting(&t, &s[10]), "rewind skipping levels to depth 10 failed");
            TRY(verify_live(&bl));
            TRY(check_no_overlap(&bl));
            ra_rewind(r, m[0]);
            for (size_t i = start[0]; i < bl.n; i++) bl.v[i].live = 0;
            t = stats_of(r);
            CHECK(same_accounting(&t, &s[0]), "rewind to depth 0 failed");
        } else {
            ra_rewind(r, m[0]);
            for (size_t i = start[0]; i < bl.n; i++) bl.v[i].live = 0;
        }
        (void)base;
        TRY(verify_live(&bl));
    }
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T11 ---------------------------------------------------------------- */
static int t_markers_reuse(void) {
    uint64_t rs = g_seed ^ 0x11;
    ra_region_t* r = make_region(1 * MiB, 1 * MiB, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t keep; bl_init(&keep, 64);
    for (int i = 0; i < 32; i++) TRY(alloc_track(r, &keep, 256, 8, 0, 0, 0, NULL));
    ra_stats_t s0 = stats_of(r);
    blist_t tmp; bl_init(&tmp, 128);
    for (int it = 0; it < 10000; it++) {
        ra_marker_t m = ra_mark(r);
        tmp.n = 0;
        for (int i = 0; i < 64; i++) {
            size_t size = rng_range(&rs, 16, 2048);
            void* p = ra_alloc(r, size, 16);
            CHECK(p, "iteration %d: NULL inside a mark/rewind loop (rewind does not free memory?)", it);
            if (i < 4) {
                blk_t* b = bl_push(&tmp);
                b->p = (uint8_t*)p; b->size = size; b->id = g_next_id++; b->live = 1;
                fill(b);
            }
        }
        TRY(verify_live(&tmp));
        ra_rewind(r, m);
        if (it % 1000 == 0) {
            ra_stats_t t = stats_of(r);
            CHECK(same_accounting(&t, &s0), "iteration %d: accounting drifted", it);
            TRY(verify_live(&keep));
        }
    }

    /* rewinding across chunk growth must not leak */
    ra_destroy(r);
    r = make_region(64 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    keep.n = 0;
    for (int i = 0; i < 16; i++) TRY(alloc_track(r, &keep, 1000, 8, 0, 0, 0, NULL));
    uint64_t reserved_first = 0;
    for (int it = 0; it < 300; it++) {
        ra_marker_t m = ra_mark(r);
        for (int i = 0; i < 1024; i++) CHECK(ra_alloc(r, 1024, 8), "NULL during growth");
        ra_rewind(r, m);
        ra_stats_t t = stats_of(r);
        if (it == 0) reserved_first = t.bytes_reserved;
        CHECK(t.bytes_reserved <= 2 * reserved_first,
              "bytes_reserved grows across mark/alloc/rewind cycles (%llu -> %llu): chunks leak",
              (unsigned long long)reserved_first, (unsigned long long)t.bytes_reserved);
    }
    TRY(verify_live(&keep));

    /* rewind must release hot, cold and group sub-regions too */
    ra_destroy(r);
    r = make_region(64 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    keep.n = 0;
    for (int i = 0; i < 16; i++) TRY(alloc_track(r, &keep, 500, 8, 1, (uint32_t)(i % 3), (uint32_t)i, NULL));
    reserved_first = 0;
    for (int it = 0; it < 300; it++) {
        ra_marker_t m = ra_mark(r);
        for (int i = 0; i < 600; i++) {
            ra_request_t q = {1000, 8, (uint32_t)(1 + i % 2), (uint32_t)(i % 5)};
            CHECK(ra_alloc_ex(r, &q), "NULL from ra_alloc_ex inside a mark/rewind loop");
        }
        ra_rewind(r, m);
        ra_stats_t t = stats_of(r);
        if (it == 0) reserved_first = t.bytes_reserved;
        CHECK(t.bytes_reserved <= 2 * reserved_first,
              "bytes_reserved grows across mark/alloc_ex(hot,cold)/rewind cycles (%llu -> %llu): "
              "rewind does not release hot/cold/group memory",
              (unsigned long long)reserved_first, (unsigned long long)t.bytes_reserved);
    }
    TRY(verify_live(&keep));
    bl_free(&keep); bl_free(&tmp);
    ra_destroy(r);
    return R_PASS;
}

/* T12 ---------------------------------------------------------------- */
static int t_reset(void) {
    uint64_t rs = g_seed ^ 0x12;
    ra_region_t* r = make_region(1 * MiB, 1 * MiB, 0, 0);
    CHECK(r, "ra_create failed");
    for (int it = 0; it < 1000; it++) {
        for (int i = 0; i < 200; i++)
            CHECK(ra_alloc(r, 4096, 8), "iteration %d: NULL before 800 KiB used (reset does not free?)", it);
        ra_reset(r);
        ra_stats_t s = stats_of(r);
        CHECK(s.bytes_requested == 0 && s.bytes_used == 0,
              "after reset bytes_requested=%llu bytes_used=%llu (expected 0)",
              (unsigned long long)s.bytes_requested, (unsigned long long)s.bytes_used);
        CHECK(s.peak_bytes_used >= 200 * 4096, "reset cleared peak_bytes_used");
    }
    blist_t bl; bl_init(&bl, 1024);
    for (int i = 0; i < 500; i++) TRY(alloc_track(r, &bl, rng_range(&rs, 1, 1500), 8, 0, 0, 0, NULL));
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    ra_destroy(r);

    r = make_region(64 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    uint64_t reserved_first = 0;
    for (int it = 0; it < 200; it++) {
        for (int i = 0; i < 1024; i++) CHECK(ra_alloc(r, 4000, 8), "NULL during growth");
        ra_reset(r);
        ra_stats_t s = stats_of(r);
        if (it == 0) reserved_first = s.bytes_reserved;
        CHECK(s.bytes_reserved <= 2 * reserved_first,
              "bytes_reserved grows across alloc/reset cycles (%llu -> %llu): memory is not reused",
              (unsigned long long)reserved_first, (unsigned long long)s.bytes_reserved);
    }
    bl.n = 0;
    ra_marker_t m = ra_mark(r);
    (void)m;
    for (int i = 0; i < 100; i++) TRY(alloc_track(r, &bl, 64, 8, 0, 0, 0, NULL));
    ra_reset(r);   /* reset with a pending marker */
    bl.n = 0;
    ra_marker_t m2 = ra_mark(r);
    for (int i = 0; i < 100; i++) TRY(alloc_track(r, &bl, 64, 8, 0, 0, 0, NULL));
    ra_rewind(r, m2);
    ra_stats_t s = stats_of(r);
    CHECK(s.bytes_requested == 0 && s.bytes_used == 0, "mark after reset, then rewind: accounting not zero");
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T13 ---------------------------------------------------------------- */
static int t_stats_exact(void) {
    uint64_t rs = g_seed ^ 0x13;
    ra_region_t* r = make_region(128 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    uint64_t expect = 0;
    uint64_t prev_peak = 0;
    for (int i = 0; i < 50000; i++) {
        uint64_t k = rng_range(&rs, 0, 99);
        size_t size = k < 5 ? 0 : k < 90 ? rng_range(&rs, 1, 512) : rng_range(&rs, 513, 20000);
        size_t align = rng_align(&rs, 8);
        void* p;
        if (k % 2) {
            ra_request_t q = {size, align, (uint32_t)rng_range(&rs, 0, 3), (uint32_t)rng_range(&rs, 0, 5)};
            p = ra_alloc_ex(r, &q);
        } else {
            p = ra_alloc(r, size, align);
        }
        CHECK(p, "allocation %d returned NULL", i);
        expect += size;
        if (i % 7 == 0) {
            (void)ra_alloc(r, SIZE_MAX - 16, 8);           /* failure: no accounting */
            (void)ra_alloc(r, 32, 3);
        }
        if (i % 97 == 0) {
            ra_stats_t s = stats_of(r);
            CHECK(s.bytes_requested == expect, "bytes_requested = %llu, expected exactly %llu",
                  (unsigned long long)s.bytes_requested, (unsigned long long)expect);
            TRY(check_stats_invariants(&s, 0, "stats_exact"));
            CHECK(s.peak_bytes_used >= prev_peak, "peak_bytes_used decreased");
            prev_peak = s.peak_bytes_used;
        }
    }
    ra_destroy(r);
    return R_PASS;
}

/* T14 ---------------------------------------------------------------- */
static int t_alloc_ex(void) {
    uint64_t rs = g_seed ^ 0x14;
    ra_region_t* r = make_region(256 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t bl; bl_init(&bl, 1 << 15);

    /* hint NONE + group 0 must behave like ra_alloc, including accounting */
    for (int i = 0; i < 1000; i++) {
        size_t size = rng_range(&rs, 1, 1000);
        ra_stats_t s0 = stats_of(r);
        TRY(alloc_track(r, &bl, size, 8, 1, RA_HINT_NONE, 0, NULL));
        ra_stats_t s1 = stats_of(r);
        CHECK(s1.bytes_requested - s0.bytes_requested == size,
              "ra_alloc_ex(NONE, group 0) changed bytes_requested by %llu for size %zu",
              (unsigned long long)(s1.bytes_requested - s0.bytes_requested), size);
        TRY(alloc_track(r, &bl, size, 8, 0, 0, 0, NULL));
    }
    /* unknown hint values are treated as NONE, never rejected */
    for (uint32_t h = 3; h < 10; h++) TRY(alloc_track(r, &bl, 64, 8, 1, h, 0, NULL));
    TRY(alloc_track(r, &bl, 64, 8, 1, 0xFFFFFFFFu, 0xFFFFFFFFu, NULL));

    /* mixed hints and groups with markers */
    ra_stats_t sm = stats_of(r);
    size_t mark_n = bl.n;
    ra_marker_t m = ra_mark(r);
    for (int i = 0; i < 20000; i++) {
        uint32_t hint = (uint32_t)rng_range(&rs, 0, 2);
        uint32_t group = (uint32_t)rng_range(&rs, 0, 20);
        TRY(alloc_track(r, &bl, rng_range(&rs, 1, 2048), rng_align(&rs, 7), 1, hint, group, NULL));
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    ra_rewind(r, m);
    for (size_t i = mark_n; i < bl.n; i++) bl.v[i].live = 0;
    ra_stats_t t = stats_of(r);
    CHECK(same_accounting(&t, &sm), "rewind did not restore accounting across hot/cold/group allocations");
    for (int i = 0; i < 20000; i++) {
        uint32_t hint = (uint32_t)rng_range(&rs, 0, 2);
        TRY(alloc_track(r, &bl, rng_range(&rs, 1, 2048), 8, 1, hint, (uint32_t)rng_range(&rs, 0, 20), NULL));
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    ra_reset(r);
    t = stats_of(r);
    CHECK(t.bytes_requested == 0 && t.bytes_used == 0, "reset left accounting in hot/cold/group sub-regions");
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T15 ---------------------------------------------------------------- */
static int t_free(void) {
    uint64_t rs = g_seed ^ 0x15;
    ra_region_t* r = make_region(1 * MiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    ra_free(r, NULL, 64);    /* must be harmless */
    blist_t bl; bl_init(&bl, 8192);
    for (int i = 0; i < 4000; i++) TRY(alloc_track(r, &bl, rng_range(&rs, 1, 4096), rng_align(&rs, 6), 0, 0, 0, NULL));
    for (size_t i = 0; i < bl.n; i += 2) {
        ra_free(r, bl.v[i].p, bl.v[i].size);
        bl.v[i].live = 0;
    }
    TRY(verify_live(&bl));      /* freeing must not touch other blocks */

    if (!(ra_capabilities() & RA_CAP_FREE)) {
        ra_destroy(r);
        bl_free(&bl);
        snprintf(g_msg, sizeof g_msg, "RA_CAP_FREE not claimed: checked ra_free is harmless only");
        return R_PASS;
    }

    /* reuse: free K blocks of one size, allocate K again; bytes_used must not grow >10% */
    static const size_t sizes[] = {16, 24, 64, 100, 256, 1000};
    for (size_t si = 0; si < sizeof sizes / sizeof *sizes; si++) {
        size_t sz = sizes[si];
        const int K = 512;
        blk_t* first = NULL;
        size_t base = bl.n;
        for (int i = 0; i < K; i++) TRY(alloc_track(r, &bl, sz, 8, 0, 0, 0, i ? NULL : &first));
        for (int i = 0; i < K; i++) { ra_free(r, bl.v[base + i].p, sz); bl.v[base + i].live = 0; }
        ra_stats_t s0 = stats_of(r);
        for (int i = 0; i < K; i++) TRY(alloc_track(r, &bl, sz, 8, 0, 0, 0, NULL));
        ra_stats_t s1 = stats_of(r);
        uint64_t grew = s1.bytes_used - s0.bytes_used;
        CHECK(grew * 10 <= (uint64_t)K * sz,
              "RA_CAP_FREE claimed but freed %zu-byte blocks were not reused (bytes_used grew by %llu)",
              sz, (unsigned long long)grew);
        TRY(check_stats_invariants(&s1, 1, "after free/reuse"));
        (void)first;
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));

    /* reused blocks must honour the new request's alignment */
    for (int i = 0; i < 2000; i++) {
        size_t sz = rng_range(&rs, 1, 512);
        blk_t* b = NULL;
        TRY(alloc_track(r, &bl, sz, rng_align(&rs, 3), 0, 0, 0, &b));
        ra_free(r, b->p, b->size);
        b->live = 0;
        TRY(alloc_track(r, &bl, sz, rng_align(&rs, 8), 0, 0, 0, NULL));
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T16 ---------------------------------------------------------------- */
static int t_free_rewind(void) {
    if (!(ra_capabilities() & RA_CAP_FREE)) SKIPF("RA_CAP_FREE not claimed");
    uint64_t rs = g_seed ^ 0x16;
    ra_region_t* r = make_region(256 * KiB, 0, 0, 0);
    CHECK(r, "ra_create failed");
    blist_t bl; bl_init(&bl, 1 << 15);
    for (int round = 0; round < 200; round++) {
        size_t pre = bl.n;
        for (int i = 0; i < 50; i++) TRY(alloc_track(r, &bl, rng_range(&rs, 8, 256), 8, 0, 0, 0, NULL));
        ra_marker_t m = ra_mark(r);
        size_t post = bl.n;
        for (int i = 0; i < 50; i++) TRY(alloc_track(r, &bl, rng_range(&rs, 8, 256), 8, 0, 0, 0, NULL));
        /* free some blocks from after the marker and some from before it */
        for (size_t i = post; i < bl.n; i += 2) { ra_free(r, bl.v[i].p, bl.v[i].size); bl.v[i].live = 0; }
        for (size_t i = pre; i < post; i += 5) { ra_free(r, bl.v[i].p, bl.v[i].size); bl.v[i].live = 0; }
        ra_rewind(r, m);
        for (size_t i = post; i < bl.n; i++) bl.v[i].live = 0;
        /* allocate a lot: must never hand out memory overlapping live blocks */
        for (int i = 0; i < 100; i++) TRY(alloc_track(r, &bl, rng_range(&rs, 8, 256), 8, 0, 0, 0, NULL));
        if (round % 20 == 0) { TRY(verify_live(&bl)); TRY(check_no_overlap(&bl)); }
        if (round % 50 == 49) {
            for (size_t i = 0; i < bl.n; i += 3)
                if (bl.v[i].live) { ra_free(r, bl.v[i].p, bl.v[i].size); bl.v[i].live = 0; }
            ra_reset(r);
            for (size_t i = 0; i < bl.n; i++) bl.v[i].live = 0;
            bl.n = 0;
        }
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T17 ---------------------------------------------------------------- */
static int t_epochs(void) {
    uint64_t rs = g_seed ^ 0x17;
    if (!(ra_capabilities() & RA_CAP_EPOCHS)) {
        /* without the capability, ra_epoch_advance must be a no-op */
        ra_region_t* r = make_region(1 * MiB, 0, 0, 4);
        CHECK(r, "ra_create failed");
        blist_t bl; bl_init(&bl, 256);
        for (int i = 0; i < 100; i++) TRY(alloc_track(r, &bl, 200, 8, 0, 0, 0, NULL));
        ra_stats_t s0 = stats_of(r);
        for (int i = 0; i < 10; i++) ra_epoch_advance(r);
        ra_stats_t s1 = stats_of(r);
        CHECK(same_accounting(&s0, &s1), "ra_epoch_advance changed accounting without RA_CAP_EPOCHS");
        TRY(verify_live(&bl));
        bl_free(&bl);
        ra_destroy(r);
        snprintf(g_msg, sizeof g_msg, "RA_CAP_EPOCHS not claimed: checked no-op behaviour only");
        return R_PASS;
    }

    /* epochs disabled (0 or 1): advance is a no-op */
    for (uint32_t e = 0; e <= 1; e++) {
        ra_region_t* r = make_region(1 * MiB, 0, 0, e);
        CHECK(r, "ra_create(epochs=%u) failed", e);
        blist_t bl; bl_init(&bl, 64);
        for (int i = 0; i < 50; i++) TRY(alloc_track(r, &bl, 300, 8, 0, 0, 0, NULL));
        ra_stats_t s0 = stats_of(r);
        ra_epoch_advance(r);
        ra_epoch_advance(r);
        ra_stats_t s1 = stats_of(r);
        CHECK(same_accounting(&s0, &s1), "epochs=%u: ra_epoch_advance must be a no-op", e);
        TRY(verify_live(&bl));
        bl_free(&bl);
        ra_destroy(r);
    }

    const uint32_t N = 4;
    const uint64_t per_epoch = 256 * KiB;
    ra_region_t* r = make_region(512 * KiB, 512 * KiB, 0, N);   /* limits apply per epoch slot */
    CHECK(r, "ra_create(epochs=4) failed");
    blist_t bl; bl_init(&bl, 1 << 16);
    uint64_t req[64] = {0};
    for (uint32_t e = 0; e < 60; e++) {
        size_t start = bl.n;
        uint64_t total = 0;
        while (total < per_epoch) {
            size_t sz = rng_range(&rs, 16, 2048);
            uint32_t hint = (uint32_t)rng_range(&rs, 0, 2);
            blk_t* b = NULL;
            TRY(alloc_track(r, &bl, sz, 16, 1, hint, 0, &b));
            b->epoch = e;
            total += sz;
        }
        req[e] = total;
        /* a marker inside the epoch */
        ra_stats_t sm = stats_of(r);
        ra_marker_t m = ra_mark(r);
        for (int i = 0; i < 20; i++) CHECK(ra_alloc(r, 500, 8), "epoch %u: NULL after marker", e);
        ra_rewind(r, m);
        ra_stats_t st = stats_of(r);
        CHECK(same_accounting(&st, &sm), "epoch %u: rewind inside an epoch did not restore accounting", e);

        /* blocks of the last N epochs (including this one) must be intact */
        for (size_t i = 0; i < bl.n; i++) bl.v[i].live = (bl.v[i].epoch + N > e);
        TRY(verify_live(&bl));
        TRY(check_no_overlap(&bl));
        uint64_t expect = 0;
        for (uint32_t k = (e + 1 >= N ? e + 1 - N : 0); k <= e; k++) expect += req[k];
        CHECK(st.bytes_requested == expect,
              "epoch %u: bytes_requested=%llu, expected %llu (sum over the %u live epochs)", e,
              (unsigned long long)st.bytes_requested, (unsigned long long)expect, N);
        (void)start;
        ra_epoch_advance(r);
    }
    ra_reset(r);
    ra_stats_t s = stats_of(r);
    CHECK(s.bytes_requested == 0 && s.bytes_used == 0, "reset did not clear all epochs");
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

/* T18 ---------------------------------------------------------------- */
static int t_multi_region(void) {
    uint64_t rs = g_seed ^ 0x18;
    enum { R = 8 };
    ra_region_t* r[R];
    blist_t bl[R];
    for (int i = 0; i < R; i++) {
        r[i] = make_region((uint64_t)(16 << i) * KiB, 0, (i & 1) ? RA_CFG_PREFAULT : 0,
                           (i == 5) ? 3 : 0);
        CHECK(r[i], "ra_create #%d failed", i);
        ra_warmup(r[i]);
        bl_init(&bl[i], 4096);
    }
    for (int k = 0; k < 20000; k++) {
        int i = (int)rng_range(&rs, 0, R - 1);
        if (!r[i]) continue;
        TRY(alloc_track(r[i], &bl[i], rng_range(&rs, 1, 1024), rng_align(&rs, 6),
                        (int)(k & 1), (uint32_t)rng_range(&rs, 0, 2), 0, NULL));
        if (k == 10000) {
            ra_destroy(r[3]);
            r[3] = NULL;
            for (size_t j = 0; j < bl[3].n; j++) bl[3].v[j].live = 0;
            ra_reset(r[6]);
            for (size_t j = 0; j < bl[6].n; j++) bl[6].v[j].live = 0;
        }
    }
    blist_t all; bl_init(&all, 1 << 16);
    for (int i = 0; i < R; i++) {
        TRY(verify_live(&bl[i]));
        for (size_t j = 0; j < bl[i].n; j++) *bl_push(&all) = bl[i].v[j];
    }
    TRY(check_no_overlap(&all));
    for (int i = 0; i < R; i++) { ra_destroy(r[i]); bl_free(&bl[i]); }
    bl_free(&all);
    return R_PASS;
}

/* T19 ---------------------------------------------------------------- */
typedef struct { uint64_t seed; int rc; char msg[256]; } thr_arg_t;

static void* thread_body(void* vp) {
    thr_arg_t* a = (thr_arg_t*)vp;
    uint64_t rs = a->seed;
    ra_region_t* r = make_region(64 * KiB, 0, 0, 0);
    a->rc = R_PASS;
    if (!r) { a->rc = R_FAIL; snprintf(a->msg, sizeof a->msg, "ra_create failed in thread"); return NULL; }
    blist_t bl; bl_init(&bl, 1 << 14);
    for (int it = 0; it < 40 && a->rc == R_PASS; it++) {
        ra_marker_t m = ra_mark(r);
        size_t keep = bl.n;
        for (int i = 0; i < 2000; i++) {
            size_t size = rng_range(&rs, 1, 1500);
            size_t align = rng_align(&rs, 6);
            void* p = ra_alloc(r, size, align);
            if (!p || !is_aligned(p, align)) {
                a->rc = R_FAIL; snprintf(a->msg, sizeof a->msg, "thread: NULL or misaligned"); break;
            }
            blk_t* b = bl_push(&bl);
            b->p = (uint8_t*)p; b->size = size; b->live = 1;
            b->id = (uint32_t)(a->seed & 0xFFFF) * 100000u + (uint32_t)bl.n;
            fill(b);
        }
        for (size_t i = 0; i < bl.n && a->rc == R_PASS; i++) {
            const blk_t* b = &bl.v[i];
            if (!b->live) continue;
            for (uint64_t j = 0; j < b->size; j++)
                if (b->p[j] != pat(b->id, j)) {
                    a->rc = R_FAIL;
                    snprintf(a->msg, sizeof a->msg, "thread: data corruption (cross-region interference?)");
                    break;
                }
        }
        if (it % 2) {
            ra_rewind(r, m);
            for (size_t i = keep; i < bl.n; i++) bl.v[i].live = 0;
            bl.n = keep;
        }
        if (it % 10 == 9) { ra_reset(r); bl.n = 0; }
    }
    bl_free(&bl);
    ra_destroy(r);
    return NULL;
}

static int t_threads(void) {
    enum { T = 4 };
    pthread_t th[T];
    thr_arg_t args[T];
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < T; i++) {
            memset(&args[i], 0, sizeof args[i]);
            args[i].seed = g_seed ^ (0x1900 + (uint64_t)i * 7919 + (uint64_t)round);
            CHECK(pthread_create(&th[i], NULL, thread_body, &args[i]) == 0, "pthread_create failed");
        }
        for (int i = 0; i < T; i++) pthread_join(th[i], NULL);
        for (int i = 0; i < T; i++) CHECK(args[i].rc == R_PASS, "%s", args[i].msg);
    }
    return R_PASS;
}

/* T20 ---------------------------------------------------------------- */
typedef struct { ra_marker_t m; uint64_t seq; uint64_t epoch_req; } mk_t;

static int fuzz_run(uint64_t seed, uint32_t epochs, int ops) {
    uint64_t rs = seed;
    uint32_t caps = ra_capabilities();
    int epochs_on = (caps & RA_CAP_EPOCHS) && epochs >= 2;
    uint32_t ring = epochs_on ? epochs : 1;

    ra_region_t* r = make_region(rng_range(&rs, 1, 4) * 64 * KiB, 0,
                                 (uint32_t)rng_range(&rs, 0, 7) & (RA_CFG_PREFAULT | RA_CFG_HUGEPAGES), epochs);
    CHECK(r, "fuzz: ra_create failed");
    ra_warmup(r);
    blist_t bl; bl_init(&bl, (size_t)ops + 16);
    mk_t stack[RA_MAX_MARK_DEPTH];
    int depth = 0;
    uint64_t seq = 0, total_req = 0, epoch = 0;
    uint64_t* ereq = (uint64_t*)calloc(ring, sizeof(uint64_t));
    int freed_any = 0;

    for (int op = 0; op < ops; op++) {
        uint64_t k = rng_range(&rs, 0, 999);
        if (k < 600) {                                   /* allocate */
            uint64_t z = rng_range(&rs, 0, 99);
            size_t size = z < 3 ? 0 : z < 80 ? rng_range(&rs, 1, 256)
                        : z < 98 ? rng_range(&rs, 257, 8192) : rng_range(&rs, 8193, 262144);
            size_t align = rng_range(&rs, 0, 19) ? rng_align(&rs, 6) : rng_align(&rs, 12);
            int ex = (int)rng_range(&rs, 0, 1);
            blk_t* b = NULL;
            TRY(alloc_track(r, &bl, size, align, ex, (uint32_t)rng_range(&rs, 0, 2),
                            (uint32_t)rng_range(&rs, 0, 6), &b));
            b->seq = ++seq;
            b->epoch = (uint32_t)epoch;
            total_req += size;
            ereq[epoch % ring] += size;
        } else if (k < 700) {                            /* free */
            for (int tries = 0; tries < 16 && bl.n; tries++) {
                blk_t* b = &bl.v[rng_range(&rs, 0, bl.n - 1)];
                if (b->live && b->epoch == epoch) {
                    ra_free(r, b->p, b->size);
                    b->live = 0;
                    freed_any = 1;
                    break;
                }
            }
        } else if (k < 760) {                            /* mark */
            if (depth < (int)RA_MAX_MARK_DEPTH) {
                stack[depth].m = ra_mark(r);
                stack[depth].seq = seq;
                stack[depth].epoch_req = ereq[epoch % ring];
                depth++;
            }
        } else if (k < 820) {                            /* rewind */
            if (depth > 0) {
                int lvl = (int)rng_range(&rs, 0, (uint64_t)depth - 1);
                ra_rewind(r, stack[lvl].m);
                for (size_t i = 0; i < bl.n; i++)
                    if (bl.v[i].epoch == epoch && bl.v[i].seq > stack[lvl].seq) bl.v[i].live = 0;
                total_req -= ereq[epoch % ring] - stack[lvl].epoch_req;
                ereq[epoch % ring] = stack[lvl].epoch_req;
                depth = lvl + 1;
            }
        } else if (k < 830) {                            /* reset */
            ra_reset(r);
            for (size_t i = 0; i < bl.n; i++) bl.v[i].live = 0;
            total_req = 0;
            memset(ereq, 0, ring * sizeof(uint64_t));
            depth = 0;
        } else if (k < 860) {                            /* epoch advance */
            ra_epoch_advance(r);
            depth = 0;
            if (epochs_on) {
                epoch++;
                total_req -= ereq[epoch % ring];
                ereq[epoch % ring] = 0;
                for (size_t i = 0; i < bl.n; i++)
                    if (bl.v[i].epoch + ring <= epoch) bl.v[i].live = 0;
            }
        } else if (k < 990) {                            /* stats */
            ra_stats_t s = stats_of(r);
            CHECK(s.bytes_requested == total_req,
                  "fuzz op %d: bytes_requested=%llu, model expects %llu", op,
                  (unsigned long long)s.bytes_requested, (unsigned long long)total_req);
            TRY(check_stats_invariants(&s, freed_any, "fuzz"));
        } else {                                         /* full verification */
            TRY(verify_live(&bl));
            TRY(check_no_overlap(&bl));
        }
    }
    TRY(verify_live(&bl));
    TRY(check_no_overlap(&bl));
    free(ereq);
    bl_free(&bl);
    ra_destroy(r);
    return R_PASS;
}

static int t_fuzz(void) {
    TRY(fuzz_run(g_seed ^ 0x2001, 0, 20000));
    TRY(fuzz_run(g_seed ^ 0x2002, 0, 20000));
    TRY(fuzz_run(g_seed ^ 0x2003, 4, 20000));
    TRY(fuzz_run(g_seed ^ 0x2004, 2, 20000));
    return R_PASS;
}

/* T21 ---------------------------------------------------------------- */
static int t_hygiene(void) {
#ifndef RA_HOOKS
    SKIPF("built without ra_hooks (sanitizer build)");
#else
    uint64_t rs = g_seed ^ 0x21;
    const uint64_t cap = 8 * MiB;
    enum { MAXN = 40000 };
    static size_t sz[MAXN], al[MAXN];
    static void* ptr[MAXN];
    uint64_t budget = 0;
    int n = 0;
    while (n < MAXN) {
        sz[n] = rng_range(&rs, 1, 1024);
        al[n] = rng_align(&rs, 6);
        if (budget + sz[n] + al[n] > cap / 2) break;
        budget += sz[n] + al[n];
        n++;
    }
    ra_region_t* r = make_region(cap, 0, RA_CFG_PREFAULT, 0);
    CHECK(r, "ra_create failed");
    ra_warmup(r);
    ra_stats_t st;

    ra_hook_counters_t before = ra_hooks;
    /* ---- measured window: no malloc, no printing, no syscalls by the harness ---- */
    for (int i = 0; i < n; i++) { ptr[i] = ra_alloc(r, sz[i], al[i]); if (ptr[i]) *(volatile char*)ptr[i] = 1; }
    ra_marker_t m = ra_mark(r);
    for (int i = 0; i < 1000; i++) { ra_request_t q = {64, 8, RA_HINT_NONE, 0}; (void)ra_alloc_ex(r, &q); }
    ra_rewind(r, m);
    ra_get_stats(r, &st);
    ra_reset(r);
    for (int i = 0; i < n; i++) { ptr[i] = ra_alloc(r, sz[i], al[i]); if (ptr[i]) *(volatile char*)ptr[i] = 1; }
    ra_get_stats(r, &st);
    ra_hook_counters_t after = ra_hooks;
    /* ---- end of window ---- */

    for (int i = 0; i < n; i++) CHECK(ptr[i], "allocation %d within capacity returned NULL", i);
    uint64_t mc = after.malloc_calls - before.malloc_calls;
    uint64_t sc = after.syscalls - before.syscalls;
    CHECK(mc == 0 && sc == 0,
          "hot path made %llu malloc-family call(s) and %llu mmap-family syscall(s) "
          "while staying within capacity after ra_warmup",
          (unsigned long long)mc, (unsigned long long)sc);
    ra_destroy(r);
    snprintf(g_msg, sizeof g_msg, "%d allocations x2, 0 malloc, 0 syscalls", n);
    return R_PASS;
#endif
}

/* T22 ---------------------------------------------------------------- */
static int t_prefault(void) {
#ifdef RA_SANITIZER
    SKIPF("page-fault counts are not meaningful under sanitizers");
#else
    if (!(ra_capabilities() & RA_CAP_PREFAULT)) SKIPF("RA_CAP_PREFAULT not claimed");
    uint64_t rs = g_seed ^ 0x22;
    const uint64_t cap = 16 * MiB;
    enum { MAXN = 40000 };
    static size_t sz[MAXN];
    static void* ptr[MAXN];
    uint64_t budget = 0;
    int n = 0;
    while (n < MAXN) {
        sz[n] = rng_range(&rs, 64, 1024);
        if (budget + sz[n] + 64 > cap / 2) break;
        budget += sz[n] + 64;
        n++;
    }
    memset(ptr, 0, sizeof ptr);
    ra_region_t* r = make_region(cap, 0, RA_CFG_PREFAULT, 0);
    CHECK(r, "ra_create failed");
    ra_warmup(r);

    struct rusage u0, u1;
    getrusage(RUSAGE_SELF, &u0);
    for (int i = 0; i < n; i++) {
        ptr[i] = ra_alloc(r, sz[i], 64);
        if (ptr[i]) memset(ptr[i], 0x77, sz[i]);
    }
    getrusage(RUSAGE_SELF, &u1);
    long faults = (u1.ru_minflt - u0.ru_minflt) + (u1.ru_majflt - u0.ru_majflt);
    for (int i = 0; i < n; i++) CHECK(ptr[i], "allocation %d returned NULL", i);
    CHECK(faults <= 16,
          "RA_CAP_PREFAULT claimed but writing %llu KiB of fresh allocations caused %ld page faults "
          "(prefault must leave pages resident and writable)",
          (unsigned long long)(budget / 1024), faults);
    ra_destroy(r);
    snprintf(g_msg, sizeof g_msg, "%ld page faults over %llu KiB", faults, (unsigned long long)(budget / 1024));
    return R_PASS;
#endif
}

/* T23 ---------------------------------------------------------------- */
static int t_leaks(void) {
#ifndef RA_HOOKS
    SKIPF("built without ra_hooks (sanitizer build)");
#else
    uint64_t rs = g_seed ^ 0x23;
    int64_t map20 = 0, mal20 = 0;
    for (int it = 0; it < 300; it++) {
        uint32_t epochs = (it % 3 == 0) ? 3 : 0;
        ra_region_t* r = make_region(256 * KiB, 0, (it & 1) ? RA_CFG_PREFAULT : 0, epochs);
        CHECK(r, "ra_create failed (iteration %d)", it);
        ra_warmup(r);
        for (int i = 0; i < 2000; i++) {
            ra_request_t q = {rng_range(&rs, 1, 2048), 16, (uint32_t)rng_range(&rs, 0, 2), (uint32_t)(i % 4)};
            void* p = ra_alloc_ex(r, &q);
            CHECK(p, "allocation failed (iteration %d)", it);
            if (i % 5 == 0) ra_free(r, p, (size_t)q.size);
            if (i == 1000) ra_epoch_advance(r);
        }
        ra_marker_t m = ra_mark(r);
        CHECK(ra_alloc(r, 1 * MiB, 64), "large allocation failed");
        ra_rewind(r, m);
        ra_destroy(r);
        if (it == 20) { map20 = ra_hooks.mapped_live; mal20 = ra_hooks.malloc_live; }
    }
    int64_t dmap = ra_hooks.mapped_live - map20;
    int64_t dmal = ra_hooks.malloc_live - mal20;
    CHECK(dmap <= 0, "mapped memory grew by %lld bytes over 280 create/destroy cycles (leak)", (long long)dmap);
    CHECK(dmal <= 0, "%lld heap blocks leaked over 280 create/destroy cycles", (long long)dmal);
    return R_PASS;
#endif
}

/* ===================================================================== */
/* Runner                                                                 */
/* ===================================================================== */

typedef struct {
    const char* id;
    const char* name;
    int (*fn)(void);
    unsigned timeout_s;
} test_t;

static const test_t TESTS[] = {
    {"T01", "identity",          t_identity,          10},
    {"T02", "lifecycle",         t_lifecycle,         30},
    {"T03", "alignment",         t_alignment,         30},
    {"T04", "invalid_args",      t_invalid_args,      30},
    {"T05", "zero_size",         t_zero_size,         30},
    {"T06", "integrity_overlap", t_integrity_overlap, 120},
    {"T07", "growth_large",      t_growth_large,      120},
    {"T08", "max_capacity",      t_max_capacity,      120},
    {"T09", "markers_basic",     t_markers_basic,     30},
    {"T10", "markers_nested",    t_markers_nested,    60},
    {"T11", "markers_reuse",     t_markers_reuse,     120},
    {"T12", "reset",             t_reset,             120},
    {"T13", "stats_exact",       t_stats_exact,       120},
    {"T14", "alloc_ex",          t_alloc_ex,          120},
    {"T15", "free",              t_free,              60},
    {"T16", "free_rewind",       t_free_rewind,       60},
    {"T17", "epochs",            t_epochs,            120},
    {"T18", "multi_region",      t_multi_region,      60},
    {"T19", "threads",           t_threads,           120},
    {"T20", "fuzz",              t_fuzz,              300},
    {"T21", "hygiene",           t_hygiene,           60},
    {"T22", "prefault",          t_prefault,          60},
    {"T23", "leaks",             t_leaks,             120},
};
#define NTESTS (sizeof TESTS / sizeof *TESTS)

static int run_forked(const test_t* t, char* msg, size_t msgsz) {
    int fds[2];
    if (pipe(fds) != 0) { snprintf(msg, msgsz, "pipe failed"); return R_FAIL; }
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) { snprintf(msg, msgsz, "fork failed"); return R_FAIL; }
    if (pid == 0) {
        close(fds[0]);
        alarm(t->timeout_s);
        g_msg[0] = 0;
        int rc = t->fn();
        char buf[sizeof g_msg + sizeof(int)];
        memcpy(buf, &rc, sizeof rc);
        memcpy(buf + sizeof rc, g_msg, sizeof g_msg);
        ssize_t w = write(fds[1], buf, sizeof buf);
        (void)w;
        _exit(0);
    }
    close(fds[1]);
    char buf[sizeof g_msg + sizeof(int)];
    size_t got = 0;
    for (;;) {
        ssize_t k = read(fds[0], buf + got, sizeof buf - got);
        if (k > 0) { got += (size_t)k; if (got == sizeof buf) break; continue; }
        if (k < 0 && errno == EINTR) continue;
        break;
    }
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (got == sizeof buf) {
        int rc;
        memcpy(&rc, buf, sizeof rc);
        snprintf(msg, msgsz, "%s", buf + sizeof rc);
        return rc;
    }
    if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        if (sig == SIGALRM) snprintf(msg, msgsz, "timeout after %u s", t->timeout_s);
        else snprintf(msg, msgsz, "crashed with signal %d (%s)", sig, strsignal(sig));
    } else {
        snprintf(msg, msgsz, "exited with status %d before reporting", WEXITSTATUS(status));
    }
    return R_FAIL;
}

static void csv_field(FILE* f, const char* s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"') fputc('"', f);
        fputc(*s == '\n' ? ' ' : *s, f);
    }
    fputc('"', f);
}

int main(int argc, char** argv) {
    const char* csv = NULL;
    const char* only = NULL;
    const char* team = NULL;
    const char* build = "default";
    int nofork = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--csv") && i + 1 < argc) csv = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "--team") && i + 1 < argc) team = argv[++i];
        else if (!strcmp(argv[i], "--build") && i + 1 < argc) build = argv[++i];
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) g_seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--no-fork")) nofork = 1;
        else if (!strcmp(argv[i], "--list")) {
            for (size_t k = 0; k < NTESTS; k++) printf("%s %s\n", TESTS[k].id, TESTS[k].name);
            return 0;
        } else {
            fprintf(stderr, "usage: %s [--team NAME] [--build LABEL] [--csv FILE] [--only T01,T02] "
                            "[--seed N] [--no-fork] [--list]\n", argv[0]);
            return 2;
        }
    }
    if (!team) team = ra_name() ? ra_name() : "unknown";

    FILE* out = NULL;
    if (csv) {
        int exists = access(csv, F_OK) == 0;
        out = fopen(csv, "a");
        if (!out) { perror(csv); return 2; }
        if (!exists) fprintf(out, "team,build,test_id,test_name,result,message\n");
    }

    printf("region_alloc conformance tests  team=%s build=%s api=%u caps=0x%02x seed=0x%llx\n",
           team, build, ra_api_version(), ra_capabilities(), (unsigned long long)g_seed);
    int counts[3] = {0, 0, 0};
    for (size_t k = 0; k < NTESTS; k++) {
        const test_t* t = &TESTS[k];
        if (only && !strstr(only, t->id)) continue;
        char msg[sizeof g_msg];
        struct timeval a, b;
        gettimeofday(&a, NULL);
        int rc;
        if (nofork) { g_msg[0] = 0; rc = t->fn(); snprintf(msg, sizeof msg, "%s", g_msg); }
        else rc = run_forked(t, msg, sizeof msg);
        gettimeofday(&b, NULL);
        double secs = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_usec - a.tv_usec) / 1e6;
        if (rc < 0 || rc > 2) rc = R_FAIL;
        counts[rc]++;
        printf("[%s] %s %-18s %6.2fs  %s\n", RESULT_NAME[rc], t->id, t->name, secs, msg);
        fflush(stdout);
        if (out) {
            csv_field(out, team); fputc(',', out);
            csv_field(out, build); fputc(',', out);
            fprintf(out, "%s,%s,%s,", t->id, t->name, RESULT_NAME[rc]);
            csv_field(out, msg);
            fputc('\n', out);
        }
    }
    printf("summary: %d passed, %d failed, %d skipped\n", counts[R_PASS], counts[R_FAIL], counts[R_SKIP]);
    if (out) fclose(out);
    return counts[R_FAIL] ? 1 : 0;
}
