#ifndef mandel_bench_h
#define mandel_bench_h

#include "../gpgpu_math.h"
#include "../mandelbrot/mandelbrot.h"

/*
 * The Mandelbrot set at full resolution, one escape_time() (mandelbrot.h,
 * Q20 fixed point, every pixel runs all max_iter iterations) per pixel, into
 * a 0x00RRGGBB framebuffer. The compute-bound end of the benchmarks: about
 * 15 instructions per iteration and one store per pixel.
 *
 * The view is centered on (MANDEL_BENCH_CX, 0) with `step` (Q20) between
 * pixels.
 *
 * GPU: lane x0 + first of each row, stride = GPGPU_NUM_CORES, so a store
 * writes consecutive pixels (one DDR burst). width must be a multiple of
 * GPGPU_NUM_CORES on the GPU.
 */
#define MANDEL_BENCH_CX (-(3 << FP_SHIFT) / 4)

INLINE unsigned int mandel_color(int n, int max_iter)
{
    unsigned int inside = (unsigned int)mask_of(n == max_iter);
    unsigned int u = (unsigned int)n;
    unsigned int color = ((u * 9u & 255u) << 16) | ((u * 5u & 255u) << 8) | (u * 3u & 255u);

    return color & ~inside;
}

INLINE void mandel_rows(unsigned int *fb, int width, int height, int max_iter, int step,
                        int first, int stride)
{
    for (int y = 0; y < height; y++) {
        int ci = (y - (height >> 1)) * step;

        for (int x = first; x < width; x += stride) {
            int cr = MANDEL_BENCH_CX + (x - (width >> 1)) * step;
            int n = escape_time(0, 0, cr, ci, max_iter);

            fb[y * width + x] = mandel_color(n, max_iter);
        }
    }
}

/* The largest picture of the benchmark: the size of the GPU's buffer. */
#define MANDEL_BENCH_MAX_PIXELS (1280u * 720u)

#endif /* mandel_bench_h */
