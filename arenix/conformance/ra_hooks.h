#ifndef RA_HOOKS_H
#define RA_HOOKS_H
#include <stdint.h>

typedef struct {
    uint64_t malloc_calls;   /* malloc/calloc/realloc/memalign-family calls */
    uint64_t free_calls;
    int64_t  malloc_live;    /* blocks allocated minus blocks freed          */
    uint64_t syscalls;       /* mmap/munmap/mremap/madvise/mprotect/mlock/brk */
    int64_t  mapped_live;    /* bytes mapped minus bytes unmapped            */
} ra_hook_counters_t;

#ifdef RA_HOOKS
extern ra_hook_counters_t ra_hooks;
#endif

#endif
