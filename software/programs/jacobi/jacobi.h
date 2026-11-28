#ifndef jacobi_h
#define jacobi_h

#include "../gpgpu_math.h"

/*
 * One Jacobi sweep of the 2D Laplace equation on an int32 grid (fixed point):
 * out[y][x] = (in[y-1][x] + in[y+1][x] + in[y][x-1] + in[y][x+1]) >> 2 for
 * every interior point; the border of out is a copy of the border of in
 * (fixed boundary values). Rows are width words apart.
 *
 * GPU: a lane owns column x and walks down the grid, keeping the points
 * above and at the row in registers, so each new row costs three loads (the
 * point below, left and right) and one store, all coalesced over the lanes.
 * width must be a multiple of GPGPU_NUM_CORES on the GPU.
 *
 * CPU: the plain row-by-row loop over the same formula.
 */

INLINE void jacobi_column(const int *in, int *out, int width, int height, int x)
{
    /* Columns 0 and width - 1 copy in: their stencil value is dropped. */
    int border = mask_of((x == 0) | (x == width - 1));
    const int *p = in + width + x;
    int *q = out + width + x;
    int up = in[x];
    int mid = p[0];

    out[x] = up;
    for (int y = 1; y < height - 1; y++) {
        int down = p[width];
        int value = (up + down + p[-1] + p[1]) >> 2;

        *q = select_mask(border, mid, value);
        up = mid;
        mid = down;
        p += width;
        q += width;
    }
    *q = mid;
}

INLINE void jacobi_lane(const int *in, int *out, int width, int height, int first, int stride)
{
    for (int x = first; x < width; x += stride)
        jacobi_column(in, out, width, height, x);
}

INLINE void jacobi_cpu(const int *in, int *out, int width, int height)
{
    for (int x = 0; x < width; x++) {
        out[x] = in[x];
        out[(height - 1) * width + x] = in[(height - 1) * width + x];
    }
    for (int y = 1; y < height - 1; y++) {
        const int *p = in + y * width;
        int *q = out + y * width;

        q[0] = p[0];
        for (int x = 1; x < width - 1; x++)
            q[x] = (p[x - width] + p[x + width] + p[x - 1] + p[x + 1]) >> 2;
        q[width - 1] = p[width - 1];
    }
}

/* The largest grid of the benchmark: the size of the GPU's buffers. */
#define JACOBI_MAX_POINTS (512u * 512u)

#endif /* jacobi_h */
