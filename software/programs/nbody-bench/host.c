/*
 * nbody-bench: the benchmark's host program. Times nbody_gpu against the same
 * C on the A9, scalar and NEON (bench_host.h), for each number of bodies.
 */
#include "bench_host.h"
#include "nbody-bench_kernels.h"

#define MAX_WORDS (4u * NBODY_BENCH_MAX_N)

static int host_in[MAX_WORDS];
static int out_gpu[MAX_WORDS], out_scalar[MAX_WORDS], out_neon[MAX_WORDS];

BENCH_SCALAR static void nbody_scalar(const int *in, int *out, unsigned int n)
{
    nbody_cpu(in, out, n);
}

BENCH_NEON static void nbody_neon(const int *in, int *out, unsigned int n)
{
    nbody_cpu(in, out, n);
}

typedef struct {
    unsigned int n;
} ctx_t;

static void run_scalar(const void *p) { nbody_scalar(host_in, out_scalar, ((const ctx_t *)p)->n); }
static void run_neon(const void *p) { nbody_neon(host_in, out_neon, ((const ctx_t *)p)->n); }

static void run_gpu(const void *p)
{
    GPGPU_CHECK(gpgpu_launch(nbody_gpu, gpgpu_dim3(1), gpgpu_symbol_address(nbody_bench_sym_dev_in),
                             gpgpu_symbol_address(nbody_bench_sym_dev_out), ((const ctx_t *)p)->n));
}

static void fetch_gpu(const void *p)
{
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(out_gpu, nbody_bench_sym_dev_out, 16u * ((const ctx_t *)p)->n, 0));
}

int gpgpu_main(int argc, char **argv)
{
    /* Multiples of NBODY_PER_LANE * 32. */
    static const unsigned int board_sizes[] = { 256u, 1024u, NBODY_BENCH_MAX_N };
    static const unsigned int sim_sizes[] = { 256u };
    (void)argc;
    (void)argv;

    int board = bench_begin("nbody-bench");
    const unsigned int *sizes = board ? board_sizes : sim_sizes;
    unsigned int count = board ? 3u : 1u;

    for (unsigned int s = 0; s < count; s++) {
        unsigned int n = sizes[s];
        size_t bytes = 16u * n;
        ctx_t ctx = { n };

        nbody_init(host_in, n);
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(nbody_bench_sym_dev_in, host_in, bytes, 0));
        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(nbody_bench_sym_dev_out), 0, bytes));

        bench_t m = { .bench = "nbody-bench", .size = n, .work = (uint64_t)n * n, .gpu_launch = run_gpu,
                      .gpu_fetch = fetch_gpu, .scalar = run_scalar, .neon = run_neon, .ctx = &ctx,
                      .gpu_out = out_gpu, .scalar_out = out_scalar, .neon_out = out_neon,
                      .out_bytes = (uint32_t)bytes };
        bench_measure(&m);
    }
    return bench_end("nbody-bench");
}
