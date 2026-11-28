/*
 * vecadd: c[i] = a[i] + b[i] on the GPU (benchmark; host.c times it against
 * the A9). One block of 32 lanes walks the vectors with stride 32 (vecadd.h),
 * so the lanes of one step read and write consecutive words.
 */
#include "gpgpu_device.h"
#include "vecadd.h"

GPGPU_DEVICE int dev_a[VECADD_MAX_N] __attribute__((aligned(128)));
GPGPU_DEVICE int dev_b[VECADD_MAX_N] __attribute__((aligned(128)));
GPGPU_DEVICE int dev_c[VECADD_MAX_N] __attribute__((aligned(128)));

/* n: a multiple of 32. Launch over gpgpu_dim3(1) (any grid works). */
GPGPU_GLOBAL void vecadd_gpu(const int *a, const int *b, int *c, unsigned int n)
{
    vecadd(a, b, c, n, gpgpu_block_idx_x() * GPGPU_BLOCK_SIZE + gpgpu_thread_idx(),
           gpgpu_grid_dim_x() * GPGPU_BLOCK_SIZE);
}
