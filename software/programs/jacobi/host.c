/*
 * jacobi: the benchmark's host program. Times jacobi_gpu against the same C
 * on the A9, scalar and NEON (bench_host.h), for each grid size.
 */
#include "bench_host.h"
#include "jacobi_kernels.h"

static int host_in[JACOBI_MAX_POINTS];
static int out_gpu[JACOBI_MAX_POINTS], out_scalar[JACOBI_MAX_POINTS], out_neon[JACOBI_MAX_POINTS];

BENCH_SCALAR static void jacobi_scalar(const int *in, int *out, int width, int height)
{
    jacobi_cpu(in, out, width, height);
}

BENCH_NEON static void jacobi_neon(const int *in, int *out, int width, int height)
{
    jacobi_cpu(in, out, width, height);
}

typedef struct {
    int width, height;
} ctx_t;

static void run_scalar(const void *p)
{
    const ctx_t *x = p;

    jacobi_scalar(host_in, out_scalar, x->width, x->height);
}

static void run_neon(const void *p)
{
    const ctx_t *x = p;

    jacobi_neon(host_in, out_neon, x->width, x->height);
}

static void run_gpu(const void *p)
{
    const ctx_t *x = p;

    GPGPU_CHECK(gpgpu_launch(jacobi_gpu, gpgpu_dim3(1), gpgpu_symbol_address(jacobi_sym_dev_in),
                             gpgpu_symbol_address(jacobi_sym_dev_out), x->width, x->height));
}

static void fetch_gpu(const void *p)
{
    const ctx_t *x = p;

    GPGPU_CHECK(gpgpu_memcpy_from_symbol(out_gpu, jacobi_sym_dev_out,
                                         (size_t)x->width * (size_t)x->height * sizeof(int), 0));
}

int gpgpu_main(int argc, char **argv)
{
    /* Square grids; widths are multiples of 32. */
    static const int board_sizes[] = { 256, 512 };
    static const int sim_sizes[] = { 64 };
    (void)argc;
    (void)argv;

    int board = bench_begin("jacobi");
    const int *sizes = board ? board_sizes : sim_sizes;
    unsigned int count = board ? 2u : 1u;

    for (unsigned int s = 0; s < count; s++) {
        int width = sizes[s], height = sizes[s];
        size_t bytes = (size_t)width * (size_t)height * sizeof(int);
        ctx_t ctx = { width, height };

        bench_fill_int(host_in, (uint32_t)(width * height), 0, 1 << 20, (uint32_t)width);
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(jacobi_sym_dev_in, host_in, bytes, 0));
        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(jacobi_sym_dev_out), 0, bytes));

        bench_t m = { .bench = "jacobi", .size = (uint32_t)width, .work = (uint64_t)width * (uint64_t)height,
                      .gpu_launch = run_gpu, .gpu_fetch = fetch_gpu, .scalar = run_scalar, .neon = run_neon,
                      .ctx = &ctx, .gpu_out = out_gpu, .scalar_out = out_scalar, .neon_out = out_neon,
                      .out_bytes = (uint32_t)bytes };
        bench_measure(&m);
    }
    return bench_end("jacobi");
}
