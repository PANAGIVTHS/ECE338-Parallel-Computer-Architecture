/*
 * llm: the host program. Runs a llama2.c model (weights.bin, from tools/llm.py
 * export) on the GPU one token at a time, greedily, and prints the story.
 *
 *   gpgpu_main([tokens [weights.bin [trace_tokens trace.bin]]])
 *
 * tokens: how many to generate (default 64). weights.bin is read into GMEM at
 * LLM_WEIGHTS in the simulator; on the board it must be there already (the
 * header's magic is checked). With trace_tokens > 0, every intermediate buffer
 * of the first trace_tokens tokens goes to trace.bin, for tools/llm.py check
 * to compare with the integer reference (simulator only).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpgpu.h"
#include "llm.h"
#include "llm_kernels.h"

#define DEV(addr) ((void *)(uintptr_t)(addr))

typedef struct {
    const uint32_t *q;
    const int32_t *wm;
    int ew, rows, rows_pad, cols, cols_pad;
} matrix_t;

static const uint32_t *hdr;
static int D, H, HP, L, NH, NKV, V, S, HS, KV;
static FILE *trace;

static matrix_t matrix(int i)
{
    const uint32_t *t = (const uint32_t *)DEV(LLM_WEIGHTS + hdr[H_MAT_TABLE]) + i * M_WORDS;
    matrix_t m = {(const uint32_t *)DEV(LLM_WEIGHTS + t[M_Q_OFF]), (const int32_t *)DEV(LLM_WEIGHTS + t[M_S_OFF]),
                  (int)t[M_EW], (int)t[M_ROWS], (int)t[M_ROWS_PAD], (int)t[M_COLS], (int)t[M_COLS_PAD]};
    return m;
}

static matrix_t layer_matrix(int l, int k) { return matrix(1 + l * MATS_PER_LAYER + k); }

static const int32_t *rms_gain(int i)
{
    const uint32_t *t = (const uint32_t *)DEV(LLM_WEIGHTS + hdr[H_RMS_TABLE]);
    return (const int32_t *)DEV(LLM_WEIGHTS + t[i]);
}

static int32_t *k_cache(int l) { return (int32_t *)DEV(LLM_KV_CACHE) + (size_t)l * S * KV; }
static int32_t *v_cache(int l) { return (int32_t *)DEV(LLM_KV_CACHE) + (size_t)(L + l) * S * KV; }

/* ---- Trace (simulator) ------------------------------------------------- */

static void record(const char *name, const int32_t *a, int na, const int32_t *b, int nb)
{
    char tag[32] = {0};
    uint32_t n = (uint32_t)(na + nb);
    strncpy(tag, name, sizeof tag - 1);
    fwrite(tag, 1, sizeof tag, trace);
    fwrite(&n, 4, 1, trace);
    fwrite(a, 4, (size_t)na, trace);
    if (nb)
        fwrite(b, 4, (size_t)nb, trace);
}

static void trace_symbol(const char *name, gpgpu_symbol_t sym, int n)
{
    static int32_t buf[LLM_MAX_VOCAB];
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(buf, sym, 4u * (uint32_t)n, 0));
    record(name, buf, n, NULL, 0);
}

static void trace_device(const char *name, const int32_t *p, int n)
{
    GPGPU_CHECK(gpgpu_synchronize());
    record(name, p, n, NULL, 0); /* the simulator maps GMEM at its device addresses */
}

/* An int8 matrix input and its scale, as int32 values */
static void trace_quant(const char *name, int n)
{
    static int8_t q[LLM_MAX_HIDDEN];
    static int32_t w[LLM_MAX_HIDDEN];
    int32_t s[2];
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(q, llm_sym_llm_xq, (uint32_t)n, 0));
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(s, llm_sym_llm_scale, sizeof s, 0));
    for (int i = 0; i < n; i++)
        w[i] = q[i];
    record(name, w, n, s, 2);
}

#define T(...) do { if (trace) { __VA_ARGS__; } } while (0)

/* ---- One token --------------------------------------------------------- */

static void *sym(gpgpu_symbol_t s) { return gpgpu_symbol_address(s); }

static void gemv(matrix_t m, int32_t *out, int accumulate)
{
    GPGPU_CHECK(gpgpu_launch(llm_gemv, gpgpu_dim3((uint32_t)m.rows_pad / 32u), m.q, m.wm, m.ew, m.cols_pad,
                             (const uint32_t *)sym(llm_sym_llm_xq), (const int32_t *)sym(llm_sym_llm_scale), out,
                             accumulate));
}

static void quant(const int32_t *x, const int32_t *g, int n, int norm)
{
    GPGPU_CHECK(gpgpu_launch(llm_quant, gpgpu_dim3(1), x, g, n, norm, (int8_t *)sym(llm_sym_llm_xq),
                             (int32_t *)sym(llm_sym_llm_scale)));
}

static int step(int tok, int pos)
{
    char name[32];
    int32_t *x = sym(llm_sym_llm_x), *q = sym(llm_sym_llm_q), *att = sym(llm_sym_llm_att);
    int32_t *h1 = sym(llm_sym_llm_h1), *h3 = sym(llm_sym_llm_h3), *logits = sym(llm_sym_llm_logits);
    const int32_t *rope = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_ROPE]) + (size_t)pos * D;
    const int32_t *exp_t = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_EXP]);
    const int32_t *sig_t = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_SIG]);
    matrix_t emb = matrix(0);
    int32_t result[2];

    GPGPU_CHECK(gpgpu_launch(llm_embed, gpgpu_dim3(1), emb.q, emb.wm, emb.ew, emb.cols_pad, tok, D, x));
    T(trace_symbol("embed", llm_sym_llm_x, D));
    for (int l = 0; l < L; l++) {
        int32_t *kc = k_cache(l) + (size_t)pos * KV, *vc = v_cache(l) + (size_t)pos * KV;
#define N(s) (snprintf(name, sizeof name, "L%d." s, l), name)
        quant(x, rms_gain(2 * l), D, 1);
        T(trace_quant(N("norm_att"), D));
        gemv(layer_matrix(l, WQ), q, 0);
        gemv(layer_matrix(l, WK), kc, 0);
        gemv(layer_matrix(l, WV), vc, 0);
        GPGPU_CHECK(gpgpu_launch(llm_rope, gpgpu_dim3(1), q, D, kc, KV, rope));
        T(trace_symbol(N("q"), llm_sym_llm_q, D));
        T(trace_device(N("k"), kc, KV));
        T(trace_device(N("v"), vc, KV));
        llm_attention_t at = {(uint32_t)(uintptr_t)q, (uint32_t)(uintptr_t)k_cache(l), (uint32_t)(uintptr_t)v_cache(l),
                              (uint32_t)(uintptr_t)exp_t, (uint32_t)(uintptr_t)sym(llm_sym_llm_probs),
                              (uint32_t)(uintptr_t)att, pos, HS, KV, NH / NKV, (int)hdr[H_ISQ], S};
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_attn, &at, sizeof at, 0));
        GPGPU_CHECK(gpgpu_launch(llm_attention, gpgpu_dim3((uint32_t)NH), (const llm_attention_t *)sym(llm_sym_llm_attn)));
        T(trace_symbol(N("att"), llm_sym_llm_att, D));
        quant(att, NULL, D, 0);
        T(trace_quant(N("quant_att"), D));
        gemv(layer_matrix(l, WO), x, 1);
        T(trace_symbol(N("x_att"), llm_sym_llm_x, D));
        quant(x, rms_gain(2 * l + 1), D, 1);
        T(trace_quant(N("norm_ffn"), D));
        gemv(layer_matrix(l, W1), h1, 0);
        gemv(layer_matrix(l, W3), h3, 0);
        T(trace_symbol(N("h1"), llm_sym_llm_h1, H));
        T(trace_symbol(N("h3"), llm_sym_llm_h3, H));
        GPGPU_CHECK(gpgpu_launch(llm_swiglu, gpgpu_dim3(1), h1, h3, sig_t, HP));
        T(trace_symbol(N("swiglu"), llm_sym_llm_h1, H));
        quant(h1, NULL, HP, 0);
        T(trace_quant(N("quant_ffn"), H));
        gemv(layer_matrix(l, W2), x, 1);
        T(trace_symbol(N("x_ffn"), llm_sym_llm_x, D));
#undef N
    }
    quant(x, rms_gain(2 * L), D, 1);
    T(trace_quant("norm_final", D));
    gemv(emb, logits, 0);
    T(trace_symbol("logits", llm_sym_llm_logits, V));
    GPGPU_CHECK(gpgpu_launch(llm_argmax, gpgpu_dim3(1), logits, V, (int32_t *)sym(llm_sym_llm_token)));
    GPGPU_CHECK(gpgpu_memcpy_from_symbol(result, llm_sym_llm_token, sizeof result, 0));
    T(record("token", result, 1, NULL, 0));
    return result[0];
}

/* ---- Text -------------------------------------------------------------- */

static void print_token(int prev, int tok)
{
    const uint32_t *offs = (const uint32_t *)DEV(LLM_WEIGHTS + hdr[H_TOK]);
    const char *bytes = (const char *)(offs + V + 1);
    const char *p = bytes + offs[tok];
    int n = (int)(offs[tok + 1] - offs[tok]);
    if (prev == (int)hdr[H_BOS] && n > 0 && p[0] == ' ') {
        p++;
        n--;
    }
    gpgpu_printf("%.*s", n, p);
}

/* ---- Main -------------------------------------------------------------- */

static int load_weights(const char *path)
{
#ifndef SDT /* the simulator: read the file into GMEM at LLM_WEIGHTS */
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        gpgpu_printf("cannot open %s\n", path);
        return 1;
    }
    size_t n = fread(DEV(LLM_WEIGHTS), 1, LLM_KV_CACHE - LLM_WEIGHTS, f);
    fclose(f);
    gpgpu_printf("%s: %u bytes at 0x%08x\n", path, (unsigned)n, LLM_WEIGHTS);
#else
    (void)path; /* the board: put there before the program starts */
#endif
    return 0;
}

int gpgpu_main(int argc, char **argv)
{
    int tokens = argc > 1 ? atoi(argv[1]) : 64;
    const char *path = argc > 2 ? argv[2] : "weights.bin";
    int trace_tokens = argc > 3 ? atoi(argv[3]) : 0;
    gpgpu_properties_t props;

    GPGPU_CHECK(gpgpu_get_properties(&props));
    if (load_weights(path))
        return 1;
    hdr = (const uint32_t *)DEV(LLM_WEIGHTS);
    if (hdr[H_MAGIC] != LLM_MAGIC || hdr[H_VERSION] != LLM_VERSION) {
        gpgpu_printf("no weights at 0x%08x (magic 0x%08x, version %u)\n", LLM_WEIGHTS, (unsigned)hdr[H_MAGIC],
                     (unsigned)hdr[H_VERSION]);
        return 1;
    }
    D = (int)hdr[H_DIM], H = (int)hdr[H_HIDDEN], HP = (int)hdr[H_HIDDEN_PAD], L = (int)hdr[H_LAYERS];
    NH = (int)hdr[H_HEADS], NKV = (int)hdr[H_KV_HEADS], V = (int)hdr[H_VOCAB], S = (int)hdr[H_SEQ];
    HS = (int)hdr[H_HEAD_SIZE], KV = (int)hdr[H_KV_DIM];
    if (D > LLM_MAX_DIM || HP > LLM_MAX_HIDDEN || V > LLM_MAX_VOCAB || NH > LLM_MAX_HEADS || S > LLM_MAX_SEQ ||
        (uint64_t)LLM_KV_CACHE + 8ull * L * S * KV > LLM_KV_END) {
        gpgpu_printf("the model is larger than the program's buffers\n");
        return 1;
    }
    if ((uintptr_t)sym(llm_sym_llm_probs) + 4u * LLM_MAX_HEADS * LLM_MAX_SEQ > LLM_WEIGHTS) {
        gpgpu_printf("the program's data overlaps the weights\n");
        return 1;
    }
    gpgpu_printf("llm on the %s: dim %d, hidden %d, %d layers, %d heads (%d kv), vocab %d, seq %d\n", props.backend,
                 D, H, L, NH, NKV, V, S);

    if (trace_tokens > 0) {
        trace = fopen(argc > 4 ? argv[4] : "trace.bin", "wb");
        if (trace == NULL)
            return 1;
    }
    if (tokens > S - 1)
        tokens = S - 1;

    int tok = (int)hdr[H_BOS], prev = tok;
    uint32_t t0 = gpgpu_time_ms();
    int n = 0;
    for (int pos = 0; pos < tokens; pos++) {
        if (trace && pos == trace_tokens) {
            fclose(trace);
            trace = NULL;
        }
        int next = step(tok, pos);
        n++;
        if (next == (int)hdr[H_EOS] || next == (int)hdr[H_BOS])
            break;
        print_token(tok, next);
        prev = tok;
        tok = next;
    }
    (void)prev;
    uint32_t ms = gpgpu_time_ms() - t0;
    if (trace)
        fclose(trace);
    gpgpu_printf("\n[%d tokens in %u ms: %.2f tokens/s]\n", n, (unsigned)ms, ms ? 1000.0 * n / ms : 0.0);
    return 0;
}
