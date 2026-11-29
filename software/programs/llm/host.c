/*
 * llm: the host program. Runs a llama2.c model (weights.bin, from tools/llm.py
 * export) on the GPU one token at a time, greedily, and prints the story.
 *
 *   gpgpu_main([tokens [weights.bin [trace_tokens trace.bin [profile [display [frame.ppm]]]]]] [q=question])
 *
 * tokens: how many to generate (default 64). weights.bin is read into GMEM at
 * LLM_WEIGHTS in the simulator; on the board it must be there already (the
 * header's magic is checked). With trace_tokens > 0, every intermediate buffer
 * of the first trace_tokens tokens goes to trace.bin, for tools/llm.py check
 * to compare with the integer reference (simulator only). With profile = 1,
 * every launch is waited for and timed: wall time on the host's clock and, on
 * the board, the GPU's own PERF_KERNEL_CYCLES; a table per kind of kernel
 * follows the story. (Waiting after each launch makes the run a little slower
 * than a normal one; the normal tokens/s is the run without profile.)
 *
 * With display = 1 the story, the next-token candidates, the attention and
 * the speed are drawn on HDMI (display.h); the key d turns the display off and
 * on while the story runs. Off, nothing of it runs. In the simulator the last
 * frame is written to frame.ppm (default llm_frame.ppm).
 *
 * A chat model (weights.bin with a chat section, e.g. SmolLM2-Instruct)
 * answers q=question, with _ for spaces (the monitor's arguments have none),
 * or without q= the line typed on the console (the board's UART, e.g.
 * printf 'What is a GPU?\n' | sudo tee /dev/ttyUSB0; stdin in the simulator):
 * the A9 encodes the question with the model's byte-level BPE, puts it in the
 * chat template and runs those tokens first; then `tokens` are generated.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpgpu.h"
#include "llm.h"
#include "llm_kernels.h"

#ifdef SDT /* the board: the A9's global timer and the GPU's perf counters */
#include "gpgpu_display.h"
#include "gpgpu_platform.h"
#include "xil_io.h"
#include "xcortexa9_config.h"
#include "xiltimer.h"
static uint64_t now_us(void)
{
    /* The global timer counts at half the CPU clock, as in the runtime's backend */
    static uint64_t per_us;
    XTime t;
    if (per_us == 0)
        per_us = (uint64_t)XGet_CpuFreq() / 2u / 1000000u;
    XTime_GetTime(&t);
    return (uint64_t)t / per_us;
}
#include "xparameters.h"
/* The display's VDMA (MM2S) registers, for checking that HDMI scanout runs */
static void vdma_report(const char *when)
{
    uint32_t b = XPAR_XAXIVDMA_0_BASEADDR;
    gpgpu_printf("VDMA %s: CR 0x%08x SR 0x%08x park 0x%08x start0 0x%08x start1 0x%08x hsize %u vsize %u\n", when,
                 (unsigned)Xil_In32(b + 0x00), (unsigned)Xil_In32(b + 0x04), (unsigned)Xil_In32(b + 0x28),
                 (unsigned)Xil_In32(b + 0x5C), (unsigned)Xil_In32(b + 0x60), (unsigned)Xil_In32(b + 0x54),
                 (unsigned)Xil_In32(b + 0x50));
}
static uint64_t perf_read(uint32_t offset)
{
    uint32_t base = GPGPU_BASEADDR + offset;
    uint32_t lo = Xil_In32(base), hi = Xil_In32(base + GPGPU_PERF_HI_OFFSET);
    return (uint64_t)hi << 32 | lo;
}
#define PERF_GLOBALS GPGPU_PERF_GLOBAL_COUNT
#define PERF_LEAVES GPGPU_PERF_WARP_LEAF_COUNT
/* The last run's global counters and warp 0's leaves (cleared at every START) */
static void gpu_counters(uint64_t *global, uint64_t *leaf)
{
    for (uint32_t i = 0; i < PERF_GLOBALS; i++)
        global[i] += perf_read(GPGPU_PERF_GLOBAL_BASE + GPGPU_PERF_COUNTER_BYTES * i);
    for (uint32_t i = 0; i < PERF_LEAVES; i++)
        leaf[i] += perf_read(GPGPU_PERF_WARP_BASE + GPGPU_PERF_COUNTER_BYTES * i);
}
#else /* the simulator: no cycles */
#include <time.h>
static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
#define PERF_GLOBALS 26
#define PERF_LEAVES 12
static void gpu_counters(uint64_t *global, uint64_t *leaf) { (void)global; (void)leaf; }
static void vdma_report(const char *when) { (void)when; }
#endif

/* Indices (gpgpu_platform.h, ControlPkg/PerfPkg) */
enum { G_CYCLES = 0, G_AR_TRANSFER = 13, G_AR_BLOCKED = 14, G_R_TRANSFER = 16, G_R_BLOCKED = 17, G_R_WAIT = 18,
       G_RD_OWED_SUM = 20, G_RD_LANE_LOADS = 22, G_BRAM_ACCESSES = 23 };
static const char *const leaf_name[PERF_LEAVES] = {"st_ring", "st_admit", "st_data", "ld_ring", "ld_admit", "ld_data",
                                                    "bram", "fill", "branch", "ld_use", "mul", "issued"};

/* ---- Profile ----------------------------------------------------------- */

enum { P_EMBED, P_NORM, P_QUANT, P_QKV, P_WO, P_W13, P_W2, P_CLS, P_ROPE, P_ATTN, P_SWIGLU, P_ARGMAX, P_TOPK,
       P_HEAT, P_DRAW, P_KINDS };
static const char *const kind_name[P_KINDS] = {"embed", "rmsnorm+quant", "quant", "gemv q,k,v", "gemv wo",
                                               "gemv w1,w3", "gemv w2", "gemv classifier", "rope", "attention",
                                               "swiglu", "argmax", "display topk", "display heat",
                                               "display draw"};
static struct {
    uint32_t launches;
    uint64_t us, weight_bytes;
    uint64_t global[PERF_GLOBALS], leaf[PERF_LEAVES];
} prof[P_KINDS];
static int profiling;
static uint64_t prof_t0;

static void prof_begin(void)
{
    if (profiling)
        prof_t0 = now_us();
}

static void prof_end(int kind, uint64_t weight_bytes)
{
    if (!profiling)
        return;
    GPGPU_CHECK(gpgpu_synchronize());
    prof[kind].us += now_us() - prof_t0;
    gpu_counters(prof[kind].global, prof[kind].leaf);
    prof[kind].launches++;
    prof[kind].weight_bytes += weight_bytes;
}

static void prof_report(int tokens, uint32_t clock_khz)
{
    uint64_t us = 0, cycles = 0, bytes = 0;
    uint32_t launches = 0;
    for (int k = 0; k < P_KINDS; k++) {
        us += prof[k].us;
        cycles += prof[k].global[G_CYCLES];
        bytes += prof[k].weight_bytes;
        launches += prof[k].launches;
    }
    gpgpu_printf("\nprofile over %d tokens (per token; wall = launch + run + wait, GPU = PERF_KERNEL_CYCLES)\n", tokens);
    gpgpu_printf("%-16s %8s %10s %10s %6s %10s %12s\n", "kernel", "launches", "wall ms", "GPU ms", "share",
                 "us/launch", "weights/cyc");
    for (int k = 0; k < P_KINDS; k++) {
        if (prof[k].launches == 0)
            continue;
        uint64_t wall_x100 = prof[k].us * 100u / 1000u / (uint64_t)tokens; /* ms x 100 per token */
        uint64_t gpu_x100 = clock_khz ? prof[k].global[G_CYCLES] * 100u / clock_khz / (uint64_t)tokens : 0;
        uint64_t share = us ? prof[k].us * 1000u / us : 0;                 /* x 10 */
        uint64_t per = prof[k].us * 10u / prof[k].launches;                 /* us x 10 */
        uint64_t wpc = prof[k].global[G_CYCLES] ? prof[k].weight_bytes * 100u / prof[k].global[G_CYCLES] : 0;
        gpgpu_printf("%-16s %8u %7u.%02u %7u.%02u %4u.%u %8u.%u", kind_name[k], (unsigned)(prof[k].launches / (uint32_t)tokens),
                     (unsigned)(wall_x100 / 100), (unsigned)(wall_x100 % 100), (unsigned)(gpu_x100 / 100),
                     (unsigned)(gpu_x100 % 100), (unsigned)(share / 10), (unsigned)(share % 10), (unsigned)(per / 10),
                     (unsigned)(per % 10));
        if (prof[k].weight_bytes)
            gpgpu_printf(" %9u.%02u", (unsigned)(wpc / 100), (unsigned)(wpc % 100));
        gpgpu_printf("\n");
    }
    uint64_t wall_x100 = us * 100u / 1000u / (uint64_t)tokens;
    uint64_t gpu_x100 = clock_khz ? cycles * 100u / clock_khz / (uint64_t)tokens : 0;
    gpgpu_printf("%-16s %8u %7u.%02u %7u.%02u\n", "total", (unsigned)(launches / (uint32_t)tokens),
                 (unsigned)(wall_x100 / 100), (unsigned)(wall_x100 % 100), (unsigned)(gpu_x100 / 100),
                 (unsigned)(gpu_x100 % 100));
    if (cycles)
        gpgpu_printf("weights: %u bytes per token; GPU %u.%02u bytes/cycle overall\n", (unsigned)(bytes / (uint64_t)tokens),
                     (unsigned)(bytes * 100u / cycles / 100u), (unsigned)(bytes * 100u / cycles % 100u));
    if (!cycles)
        return;

    /* Where the warp's cycles go (each GPU cycle is in exactly one leaf), in % of the kind's cycles */
    gpgpu_printf("\nwarp cycles by leaf, %% of each kernel's GPU cycles\n%-16s", "kernel");
    for (int i = 0; i < (int)PERF_LEAVES; i++)
        gpgpu_printf(" %8s", leaf_name[i]);
    gpgpu_printf("\n");
    for (int k = 0; k < P_KINDS; k++) {
        uint64_t c = prof[k].global[G_CYCLES];
        if (prof[k].launches == 0 || c == 0)
            continue;
        gpgpu_printf("%-16s", kind_name[k]);
        for (int i = 0; i < (int)PERF_LEAVES; i++) {
            uint64_t x = prof[k].leaf[i] * 1000u / c;
            gpgpu_printf(" %6u.%u", (unsigned)(x / 10), (unsigned)(x % 10));
        }
        gpgpu_printf("\n");
    }

    /* The DDR read channel: per read burst (AR) and per warp load instruction */
    gpgpu_printf("\nDDR reads per kernel (per token): bursts, beats, burst lifetime AR->RLAST, R wait = no beat owed yet\n");
    gpgpu_printf("%-16s %9s %9s %10s %10s %12s %12s\n", "kernel", "bursts", "beats", "life cyc", "R wait %",
                 "ld_data/ld", "cyc/128B");
    for (int k = 0; k < P_KINDS; k++) {
        uint64_t *g = prof[k].global, ar = g[G_AR_TRANSFER];
        if (prof[k].launches == 0 || ar == 0)
            continue;
        uint64_t warp_loads = g[G_RD_LANE_LOADS] / 32u ? g[G_RD_LANE_LOADS] / 32u : 1u;
        uint64_t life = g[G_RD_OWED_SUM] * 10u / ar;                        /* x 10 */
        uint64_t wait = g[G_CYCLES] ? g[G_R_WAIT] * 1000u / g[G_CYCLES] : 0; /* % x 10 */
        uint64_t per_ld = prof[k].leaf[5] * 10u / warp_loads;               /* ld_data cycles per warp load, x 10 */
        uint64_t per_128 = prof[k].weight_bytes ? g[G_CYCLES] * 1280u / prof[k].weight_bytes : 0; /* x 10 */
        gpgpu_printf("%-16s %9u %9u %8u.%u %8u.%u %10u.%u %10u.%u\n", kind_name[k], (unsigned)(ar / (uint64_t)tokens),
                     (unsigned)(g[G_R_TRANSFER] / (uint64_t)tokens), (unsigned)(life / 10), (unsigned)(life % 10),
                     (unsigned)(wait / 10), (unsigned)(wait % 10), (unsigned)(per_ld / 10), (unsigned)(per_ld % 10),
                     (unsigned)(per_128 / 10), (unsigned)(per_128 % 10));
    }
}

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

#include "display.h"
static int32_t disp_top[15], disp_heat[LLM_MAX_LAYERS * LLM_HEAT_BINS];

static void gemv_kind(int kind, matrix_t m, int32_t *out, int accumulate)
{
    uint32_t info = (uint32_t)m.cols_pad | (uint32_t)m.ew << 16 | (uint32_t)(accumulate != 0) << 31;
    uint32_t blocks = (uint32_t)m.rows_pad / 32u;

    /* R rows per lane: the largest kernel whose R divides the 32-row blocks */
    prof_begin();
    if (blocks % 4u == 0)
        GPGPU_CHECK(gpgpu_launch(llm_gemv4, gpgpu_dim3(blocks / 4u), m.q, m.wm, out, info));
    else if (blocks % 3u == 0)
        GPGPU_CHECK(gpgpu_launch(llm_gemv3, gpgpu_dim3(blocks / 3u), m.q, m.wm, out, info));
    else if (blocks % 2u == 0)
        GPGPU_CHECK(gpgpu_launch(llm_gemv2, gpgpu_dim3(blocks / 2u), m.q, m.wm, out, info));
    else
        GPGPU_CHECK(gpgpu_launch(llm_gemv1, gpgpu_dim3(blocks), m.q, m.wm, out, info));
    prof_end(kind, (uint64_t)m.rows_pad * (uint64_t)m.cols_pad);
}

static void quant(const int32_t *x, const int32_t *g, int n, int norm)
{
    prof_begin();
    GPGPU_CHECK(gpgpu_launch(llm_quant, gpgpu_dim3(1), x, g, n, norm, (int8_t *)sym(llm_sym_llm_xq),
                             (int32_t *)sym(llm_sym_llm_scale)));
    prof_end(norm ? P_NORM : P_QUANT, 0);
}

#define PROF(kind, call) do { prof_begin(); call; prof_end(kind, 0); } while (0)

/* need = 0: a prompt token whose next-token choice is not needed (no
 * classifier, no argmax); returns -1 then */
static int step(int tok, int pos, int need)
{
    char name[32];
    int32_t *x = sym(llm_sym_llm_x), *q = sym(llm_sym_llm_q), *att = sym(llm_sym_llm_att);
    int32_t *h1 = sym(llm_sym_llm_h1), *h3 = sym(llm_sym_llm_h3), *logits = sym(llm_sym_llm_logits);
    const int32_t *rope = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_ROPE]) + (size_t)pos * D;
    const int32_t *exp_t = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_EXP]);
    const int32_t *sig_t = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_SIG]);
    matrix_t emb = matrix(0);
    int32_t result[2];

    PROF(P_EMBED, GPGPU_CHECK(gpgpu_launch(llm_embed, gpgpu_dim3(1), emb.q, emb.wm, emb.ew, emb.cols_pad, tok, D, x)));
    T(trace_symbol("embed", llm_sym_llm_x, D));
    for (int l = 0; l < L; l++) {
        int32_t *kc = k_cache(l) + (size_t)pos * KV, *vc = v_cache(l) + (size_t)pos * KV;
#define N(s) (snprintf(name, sizeof name, "L%d." s, l), name)
        quant(x, rms_gain(2 * l), D, 1);
        T(trace_quant(N("norm_att"), D));
        gemv_kind(P_QKV, layer_matrix(l, WQ), q, 0);
        gemv_kind(P_QKV, layer_matrix(l, WK), kc, 0);
        gemv_kind(P_QKV, layer_matrix(l, WV), vc, 0);
        PROF(P_ROPE, GPGPU_CHECK(gpgpu_launch(llm_rope, gpgpu_dim3(1), q, D, kc, KV, rope)));
        T(trace_symbol(N("q"), llm_sym_llm_q, D));
        T(trace_device(N("k"), kc, KV));
        T(trace_device(N("v"), vc, KV));
        llm_attention_t at = {(uint32_t)(uintptr_t)q, (uint32_t)(uintptr_t)k_cache(l), (uint32_t)(uintptr_t)v_cache(l),
                              (uint32_t)(uintptr_t)exp_t,
                              (uint32_t)(uintptr_t)((int32_t *)sym(llm_sym_llm_probs) + (size_t)l * NH * S),
                              (uint32_t)(uintptr_t)att, pos, HS, KV, NH / NKV, (int)hdr[H_ISQ], S};
        prof_begin();
        GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_attn, &at, sizeof at, 0));
        GPGPU_CHECK(gpgpu_launch(llm_attention, gpgpu_dim3((uint32_t)NH), (const llm_attention_t *)sym(llm_sym_llm_attn)));
        prof_end(P_ATTN, 0);
        T(trace_symbol(N("att"), llm_sym_llm_att, D));
        quant(att, NULL, D, 0);
        T(trace_quant(N("quant_att"), D));
        gemv_kind(P_WO, layer_matrix(l, WO), x, 1);
        T(trace_symbol(N("x_att"), llm_sym_llm_x, D));
        quant(x, rms_gain(2 * l + 1), D, 1);
        T(trace_quant(N("norm_ffn"), D));
        gemv_kind(P_W13, layer_matrix(l, W1), h1, 0);
        gemv_kind(P_W13, layer_matrix(l, W3), h3, 0);
        T(trace_symbol(N("h1"), llm_sym_llm_h1, H));
        T(trace_symbol(N("h3"), llm_sym_llm_h3, H));
        PROF(P_SWIGLU, GPGPU_CHECK(gpgpu_launch(llm_swiglu, gpgpu_dim3(1), h1, h3, sig_t, HP)));
        T(trace_symbol(N("swiglu"), llm_sym_llm_h1, H));
        quant(h1, NULL, HP, 0);
        T(trace_quant(N("quant_ffn"), H));
        gemv_kind(P_W2, layer_matrix(l, W2), x, 1);
        T(trace_symbol(N("x_ffn"), llm_sym_llm_x, D));
#undef N
    }
    if (!need)
        return -1;
    quant(x, rms_gain(2 * L), D, 1);
    T(trace_quant("norm_final", D));
    gemv_kind(P_CLS, emb, logits, 0);
    T(trace_symbol("logits", llm_sym_llm_logits, V));
    if (disp.on) {
        /* the top 5 (top[0] is the argmax's token) and the attention heat */
        int binw = (pos + LLM_HEAT_BINS) / LLM_HEAT_BINS;
        prof_begin();
        GPGPU_CHECK(gpgpu_launch(llm_topk, gpgpu_dim3(1), logits, V, exp_t, (int32_t *)sym(llm_sym_llm_top)));
        GPGPU_CHECK(gpgpu_memcpy_from_symbol(disp_top, llm_sym_llm_top, sizeof disp_top, 0));
        prof_end(P_TOPK, 0);
        prof_begin();
        GPGPU_CHECK(gpgpu_launch(llm_heat_bins, gpgpu_dim3((uint32_t)L), (const int32_t *)sym(llm_sym_llm_probs), NH, S,
                                 pos, LLM_HEAT_BINS, binw, (int32_t *)sym(llm_sym_llm_heat)));
        GPGPU_CHECK(gpgpu_memcpy_from_symbol(disp_heat, llm_sym_llm_heat, 4u * (uint32_t)(L * LLM_HEAT_BINS), 0));
        prof_end(P_HEAT, 0);
        result[0] = disp_top[0];
        result[1] = disp_top[5];
    } else {
        prof_begin();
        GPGPU_CHECK(gpgpu_launch(llm_argmax, gpgpu_dim3(1), logits, V, (int32_t *)sym(llm_sym_llm_token)));
        GPGPU_CHECK(gpgpu_memcpy_from_symbol(result, llm_sym_llm_token, sizeof result, 0));
        prof_end(P_ARGMAX, 0);
    }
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

/* ---- Chat: byte-level BPE (tools/bpe.py, the same steps) ---------------- */

#define MERGE_SLOTS (1u << 17)
static uint32_t merge_key[MERGE_SLOTS];
static int32_t merge_rank[MERGE_SLOTS], merge_to[MERGE_SLOTS];
static const int32_t *chat_byte, *chat_prefix, *chat_suffix;
static int chat_n_prefix, chat_n_suffix;

static uint32_t merge_slot(uint32_t key) { return (key * 2654435761u) >> 15; }

static int chat_init(void)
{
    if (hdr[H_CHAT] == 0)
        return 0;
    const int32_t *c = (const int32_t *)DEV(LLM_WEIGHTS + hdr[H_CHAT]);
    if ((uint32_t)c[0] != LLM_CHAT_MAGIC)
        return 0;
    int n = c[1];
    const int32_t *m = c + 4 + 256;
    chat_byte = c + 4;
    chat_prefix = m + 3 * n, chat_n_prefix = c[2];
    chat_suffix = chat_prefix + c[2], chat_n_suffix = c[3];
    memset(merge_rank, 0xFF, sizeof merge_rank);
    for (int r = 0; r < n; r++) {
        uint32_t key = (uint32_t)m[3 * r] << 16 | (uint32_t)m[3 * r + 1];
        uint32_t s = merge_slot(key);
        while (merge_rank[s] >= 0 && merge_key[s] != key)
            s = (s + 1) & (MERGE_SLOTS - 1);
        if (merge_rank[s] < 0) /* the first, lowest rank, wins */
            merge_key[s] = key, merge_rank[s] = r, merge_to[s] = m[3 * r + 2];
    }
    return 1;
}

static int merge_find(int a, int b, int *to)
{
    uint32_t key = (uint32_t)a << 16 | (uint32_t)b;
    for (uint32_t s = merge_slot(key); merge_rank[s] >= 0; s = (s + 1) & (MERGE_SLOTS - 1))
        if (merge_key[s] == key) {
            *to = merge_to[s];
            return merge_rank[s];
        }
    return -1;
}

static int bpe_piece(const unsigned char *p, int n, int32_t *out)
{
    int k = 0;
    for (int i = 0; i < n; i++)
        if (chat_byte[p[i]] >= 0)
            out[k++] = chat_byte[p[i]];
    for (;;) {
        int best = -1, at = -1, to = 0;
        for (int i = 0; i + 1 < k; i++) {
            int t, r = merge_find(out[i], out[i + 1], &t);
            if (r >= 0 && (best < 0 || r < best))
                best = r, at = i, to = t;
        }
        if (best < 0)
            break;
        out[at] = to;
        memmove(out + at + 1, out + at + 2, (size_t)(k - at - 2) * sizeof *out);
        k--;
    }
    return k;
}

static int is_letter(int c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 128; }
static int is_digit(int c) { return c >= '0' && c <= '9'; }
static int is_space(int c) { return c == ' ' || (c >= 9 && c <= 13); }
static int is_other(int c) { return !is_space(c) && !is_letter(c) && !is_digit(c); }

/* GPT-2's split ('s 't 're 've 'm 'll 'd, " ?" letters | digits | others,
 * whitespace) of a run without digits, each piece BPE-encoded */
static int bpe_run(const unsigned char *s, int n, int32_t *out)
{
    static const char *const suf[7] = {"s", "t", "re", "ve", "m", "ll", "d"};
    int k = 0, i = 0;
    while (i < n) {
        int j = i, e = -1;
        if (s[i] == '\'')
            for (int q = 0; q < 7 && e < 0; q++) {
                int len = (int)strlen(suf[q]);
                if (i + 1 + len <= n && memcmp(s + i + 1, suf[q], (size_t)len) == 0)
                    e = i + 1 + len;
            }
        if (e < 0) {
            j = s[i] == ' ' && i + 1 < n ? i + 1 : i;
            int (*cls)(int) = is_letter(s[j]) ? is_letter : is_digit(s[j]) ? is_digit : is_other(s[j]) ? is_other : NULL;
            if (cls != NULL) {
                for (e = j; e < n && cls(s[e]); e++)
                    ;
            } else { /* whitespace, less its last when a non-space follows */
                for (e = i; e < n && is_space(s[e]); e++)
                    ;
                if (e < n && e - i > 1)
                    e--;
            }
        }
        k += bpe_piece(s + i, e - i, out + k);
        i = e;
    }
    return k;
}

static int bpe_encode(const char *text, int32_t *out)
{
    const unsigned char *s = (const unsigned char *)text;
    int k = 0, start = 0, n = (int)strlen(text);
    for (int i = 0; i <= n; i++)
        if (i == n || is_digit(s[i])) { /* every digit is a piece of its own */
            k += bpe_run(s + start, i - start, out + k);
            if (i < n)
                k += bpe_piece(s + i, 1, out + k);
            start = i + 1;
        }
    return k;
}

#ifdef SDT
/* The question on the display: "You: " and what is typed so far */
static void show_question(const char *q)
{
    disp.story_len = 0;
    story_text("You: "), story_text(q);
    layout_story();
    display_flush();
    GPGPU_CHECK(gpgpu_synchronize());
}
#endif

/* The question, typed on the console: printable characters until Enter
 * (empty lines are skipped), backspace deletes. With live, the display shows
 * it as it is typed, redrawn once the input pauses for 3 ms: the UART is
 * polled with a 64-byte FIFO, so pasted text must arrive whole first. */
static void read_question(char *q, int size, int live)
{
    int k = 0;
    gpgpu_printf("Ask (end with Enter): ");
#ifdef SDT
    int changed = live;
    uint64_t t_key = 0;
    for (;;) {
        int c = gpgpu_key();
        if (c < 0) {
            if (changed && now_us() - t_key > 3000) {
                q[k] = 0;
                show_question(q);
                changed = 0;
            }
            continue;
        }
        t_key = now_us();
        changed = live;
        if (c == '\r' || c == '\n') {
            if (k > 0)
                break;
            continue;
        }
        if ((c == 8 || c == 127) && k > 0) {
            k--;
            gpgpu_printf("\b \b");
        } else if (c >= 32 && c < 127 && k < size - 1) {
            q[k++] = (char)c;
            gpgpu_printf("%c", c);
        }
    }
    gpgpu_printf("\n");
#else
    (void)live;
    if (fgets(q, size, stdin) != NULL)
        k = (int)strcspn(q, "\r\n");
#endif
    q[k] = 0;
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
    /* q=question anywhere: taken out before the positional arguments */
    static char question[256];
    static char *args[16];
    int n_args = 0, stop_display = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "stopdisplay") == 0) {
            stop_display = 1; /* halt the display DMA, so DDR can be loaded over JTAG */
        } else if (strncmp(argv[i], "q=", 2) == 0) {
            strncpy(question, argv[i] + 2, sizeof question - 1);
            for (char *c = question; *c; c++)
                if (*c == '_')
                    *c = ' ';
        } else if (n_args < 16) {
            args[n_args++] = argv[i];
        }
    }
    argc = n_args, argv = args;
    if (stop_display) {
#ifdef SDT
        gpgpu_printf("display DMA stop: %d\n", gpgpu_display_stop());
        vdma_report("after stop");
#endif
        return 0;
    }

    int tokens = argc > 1 ? atoi(argv[1]) : 64;
    const char *path = argc > 2 ? argv[2] : "weights.bin";
    int trace_tokens = argc > 3 ? atoi(argv[3]) : 0;
    profiling = argc > 5 ? atoi(argv[5]) : 0;
    int display = argc > 6 ? atoi(argv[6]) : 0, display_ready = 0;
    gpgpu_properties_t props;

    GPGPU_CHECK(gpgpu_get_properties(&props));
    vdma_report("at start");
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
        L > LLM_MAX_LAYERS ||
        (uint64_t)LLM_KV_CACHE + 8ull * L * S * KV > LLM_KV_END) {
        gpgpu_printf("the model is larger than the program's buffers\n");
        return 1;
    }
    const gpgpu_symbol_t syms[] = {llm_sym_llm_probs, llm_sym_llm_rows, llm_sym_llm_text, llm_sym_llm_tiles,
                                   llm_sym_llm_logits, llm_sym_llm_heat};
    for (unsigned i = 0; i < sizeof syms / sizeof syms[0]; i++)
        if ((uint64_t)syms[i].address + syms[i].bytes > LLM_WEIGHTS) {
            gpgpu_printf("the program's data overlaps the weights\n");
            return 1;
        }
    gpgpu_printf("llm on the %s: dim %d, hidden %d, %d layers, %d heads (%d kv), vocab %d, seq %d\n", props.backend,
                 D, H, L, NH, NKV, V, S);
    /* The weights as they are in memory: compare with tools/llm.py checksum <weights.bin> */
    uint32_t sum = 0;
    for (uint32_t i = 0; i < hdr[H_FILE_SIZE] / 4u; i++)
        sum = ((sum << 5) | (sum >> 27)) ^ hdr[i];
    gpgpu_printf("weights checksum 0x%08x (%u bytes)\n", (unsigned)sum, (unsigned)hdr[H_FILE_SIZE]);
    if (argc > 8) { /* per-MiB FNV-1a, to find damaged parts: tools/llm.py chunks */
        for (uint32_t c = 0; c * 262144u < hdr[H_FILE_SIZE] / 4u; c++) {
            uint32_t h = 2166136261u, end = (c + 1) * 262144u < hdr[H_FILE_SIZE] / 4u ? (c + 1) * 262144u : hdr[H_FILE_SIZE] / 4u;
            for (uint32_t i = c * 262144u; i < end; i++)
                h = (h ^ hdr[i]) * 16777619u;
            gpgpu_printf("MiB %u: 0x%08x\n", (unsigned)c, (unsigned)h);
        }
    }

    if (trace_tokens > 0) {
        trace = fopen(argc > 4 ? argv[4] : "trace.bin", "wb");
        if (trace == NULL)
            return 1;
    }
    if (tokens > S - 1)
        tokens = S - 1;

    disp.model = D == 64 ? "stories260K" : D == 288 ? "stories15M" : D == 512 ? "stories42M" : D == 576 ? "SmolLM2-135M" : D == 768 ? "stories110M" : "llama";
    for (uint32_t i = 0; i < hdr[H_N_MATS]; i++) {
        matrix_t m = matrix((int)i);
        disp.weight_bytes += (uint32_t)(m.rows_pad * m.cols_pad);
    }

    /* The display starts fresh: for a chat model with the question as it is typed */
    if (display) {
        disp.fb = gpgpu_framebuffer(0);
        GPGPU_CHECK(gpgpu_display(0));
        display_setup();
        display_ready = 1;
        disp.on = 1;
    }

    /* The prompt: the chat template around the question, or the BOS token */
    static int32_t prompt[512];
    int np = 0;
    int chat = chat_init();
    if (chat && !question[0])
        read_question(question, sizeof question, display);
    if (chat && question[0]) {
        memcpy(prompt, chat_prefix, sizeof *prompt * (size_t)chat_n_prefix);
        np = chat_n_prefix;
        np += bpe_encode(question, prompt + np);
        memcpy(prompt + np, chat_suffix, sizeof *prompt * (size_t)chat_n_suffix);
        np += chat_n_suffix;
        gpgpu_printf("You: %s\n[%d prompt tokens]\n", question, np);
    } else {
        if (question[0])
            gpgpu_printf("[this model has no chat template: q= ignored]\n");
        prompt[np++] = (int)hdr[H_BOS];
    }
    if (np + tokens > S)
        tokens = S - np;

    /* Under the question: the prompt's progress until the answer starts */
    if (np > 1 && question[0]) {
        disp.story_len = 0;
        story_text("You: "), story_text(question), story_text("\n\n");
        disp.prompt_n = np;
    }

    int tok = prompt[0], prev = tok;
    uint32_t t0 = gpgpu_time_ms(), t_prompt = 0;
    int n = 0;
    for (int pos = 0; pos < np - 1 + tokens; pos++) {
        if (pos < np - 1) { /* a prompt token: only the KV cache matters */
            if (disp.on) {
                disp.prompt_done = pos;
                layout_story();
                display_flush();
                GPGPU_CHECK(gpgpu_synchronize());
            }
            step(prompt[pos], pos, 0);
            continue;
        }
        if (pos == np - 1) {
            tok = prompt[pos];
            t_prompt = gpgpu_time_ms() - t0;
            t0 = gpgpu_time_ms();
            if (np > 1)
                gpgpu_printf("[prompt in %u ms]\nSmolLM2: ", (unsigned)t_prompt);
            disp.prompt_done = disp.prompt_n = 0; /* the answer replaces the progress line */
        }
        /* d: the display off or on */
        int key = gpgpu_key();
        if (key == 'd' || key == 'D') {
            display = !display;
            gpgpu_printf("\n[display %s]\n", display ? "on" : "off");
        }
        if (display && !display_ready) {
            disp.fb = gpgpu_framebuffer(0);
            GPGPU_CHECK(gpgpu_display(0));
            display_setup();
            display_ready = 1;
        }
        if (!display && disp.on) { /* switching off: say so, then nothing more */
            clear_panel(P_RATE, B_PANEL);
            puts_at(P_RATE, 1, 0, "RENDER OFF  (d)", C_MAGENTA);
            display_flush();
        }
        if (display && !disp.on && display_ready && disp.frames)
            memset(disp.dirty, 1, sizeof disp.dirty); /* switching back on: redraw everything */
        disp.on = display;

        if (trace && pos == trace_tokens) {
            fclose(trace);
            trace = NULL;
        }
        int next = step(tok, pos, 1);
        n++;
        if (next == (int)hdr[H_EOS] || next == (int)hdr[H_BOS])
            break;
        print_token(tok, next);
        story_add(tok, next); /* always, so the story is whole when the display comes back */
        if (disp.on) {
            uint64_t t = now_us();
            disp.t_hist[disp.frames++ % 8] = t;
            layout_story();
            layout_next(disp_top);
            layout_att(disp_heat, pos);
            layout_stats(pos);
            prof_begin();
            display_flush();
            prof_end(P_DRAW, 0);
            GPGPU_CHECK(gpgpu_synchronize());
            disp.render_us = now_us() - t;
        }
        prev = tok;
        tok = next;
    }
    (void)prev;
    if (profiling)
        prof_report(n, props.clock_khz);
    if (display_ready) {
        /* The frame as drawn: a checksum of the title and story (x < 800), which
         * do not depend on timing, the same on the board and in the simulator */
        static uint32_t px[LLM_FB_WIDTH * LLM_FB_HEIGHT];
        GPGPU_CHECK(gpgpu_memcpy(px, disp.fb, sizeof px, GPGPU_DEVICE_TO_HOST));
        uint32_t sum = 2166136261u; /* FNV-1a over the pixels */
        for (int yy = 0; yy < LLM_FB_HEIGHT; yy++)
            for (int xx = 0; xx < 800; xx++)
                sum = (sum ^ px[yy * LLM_FB_WIDTH + xx]) * 16777619u;
        gpgpu_printf("\nframe checksum (title and story) 0x%08x, pixel (40,40) 0x%06x\n", (unsigned)sum,
                     (unsigned)px[40 * LLM_FB_WIDTH + 40]);
    }
#ifndef SDT
    if (display_ready) { /* the simulator: the last frame as a PPM */
        static uint32_t px[LLM_FB_WIDTH * LLM_FB_HEIGHT];
        static uint8_t rgb[LLM_FB_WIDTH * LLM_FB_HEIGHT * 3];
        GPGPU_CHECK(gpgpu_memcpy(px, disp.fb, sizeof px, GPGPU_DEVICE_TO_HOST));
        for (int i = 0; i < LLM_FB_WIDTH * LLM_FB_HEIGHT; i++)
            rgb[3 * i] = (uint8_t)(px[i] >> 16), rgb[3 * i + 1] = (uint8_t)(px[i] >> 8), rgb[3 * i + 2] = (uint8_t)px[i];
        FILE *f = fopen(argc > 7 ? argv[7] : "llm_frame.ppm", "wb");
        if (f != NULL) {
            fprintf(f, "P6\n%d %d\n255\n", LLM_FB_WIDTH, LLM_FB_HEIGHT);
            fwrite(rgb, 1, sizeof rgb, f);
            fclose(f);
        }
    }
#endif
    uint32_t ms = gpgpu_time_ms() - t0;
    if (trace)
        fclose(trace);
    unsigned centi = ms ? (unsigned)(100000u * (unsigned)n / ms) : 0u; /* tokens/s x 100, no float printf */
    gpgpu_printf("\n[%d tokens in %u ms: %u.%02u tokens/s]\n", n, (unsigned)ms, centi / 100u, centi % 100u);
    return 0;
}
