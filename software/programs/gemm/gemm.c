/*
 * gemm: C = A * B for n x n int32 matrices on the GPU (benchmark; host.c
 * times it against the A9). Each lane computes a GEMM_TR x GEMM_TC tile of C
 * in registers (gemm.h).
 */
/* Schedule for a pipeline with a multi-cycle MUL: independent instructions
 * fill the MUL latency instead of a stall (the default tuning ignores it). */
#pragma GCC target("tune=sifive-7-series")
#include "gpgpu_device.h"
#include "gemm.h"

/* A column-major, B and C row-major (gemm.h). */
GPGPU_DEVICE int dev_a[GEMM_MAX_N * GEMM_MAX_N] __attribute__((aligned(128)));
GPGPU_DEVICE int dev_b[GEMM_MAX_N * GEMM_MAX_N] __attribute__((aligned(128)));
GPGPU_DEVICE int dev_c[GEMM_MAX_N * GEMM_MAX_N] __attribute__((aligned(128)));

/* n: a multiple of GEMM_TC * 32. Block (x, y) computes rows GEMM_TR * y
 * onwards of the GEMM_TC * 32 columns from GEMM_TC * 32 * x: launch over
 * gpgpu_dim3(n / (GEMM_TC * 32), n / GEMM_TR). */
GPGPU_GLOBAL void gemm_gpu(const int *a, const int *b, int *c, unsigned int n)
{
    gemm_tile(a, b, c, n, gpgpu_block_idx_y() * GEMM_TR,
              gpgpu_block_idx_x() * GEMM_TC * GPGPU_BLOCK_SIZE + gpgpu_thread_idx(), GPGPU_BLOCK_SIZE);
}
