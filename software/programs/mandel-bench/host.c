/*
 * mandel-bench: the benchmark's host program. Times mandel_gpu against the
 * same C on the A9, scalar and NEON (bench_host.h), for each picture size.
 */
#include "bench_host.h"
#include "mandel-bench_kernels.h"

#define MAX_ITER 64

static unsigned int out_gpu[MANDEL_BENCH_MAX_PIXELS], out_scalar[MANDEL_BENCH_MAX_PIXELS],
    out_neon[MANDEL_BENCH_MAX_PIXELS];

BENCH_SCALAR static void mandel_scalar(unsigned int *pixels, int width, int height, int max_iter, int step)
{
    mandel_rows(pixels, width, height, max_iter, step, 0, 1);
}

BENCH_NEON static void mandel_neon(unsigned int *pixels, int width, int height, int max_iter, int step)
{
    mandel_rows(pixels, width, height, max_iter, step, 0, 1);
}

typedef struct {
    int width, height, step;
} ctx_t;

static void run_scalar(const void *p)
{
    const ctx_t *x = p;

    mandel_scalar(out_scalar, x->width, x->height, MAX_ITER, x->step);
}

static void run_neon(const void *p)
{
    const ctx_t *x = p;

    mandel_neon(out_neon, x->width, x->height, MAX_ITER, x->step);
}

static void run_gpu(const void *p)
{
    const ctx_t *x = p;

    GPGPU_CHECK(gpgpu_launch(mandel_gpu, gpgpu_dim3(1), gpgpu_symbol_address(mandel_bench_sym_dev_pixels),
                             x->width, x->height, MAX_ITER, x->step));
}

static void fetch_gpu(const void *p)
{
    const ctx_t *x = p;

    GPGPU_CHECK(gpgpu_memcpy_from_symbol(out_gpu, mandel_bench_sym_dev_pixels,
                                         (size_t)x->width * (size_t)x->height * sizeof(unsigned int), 0));
}

int gpgpu_main(int argc, char **argv)
{
    /* width x height; widths are multiples of 32. */
    static const int board_sizes[][2] = { { 640, 360 }, { 1280, 720 } };
    static const int sim_sizes[][2] = { { 128, 72 } };
    (void)argc;
    (void)argv;

    int board = bench_begin("mandel-bench");
    const int(*sizes)[2] = board ? board_sizes : sim_sizes;
    unsigned int count = board ? 2u : 1u;

    for (unsigned int s = 0; s < count; s++) {
        int width = sizes[s][0], height = sizes[s][1];
        size_t bytes = (size_t)width * (size_t)height * sizeof(unsigned int);
        ctx_t ctx = { width, height, (3 << FP_SHIFT) / width };

        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(mandel_bench_sym_dev_pixels), 0, bytes));

        bench_t m = { .bench = "mandel-bench", .size = (uint32_t)width,
                      .work = (uint64_t)width * (uint64_t)height * MAX_ITER, .gpu_launch = run_gpu,
                      .gpu_fetch = fetch_gpu, .scalar = run_scalar, .neon = run_neon, .ctx = &ctx,
                      .gpu_out = out_gpu, .scalar_out = out_scalar, .neon_out = out_neon,
                      .out_bytes = (uint32_t)bytes };
        bench_measure(&m);
    }
    return bench_end("mandel-bench");
}
