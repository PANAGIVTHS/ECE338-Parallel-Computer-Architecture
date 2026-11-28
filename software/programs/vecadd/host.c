/*
 * vecadd: the benchmark's host program. Times vecadd_gpu against the same C
 * on the A9, scalar and NEON (bench_host.h), for each size.
 */
#include "bench_host.h"
#include "vecadd_kernels.h"

static int host_a[VECADD_MAX_N], host_b[VECADD_MAX_N];
static int out_gpu[VECADD_MAX_N], out_scalar[VECADD_MAX_N], out_neon[VECADD_MAX_N];

BENCH_SCALAR static void vecadd_scalar(const int *a, const int *b, int *c, unsigned int n)
{
    vecadd(a, b, c, n, 0, 1);
}

BENCH_NEON static void vecadd_neon(const int *a, const int *b, int *c, unsigned int n)
{
    vecadd(a, b, c, n, 0, 1);
}

typedef struct {
    unsigned int n;
} ctx_t;

static void run_scalar(const void *p) { vecadd_scalar(host_a, host_b, out_scalar, ((const ctx_t *)p)->n); }
static void run_neon(const void *p) { vecadd_neon(host_a, host_b, out_neon, ((const ctx_t *)p)->n); }

static void run_gpu(const void *p)
{
    GPGPU_CHECK(gpgpu_launch(vecadd_gpu, gpgpu_dim3(1), gpgpu_symbol_address(vecadd_sym_dev_a),
                             gpgpu_symbol_address(vecadd_sym_dev_b), gpgpu_symbol_address(vecadd_sym_dev_c),
                             ((const ctx_t *)p)->n));
}

static void fetch_gpu(const void *p)
{
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(out_gpu, vecadd_sym_dev_c, ((const ctx_t *)p)->n * sizeof(int), 0));
}

int gpgpu_main(int argc, char **argv)
{
    static const unsigned int board_sizes[] = { 4096u, 65536u, VECADD_MAX_N };
    static const unsigned int sim_sizes[] = { 4096u };
    (void)argc;
    (void)argv;

    int board = bench_begin("vecadd");
    const unsigned int *sizes = board ? board_sizes : sim_sizes;
    unsigned int count = board ? 3u : 1u;

    for (unsigned int s = 0; s < count; s++) {
        unsigned int n = sizes[s];
        size_t bytes = n * sizeof(int);
        ctx_t ctx = { n };

        bench_fill_int(host_a, n, -100000, 100000, n);
        bench_fill_int(host_b, n, -100000, 100000, 3u * n + 1u);
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(vecadd_sym_dev_a, host_a, bytes, 0));
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(vecadd_sym_dev_b, host_b, bytes, 0));
        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(vecadd_sym_dev_c), 0, bytes));

        bench_t m = { .bench = "vecadd", .size = n, .work = n, .gpu_launch = run_gpu, .gpu_fetch = fetch_gpu,
                      .scalar = run_scalar, .neon = run_neon, .ctx = &ctx, .gpu_out = out_gpu,
                      .scalar_out = out_scalar, .neon_out = out_neon, .out_bytes = (uint32_t)bytes };
        bench_measure(&m);
    }
    return bench_end("vecadd");
}
