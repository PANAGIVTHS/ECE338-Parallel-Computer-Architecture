/*
 * nbody-bench: one all-pairs step of n bodies on the GPU (benchmark; host.c
 * times it against the A9), the force model of programs/nbody.
 */
/* Schedule for a pipeline with a multi-cycle MUL: independent instructions
 * fill the MUL latency instead of a stall (the default tuning ignores it). */
#pragma GCC target("tune=sifive-7-series")
#include "gpgpu_device.h"
#include "nbody-bench.h"

/* The state: x, y, vx, vy arrays of n words each, back to back. */
GPGPU_DEVICE int dev_in[4 * NBODY_BENCH_MAX_N] __attribute__((aligned(128)));
GPGPU_DEVICE int dev_out[4 * NBODY_BENCH_MAX_N] __attribute__((aligned(128)));

/* n: a multiple of NBODY_PER_LANE * 32. Launch over gpgpu_dim3(1). */
GPGPU_GLOBAL void nbody_gpu(const int *in, int *out, unsigned int n)
{
    nbody_lane(in, out, n, gpgpu_thread_idx(), GPGPU_BLOCK_SIZE);
}
