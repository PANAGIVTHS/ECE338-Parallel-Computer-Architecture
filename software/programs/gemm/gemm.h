#ifndef gemm_h
#define gemm_h

#include "../gpgpu_math.h"

/*
 * Integer matrix multiply, C = A * B, n x n int32 matrices: B and C in
 * row-major order, A in column-major order (a[k * n + i] is A[i][k]), on both
 * targets. Products wrap modulo 2^32, like C's unsigned arithmetic.
 *
 * GPU: a lane computes a register tile of GEMM_TR rows by GEMM_TC columns.
 * Its columns are j, j + stride, ... (stride = GPGPU_NUM_CORES), so the B
 * loads of one k are GEMM_TC coalesced row segments, and the A loads are
 * GEMM_TR consecutive words that every lane reads at once (one beat each).
 * Per k that is GEMM_TR + GEMM_TC loads for GEMM_TR * GEMM_TC multiply-adds.
 * With A column-major, the A words of one k are consecutive and A and B
 * advance by the same n words, which keeps the 16 accumulators in registers.
 * A block of 32 lanes computes one GEMM_TR x (GEMM_TC * 32) tile of C
 * (gemm.c): the grid has a block per tile.
 *
 * CPU: the i-k-j loop order, the usual cache-friendly order that GCC
 * vectorizes with NEON.
 *
 * On the GPU, n must be a multiple of GEMM_TR and of GEMM_TC * GPGPU_NUM_CORES.
 */
#define GEMM_TR 4
#define GEMM_TC 4

/* One row of the tile: four multiply-adds of a broadcast A word. */
#define GEMM_ROW(x, r)                                                           \
    do {                                                                         \
        c##r##0 += (x) * b0; c##r##1 += (x) * b1;                                \
        c##r##2 += (x) * b2; c##r##3 += (x) * b3;                                \
    } while (0)

INLINE void gemm_tile(const int *a, const int *b, int *c, unsigned int n,
                      unsigned int i0, unsigned int j, unsigned int stride)
{
    const int *ak = a + i0;
    const int *bk = b + j;
    const int *b_end = bk + n * n;
    int c00 = 0, c01 = 0, c02 = 0, c03 = 0, c10 = 0, c11 = 0, c12 = 0, c13 = 0;
    int c20 = 0, c21 = 0, c22 = 0, c23 = 0, c30 = 0, c31 = 0, c32 = 0, c33 = 0;

    do {
        int b0 = bk[0];
        int b1 = bk[stride];
        int b2 = bk[2 * stride];
        int b3 = bk[3 * stride];

        GEMM_ROW(ak[0], 0);
        GEMM_ROW(ak[1], 1);
        GEMM_ROW(ak[2], 2);
        GEMM_ROW(ak[3], 3);
        ak += n;
        bk += n;
    } while (bk != b_end);

    int *c0 = c + i0 * n + j;

    c0[0] = c00; c0[stride] = c01; c0[2 * stride] = c02; c0[3 * stride] = c03; c0 += n;
    c0[0] = c10; c0[stride] = c11; c0[2 * stride] = c12; c0[3 * stride] = c13; c0 += n;
    c0[0] = c20; c0[stride] = c21; c0[2 * stride] = c22; c0[3 * stride] = c23; c0 += n;
    c0[0] = c30; c0[stride] = c31; c0[2 * stride] = c32; c0[3 * stride] = c33;
}

#undef GEMM_ROW

INLINE void gemm_cpu(const int *a, const int *b, int *c, unsigned int n)
{
    for (unsigned int i = 0; i < n; i++) {
        int *ci = c + i * n;

        for (unsigned int j = 0; j < n; j++)
            ci[j] = 0;
        for (unsigned int k = 0; k < n; k++) {
            int aik = a[k * n + i];
            const int *bk = b + k * n;

            for (unsigned int j = 0; j < n; j++)
                ci[j] += aik * bk[j];
        }
    }
}

/* The largest n of the benchmark: the size of the GPU's buffers. */
#define GEMM_MAX_N 512u

#endif /* gemm_h */
