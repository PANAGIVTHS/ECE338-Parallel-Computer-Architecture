/*
 * conv2d: the Sobel edge magnitude of an 8-bit image on the GPU (benchmark;
 * host.c times it against the A9). A lane owns 4 columns (one word) and walks
 * down the image (conv2d.h); a block covers 4 * 32 columns.
 */
#include "gpgpu_device.h"
#include "conv2d.h"

/* CONV2D_GUARD bytes before and after the image: the strips at the left and
 * right edges read the word beside the image. */
GPGPU_DEVICE unsigned char dev_in[CONV2D_GUARD + CONV2D_MAX_PIXELS + CONV2D_GUARD] __attribute__((aligned(128)));
GPGPU_DEVICE unsigned char dev_out[CONV2D_MAX_PIXELS] __attribute__((aligned(128)));

/* in: the image (dev_in + CONV2D_GUARD); width: a multiple of 4 * 32. Rows 0
 * and height - 1 of out are left as they are. Block x computes the 4 * 32
 * columns from 4 * 32 * x: launch over gpgpu_dim3(width / (4 * 32)). */
GPGPU_GLOBAL void conv2d_gpu(const unsigned char *in, unsigned char *out, int width, int height)
{
    conv2d_strip(in, out, width, height,
                 (int)(4u * (gpgpu_block_idx_x() * GPGPU_BLOCK_SIZE + gpgpu_thread_idx())));
}
