#define _GNU_SOURCE

#include "region_alloc.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#define DEFAULT_CAPACITY    (1024ULL * 1024ULL)       /* 1 MiB */
#define MIN_GROW_CHUNK      (64ULL * 1024ULL)         /* 64 KiB */
#define MAX_GROW_CHUNK      (16ULL * 1024ULL * 1024ULL)/* 4 MiB */
#define PAGE_BYTES          4096ULL


typedef struct ra_chunk {
    struct ra_chunk* next;
    uint8_t*         data;
    size_t           usable_size;
    size_t           mmap_size;
    size_t           offset;
} ra_chunk_t;

struct ra_region {
    ra_chunk_t* head;
    ra_chunk_t* current;

    uint64_t    capacity;
    uint64_t    max_capacity;
    uint64_t    next_chunk_size;

    uint64_t    bytes_requested;
    uint64_t    bytes_used;
    uint64_t    bytes_reserved;
    uint64_t    peak_bytes_used;
    uint64_t    slow_path_count;
    uint64_t    chunk_count;
    int prefault;
};

static size_t round_up_page(size_t n) {
    if (n == 0) {
        return (size_t)PAGE_BYTES;
    }
    return (n + (size_t)PAGE_BYTES - 1u) & ~((size_t)PAGE_BYTES - 1u);
}

static ra_chunk_t* chunk_create(size_t min_usable, int populate) {

    if (min_usable > SIZE_MAX - (size_t)(2 * PAGE_BYTES)) {
        return NULL;
    }
    size_t usable = round_up_page(min_usable);
    size_t total = (size_t)PAGE_BYTES + usable;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (populate) {
        flags |= MAP_POPULATE;   /* pages arrive now, not on first write */
    }
    void* mem = mmap(NULL, total, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (mem == MAP_FAILED) {
        return NULL;
    }

    ra_chunk_t* c = (ra_chunk_t*)mem;
    c->next = NULL;
    c->data = (uint8_t*)mem + PAGE_BYTES;
    c->usable_size = usable;
    c->mmap_size = total;
    c->offset = 0;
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
    return RA_CAP_PREFAULT;
}

/* ---- Lifecycle --------------------------------------------------------- */

ra_region_t* ra_create(const ra_config_t* cfg) {
    uint64_t cap = DEFAULT_CAPACITY;
    uint64_t max_cap = 0;

    if (cfg != NULL) {
        if (cfg->max_capacity != 0 && cfg->max_capacity < cfg->capacity) {
            return NULL;
        }
        max_cap = cfg->max_capacity;
        if (cfg->capacity != 0) {
            cap = cfg->capacity;
        } else if (max_cap != 0 && cap > max_cap) {
            cap = max_cap;
        }
    }

    if (cap > (uint64_t)SIZE_MAX - (2 * PAGE_BYTES)) {
        return NULL;
    }
    int populate = (cfg != NULL) && ((cfg->flags & RA_CFG_PREFAULT) != 0);
    void* rmem = mmap(NULL, (size_t)PAGE_BYTES, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (rmem == MAP_FAILED) {
        return NULL;
    }

    ra_chunk_t* head = chunk_create((size_t)cap, populate);
    if (head == NULL) {
        munmap(rmem, (size_t)PAGE_BYTES);
        return NULL;
    }

    ra_region_t* r = (ra_region_t*)rmem;
    memset(r, 0, sizeof(*r));
    r->head = head;
    r->current = head;
    r->prefault = populate;
    r->capacity = cap;
    r->max_capacity = max_cap;
    r->next_chunk_size = (cap >= MIN_GROW_CHUNK) ? cap : MIN_GROW_CHUNK;
    if (r->next_chunk_size > MAX_GROW_CHUNK) {
        r->next_chunk_size = MAX_GROW_CHUNK;
    }
    r->bytes_reserved = PAGE_BYTES + head->mmap_size;
    r->chunk_count = 1;
    return r;
}

void ra_destroy(ra_region_t* r) {
    if (r == NULL) {
        return;
    }
    ra_chunk_t* c = r->head;
    while (c != NULL) {
        ra_chunk_t* next = c->next;
        munmap(c, c->mmap_size);
        c = next;
    }
    
    munmap(r, (size_t)PAGE_BYTES);
}

/* Make every page of [p, p+len) resident and writable, keeping its contents. */
static void prefault_range(uint8_t* p, size_t len) {
#ifdef MADV_POPULATE_WRITE
    if (madvise(p, len, MADV_POPULATE_WRITE) == 0) {
        return;                  /* kernel filled every page in one call */
    }
#endif
    /* Fallback: write each page's first byte back to itself */
    volatile uint8_t* v = p;
    for (size_t i = 0; i < len; i += (size_t)PAGE_BYTES) {
        v[i] = v[i];
    }
}

void ra_warmup(ra_region_t* r) {
    /* Pre-fault every chunk we hold, including ones kept from earlier growth */
    for (ra_chunk_t* c = r->head; c != NULL; c = c->next) {
        prefault_range(c->data, c->usable_size);
    }
}

/* ---- Allocation -------------------------------------------------------- */

void* ra_alloc(ra_region_t* r, size_t size, size_t align) {
    if (align == 0) {
        align = 1;
    }
    if ((align & (align - 1u)) != 0 || align > RA_MAX_ALIGN) {
        return NULL;
    }
    if (size == 0) {
        return (void*)r->head->data;
    }
    if (size > SIZE_MAX - (size_t)(2 * PAGE_BYTES)) {
        return NULL;
    }

    /* Fast path: bump pointer in current chunk */
    ra_chunk_t* c = r->current;
    uintptr_t cur = (uintptr_t)(c->data + c->offset);
    uintptr_t aligned = (cur + (align - 1u)) & ~(uintptr_t)(align - 1u);
    size_t pad = (size_t)(aligned - cur);
    size_t rem = c->usable_size - c->offset;

    if (pad <= rem && size <= rem - pad) {
        size_t delta = pad + size;
        if (r->max_capacity != 0 &&
            (delta > r->max_capacity || r->bytes_used > r->max_capacity - delta)) {
            return NULL;
        }
        c->offset += delta;
        r->bytes_used += delta;
        r->bytes_requested += size;
        if (r->bytes_used > r->peak_bytes_used) {
            r->peak_bytes_used = r->bytes_used;
        }
        return (void*)aligned;
    }

    /* Slow path: abandon remainder of current chunk and acquire a new chunk */
    size_t abandoned = (c->offset > 0) ? (c->usable_size - c->offset) : 0;
    if (r->max_capacity != 0) {
        if (abandoned > r->max_capacity ||
            size > r->max_capacity - abandoned ||
            r->bytes_used > r->max_capacity - abandoned - size) {
            return NULL;
        }
    }

    /* Reuse the following chunk if the request fits in it 
    * For example if chunks (small parts of allocators) are connected then instead of clearing up the chunks keep them as it is, 1->2->3->4
    * if we have these and chunks fills in that order, and we want to reuse it, we keep the regions 1->2->3->4 we erase 1 
    * then move on to 2, erase 2, fill 2, this pattern. 
    */
    /* Scan ahead through all idle chunks after c for the first one that fits */
    ra_chunk_t* prev = c;
    ra_chunk_t* next = c->next;
    while (next != NULL && next->usable_size < size) {
        prev = next;
        next = next->next;
    }

    if (next != NULL) {
        if (prev != c) {
            /* Move the fitting chunk up to sit right after c */
            prev->next = next->next;
            next->next = c->next;
            c->next = next;
        }
    } else {
        size_t alloc_sz = (size_t)r->next_chunk_size;
        if (alloc_sz < size) {
            alloc_sz = size;
        }
        if (r->max_capacity != 0) {
            uint64_t rem_budget = r->max_capacity - r->bytes_used - abandoned;
            if (alloc_sz > rem_budget) {
                alloc_sz = (size_t)rem_budget;
            }
        }
        next = chunk_create(alloc_sz, r->prefault);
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
    }

    next->offset = size;   /* "erases" the chunk on arrival */
    r->current = next;

    r->bytes_used += abandoned + size;
    r->bytes_requested += size;
    r->slow_path_count += 1;
    if (r->bytes_used > r->peak_bytes_used) {
        r->peak_bytes_used = r->bytes_used;
    }
    return (void*)next->data;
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
    m.opaque[1] = (uint64_t)r->current->offset;
    m.opaque[2] = r->bytes_requested;
    m.opaque[3] = r->bytes_used;
    return m;
}

void ra_rewind(ra_region_t* r, ra_marker_t m) {
    /* Keep later chunks linked; they are reused when we reach them again */
    ra_chunk_t* saved_chunk = (ra_chunk_t*)(uintptr_t)m.opaque[0];
    r->current = saved_chunk;
    r->current->offset = (size_t)m.opaque[1];
    r->bytes_requested = m.opaque[2];
    r->bytes_used = m.opaque[3];
}

void ra_reset(ra_region_t* r) {
    /* Constant time: just move the pen back to the start of chunk 1 */
    r->head->offset = 0;
    r->current = r->head;
    r->bytes_requested = 0;
    r->bytes_used = 0;
}

void ra_epoch_advance(ra_region_t* r) {
    (void)r;
}

/* ---- Introspection ----------------------------------------------------- */

void ra_get_stats(const ra_region_t* r, ra_stats_t* out) {
    out->bytes_requested = r->bytes_requested;
    out->bytes_used      = r->bytes_used;
    out->bytes_reserved  = r->bytes_reserved;
    out->peak_bytes_used = r->peak_bytes_used;
    out->slow_path_count = r->slow_path_count;
    out->chunk_count     = r->chunk_count;
    out->reserved[0]     = 0;
    out->reserved[1]     = 0;
}
