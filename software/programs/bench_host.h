#ifndef BENCH_HOST_H
#define BENCH_HOST_H

/*
 * The host side of the GPU vs. Cortex-A9 benchmarks (vecadd, gemm,
 * nbody-bench, mandel-bench, conv2d, jacobi): one program each, whose host.c
 * includes this header. Only for host.c: kernels never include it.
 *
 * A benchmark's algorithm is in its <program>.h, the same C for both sides:
 * <program>.c launches the lane version on the GPU, host.c runs the CPU
 * version twice, compiled as BENCH_SCALAR (-O2, no SIMD) and BENCH_NEON (-O3
 * with NEON auto-vectorization; the A9 build is vfpv3 otherwise), and
 * bench_measure() times the three and compares their results.
 *
 * On the board every size runs, with best-of-N timing and the GPU's
 * performance counters (the driver's gpgpu_perf_read, linked into every A9
 * program). In the simulator only the smallest sizes run, once: there the
 * numbers mean nothing, it checks that the kernels are correct.
 *
 * Results are CSV lines on the console, read by software/bench/analyze.py:
 *
 *   RESULT,bench,size,work,gpu_ns,gpu_cycles,scalar_cold_ns,scalar_ns,neon_cold_ns,neon_ns,gpu_bad,neon_bad
 *   STALLS,bench,size,kernel_cycles,<the warp 0 leaves of the best run>   (board only)
 *
 * gpu_ns is the launch until gpgpu_synchronize() returns, so it includes the
 * runtime's launch (the launch block written to GMEM, START, the wait).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gpgpu.h"

/* Every helper here: a program uses only some of them. */
#define BENCH_FN static __attribute__((unused))

#ifdef __arm__
#define BENCH_BOARD 1
#include "gpgpu_driver.h"
#include "sleep.h"
#include "xcortexa9_config.h"
#include "xil_cache.h"
#include "xiltimer.h"
/* xil_types.h defines INLINE too; the benchmarks' headers define their own
 * (gpgpu_math.h). */
#undef INLINE
#else
#define BENCH_BOARD 0
#include <time.h>
#endif

/* The two CPU builds of one C function. noipa: the call sites' constants and
 * buffers must not leak into them (the A9 code sees only its pointers, as a
 * function in another file would). */
#define BENCH_SCALAR __attribute__((noipa, optimize("O2", "no-tree-vectorize")))
#ifdef __arm__
#define BENCH_NEON __attribute__((noipa, optimize("O3", "tree-vectorize"), target("fpu=neon")))
#else
#define BENCH_NEON __attribute__((noipa, optimize("O3", "tree-vectorize")))
#endif

/* ------------------------------------------------------------------ time */

#if BENCH_BOARD
static uint64_t bench_counts_per_second;

BENCH_FN uint64_t bench_ticks(void)
{
    XTime t;

    XTime_GetTime(&t);
    return (uint64_t)t;
}

BENCH_FN uint64_t bench_ns(uint64_t ticks)
{
    return ticks * 1000000000ULL / bench_counts_per_second;
}
#else
BENCH_FN uint64_t bench_ticks(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

BENCH_FN uint64_t bench_ns(uint64_t ticks)
{
    return ticks;
}
#endif

/* Clean and invalidate the A9's L1 and L2, for a cold-cache run. */
BENCH_FN void bench_flush_caches(void)
{
#if BENCH_BOARD
    Xil_DCacheFlush();
#endif
}

/* -------------------------------------------------------------- printing */

/* The console's printf may lack %llu. */
BENCH_FN void bench_field(uint64_t value)
{
    char digits[22];
    int i = 21;

    digits[i] = '\0';
    do {
        digits[--i] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0U);
    digits[--i] = ',';
    gpgpu_printf("%s", &digits[i]);
}

/* ------------------------------------------------------------ test data */

static uint32_t bench_lcg_state;

BENCH_FN uint32_t bench_lcg(void)
{
    bench_lcg_state = bench_lcg_state * 1664525U + 1013904223U;
    return bench_lcg_state >> 8;
}

/* n ints in [lo, hi], from a seed. */
BENCH_FN void bench_fill_int(int *p, uint32_t n, int lo, int hi, uint32_t seed)
{
    bench_lcg_state = seed;
    for (uint32_t i = 0; i < n; i++)
        p[i] = lo + (int)(bench_lcg() % (uint32_t)(hi - lo + 1));
}

BENCH_FN uint32_t bench_mismatches(const void *a, const void *b, uint32_t bytes)
{
    const unsigned char *x = a, *y = b;
    uint32_t bad = 0;

    for (uint32_t i = 0; i < bytes; i++)
        bad += x[i] != y[i];
    return bad;
}

/* ------------------------------------------------------------ the program */

static int bench_failed;
static int bench_on_board; /* the xc7z020 backend, not the simulator */

/* The header lines, once per program. Returns 1 on the board, 0 in the
 * simulator: which sizes to run. */
BENCH_FN int bench_begin(const char *program)
{
    gpgpu_properties_t p;

    GPGPU_CHECK(gpgpu_get_properties(&p));
    bench_on_board = BENCH_BOARD && p.clock_khz != 0U;
    gpgpu_printf("\nGPGPU benchmark %s: GPU vs. Cortex-A9\n", program);
    gpgpu_printf("GPU: %s, build %08x, %u lanes, %u kHz, IMEM %u / shared %u bytes\n", p.backend,
                 (unsigned int)p.build_id, (unsigned int)p.lanes, (unsigned int)p.clock_khz,
                 (unsigned int)p.imem_bytes, (unsigned int)p.shared_bytes);
#if BENCH_BOARD
    usleep(1); /* XilTimer starts the global timer on the first sleep */
    bench_counts_per_second = XGet_CpuFreq() / 2U;
    gpgpu_printf("CPU,%u kHz\n", (unsigned int)(XGet_CpuFreq() / 1000U));
#endif
    gpgpu_printf("RESULT_HEADER,bench,size,work,gpu_ns,gpu_cycles,scalar_cold_ns,scalar_ns,neon_cold_ns,neon_ns,"
                 "gpu_bad,neon_bad\n");
    return bench_on_board;
}

/* The program's status: 0 if every result matched. */
BENCH_FN int bench_end(const char *program)
{
    gpgpu_printf("BENCH_DONE,%s,%s\n", program, bench_failed ? "errors" : "ok");
    return bench_failed;
}

/* ---------------------------------------------------------- measurement */

typedef void (*bench_fn)(const void *ctx);

typedef struct {
    const char *bench;
    uint32_t size;          /* the size in the CSV */
    uint64_t work;          /* units of work: elements, MACs, ... */
    bench_fn gpu_launch;    /* gpgpu_launch(...) of the kernel, without waiting */
    bench_fn gpu_fetch;     /* copy the GPU's result into gpu_out */
    bench_fn scalar, neon;  /* the CPU versions, into scalar_out and neon_out */
    const void *ctx;
    const void *gpu_out, *scalar_out, *neon_out;
    uint32_t out_bytes;
} bench_t;

typedef struct {
    uint64_t ns;
    uint64_t cycles;
#if BENCH_BOARD
    gpgpu_perf_t perf;
#endif
} bench_gpu_time_t;

/* Best of `reps` runs of the kernel. */
BENCH_FN void bench_gpu_run(const bench_t *m, uint32_t reps, bench_gpu_time_t *best)
{
#if BENCH_BOARD
    static gpgpu_perf_t perf;
#endif

    best->ns = ~0ULL;
    best->cycles = 0;
    for (uint32_t r = 0; r < reps; r++) {
        uint64_t start = bench_ticks();

        m->gpu_launch(m->ctx);
        GPGPU_CHECK(gpgpu_synchronize());
        uint64_t ns = bench_ns(bench_ticks() - start);

#if BENCH_BOARD
        if (bench_on_board && gpgpu_perf_read(&perf) != GPGPU_OK) {
            gpgpu_printf("ERROR: %s: the performance counters did not read\n", m->bench);
            bench_failed = 1;
        }
#endif
        if (ns < best->ns) {
            best->ns = ns;
#if BENCH_BOARD
            if (bench_on_board) {
                best->cycles = perf.global[GPGPU_PERF_KERNEL_CYCLES];
                best->perf = perf;
            }
#endif
        }
    }
}

typedef struct {
    uint64_t cold_ns, warm_ns;
} bench_cpu_time_t;

/* Once with cold caches, then the best of `reps` warm runs. */
BENCH_FN void bench_cpu_run(bench_fn fn, const void *ctx, uint32_t reps, bench_cpu_time_t *t)
{
    bench_flush_caches();
    uint64_t start = bench_ticks();

    fn(ctx);
    t->cold_ns = bench_ns(bench_ticks() - start);
    t->warm_ns = ~0ULL;
    for (uint32_t r = 0; r < reps; r++) {
        start = bench_ticks();
        fn(ctx);
        uint64_t ns = bench_ns(bench_ticks() - start);

        if (ns < t->warm_ns)
            t->warm_ns = ns;
    }
}

/* About half a second of repetitions, 2 to 10 runs; 1 in the simulator. */
BENCH_FN uint32_t bench_reps_for(uint64_t ns)
{
    if (!bench_on_board)
        return 1U;
    uint64_t reps = ns == 0U ? 10U : 500000000ULL / ns;

    return reps < 2U ? 2U : reps > 10U ? 10U : (uint32_t)reps;
}

/* Times the GPU and both CPU versions, compares the GPU's and NEON's results
 * with the scalar one and prints the CSV lines. The inputs must be in place. */
BENCH_FN void bench_measure(const bench_t *m)
{
    bench_gpu_time_t gpu;
    bench_cpu_time_t scalar, neon;

    bench_gpu_run(m, 1U, &gpu); /* sizes the repetitions */
    uint32_t reps = bench_reps_for(gpu.ns);

    if (reps > 1U)
        bench_gpu_run(m, reps, &gpu);
    m->gpu_fetch(m->ctx);
    bench_cpu_run(m->scalar, m->ctx, reps, &scalar);
    bench_cpu_run(m->neon, m->ctx, reps, &neon);

    uint32_t gpu_bad = bench_mismatches(m->gpu_out, m->scalar_out, m->out_bytes);
    uint32_t neon_bad = bench_mismatches(m->neon_out, m->scalar_out, m->out_bytes);

    bench_failed |= gpu_bad != 0U || neon_bad != 0U;
    gpgpu_printf("RESULT,%s", m->bench);
    bench_field(m->size);
    bench_field(m->work);
    bench_field(gpu.ns);
    bench_field(gpu.cycles);
    bench_field(scalar.cold_ns);
    bench_field(scalar.warm_ns);
    bench_field(neon.cold_ns);
    bench_field(neon.warm_ns);
    bench_field(gpu_bad);
    bench_field(neon_bad);
    gpgpu_printf("\n");
#if BENCH_BOARD
    if (bench_on_board) {
        gpgpu_printf("STALLS,%s", m->bench);
        bench_field(m->size);
        bench_field(gpu.cycles);
        for (uint32_t l = 0; l < GPGPU_PERF_WARP_LEAF_COUNT; l++)
            bench_field(gpu.perf.warp[0][l]);
        gpgpu_printf("\n");
    }
#endif
}

#endif /* BENCH_HOST_H */
