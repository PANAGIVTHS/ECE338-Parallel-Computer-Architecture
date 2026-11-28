#ifndef conv2d_h
#define conv2d_h

#include "../gpgpu_math.h"

/*
 * Sobel edge magnitude, two 3x3 convolutions of an 8-bit grayscale image:
 * out = min(255, |gx| + |gy|) for every interior pixel; the border pixels of
 * out are 0 (the first and last row are left as they are: clear them first).
 *
 * GPU: a lane owns 4 neighbouring columns, x .. x + 3 (one word), and walks
 * down the image with the 3x3 window in registers: three words per row (the
 * word left of x, the word at x and the word right of it), so each new row
 * costs three coalesced word loads for 4 outputs and one word store.
 * The 32 lanes of a block take 32 consecutive words, and the grid has a
 * block per 4 * 32 columns (conv2d.c). width must be a multiple of
 * 4 * GPGPU_NUM_CORES on the GPU.
 *
 * CPU: the plain per-pixel loop over the same formula.
 */

/* Column c (-1 .. 4) of the row whose words are l, m, r around x. */
INLINE int conv2d_px(unsigned int l, unsigned int m, unsigned int r, int c)
{
    if (c < 0)
        return (int)(l >> 24);
    if (c > 3)
        return (int)(r & 255u);
    return (int)((m >> (8 * c)) & 255u);
}

INLINE int conv2d_mag(int gx, int gy)
{
    return min255(abs_int(gx) + abs_int(gy));
}

/* The 4 outputs of one row, from the rows above (t), at (m) and below (b). */
INLINE unsigned int conv2d_word(unsigned int tl, unsigned int tm, unsigned int tr,
                                unsigned int ml, unsigned int mm, unsigned int mr,
                                unsigned int bl, unsigned int bm, unsigned int br)
{
    int v[6], h[6];
    unsigned int word = 0;

    /* v: vertical [1 2 1] sums (for gx), h: bottom minus top (for gy). */
#pragma GCC unroll 6
    for (int c = -1; c <= 4; c++) {
        int t = conv2d_px(tl, tm, tr, c);
        int m = conv2d_px(ml, mm, mr, c);
        int b = conv2d_px(bl, bm, br, c);

        v[c + 1] = t + 2 * m + b;
        h[c + 1] = b - t;
    }
#pragma GCC unroll 4
    for (int k = 0; k < 4; k++) {
        int gx = v[k + 2] - v[k];
        int gy = h[k] + 2 * h[k + 1] + h[k + 2];

        word |= (unsigned int)conv2d_mag(gx, gy) << (8 * k);
    }
    return word;
}

/* Columns x .. x + 3 of rows 1 .. height - 2; x is a multiple of 4. */
INLINE void conv2d_strip(const unsigned char *in, unsigned char *out, int width, int height, int x)
{
    const unsigned int *row = (const unsigned int *)(in + x);
    int words = width >> 2;
    unsigned int tl = row[-1], tm = row[0], tr = row[1];
    unsigned int ml = row[words - 1], mm = row[words], mr = row[words + 1];
    /* Output bytes at column 0 and width - 1 are border pixels: 0. */
    unsigned int keep = ~((0xFFu & (unsigned int)mask_of(x == 0)) |
                          (0xFF000000u & (unsigned int)mask_of(x + 4 == width)));
    unsigned int *dst = (unsigned int *)(out + x) + words;

    row += 2 * words;
    for (int y = 1; y < height - 1; y++) {
        unsigned int bl = row[-1], bm = row[0], br = row[1];

        *dst = conv2d_word(tl, tm, tr, ml, mm, mr, bl, bm, br) & keep;
        tl = ml; tm = mm; tr = mr;
        ml = bl; mm = bm; mr = br;
        row += words;
        dst += words;
    }
}

INLINE void conv2d_cpu(const unsigned char *in, unsigned char *out, int width, int height)
{
    for (int y = 1; y < height - 1; y++) {
        const unsigned char *t = in + (y - 1) * width;
        const unsigned char *m = t + width;
        const unsigned char *b = m + width;
        unsigned char *o = out + y * width;

        o[0] = 0;
        for (int x = 1; x < width - 1; x++) {
            int gx = (t[x + 1] + 2 * m[x + 1] + b[x + 1]) - (t[x - 1] + 2 * m[x - 1] + b[x - 1]);
            int gy = (b[x - 1] + 2 * b[x] + b[x + 1]) - (t[x - 1] + 2 * t[x] + t[x + 1]);

            o[x] = (unsigned char)conv2d_mag(gx, gy);
        }
        o[width - 1] = 0;
    }
}

/* The largest image of the benchmark: the size of the GPU's buffers. */
#define CONV2D_MAX_PIXELS (1280u * 720u)
/* Readable bytes the GPU needs before and after the image (one burst). */
#define CONV2D_GUARD 128u

#endif /* conv2d_h */
