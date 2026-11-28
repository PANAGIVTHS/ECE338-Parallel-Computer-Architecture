#ifndef nbody_bench_h
#define nbody_bench_h

#include "../gpgpu_math.h"
#include "../nbody/nbody.h"

/*
 * One step of the all-pairs integer n-body of software/programs/nbody (same
 * force model: nbody.h), for n bodies in GMEM instead of one per lane.
 *
 * State: four int arrays of n words, back to back: x, y, vx, vy. A step reads
 * `in` and writes `out` (separate buffers, so every body sees the positions
 * of the step before).
 *
 * GPU: a lane integrates NBODY_PER_LANE bodies, i, i + stride, ..., and reads
 * every other body once for all of them (one beat each, the same word in
 * every lane), so each pair of loads feeds NBODY_PER_LANE interactions.
 *
 * On the GPU, n must be a multiple of NBODY_PER_LANE * GPGPU_NUM_CORES.
 */
#ifndef NBODY_PER_LANE
#define NBODY_PER_LANE 2
#endif

INLINE void nbody_accumulate(int xi, int yi, int xj, int yj, int mj, int *ax, int *ay)
{
    int dx = xj - xi;
    int dy = yj - yi;
    int w = force_weight(dx, dy) * mj;

    *ax += sign_int(dx) * w;
    *ay += sign_int(dy) * w;
}

INLINE void nbody_store(const int *in, int *out, unsigned int n, unsigned int i, int ax, int ay)
{
    int vx = in[2 * n + i] + (ax >> 2);
    int vy = in[3 * n + i] + (ay >> 2);

    out[i] = in[i] + vx;
    out[n + i] = in[n + i] + vy;
    out[2 * n + i] = vx;
    out[3 * n + i] = vy;
}

INLINE void nbody_group(const int *in, int *out, unsigned int n, unsigned int i, unsigned int stride)
{
    const int *x = in;
    const int *y = in + n;
    /* Fully unrolled, so these stay in registers. */
    int xb[NBODY_PER_LANE], yb[NBODY_PER_LANE], ax[NBODY_PER_LANE], ay[NBODY_PER_LANE];

#pragma GCC unroll 8
    for (int b = 0; b < NBODY_PER_LANE; b++) {
        xb[b] = x[i + (unsigned int)b * stride];
        yb[b] = y[i + (unsigned int)b * stride];
        ax[b] = 0;
        ay[b] = 0;
    }

    for (unsigned int j = 0; j < n; j++) {
        int xj = x[j], yj = y[j], mj = body_mass(j);

#pragma GCC unroll 8
        for (int b = 0; b < NBODY_PER_LANE; b++)
            nbody_accumulate(xb[b], yb[b], xj, yj, mj, &ax[b], &ay[b]);
    }

#pragma GCC unroll 8
    for (int b = 0; b < NBODY_PER_LANE; b++)
        nbody_store(in, out, n, i + (unsigned int)b * stride, ax[b], ay[b]);
}

INLINE void nbody_lane(const int *in, int *out, unsigned int n, unsigned int first, unsigned int stride)
{
    for (unsigned int i0 = 0; i0 < n; i0 += NBODY_PER_LANE * stride)
        nbody_group(in, out, n, i0 + first, stride);
}

/* The same step, one body at a time. */
INLINE void nbody_cpu(const int *in, int *out, unsigned int n)
{
    const int *x = in;
    const int *y = in + n;

    for (unsigned int i = 0; i < n; i++) {
        int xi = x[i], yi = y[i];
        int ax = 0, ay = 0;

        for (unsigned int j = 0; j < n; j++)
            nbody_accumulate(xi, yi, x[j], y[j], body_mass(j), &ax, &ay);
        nbody_store(in, out, n, i, ax, ay);
    }
}

/* The initial state of nbody.h, repeated over n bodies. */
INLINE void nbody_init(int *state, unsigned int n)
{
    for (unsigned int i = 0; i < n; i++) {
        state[i] = init_x(i) + (int)(i >> 5) * 7;
        state[n + i] = init_y(i) + (int)(i >> 5) * 3;
        state[2 * n + i] = init_vx(i);
        state[3 * n + i] = init_vy(i);
    }
}

/* The largest n of the benchmark: the size of the GPU's buffers. */
#define NBODY_BENCH_MAX_N 2048u

#endif /* nbody_bench_h */
