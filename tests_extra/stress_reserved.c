/* Stress for "does bytes_reserved creep up over mark/grow/rewind cycles with
 * varying sizes?" and "do failed allocations leave stats untouched?" */
#include "region_alloc.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static uint64_t s = 88172645463325252ULL;
static uint64_t rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }

int main(void) {
    int bad = 0; double tot_ratio = 0, max_ratio = 0;
    for (int seed = 0; seed < 50; seed++) {
        s = 0x9E3779B97F4A7C15ULL * (uint64_t)(seed + 1);
        ra_config_t c; memset(&c, 0, sizeof c); c.capacity = 64 << 10;
        ra_region_t* r = ra_create(&c);
        uint64_t worst_live = 0, res_after_warm = 0, res_final = 0;
        for (int it = 0; it < 2000; it++) {
            ra_marker_t m = ra_mark(r);
            int n = 1 + (int)(rnd() % 300);
            uint64_t live = 0;
            for (int i = 0; i < n; i++) {
                size_t sz = (rnd() % 100 < 97) ? 1 + rnd() % 4096 : 1 + rnd() % (6u << 20);
                size_t al = (size_t)1 << (rnd() % 13);
                if (!ra_alloc(r, sz, al)) { printf("NULL!\n"); return 1; }
                live += sz + al;
            }
            if (live > worst_live) worst_live = live;
            ra_rewind(r, m);
            ra_stats_t st; ra_get_stats(r, &st);
            if (it == 200) res_after_warm = st.bytes_reserved;
            res_final = st.bytes_reserved;
        }
        /* failed allocations must not change stats */
        ra_stats_t a, b; ra_get_stats(r, &a);
        ra_alloc(r, SIZE_MAX - 5, 8); ra_alloc(r, 16, 3); ra_alloc(r, (size_t)1 << 50, 64);
        ra_get_stats(r, &b);
        if (memcmp(&a, &b, sizeof a)) { printf("seed %d: failed alloc changed stats\n", seed); bad = 1; }
        double growth = (double)res_final / (double)res_after_warm;
        if (seed < 5 || growth > 1.5)
            printf("seed %2d: reserved after warm-up %6.1f MiB, final %6.1f MiB (x%.2f), worst live set %5.1f MiB\n",
                   seed, res_after_warm / 1048576.0, res_final / 1048576.0, growth, worst_live / 1048576.0);
        if (growth > 2.0) bad = 1;
        tot_ratio += (double)res_final / worst_live; if ((double)res_final / worst_live > max_ratio) max_ratio = (double)res_final / worst_live;
        ra_destroy(r);
    }
    printf("reserved / worst live set: mean %.2fx, max %.2fx\n", tot_ratio / 50, max_ratio);
    puts(bad ? "STRESS: FAIL" : "STRESS: OK");
    return bad;
}
