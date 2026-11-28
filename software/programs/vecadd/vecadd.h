#ifndef vecadd_h
#define vecadd_h

#include "../gpgpu_math.h"

/*
 * Vector addition, c[i] = a[i] + b[i] for 32-bit integers: the
 * bandwidth-bound end of the benchmarks (two loads, one store and one add per
 * element).
 *
 * One body for every target. The GPU calls it with first = lane id and
 * stride = GPGPU_NUM_CORES, so the lanes of one iteration touch consecutive
 * words (one DDR burst per load or store). A CPU calls it with first = 0 and
 * stride = 1, the plain sequential loop.
 *
 * On the GPU, n must be a multiple of GPGPU_NUM_CORES: the loop condition is
 * then the same on every lane (branches follow lane 0; no divergence yet).
 */
INLINE void vecadd(const int *a, const int *b, int *c, unsigned int n,
                   unsigned int first, unsigned int stride)
{
    for (unsigned int i = first; i < n; i += stride)
        c[i] = a[i] + b[i];
}

/* The largest n of the benchmark: the size of the GPU's buffers. */
#define VECADD_MAX_N 262144u

#endif /* vecadd_h */
