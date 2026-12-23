/*
 * region_alloc.h  -  Region allocator common API, version 1.
 *
 * DO NOT MODIFY. The evaluation harness compiles every submission against
 * its own copy of this file; any local edits are ignored.
 *
 * The full contract (semantics, error cases, what the harness checks) is in
 * API_SPEC.md. Where this header and API_SPEC.md disagree, API_SPEC.md wins.
 */
#ifndef REGION_ALLOC_H
#define REGION_ALLOC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RA_API_VERSION 1u

/* Largest alignment a submission must support. Larger values return NULL. */
#define RA_MAX_ALIGN 4096u

/* Deepest marker nesting the harness will ever use. */
#define RA_MAX_MARK_DEPTH 64u

/* ---- Capability bits, returned by ra_capabilities() ------------------- */
#define RA_CAP_FREE      (1u << 0)  /* ra_free makes blocks reusable         */
#define RA_CAP_HINTS     (1u << 1)  /* hot/cold hints change placement       */
#define RA_CAP_GROUPS    (1u << 2)  /* co-location groups change placement   */
#define RA_CAP_EPOCHS    (1u << 3)  /* epoch rotation (ra_epoch_advance)     */
#define RA_CAP_HUGEPAGES (1u << 4)  /* honours RA_CFG_HUGEPAGES              */
#define RA_CAP_PREFAULT  (1u << 5)  /* honours RA_CFG_PREFAULT               */
#define RA_CAP_ALL_V1    (0x3Fu)    /* every bit defined in version 1        */

/* ---- Configuration flags, ra_config_t.flags --------------------------- */
#define RA_CFG_HUGEPAGES (1u << 0)  /* back memory with huge pages if possible */
#define RA_CFG_PREFAULT  (1u << 1)  /* make all initial memory resident and
                                       writable by the end of ra_warmup      */
#define RA_CFG_MLOCK     (1u << 2)  /* try to lock memory (failure ignored)  */

/* ---- Placement hints, ra_request_t.hint ------------------------------- */
#define RA_HINT_NONE 0u
#define RA_HINT_HOT  1u
#define RA_HINT_COLD 2u

/* Opaque region handle; each submission defines struct ra_region. */
typedef struct ra_region ra_region_t;

/* Opaque marker. Contents are implementation-defined. Implementations that
   need more than 128 bytes of state may keep it inside the region and store
   a reference here. Passed and returned by value. */
typedef struct {
    uint64_t opaque[16];
} ra_marker_t;

/* All fields are fixed-width; there is no implicit padding. */
typedef struct {
    uint64_t capacity;      /* bytes usable by ra_alloc without growth;
                               0 = implementation default                  */
    uint64_t max_capacity;  /* upper bound on bytes_used; 0 = unbounded.
                               Non-zero and < capacity => ra_create fails  */
    uint32_t flags;         /* RA_CFG_* ; unknown bits are ignored         */
    uint32_t epochs;        /* epoch ring size; 0 or 1 = epochs disabled   */
    uint32_t reserved0;     /* must be 0                                   */
    uint32_t reserved1;     /* must be 0                                   */
    uint64_t reserved[4];   /* must be 0                                   */
} ra_config_t;              /* 64 bytes */

typedef struct {
    uint64_t size;          /* bytes requested                             */
    uint64_t align;         /* 0 or a power of two <= RA_MAX_ALIGN         */
    uint32_t hint;          /* RA_HINT_* ; unknown values = RA_HINT_NONE   */
    uint32_t group;         /* 0 = no group                                */
} ra_request_t;             /* 24 bytes */

typedef struct {
    uint64_t bytes_requested;  /* sum of sizes of successful allocations in
                                  live memory (see API_SPEC.md 4.6)        */
    uint64_t bytes_used;       /* bytes consumed incl. alignment padding and
                                  abandoned chunk tails                   */
    uint64_t bytes_reserved;   /* address space currently mapped by the
                                  region, including metadata              */
    uint64_t peak_bytes_used;  /* max bytes_used since ra_create          */
    uint64_t slow_path_count;  /* allocations that left the fast path,
                                  since ra_create                         */
    uint64_t chunk_count;      /* memory chunks currently held            */
    uint64_t reserved[2];      /* set to 0                                */
} ra_stats_t;                  /* 64 bytes */

/* ---- Identity ---------------------------------------------------------- */
const char*  ra_name(void);          /* static, non-NULL, 1-32 chars [A-Za-z0-9_-] */
uint32_t     ra_api_version(void);   /* must return RA_API_VERSION                 */
uint32_t     ra_capabilities(void);  /* OR of RA_CAP_* actually implemented        */

/* ---- Lifecycle --------------------------------------------------------- */
ra_region_t* ra_create(const ra_config_t* cfg);  /* cfg may be NULL; NULL on failure */
void         ra_destroy(ra_region_t* r);         /* r may be NULL                   */
void         ra_warmup(ra_region_t* r);          /* idempotent; stats unchanged      */

/* ---- Allocation -------------------------------------------------------- */
void*        ra_alloc(ra_region_t* r, size_t size, size_t align);
void*        ra_alloc_ex(ra_region_t* r, const ra_request_t* req);
void         ra_free(ra_region_t* r, void* p, size_t size);

/* ---- Bulk release ------------------------------------------------------ */
ra_marker_t  ra_mark(ra_region_t* r);
void         ra_rewind(ra_region_t* r, ra_marker_t m);
void         ra_reset(ra_region_t* r);
void         ra_epoch_advance(ra_region_t* r);

/* ---- Introspection ----------------------------------------------------- */
void         ra_get_stats(const ra_region_t* r, ra_stats_t* out);

#ifdef __cplusplus
}
#endif

/* Compile-time layout checks (C11 / C++11). */
#if defined(__cplusplus)
static_assert(sizeof(ra_config_t) == 64, "ra_config_t layout");
static_assert(sizeof(ra_request_t) == 24, "ra_request_t layout");
static_assert(sizeof(ra_stats_t) == 64, "ra_stats_t layout");
static_assert(sizeof(ra_marker_t) == 128, "ra_marker_t layout");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(ra_config_t) == 64, "ra_config_t layout");
_Static_assert(sizeof(ra_request_t) == 24, "ra_request_t layout");
_Static_assert(sizeof(ra_stats_t) == 64, "ra_stats_t layout");
_Static_assert(sizeof(ra_marker_t) == 128, "ra_marker_t layout");
#endif

#endif /* REGION_ALLOC_H */
