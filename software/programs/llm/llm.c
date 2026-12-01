/*
 * llm: the GPU kernels of the integer transformer (llm.h). Each one is the
 * operation of the same name in tools/intmodel.py, bit for bit.
 *
 * The 32 lanes run in lockstep and every branch must go the same way in all of
 * them: loop bounds and divisions use only values that are the same in every
 * lane (sizes, a vector's max, a softmax sum), and per-lane choices are masks.
 * A lane with nothing to do in a vector's last chunk repeats the last element:
 * it reads and writes the same values as the lane that owns it.
 */
#include "llm.h"

#ifdef __riscv

#include "gpgpu_device.h"
#include "gpgpu_math.h"
#include "llm_font.h"

#define LANES GPGPU_NUM_CORES

typedef int64_t i64;
typedef uint64_t u64;

/* ---- Activations (GMEM) ------------------------------------------------ */

GPGPU_DEVICE int32_t llm_x[LLM_MAX_DIM];        /* hidden state */
GPGPU_DEVICE int32_t llm_q[LLM_MAX_DIM];        /* query */
GPGPU_DEVICE int32_t llm_att[LLM_MAX_DIM];      /* attention output */
GPGPU_DEVICE int32_t llm_h1[LLM_MAX_HIDDEN];    /* FFN gate, then SwiGLU */
GPGPU_DEVICE int32_t llm_h3[LLM_MAX_HIDDEN];    /* FFN up */
GPGPU_DEVICE int32_t llm_logits[LLM_MAX_VOCAB];
GPGPU_DEVICE int8_t llm_xq[LLM_MAX_HIDDEN] __attribute__((aligned(128))); /* a matrix input */
GPGPU_DEVICE int32_t llm_scale[2];              /* its scale: s_m, s_x */
GPGPU_DEVICE int32_t llm_probs[LLM_MAX_LAYERS * LLM_MAX_HEADS * LLM_MAX_SEQ]; /* [layer][head][pos] weights */
GPGPU_DEVICE int32_t llm_token[2];              /* argmax: index, value */
GPGPU_DEVICE llm_attention_t llm_attn;          /* attention's settings */

/* Display (llm.h): top 5, attention heat, the screen's panels and cells */
GPGPU_DEVICE int32_t llm_top[15];               /* 5 indices, 5 logits, 5 probabilities (Q16) */
GPGPU_DEVICE int32_t llm_heat[LLM_MAX_LAYERS * LLM_HEAT_BINS];
GPGPU_DEVICE llm_screen_t llm_screen;
GPGPU_DEVICE llm_panel_t llm_panels[LLM_MAX_PANELS];
GPGPU_DEVICE uint32_t llm_tiles[LLM_TILES_X * LLM_TILES_Y];
GPGPU_DEVICE uint8_t llm_text[LLM_TEXT_BYTES];
GPGPU_DEVICE uint8_t llm_attr[LLM_TEXT_BYTES];
GPGPU_DEVICE uint32_t llm_palette[LLM_PALETTE_WORDS];
GPGPU_DEVICE uint32_t llm_rows[LLM_FB_HEIGHT];  /* background colour per screen row */
GPGPU_CONSTANT const uint32_t llm_font[LLM_FONT_WORDS] = LLM_FONT_INIT;

/* Shared memory for the reductions across the lanes, and the top-5 merge */
GPGPU_SHARED volatile int32_t red_a[LANES];
GPGPU_SHARED volatile int32_t red_b[LANES];
GPGPU_SHARED volatile int32_t top_v[5 * LANES];
GPGPU_SHARED volatile int32_t top_i[5 * LANES];

/* ---- Lane helpers ------------------------------------------------------ */

static inline int lane(void) { return (int)gpgpu_thread_idx(); }

/* mask_of hides the masks from GCC, which would turn these back into branches */
INLINE int32_t imin(int32_t a, int32_t b) { return select_mask(mask_of(a < b), a, b); }
INLINE int32_t imax(int32_t a, int32_t b) { return select_mask(mask_of(a > b), a, b); }

/* Round-to-nearest arithmetic shift of a 64-bit value; s is the same in every lane. */
INLINE i64 rsr64(i64 v, int s)
{
    if (s <= 0)
        return v << (-s);
    return (v + ((i64)1 << (s - 1))) >> s;
}

/* Butterfly reductions: every lane ends with the result. */
INLINE int32_t lanes_max(int32_t v)
{
    const int l = lane();
    for (int k = LANES / 2; k > 0; k >>= 1) {
        red_a[l] = v;
        gpgpu_syncthreads();
        int32_t o = red_a[l ^ k];
        gpgpu_syncthreads();
        v = imax(v, o);
    }
    return v;
}

INLINE int32_t lanes_sum(int32_t v)
{
    const int l = lane();
    for (int k = LANES / 2; k > 0; k >>= 1) {
        red_a[l] = v;
        gpgpu_syncthreads();
        int32_t o = red_a[l ^ k];
        gpgpu_syncthreads();
        v += o;
    }
    return v;
}

INLINE i64 lanes_sum64(i64 v)
{
    const int l = lane();
    for (int k = LANES / 2; k > 0; k >>= 1) {
        red_a[l] = (int32_t)v;
        red_b[l] = (int32_t)(v >> 32);
        gpgpu_syncthreads();
        i64 o = (i64)(((u64)(uint32_t)red_b[l ^ k] << 32) | (uint32_t)red_a[l ^ k]);
        gpgpu_syncthreads();
        v += o;
    }
    return v;
}

/* ---- Uniform scalar math (same inputs in every lane) ------------------- */

static u64 udiv64_uniform(u64 n, u64 d)
{
    u64 q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) {
            r -= d;
            q |= (u64)1 << i;
        }
    }
    return q;
}

/* floor(sqrt(n)), like Python's math.isqrt */
static u64 isqrt64_uniform(u64 n)
{
    u64 res = 0, bit = (u64)1 << 62;
    while (bit > n)
        bit >>= 2;
    while (bit != 0) {
        if (n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

/* n * 2^-base as m * 2^-e with m in [2^30, 2^31), truncating (intmodel.normalize) */
static void normalize(u64 n, int base, int32_t *m, int32_t *e)
{
    if (n == 0) {
        *m = 1 << 30;
        *e = 0;
        return;
    }
    int b = 0;
    for (u64 t = n; t != 0; t >>= 1)
        b++;
    if (b > 31) {
        *m = (int32_t)(n >> (b - 31));
        *e = base - (b - 31);
    } else {
        *m = (int32_t)(n << (31 - b));
        *e = base + (31 - b);
    }
}

/* e^-d for d >= 0 in Q16: 2^-(d log2 e), a shift and a table with linear steps */
INLINE int32_t exp_neg(int32_t d, const int32_t *table)
{
    i64 y = rsr64((i64)d * LLM_LOG2E_Q16, 16);
    int32_t gone = mask_of((int32_t)(y >> 21)); /* a shift of 32 or more */
    int32_t n = (int32_t)(y >> 16) & 31;
    int32_t f = (int32_t)y & 0xFFFF;
    int32_t i = f >> 8, fr = f & 0xFF;
    int32_t a = table[i], b = table[i + 1];
    int32_t v = a + (((b - a) * fr) >> 8);
    return (v >> n) & ~gone;
}

/* ---- Kernels ----------------------------------------------------------- */

/*
 * x = int8 vector of n values and its scale. With norm, RMSNorm with gain g
 * first: the 1/rms factor only changes the scale, so q = round(127 t / max|t|)
 * of t = x * g. Launch over 1 block; n a multiple of 32.
 */
GPGPU_GLOBAL void llm_quant(const int32_t *x, const int32_t *g, int n, int norm, int8_t *out, int32_t *scale)
{
    const int l = lane();
    const int iters = n / LANES;
    u64 sq = 1;

    if (norm) {
        i64 ss = 0;
        for (int i = 0; i < iters; i++) {
            int32_t v = x[l + LANES * i];
            ss += (i64)v * v;
        }
        ss = lanes_sum64(ss);
        sq = isqrt64_uniform(udiv64_uniform((u64)ss, (u64)n) + LLM_EPS_Q32);
        if (sq == 0)
            sq = 1;
    }

    int32_t m = 0;
    for (int i = 0; i < iters; i++) {
        int32_t v = x[l + LANES * i];
        int32_t t = norm ? (int32_t)rsr64((i64)v * g[l + LANES * i], LLM_G_FRAC) : v;
        m = imax(m, abs_int(t));
    }
    m = lanes_max(m);
    uint32_t r = m != 0 ? udiv_uniform(127u << 24, (uint32_t)m) : 0;

    for (int i = 0; i < iters; i++) {
        int32_t v = x[l + LANES * i];
        int32_t t = norm ? (int32_t)rsr64((i64)v * g[l + LANES * i], LLM_G_FRAC) : v;
        int32_t q = (t * (int32_t)r + (1 << 23)) >> 24;
        out[l + LANES * i] = (int8_t)imax(imin(q, 127), -127);
    }

    int32_t s_m, s_x;
    if (norm)
        normalize(udiv64_uniform((u64)(uint32_t)m << 32, 127 * sq), 32, &s_m, &s_x);
    else
        normalize(udiv64_uniform((u64)(uint32_t)m << 32, 127), 48, &s_m, &s_x);
    if (m == 0) {
        s_m = 1 << 30;
        s_x = 0;
    }
    scale[0] = s_m;
    scale[1] = s_x;
}

/* The four signed bytes of a word, multiplied pairwise and summed */
INLINE int32_t dot4(uint32_t a, uint32_t b)
{
    return ((int32_t)(a << 24) >> 24) * ((int32_t)(b << 24) >> 24) +
           ((int32_t)(a << 16) >> 24) * ((int32_t)(b << 16) >> 24) +
           ((int32_t)(a << 8) >> 24) * ((int32_t)(b << 8) >> 24) +
           ((int32_t)a >> 24) * ((int32_t)b >> 24);
}

/*
 * out = W xq in Q16 (+ out when accumulate). W is tiled
 * (tools/intmodel.tile_matrix): word j of the 32 rows of a block is
 * consecutive, one 128-byte burst per load. Each lane computes R rows, one in
 * each of R consecutive 32-row blocks, so every word of x it loads (the same in
 * all lanes, a full DDR round trip) and unpacks serves R rows: a launch over
 * rows_pad / 32 / R blocks, R dividing rows_pad / 32. The sums are the same as
 * one row per lane, so the results are too. (R = 8 would spill: 176 bytes of
 * stack, a lane has 128.) The input is llm_xq with its
 * scale llm_scale; info packs cols_pad (bits 0-15), ew (16-23) and accumulate
 * (bit 31), so the entry code keeps only 4 parameters on the lane's stack.
 */
INLINE void gemv_rows(const uint32_t *w, const int32_t *wm, int32_t *out, uint32_t info, const int R)
{
    const uint32_t *xq = (const uint32_t *)llm_xq;
    const int cols_pad = (int)(info & 0xFFFFu), ew = (int)((info >> 16) & 0xFFu);
    const int accumulate = (int)(info >> 31);
    const int l = lane();
    const uint32_t b = gpgpu_block_idx_x();
    const int words = cols_pad >> 2;
    const uint32_t block_words = (uint32_t)words * LANES;
    const uint32_t *row = w + b * (uint32_t)R * block_words + l;
    int32_t acc[R];

#pragma GCC unroll 8
    for (int k = 0; k < R; k++)
        acc[k] = 0;
    for (int j = 0; j < words; j++) {
        uint32_t xv = xq[j];
        int32_t x0 = (int32_t)(xv << 24) >> 24, x1 = (int32_t)(xv << 16) >> 24;
        int32_t x2 = (int32_t)(xv << 8) >> 24, x3 = (int32_t)xv >> 24;
#pragma GCC unroll 8
        for (int k = 0; k < R; k++) {
            uint32_t wv = row[k * block_words + j * LANES];
            acc[k] += ((int32_t)(wv << 24) >> 24) * x0 + ((int32_t)(wv << 16) >> 24) * x1 +
                      ((int32_t)(wv << 8) >> 24) * x2 + ((int32_t)wv >> 24) * x3;
        }
    }

    const uint32_t s_m = (uint32_t)llm_scale[0];
    const int shift = ew + llm_scale[1] - 47;
#pragma GCC unroll 8
    for (int k = 0; k < R; k++) {
        const int r = ((int)b * R + k) * LANES + l;
        uint32_t c = (uint32_t)(((u64)(uint32_t)wm[r] * s_m) >> 31);
        int32_t y = (int32_t)rsr64((i64)acc[k] * (int32_t)c, shift);
        if (accumulate)
            y += out[r];
        out[r] = y;
    }
}

#define LLM_GEMV(R)                                                                              \
    GPGPU_GLOBAL void llm_gemv##R(const uint32_t *w, const int32_t *wm, int32_t *out, uint32_t info) \
    {                                                                                            \
        gemv_rows(w, wm, out, info, R);                                                          \
    }
LLM_GEMV(1)
LLM_GEMV(2)
LLM_GEMV(3)
LLM_GEMV(4)

/* x = row tok of the embedding (int8 per row) in Q16. Launch over 1 block. */
GPGPU_GLOBAL void llm_embed(const uint32_t *w, const int32_t *wm, int ew, int cols_pad, int tok, int n, int32_t *x)
{
    const int l = lane();
    const uint32_t *base = w + (uint32_t)(tok >> 5) * (uint32_t)(cols_pad >> 2) * LANES + (tok & 31);
    uint32_t c = (uint32_t)(((u64)(uint32_t)wm[tok] << 30) >> 31);

    for (int i = 0; i < n / LANES; i++) {
        int d = l + LANES * i;
        uint32_t word = base[(d >> 2) * LANES];
        int32_t q = (int32_t)(word << (24 - 8 * (d & 3))) >> 24;
        x[d] = (int32_t)rsr64((i64)q * (int32_t)c, ew + 30 - 47);
    }
}

INLINE void rotate(int32_t *v, int pairs, const int32_t *table)
{
    const int l = lane();
    for (int i = 0; i < (pairs + LANES - 1) / LANES; i++) {
        int p = imin(l + LANES * i, pairs - 1);
        int32_t a = v[2 * p], b = v[2 * p + 1];
        int32_t c = table[2 * p], s = table[2 * p + 1];
        v[2 * p] = (int32_t)rsr64((i64)a * c - (i64)b * s, LLM_ROPE_FRAC);
        v[2 * p + 1] = (int32_t)rsr64((i64)a * s + (i64)b * c, LLM_ROPE_FRAC);
    }
}

/* RoPE of q (nq values) and k (nk) at one position: table = that position's
 * cos, sin per pair. Launch over 1 block. */
GPGPU_GLOBAL void llm_rope(int32_t *q, int nq, int32_t *k, int nk, const int32_t *table)
{
    rotate(q, nq / 2, table);
    rotate(k, nk / 2, table);
}

/*
 * Attention of head h = block x at position a->pos: scores against the cached
 * keys, softmax, and the weighted sum of the cached values into a->out.
 * k_cache and v_cache are this layer's [pos][kv_dim]; probs holds seq words
 * per head. Launch over n_heads blocks.
 */
GPGPU_GLOBAL void llm_attention(const llm_attention_t *a)
{
    const int32_t *q = (const int32_t *)a->q, *k_cache = (const int32_t *)a->k_cache;
    const int32_t *v_cache = (const int32_t *)a->v_cache, *exp_table = (const int32_t *)a->exp_table;
    int32_t *probs = (int32_t *)a->probs, *out = (int32_t *)a->out;
    const int pos = a->pos, hs = a->head_size, kv_dim = a->kv_dim, kv_mul = a->kv_mul, isq = a->isq;
    const int seq = a->seq;
    const int l = lane();
    const uint32_t h = gpgpu_block_idx_x();
    const int kv_off = (int)udiv_uniform(h, (uint32_t)kv_mul) * hs;
    const int32_t *qh = q + h * (uint32_t)hs;
    int32_t *p = probs + h * (uint32_t)seq;
    const int chunks = (pos + LANES) / LANES;

    int32_t mx = INT32_MIN;
    for (int c = 0; c < chunks; c++) {
        int t = imin(l + LANES * c, pos);
        const int32_t *kt = k_cache + t * kv_dim + kv_off;
        i64 dot = 0;
        for (int d = 0; d < hs; d++)
            dot += (i64)qh[d] * kt[d];
        int32_t d16 = (int32_t)rsr64(dot, 16);
        int32_t score = (int32_t)rsr64((i64)d16 * isq, 16);
        p[t] = score;
        mx = imax(mx, score);
    }
    mx = lanes_max(mx);

    int32_t total = 0;
    for (int c = 0; c < chunks; c++) {
        int t = l + LANES * c;
        int32_t valid = mask_of(t <= pos);
        t = imin(t, pos);
        int32_t e = exp_neg(mx - p[t], exp_table);
        p[t] = e;
        total += e & valid;
    }
    total = lanes_sum(total);
    uint32_t r = udiv_uniform(1u << 31, (uint32_t)total);
    for (int c = 0; c < chunks; c++) {
        int t = imin(l + LANES * c, pos);
        p[t] = (int32_t)(((uint32_t)p[t] * r) >> 15);
    }
    gpgpu_syncthreads();

    for (int c = 0; c < (hs + LANES - 1) / LANES; c++) {
        int d = imin(l + LANES * c, hs - 1);
        const int32_t *vd = v_cache + kv_off + d;
        i64 acc = 0;
        for (int t = 0; t <= pos; t++)
            acc += (i64)p[t] * vd[t * kv_dim];
        out[h * (uint32_t)hs + d] = (int32_t)rsr64(acc, 16);
    }
}

/* h1 = SiLU(h1) * h3 (n values): sigmoid from a table over [-8, 8] with linear
 * steps. Launch over 1 block. */
GPGPU_GLOBAL void llm_swiglu(int32_t *h1, const int32_t *h3, const int32_t *sig_table, int n)
{
    const int l = lane();
    for (int i = 0; i < n / LANES; i++) {
        int d = l + LANES * i;
        int32_t a = h1[d];
        int32_t z = imax(imin(a + (8 << 16), (16 << 16) - 1), 0);
        int32_t j = z >> 12, fr = z & 0xFFF;
        int32_t s0 = sig_table[j], s1 = sig_table[j + 1];
        int32_t sg = s0 + (((s1 - s0) * fr) >> 12);
        int32_t silu = (int32_t)(((i64)a * sg) >> 16);
        h1[d] = (int32_t)rsr64((i64)silu * h3[d], 16);
    }
}

/* The first index of the largest of n values (n a multiple of 32), and the
 * value. Launch over 1 block. */
GPGPU_GLOBAL void llm_argmax(const int32_t *v, int n, int32_t *result)
{
    const int l = lane();
    int32_t best = INT32_MIN, at = 0;

    for (int i = 0; i < n / LANES; i++) {
        int32_t x = v[l + LANES * i];
        int32_t m = mask_of(x > best);
        best = select_mask(m, x, best);
        at = select_mask(m, l + LANES * i, at);
    }
    for (int k = LANES / 2; k > 0; k >>= 1) {
        red_a[l] = best;
        red_b[l] = at;
        gpgpu_syncthreads();
        int32_t ob = red_a[l ^ k], oa = red_b[l ^ k];
        gpgpu_syncthreads();
        int32_t m = mask_of((ob > best) | ((ob == best) & (oa < at)));
        best = select_mask(m, ob, best);
        at = select_mask(m, oa, at);
    }
    result[0] = at;
    result[1] = best;
}

/* ---- Display kernels (only launched with the display on) -------------- */

/*
 * The 5 largest of n logits (the first index wins ties, so top[0] is
 * llm_argmax's token) and their softmax probabilities in Q16. Each lane keeps
 * its own sorted 5 with masks; the 160 candidates are then merged in shared
 * memory, the same way in every lane. Launch over 1 block.
 */
GPGPU_GLOBAL void llm_topk(const int32_t *v, int n, const int32_t *exp_table, int32_t *result)
{
    const int l = lane();
    int32_t bv[5], bi[5];

    #pragma GCC unroll 5

    for (int k = 0; k < 5; k++) {
        bv[k] = INT32_MIN;
        bi[k] = 0;
    }
    for (int i = 0; i < n / LANES; i++) {
        int32_t x = v[l + LANES * i], at = l + LANES * i;
        int32_t c[5];
        #pragma GCC unroll 5
        for (int k = 0; k < 5; k++)
            c[k] = mask_of(x > bv[k]);
        #pragma GCC unroll 5
        for (int k = 4; k > 0; k--) {
            bv[k] = select_mask(c[k - 1], bv[k - 1], select_mask(c[k], x, bv[k]));
            bi[k] = select_mask(c[k - 1], bi[k - 1], select_mask(c[k], at, bi[k]));
        }
        bv[0] = select_mask(c[0], x, bv[0]);
        bi[0] = select_mask(c[0], at, bi[0]);
    }
    #pragma GCC unroll 5
    for (int k = 0; k < 5; k++) {
        top_v[5 * l + k] = bv[k];
        top_i[5 * l + k] = bi[k];
    }
    gpgpu_syncthreads();

    int32_t tv[5], ti[5];
    #pragma GCC unroll 5
    for (int k = 0; k < 5; k++) {
        int32_t best = INT32_MIN, idx = 0x7FFFFFFF, slot = 0;
        for (int j = 0; j < 5 * LANES; j++) {
            int32_t ov = top_v[j], oi = top_i[j];
            int32_t m = mask_of((ov > best) | ((ov == best) & (oi < idx)));
            best = select_mask(m, ov, best);
            idx = select_mask(m, oi, idx);
            slot = select_mask(m, j, slot);
        }
        tv[k] = best;
        ti[k] = idx;
        gpgpu_syncthreads();
        top_v[slot] = INT32_MIN; /* the same store in every lane */
        top_i[slot] = 0x7FFFFFFF;
        gpgpu_syncthreads();
    }

    int32_t total = 0;
    for (int i = 0; i < n / LANES; i++)
        total += exp_neg(tv[0] - v[l + LANES * i], exp_table);
    total = lanes_sum(total);
    #pragma GCC unroll 5
    for (int k = 0; k < 5; k++) {
        u64 e = (u64)(uint32_t)exp_neg(tv[0] - tv[k], exp_table);
        result[k] = ti[k];
        result[5 + k] = tv[k];
        result[10 + k] = (int32_t)udiv64_uniform(e << 16, (u64)(uint32_t)total);
    }
}

/*
 * Attention heat of layer = block x: for each of `bins` position bins
 * (binw positions each, up to pos), the largest over its positions of the
 * weights summed over the heads (Q16; nh * 65536 at most). probs is
 * [layer][head][seq]. Launch over n_layers blocks.
 */
GPGPU_GLOBAL void llm_heat_bins(const int32_t *probs, int nh, int seq, int pos, int bins, int binw, int32_t *out)
{
    const int l = lane();
    const uint32_t layer = gpgpu_block_idx_x();
    const int32_t *pl = probs + layer * (uint32_t)nh * (uint32_t)seq;

    for (int c = 0; c < (bins + LANES - 1) / LANES; c++) {
        int b = imin(l + LANES * c, bins - 1);
        int32_t m = 0;
        for (int i = 0; i < binw; i++) {
            int t = b * binw + i;
            int32_t valid = mask_of(t <= pos);
            t = imin(t, pos);
            int32_t sum = 0;
            for (int h = 0; h < nh; h++)
                sum += pl[h * seq + t];
            m = imax(m, sum & valid);
        }
        out[layer * (uint32_t)bins + b] = m;
    }
}

/*
 * Draw the screen's dirty tiles: block b draws tile tiles[b], 32 x 16 pixels,
 * lane i its column i. The tile's panel is the same in every lane; in a text
 * panel the tile lies in one row of cells (y0 a multiple of 16, cells at least
 * 16 high), so each lane loads its cell, colours and glyph once and then
 * stores 16 rows. Launch over the number of dirty tiles.
 */
GPGPU_GLOBAL void llm_draw(const llm_screen_t *sc)
{
    const int l = lane();
    const uint32_t tile = ((const uint32_t *)sc->tiles)[gpgpu_block_idx_x()];
    const int tx = (int)(tile & 0xFFu), ty = (int)((tile >> 8) & 0xFFu);
    const llm_panel_t *p = (const llm_panel_t *)sc->panels + (tile >> 16);
    const int x = tx * LLM_TILE_W + l, y = ty * LLM_TILE_H;
    uint32_t *out = (uint32_t *)sc->fb + y * LLM_FB_WIDTH + x;
    const uint32_t kind = p->kind;

    if ((kind & PANEL_KIND) == PANEL_FILL_ROWS) {
        const uint32_t *rows = (const uint32_t *)sc->rows + y;
        for (int r = 0; r < LLM_TILE_H; r++)
            out[r * LLM_FB_WIDTH] = rows[r];
        return;
    }
    if ((kind & PANEL_KIND) == PANEL_FILL) {
        uint32_t c = ((const uint32_t *)p->bg)[0];
        for (int r = 0; r < LLM_TILE_H; r++)
            out[r * LLM_FB_WIDTH] = c;
        return;
    }

    const int shift = (int)p->shift;
    const int lx = x - p->x0, ly = y - p->y0;
    const int cell = (ly >> (4 + shift)) * (int)p->cols + (lx >> (3 + shift));
    const uint32_t ch = ((const uint8_t *)p->text)[cell];
    const uint32_t at = ((const uint8_t *)p->attr)[cell];
    const uint32_t fg = ((const uint32_t *)p->fg)[at & 15u];
    const uint32_t bg = ((const uint32_t *)p->bg)[at >> 4];
    const uint32_t *g = (const uint32_t *)sc->font + ch * 4u;
    const uint32_t g0 = g[0], g1 = g[1], g2 = g[2], g3 = g[3];
    const int bit = 7 - ((lx >> shift) & 7);
    const uint32_t *grad = (const uint32_t *)p->grad;
    const int gradient = (kind & PANEL_GRADIENT) != 0;

    for (int r = 0; r < LLM_TILE_H; r++) {
        int gr = ((ly + r) >> shift) & 15; /* the same in every lane */
        uint32_t w = gr < 8 ? (gr < 4 ? g0 : g1) : (gr < 12 ? g2 : g3);
        uint32_t on = (w >> (8 * (gr & 3) + bit)) & 1u;
        uint32_t f = gradient ? grad[gr] : fg;
        out[r * LLM_FB_WIDTH] = (uint32_t)select_mask(mask_of((int)on), (int)f, (int)bg);
    }
}

#endif /* __riscv */
