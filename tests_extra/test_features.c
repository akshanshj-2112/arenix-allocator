/*
 * tests_extra/test_features.c - checks that the official suite does not make:
 * that hints, groups, epochs and huge pages actually change placement the
 * way we claim, and that nothing leaks.
 *
 *   gcc -std=c11 -O2 -Iarenix/include tests_extra/test_features.c src/region_alloc.c -o /tmp/tf && /tmp/tf
 */
#define _GNU_SOURCE
#include "region_alloc.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define EXPECT(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static ra_region_t* make(uint64_t cap, uint64_t max, uint32_t flags, uint32_t epochs) {
    ra_config_t c; memset(&c, 0, sizeof c);
    c.capacity = cap; c.max_capacity = max; c.flags = flags; c.epochs = epochs;
    return ra_create(&c);
}
static void* ex(ra_region_t* r, size_t size, size_t align, uint32_t hint, uint32_t group) {
    ra_request_t q = {size, align, hint, group};
    return ra_alloc_ex(r, &q);
}
static int count_maps(void) {
    FILE* f = fopen("/proc/self/maps", "r"); int n = 0, ch;
    if (!f) return -1;
    while ((ch = fgetc(f)) != EOF) n += (ch == '\n');
    fclose(f); return n;
}

static void test_hints(void) {
    puts("hints: HOT objects are packed together, away from COLD ones");
    ra_region_t* r = make(4 << 20, 0, 0, 0);
    enum { N = 2000 };
    static uint8_t* hot[N]; static uint8_t* cold[N];
    for (int i = 0; i < N; i++) {
        hot[i]  = ex(r, 32, 8, RA_HINT_HOT, 0);
        cold[i] = ex(r, 200, 8, RA_HINT_COLD, 0);
        (void)ra_alloc(r, 72, 8);                       /* unhinted noise */
    }
    int adjacent = 0;
    for (int i = 1; i < N; i++) adjacent += (hot[i] == hot[i - 1] + 32);
    EXPECT(adjacent >= N - 3, "only %d of %d hot objects adjacent", adjacent, N - 1);
    uintptr_t hlo = (uintptr_t)hot[0], hhi = (uintptr_t)hot[N - 1] + 32;
    int mixed = 0;
    for (int i = 0; i < N; i++) mixed += ((uintptr_t)cold[i] >= hlo && (uintptr_t)cold[i] < hhi);
    EXPECT(mixed == 0, "%d cold objects inside the hot range", mixed);
    printf("  %d/%d hot neighbours adjacent; hot set spans %.1f KiB (vs %.1f KiB unhinted)\n",
           adjacent, N - 1, (hhi - hlo) / 1024.0, N * (32 + 200 + 72) / 1024.0);
    ra_destroy(r);
}

static void test_groups(void) {
    puts("groups: same-group objects land in neighbouring cache lines");
    ra_region_t* r = make(4 << 20, 0, 0, 0);
    enum { G = 16, PER = 400 };
    static uint8_t* p[G][PER];
    for (int i = 0; i < PER; i++)
        for (int g = 0; g < G; g++) p[g][i] = ex(r, 24, 8, RA_HINT_NONE, (uint32_t)(g + 1));
    int adjacent = 0, total = 0;
    for (int g = 0; g < G; g++)
        for (int i = 1; i < PER; i++) { adjacent += (p[g][i] == p[g][i - 1] + 24); total++; }
    double frac = (double)adjacent / total;
    EXPECT(frac > 0.9, "only %.0f%% of same-group neighbours adjacent", frac * 100);
    printf("  %.1f%% of same-group neighbours are adjacent (without groups: 0%%)\n", frac * 100);
    /* groups stop working after a rewind (runs are invalidated), but stay correct */
    ra_marker_t m = ra_mark(r);
    for (int i = 0; i < 1000; i++) ex(r, 40, 8, RA_HINT_HOT, (uint32_t)(i % 7 + 1));
    ra_rewind(r, m);
    ra_stats_t a, b; ra_get_stats(r, &a);
    ex(r, 40, 8, RA_HINT_HOT, 3); ra_rewind(r, m); ra_get_stats(r, &b);
    EXPECT(a.bytes_used == b.bytes_used && a.bytes_requested == b.bytes_requested, "rewind after group alloc");
    ra_destroy(r);
}

static void test_epochs_unbounded(void) {
    puts("epochs: ring of 3, unbounded, with hints + groups; last 3 epochs intact");
    const uint32_t N = 3;
    ra_region_t* r = make(256 << 10, 0, 0, N);
    enum { E = 60, PER = 3000 };
    static uint8_t* blk[E][PER]; static uint32_t sz[E][PER];
    uint64_t req[E] = {0}; uint64_t seed = 7; uint64_t reserved_lap2 = 0;
    for (uint32_t e = 0; e < E; e++) {
        for (int i = 0; i < PER; i++) {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            uint32_t s = 1 + (uint32_t)(seed % 300);
            blk[e][i] = ex(r, s, 8, (uint32_t)(seed >> 40) % 3, (uint32_t)(seed >> 50) % 5);
            sz[e][i] = s; req[e] += s;
            memset(blk[e][i], (int)(e * 31 + 7), s);
        }
        uint64_t expect = 0;
        for (uint32_t k = (e + 1 >= N ? e + 1 - N : 0); k <= e; k++) expect += req[k];
        ra_stats_t st; ra_get_stats(r, &st);
        EXPECT(st.bytes_requested == expect, "epoch %u bytes_requested %llu != %llu", e,
               (unsigned long long)st.bytes_requested, (unsigned long long)expect);
        int bad = 0;
        for (uint32_t k = (e + 1 >= N ? e + 1 - N : 0); k <= e; k++)
            for (int i = 0; i < PER; i++)
                for (uint32_t j = 0; j < sz[k][i]; j++)
                    bad += blk[k][i][j] != (uint8_t)(k * 31 + 7);
        EXPECT(bad == 0, "epoch %u: %d corrupted bytes in live epochs", e, bad);
        if (e == 30) reserved_lap2 = st.bytes_reserved;   /* settled after ~10 epochs */
        if (e == E - 1) {
            EXPECT(st.bytes_reserved == reserved_lap2, "reserved kept growing after epoch 30");
            EXPECT(st.bytes_reserved <= 5 * st.bytes_used / 2, "reserved > 2.5x used");
        }
        ra_epoch_advance(r);
    }
    ra_reset(r);
    ra_stats_t st; ra_get_stats(r, &st);
    EXPECT(st.bytes_used == 0 && st.bytes_requested == 0, "reset did not clear epochs");
    printf("  reserved %.1f MiB for a ring of %u, flat from epoch 30 to %d\n", reserved_lap2 / 1048576.0, N, E - 1);
    ra_destroy(r);
}

static void test_bounded(void) {
    puts("bounded: hints/groups fall back to one stream, region still fills >= 90%");
    ra_region_t* r = make(64 << 10, 1 << 20, 0, 0);
    uint64_t got = 0;
    for (int i = 0; i < 100000; i++) {
        void* p = ex(r, 100, 8, (uint32_t)(i % 3), (uint32_t)(i % 4));
        if (!p) break;
        got += 100;
    }
    ra_stats_t st; ra_get_stats(r, &st);
    EXPECT(st.bytes_used <= (1 << 20), "exceeded max_capacity");
    EXPECT(st.bytes_used * 10 >= (uint64_t)(1 << 20) * 9, "stopped at %llu bytes (< 90%%)",
           (unsigned long long)st.bytes_used);
    printf("  filled %.1f%% of max_capacity before NULL\n", 100.0 * st.bytes_used / (1 << 20));
    ra_destroy(r);
}

static void test_hugepages(void) {
    puts("huge pages: chunks are 2 MiB aligned and THP-backed when the kernel allows it");
    ra_region_t* r = make(8 << 20, 0, RA_CFG_HUGEPAGES | RA_CFG_PREFAULT, 0);
    ra_warmup(r);
    uint8_t* p = ra_alloc(r, 64, 64);
    uintptr_t base = (uintptr_t)p & ~(uintptr_t)((2u << 20) - 1);
    EXPECT(((uintptr_t)p - base) < (64u << 10), "first object not near a 2 MiB boundary");  /* header + region struct + group table */
    FILE* f = fopen("/proc/self/smaps", "r"); char line[256]; unsigned long long lo, hi, huge_kb = 0; int in = 0;
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%llx-%llx", &lo, &hi) == 2) in = (base >= lo && base < hi);
        else if (in && strncmp(line, "AnonHugePages:", 14) == 0) huge_kb += strtoull(line + 14, NULL, 10);
    }
    if (f) fclose(f);
    FILE* t = fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r"); char mode[128] = "?";
    if (t) { if (!fgets(mode, sizeof mode, t)) mode[0] = 0; fclose(t); mode[strcspn(mode, "\n")] = 0; }
    printf("  THP setting: %s -> %llu KiB of huge pages backing the region\n", mode, huge_kb);
    ra_destroy(r);
}

static void test_leaks(void) {
    puts("leaks: 200 create/destroy cycles with every feature on");
    int before = count_maps();
    for (int i = 0; i < 200; i++) {
        ra_region_t* r = make(1 << 20, 0, RA_CFG_HUGEPAGES, (uint32_t)(i % 6));
        for (int j = 0; j < 2000; j++) ex(r, 1 + (size_t)(j * 37 % 3000), 16, (uint32_t)(j % 3), (uint32_t)(j % 9));
        ra_epoch_advance(r);
        ra_alloc(r, 5 << 20, 64);                       /* force a big growth chunk */
        ra_destroy(r);
    }
    int after = count_maps();
    EXPECT(after <= before + 2, "mappings grew from %d to %d", before, after);
    printf("  mappings before %d, after %d\n", before, after);
}

int main(void) {
    printf("capabilities: 0x%x\n", ra_capabilities());
    test_hints();
    test_groups();
    test_epochs_unbounded();
    test_bounded();
    test_hugepages();
    test_leaks();
    puts(fails ? "FEATURES: FAIL" : "FEATURES: OK");
    return fails != 0;
}
