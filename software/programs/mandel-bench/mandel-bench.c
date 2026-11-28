/*
 * mandel-bench: the Mandelbrot set, every pixel max_iter iterations, on the
 * GPU (benchmark; host.c times it against the A9).
 */
/* Schedule for a pipeline with a multi-cycle MUL: independent instructions
 * fill the MUL latency instead of a stall (the default tuning ignores it). */
#pragma GCC target("tune=sifive-7-series")
#include "gpgpu_device.h"
#include "mandel-bench.h"

/* 0x00RRGGBB pixels, width x height. */
GPGPU_DEVICE unsigned int dev_pixels[MANDEL_BENCH_MAX_PIXELS] __attribute__((aligned(128)));

/* width: a multiple of 32; step: Q20 between pixels. Launch over gpgpu_dim3(1). */
GPGPU_GLOBAL void mandel_gpu(unsigned int *pixels, int width, int height, int max_iter, int step)
{
    mandel_rows(pixels, width, height, max_iter, step, (int)gpgpu_thread_idx(), (int)GPGPU_BLOCK_SIZE);
}
