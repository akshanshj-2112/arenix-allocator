/*
 * microbench/bench.c - quick micro-benchmarks for learning and experimenting.
 * (Separate from the organisers' framework in harness/bench, which is the
 *  one to use for serious measurements.)
 *
 *   ./bench            use the region allocator
 *   ./bench malloc     use glibc malloc/free for comparison
 *
 * B1  fixed-size allocations (16, 64, 256 B)
 * B2  mixed sizes and alignments
 * B3  mark -> burst of allocations -> rewind
 * B4  build a linked list among other allocations, then walk it (locality)
 * B4g 256 hash buckets filled in random order, then walk each bucket (groups)
 * B5  order-book style: small HOT price nodes + big COLD order details (hints)
 *
 * Portable: only uses clock_gettime, so it builds on x86-64 and ARM64 alike.
 * One clock read costs ~20 ns, far more than one allocation, so latency is
 * measured over batches of BATCH calls and divided by BATCH. Tail numbers
 * (p99, p99.9, max) therefore show how often a batch hit something slow,
 * such as a page fault or a new chunk.
 */
#define _GNU_SOURCE
#include "region_alloc.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define N     (1 << 20)   /* allocations per test        */
#define BATCH 32          /* calls per latency sample    */

static int use_malloc = 0;
static ra_region_t* R;
static void* ptrs[N];
static double lat[N / BATCH];

static inline void* A(size_t size, size_t align) {
    if (use_malloc) {
        if (align <= 16) return malloc(size ? size : 1);
        return aligned_alloc(align, (size + align - 1) & ~(align - 1));
    }
    return ra_alloc(R, size, align);
}

/* Allocation with a hint and group (ignored by malloc). */
static inline void* AX(size_t size, uint32_t hint, uint32_t group) {
    if (use_malloc) return malloc(size);
    ra_request_t q = {size, 8, hint, group};
    return ra_alloc_ex(R, &q);
}

static inline double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static int cmp_d(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return (x > y) - (x < y);
}

static void release_all(int n) {
    if (use_malloc) for (int i = 0; i < n; i++) free(ptrs[i]);
    else ra_reset(R);
}

/* Throughput (best of 5 runs) plus per-batch latency percentiles. */
static void run(const char* name, const size_t* sz, const size_t* al) {
    double best = 1e30;
    for (int rep = 0; rep < 5; rep++) {
        double t0 = now_ns();
        for (int i = 0; i < N; i++) ptrs[i] = A(sz[i], al[i]);
        double t1 = now_ns();
        if (t1 - t0 < best) best = t1 - t0;
        release_all(N);
    }
    int S = N / BATCH;
    for (int s = 0; s < S; s++) {
        double t0 = now_ns();
        for (int i = s * BATCH; i < (s + 1) * BATCH; i++) ptrs[i] = A(sz[i], al[i]);
        lat[s] = (now_ns() - t0) / BATCH;
    }
    release_all(N);
    qsort(lat, (size_t)S, sizeof lat[0], cmp_d);
    printf("%-20s %6.2f ns/op | per-call ns: p50 %6.1f  p99 %7.1f  p99.9 %8.1f  max %9.1f\n",
           name, best / N, lat[S / 2], lat[(int)(S * 0.99)], lat[(int)(S * 0.999)], lat[S - 1]);
}

typedef struct node { struct node* next; uint64_t val; char payload[48]; } node_t;

int main(int argc, char** argv) {
    use_malloc = argc > 1 && !strcmp(argv[1], "malloc");
    ra_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.capacity = 512u << 20;          /* big enough that nothing needs to grow */
    cfg.flags = RA_CFG_PREFAULT;
    R = ra_create(&cfg);
    if (!R) { fprintf(stderr, "ra_create failed\n"); return 1; }
    ra_warmup(R);
    printf("== %s ==\n", use_malloc ? "glibc malloc" : ra_name());

    static size_t sz[N], al[N];
    static const size_t fixed[] = {16, 64, 256};
    for (int k = 0; k < 3; k++) {
        for (int i = 0; i < N; i++) { sz[i] = fixed[k]; al[i] = 8; }
        char nm[32];
        snprintf(nm, sizeof nm, "B1 fixed %zu B", fixed[k]);
        run(nm, sz, al);
    }

    uint64_t s = 12345;                 /* xorshift random numbers */
    for (int i = 0; i < N; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        sz[i] = 1 + s % 512;
        al[i] = (size_t)1 << ((s >> 20) % 7);   /* 1, 2, 4 ... 64 */
    }
    run("B2 mixed size/align", sz, al);

    if (!use_malloc) {
        int rounds = N / 64;
        double t0 = now_ns();
        for (int r = 0; r < rounds; r++) {
            ra_marker_t m = ra_mark(R);
            for (int i = 0; i < 64; i++) ptrs[i] = ra_alloc(R, 32 + (size_t)i, 8);
            ra_rewind(R, m);
        }
        printf("%-20s %6.1f ns per (mark + 64 allocs + rewind)\n", "B3 mark/burst/rewind",
               (now_ns() - t0) / rounds);
        ra_reset(R);
    }

    {   /* B4: nodes are interleaved with "other" objects, as in a real program */
        const int M = 1 << 19;
        node_t* head = NULL;
        node_t** tail = &head;
        void** other = malloc(sizeof(void*) * (size_t)M);
        for (int i = 0; i < M; i++) {
            node_t* n = A(sizeof(node_t), 8);
            n->val = (uint64_t)i; n->next = NULL; *tail = n; tail = &n->next;
            other[i] = A(24 + (size_t)(i % 7) * 40, 8);
        }
        if (use_malloc) for (int i = 0; i < M; i += 2) free(other[i]);
        double best = 1e30; uint64_t sum = 0;
        for (int rep = 0; rep < 5; rep++) {
            double t0 = now_ns();
            for (node_t* n = head; n; n = n->next) sum += n->val;
            double t = now_ns() - t0;
            if (t < best) best = t;
        }
        printf("%-20s %6.2f ns/node (checksum %llu)\n", "B4 list walk", best / M, (unsigned long long)sum);
        free(other);
    }

    /* B4g: a hash map with 256 buckets (chaining). Entries arrive in random
       bucket order, so without groups a bucket's chain is scattered. With
       group = bucket + 1, each bucket's nodes share cache lines. */
    {
        enum { NB = 256, NE = 1 << 19 };
        typedef struct ent { struct ent* next; uint64_t key; uint64_t val; } ent_t;
        static ent_t* bucket[NB];
        if (!use_malloc) ra_reset(R);
        memset(bucket, 0, sizeof bucket);
        uint64_t x = 99;
        for (int i = 0; i < NE; i++) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            uint32_t b = (uint32_t)(x % NB);
            ent_t* e = AX(sizeof(ent_t), RA_HINT_NONE, b + 1);
            e->key = x; e->val = (uint64_t)i; e->next = bucket[b]; bucket[b] = e;
            (void)AX(40 + (size_t)(x >> 59) * 8, RA_HINT_NONE, 0);   /* unrelated objects */
        }
        double best = 1e30; uint64_t sum = 0;
        for (int rep = 0; rep < 5; rep++) {
            double t0 = now_ns();
            for (int b = 0; b < NB; b++) for (ent_t* e = bucket[b]; e; e = e->next) sum += e->val;
            double t = now_ns() - t0;
            if (t < best) best = t;
        }
        printf("%-20s %6.2f ns/entry (checksum %llu)\n", "B4g bucket walk", best / NE, (unsigned long long)sum);
    }

    /* B5: order book. Each order = a 32-byte HOT node (price, qty, next) that
       matching touches constantly, plus a 224-byte COLD record (client, times,
       text) that is rarely read. Matching = walking the hot list. */
    {
        enum { NO = 1 << 18 };
        typedef struct hot { struct hot* next; uint64_t price; uint64_t qty; void* cold; } hot_t;
        if (!use_malloc) ra_reset(R);
        hot_t* head = NULL; hot_t** tail = &head;
        for (int i = 0; i < NO; i++) {
            hot_t* h = AX(sizeof(hot_t), RA_HINT_HOT, 0);
            char* c = AX(224, RA_HINT_COLD, 0);
            memset(c, i & 0xFF, 224);
            h->price = 1000 + (uint64_t)(i % 97); h->qty = (uint64_t)(i % 13) + 1; h->cold = c; h->next = NULL;
            *tail = h; tail = &h->next;
        }
        double best = 1e30; uint64_t sum = 0;
        for (int rep = 0; rep < 5; rep++) {
            double t0 = now_ns();
            for (hot_t* h = head; h; h = h->next) {
                sum += h->price * h->qty;
                if ((h->qty & 7) == 0) sum += ((const char*)h->cold)[0];   /* rare cold read */
            }
            double t = now_ns() - t0;
            if (t < best) best = t;
        }
        printf("%-20s %6.2f ns/order (checksum %llu)\n", "B5 order book walk", best / NO, (unsigned long long)sum);
    }

    if (!use_malloc) {
        ra_stats_t st;
        ra_get_stats(R, &st);
        printf("stats: reserved %.1f MiB, peak used %.1f MiB, slow paths %llu, chunks %llu\n",
               st.bytes_reserved / 1048576.0, st.peak_bytes_used / 1048576.0,
               (unsigned long long)st.slow_path_count, (unsigned long long)st.chunk_count);
    }
    ra_destroy(R);
    return 0;
}
