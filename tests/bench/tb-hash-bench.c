/*
 * Compare the variants of tb_hash_func().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "../../accel/tcg/tb-hash-func.h"

#define N      30000000ull
#define ROUNDS 9
#define SAMPLES 20000
#define BITS   15
#define MASK   ((1u << BITS) - 1)

typedef uint32_t (*hash_fn)(uint64_t, uint64_t, uint64_t, uint64_t, uint32_t);

static uint32_t sink;

/*
 * Not static, and read atomically, so that the compiler cannot compute
 * parts of the hash outside the loops.
 */
uint64_t bench_flags = 0x12345678abcdull;
uint64_t bench_flags2 = 7;

static void measure(hash_fn fn, double *lat, double *thr)
{
    uint32_t h = 0, x = 0;
    int64_t t = get_clock();

    /* each result feeds the next input: latency bound */
    for (uint64_t i = 0; i < N; i++) {
        h = fn(i << 12, 0x80000000 + h, qatomic_read(&bench_flags),
               qatomic_read(&bench_flags2), i & 3);
    }
    *lat = (get_clock() - t) / (double)N;

    /* independent inputs: throughput bound */
    t = get_clock();
    for (uint64_t i = 0; i < N; i++) {
        x ^= fn(i << 12, 0x80000000 + i * 4, qatomic_read(&bench_flags),
               qatomic_read(&bench_flags2), i & 3);
    }
    *thr = (get_clock() - t) / (double)N;
    sink += h + x;
}

/*
 * Each variant gets its own wrapper, so that measure() is inlined with
 * a constant hash function, like the real callers of tb_hash_func().
 */
#define VARIANT(n, f) \
    static void QEMU_FLATTEN measure_##n(double *lat, double *thr) \
    { \
        measure(f, lat, thr); \
    }
VARIANT(xxhash, tb_hash_func_xxhash)
VARIANT(aes, tb_hash_func_aes)

static const struct {
    const char *name;
    hash_fn fn;
    void (*measure)(double *lat, double *thr);
} variants[] = {
    { "xxhash", tb_hash_func_xxhash, measure_xxhash },
    { "aes", tb_hash_func_aes, measure_aes },
};

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/*
 * Run the variants interleaved, so that clock drift hits all of them
 * alike, and report the min and median of each.
 */
static void bench_all(void)
{
    double lat[ARRAY_SIZE(variants)][ROUNDS];
    double thr[ARRAY_SIZE(variants)][ROUNDS];

    for (int r = -1; r < ROUNDS; r++) { /* round -1 is a warm-up */
        for (int v = 0; v < ARRAY_SIZE(variants); v++) {
            double l, t;

            variants[v].measure(&l, &t);
            if (r >= 0) {
                lat[v][r] = l;
                thr[v][r] = t;
            }
        }
    }
    for (int v = 0; v < ARRAY_SIZE(variants); v++) {
        qsort(lat[v], ROUNDS, sizeof(double), cmp_double);
        qsort(thr[v], ROUNDS, sizeof(double), cmp_double);
        printf("%-8s latency min %.2f med %.2f ns, "
               "throughput min %.2f med %.2f ns\n", variants[v].name,
               lat[v][0], lat[v][ROUNDS / 2], thr[v][0], thr[v][ROUNDS / 2]);
    }
}

static void distribution(const char *name, hash_fn fn)
{
    uint32_t *cnt = g_new0(uint32_t, MASK + 1);
    unsigned n = 0, max = 0;
    double chi = 0, e;

    for (uint64_t pg = 0; pg < 2048; pg++) {
        for (uint64_t o = 0; o < 4096; o += 64) {
            for (int cf = 0; cf < 2; cf++) {
                uint64_t fl = (pg & 1) ? 0x8000000000000000ull : 0x1234;

                cnt[fn(0x40000000 + pg * 4096 + o,
                       0xffffffff80000000ull + pg * 4096 + o,
                       fl, pg & 3, cf) & MASK]++;
                n++;
            }
        }
    }
    e = (double)n / (MASK + 1);
    for (unsigned i = 0; i <= MASK; i++) {
        chi += (cnt[i] - e) * (cnt[i] - e) / e;
        max = MAX(max, cnt[i]);
    }
    printf("%-8s %u inputs, %u buckets: chi2/dof %.3f, max chain %u\n",
           name, n, MASK + 1, chi / MASK, max);
    g_free(cnt);
}

/*
 * Flip each of the 288 input bits and count the output bits that change,
 * 16 being ideal.  A worst case near 0 means an input bit is ignored.
 */
static void avalanche(const char *name, hash_fn fn)
{
    GRand *rand = g_rand_new_with_seed(1);
    double sum = 0, worst = 32;
    int worst_bit = 0;

    for (int bit = 0; bit < 288; bit++) {
        uint64_t flips = 0;
        double mean;

        for (int i = 0; i < SAMPLES; i++) {
            uint64_t in[5];
            uint32_t h;

            for (int j = 0; j < ARRAY_SIZE(in); j++) {
                in[j] = (uint64_t)g_rand_int(rand) << 32 | g_rand_int(rand);
            }
            h = fn(in[0], in[1], in[2], in[3], in[4]);
            in[bit / 64] ^= 1ull << (bit % 64);
            h ^= fn(in[0], in[1], in[2], in[3], in[4]);
            flips += ctpop32(h);
        }
        mean = (double)flips / SAMPLES;
        sum += mean;
        if (mean < worst) {
            worst = mean;
            worst_bit = bit;
        }
    }
    printf("%-8s avalanche mean %.2f, worst %.2f (input bit %d)\n",
           name, sum / 288, worst, worst_bit);
    g_rand_free(rand);
}

int main(void)
{
    bench_all();
    for (int i = 0; i < ARRAY_SIZE(variants); i++) {
        distribution(variants[i].name, variants[i].fn);
        avalanche(variants[i].name, variants[i].fn);
    }
    return sink == 1;
}
