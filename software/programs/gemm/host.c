/*
 * gemm: the benchmark's host program. Times gemm_gpu against the same C on
 * the A9, scalar and NEON (bench_host.h), for each size.
 */
#include "bench_host.h"
#include "gemm_kernels.h"

#define MAX_WORDS (GEMM_MAX_N * GEMM_MAX_N)

static int host_a[MAX_WORDS], host_b[MAX_WORDS];
static int out_gpu[MAX_WORDS], out_scalar[MAX_WORDS], out_neon[MAX_WORDS];

BENCH_SCALAR static void gemm_scalar(const int *a, const int *b, int *c, unsigned int n)
{
    gemm_cpu(a, b, c, n);
}

BENCH_NEON static void gemm_neon(const int *a, const int *b, int *c, unsigned int n)
{
    gemm_cpu(a, b, c, n);
}

typedef struct {
    unsigned int n;
} ctx_t;

static void run_scalar(const void *p) { gemm_scalar(host_a, host_b, out_scalar, ((const ctx_t *)p)->n); }
static void run_neon(const void *p) { gemm_neon(host_a, host_b, out_neon, ((const ctx_t *)p)->n); }

static void run_gpu(const void *p)
{
    GPGPU_CHECK(gpgpu_launch(gemm_gpu, gpgpu_dim3(((const ctx_t *)p)->n / (GEMM_TC * GPGPU_BLOCK_SIZE), ((const ctx_t *)p)->n / GEMM_TR), gpgpu_symbol_address(gemm_sym_dev_a),
                             gpgpu_symbol_address(gemm_sym_dev_b), gpgpu_symbol_address(gemm_sym_dev_c),
                             ((const ctx_t *)p)->n));
}

static void fetch_gpu(const void *p)
{
    unsigned int n = ((const ctx_t *)p)->n;

    GPGPU_CHECK(gpgpu_memcpy_from_symbol(out_gpu, gemm_sym_dev_c, n * n * sizeof(int), 0));
}

int gpgpu_main(int argc, char **argv)
{
    /* Multiples of GEMM_TC * 32. */
    static const unsigned int board_sizes[] = { 128u, 256u, GEMM_MAX_N };
    static const unsigned int sim_sizes[] = { 128u };
    (void)argc;
    (void)argv;

    int board = bench_begin("gemm");
    const unsigned int *sizes = board ? board_sizes : sim_sizes;
    unsigned int count = board ? 3u : 1u;

    for (unsigned int s = 0; s < count; s++) {
        unsigned int n = sizes[s];
        size_t bytes = n * n * sizeof(int);
        ctx_t ctx = { n };

        bench_fill_int(host_a, n * n, -128, 127, n);
        bench_fill_int(host_b, n * n, -128, 127, 3u * n + 1u);
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(gemm_sym_dev_a, host_a, bytes, 0));
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(gemm_sym_dev_b, host_b, bytes, 0));
        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(gemm_sym_dev_c), 0, bytes));

        bench_t m = { .bench = "gemm", .size = n, .work = (uint64_t)n * n * n, .gpu_launch = run_gpu,
                      .gpu_fetch = fetch_gpu, .scalar = run_scalar, .neon = run_neon, .ctx = &ctx,
                      .gpu_out = out_gpu, .scalar_out = out_scalar, .neon_out = out_neon,
                      .out_bytes = (uint32_t)bytes };
        bench_measure(&m);
    }
    return bench_end("gemm");
}
