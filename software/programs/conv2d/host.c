/*
 * conv2d: the benchmark's host program. Times conv2d_gpu (Sobel) against the
 * same C on the A9, scalar and NEON (bench_host.h), for each image size.
 */
#include "bench_host.h"
#include "conv2d_kernels.h"

/* Word-aligned: the GPU reads and writes the image a word at a time. */
static unsigned char host_in[CONV2D_MAX_PIXELS] __attribute__((aligned(4)));
static unsigned char out_gpu[CONV2D_MAX_PIXELS], out_scalar[CONV2D_MAX_PIXELS], out_neon[CONV2D_MAX_PIXELS];

BENCH_SCALAR static void conv2d_scalar(const unsigned char *in, unsigned char *out, int width, int height)
{
    conv2d_cpu(in, out, width, height);
}

BENCH_NEON static void conv2d_neon(const unsigned char *in, unsigned char *out, int width, int height)
{
    conv2d_cpu(in, out, width, height);
}

typedef struct {
    int width, height;
} ctx_t;

static void run_scalar(const void *p)
{
    const ctx_t *x = p;

    conv2d_scalar(host_in, out_scalar, x->width, x->height);
}

static void run_neon(const void *p)
{
    const ctx_t *x = p;

    conv2d_neon(host_in, out_neon, x->width, x->height);
}

static void run_gpu(const void *p)
{
    const ctx_t *x = p;

    GPGPU_CHECK(gpgpu_launch(conv2d_gpu, gpgpu_dim3((uint32_t)x->width / (4u * GPGPU_BLOCK_SIZE)),
                             (unsigned char *)gpgpu_symbol_address(conv2d_sym_dev_in) + CONV2D_GUARD,
                             gpgpu_symbol_address(conv2d_sym_dev_out), x->width, x->height));
}

static void fetch_gpu(const void *p)
{
    const ctx_t *x = p;

    GPGPU_CHECK(gpgpu_memcpy_from_symbol(out_gpu, conv2d_sym_dev_out, (size_t)x->width * (size_t)x->height, 0));
}

int gpgpu_main(int argc, char **argv)
{
    /* width x height; widths are multiples of 4 * 32. */
    static const int board_sizes[][2] = { { 640, 480 }, { 1280, 720 } };
    static const int sim_sizes[][2] = { { 256, 64 } };
    (void)argc;
    (void)argv;

    int board = bench_begin("conv2d");
    const int(*sizes)[2] = board ? board_sizes : sim_sizes;
    unsigned int count = board ? 2u : 1u;

    for (unsigned int s = 0; s < count; s++) {
        int width = sizes[s][0], height = sizes[s][1];
        size_t bytes = (size_t)width * (size_t)height;
        ctx_t ctx = { width, height };

        /* Smooth gradients with noise and a few hard edges. */
        bench_lcg_state = (uint32_t)width;
        for (int y = 0; y < height; y++)
            for (int x = 0; x < width; x++)
                host_in[y * width + x] = (unsigned char)((((unsigned int)x * 3u) ^ ((unsigned int)y * 5u)) +
                                                         (((x / 64 + y / 48) & 1) ? 96u : 0u) + (bench_lcg() & 15u));
        /* Rows 0 and height - 1 stay as they are: 0 on every side. */
        memset(out_scalar, 0, bytes);
        memset(out_neon, 0, bytes);
        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(conv2d_sym_dev_in), 0, CONV2D_GUARD + bytes + CONV2D_GUARD));
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(conv2d_sym_dev_in, host_in, bytes, CONV2D_GUARD));
        GPGPU_CHECK(gpgpu_memset(gpgpu_symbol_address(conv2d_sym_dev_out), 0, bytes));

        bench_t m = { .bench = "conv2d", .size = (uint32_t)width, .work = (uint64_t)bytes, .gpu_launch = run_gpu,
                      .gpu_fetch = fetch_gpu, .scalar = run_scalar, .neon = run_neon, .ctx = &ctx,
                      .gpu_out = out_gpu, .scalar_out = out_scalar, .neon_out = out_neon,
                      .out_bytes = (uint32_t)bytes };
        bench_measure(&m);
    }
    return bench_end("conv2d");
}
