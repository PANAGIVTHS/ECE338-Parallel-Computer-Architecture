/*
 * jacobi: one sweep of the 2D Laplace equation on the GPU (benchmark; host.c
 * times it against the A9). A lane owns a column and walks down the grid
 * (jacobi.h).
 */
#include "gpgpu_device.h"
#include "jacobi.h"

GPGPU_DEVICE int dev_in[JACOBI_MAX_POINTS] __attribute__((aligned(128)));
GPGPU_DEVICE int dev_out[JACOBI_MAX_POINTS] __attribute__((aligned(128)));

/* width: a multiple of 32. Launch over gpgpu_dim3(1). */
GPGPU_GLOBAL void jacobi_gpu(const int *in, int *out, int width, int height)
{
    jacobi_lane(in, out, width, height, (int)gpgpu_thread_idx(), (int)GPGPU_BLOCK_SIZE);
}
