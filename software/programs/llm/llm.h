#ifndef LLM_H
#define LLM_H

/*
 * llm: a Llama 2 transformer (llama2.c's TinyStories models) running entirely
 * on the GPGPU in integer arithmetic. Shared by the kernels (llm.c) and the
 * host program (host.c).
 *
 * tools/llm.py exports a model to weights.bin (format below, written by
 * tools/intmodel.py, whose IntModel is the bit-exact reference of every kernel).
 * Number formats:
 *
 *   hidden state, q, k, v, attention and FFN values ... int32 Q16
 *   matrix inputs ... int8 with a vector scale s_m * 2^-s_x (s_m in [2^30, 2^31))
 *   weights ... int8 per row with a row scale wm[r] * 2^-ew (ew per matrix)
 *   RMSNorm gains Q12, RoPE cos/sin Q14, exp2 and sigmoid tables Q16
 */

#include <stdint.h>

/* Fixed GMEM addresses: weights.bin, then the KV cache. They are not linked
 * variables, so loading the module does not clear 200 MB of .bss, and the
 * weights can be put in DDR before the program starts. The program's own
 * variables (GMEM from GMEM_BASE) must end below LLM_WEIGHTS. */
#define LLM_WEIGHTS  0x08000000u /* up to 160 MiB (SmolLM2-135M: 138 MB) */
#define LLM_KV_CACHE 0x12000000u /* k[layer][pos][kv_dim], then v */
#define LLM_KV_END   0x1C000000u

/* Largest model the activation buffers hold: stories110M's dim and hidden,
 * SmolLM2-135M's vocab and layers. */
#define LLM_MAX_DIM    768
#define LLM_MAX_HIDDEN 2048
#define LLM_MAX_VOCAB  49152
#define LLM_MAX_HEADS  12
#define LLM_MAX_SEQ    1024
#define LLM_MAX_LAYERS 30
#define LLM_DISPLAY_MAX_LAYERS 12 /* rows the display's attention panel has */

/* weights.bin header: 64 words (tools/intmodel.py, H_*) */
#define LLM_MAGIC   0x514D4C4Cu /* "LLMQ" */
#define LLM_VERSION 2u
enum {
    H_MAGIC, H_VERSION, H_DIM, H_HIDDEN, H_HIDDEN_PAD, H_LAYERS, H_HEADS, H_KV_HEADS, H_VOCAB, H_SEQ,
    H_HEAD_SIZE, H_KV_DIM, H_N_MATS, H_MAT_TABLE, H_RMS_TABLE, H_ROPE, H_EXP, H_SIG, H_TOK, H_TOK_BYTES,
    H_FILE_SIZE, H_ISQ, H_LOG2E, H_EPS, H_G_FRAC, H_ROPE_FRAC, H_BOS, H_EOS, H_CHAT, H_CHAT_BYTES
};
/* Chat section (byte-level BPE models): magic, merges, prefix and suffix
 * counts, byte -> token[256] (-1: none), merges (left, right, merged) in rank
 * order, the template's tokens before and after the question. */
#define LLM_CHAT_MAGIC 0x54414843u /* "CHAT" */
#define LLM_HEADER_WORDS 64

/* Matrix table: 8 words per matrix. Matrix 0 is the token embedding (and the
 * classifier); layer l's are 1 + 7 l + {WQ, WK, WV, WO, W1, W2, W3}. */
enum { M_Q_OFF, M_S_OFF, M_ROWS, M_ROWS_PAD, M_COLS, M_COLS_PAD, M_EW, M_WORDS = 8 };
enum { WQ, WK, WV, WO, W1, W2, W3, MATS_PER_LAYER };

/* Attention's settings, which the host writes once per token (one pointer
 * parameter instead of nine keeps the kernel's entry within its stack). */
typedef struct {
    uint32_t q, k_cache, v_cache, exp_table, probs, out; /* device addresses */
    int32_t pos, head_size, kv_dim, kv_mul, isq, seq;
} llm_attention_t;

/* ---- Display (optional; host.c display.h, kernels llm_topk/llm_heat/llm_draw) ----
 *
 * A text mode: the host lays out character and attribute grids (one per
 * panel), and the GPU draws only the 32 x 16 tiles whose cells changed. Bars,
 * heat cells and the sparkline are glyphs of the font (tools/font.py), so every
 * panel is text. A tile belongs to one panel, so the renderer's branches are the
 * same in every lane. */
#define LLM_FB_WIDTH   1280
#define LLM_FB_HEIGHT  720
#define LLM_TILE_W     32
#define LLM_TILE_H     16
#define LLM_TILES_X    (LLM_FB_WIDTH / LLM_TILE_W)
#define LLM_TILES_Y    (LLM_FB_HEIGHT / LLM_TILE_H)
#define LLM_TEXT_BYTES 4096 /* all panels' cells */
#define LLM_MAX_PANELS 16
#define LLM_PALETTE_WORDS 128
#define LLM_HEAT_BINS  48

enum {
    PANEL_TEXT = 0,      /* cells of chars and attributes */
    PANEL_FILL_ROWS = 1, /* no text: the colour of each screen row (llm_screen_t.rows) */
    PANEL_FILL = 2,      /* no text: bg[0] */
    PANEL_KIND = 3,
    PANEL_GRADIENT = 4   /* text whose colour follows the glyph row (grad) */
};

/* A panel: a rectangle of whole tiles. Text is 8 x 16 glyphs scaled by
 * 1 << shift; a cell's attribute is fg index (bits 0-3) | bg index (4-7). */
typedef struct {
    uint32_t kind;
    int32_t x0, y0;     /* pixel origin; y0 a multiple of 16 */
    uint32_t cols, shift;
    uint32_t text, attr; /* device addresses of cols x rows chars and attributes */
    uint32_t fg, bg;     /* device addresses of 16 colours each */
    uint32_t grad;       /* 16 colours by glyph row (PANEL_GRADIENT) */
} llm_panel_t;

typedef struct {
    uint32_t fb, font, rows, panels, tiles; /* device addresses; tiles: x | y << 8 | panel << 16 */
} llm_screen_t;

/* Fixed point */
#define LLM_G_FRAC    12
#define LLM_ROPE_FRAC 14
#define LLM_LOG2E_Q16 94548
#define LLM_EPS_Q32   42950u

#endif /* LLM_H */
