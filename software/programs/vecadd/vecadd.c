/*
 * vecadd: c = a + b, one element per thread. The example of the manual's
 * "Writing kernels" page.
 */
#include "gpgpu_device.h"
#include "vecadd.h"

/* The vectors, in the GPU's global memory. The host fills a and b and reads c. */
GPGPU_DEVICE int a[VECADD_MAX];
GPGPU_DEVICE int b[VECADD_MAX];
GPGPU_DEVICE int c[VECADD_MAX];

/* Thread i of the grid adds element i. Launch one block per 32 elements. */
GPGPU_GLOBAL void vecadd(const int *x, const int *y, int *sum)
{
    unsigned int i = gpgpu_block_idx_x() * gpgpu_block_dim() + gpgpu_thread_idx();

    sum[i] = x[i] + y[i];
}
