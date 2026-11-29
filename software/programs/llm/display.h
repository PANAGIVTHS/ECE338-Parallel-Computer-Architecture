/*
 * llm: the HDMI display, host side (included by host.c). The A9 lays out
 * text-mode panels (llm.h): the story, the next-token candidates, the
 * attention heat map and the stats. Each frame it rebuilds every panel's
 * cells, compares them with the last frame, and launches llm_draw over the
 * 32 x 16 tiles that changed. With the display off nothing here runs.
 */
#ifndef LLM_DISPLAY_H
#define LLM_DISPLAY_H

#define RGB(r, g, b) ((uint32_t)(r) << 16 | (uint32_t)(g) << 8 | (uint32_t)(b))

/* Theme colours (fg indices of the text palette) */
enum { C_WHITE, C_DIM, C_CYAN, C_MAGENTA, C_AMBER, C_AGE1, C_AGE2, C_AGE3, C_AGE4, C_TRACK, C_BAR1, C_BAR2,
       C_BAR3, C_BAR4 };
/* Background indices */
enum { B_PANEL, B_HIGHLIGHT, B_HEADER };
/* Palettes in llm_palette (16 words each) */
enum { PAL_TEXT_FG = 0, PAL_TEXT_BG = 16, PAL_HEAT_FG = 32, PAL_SPARK_FG = 48, PAL_GRAD = 64, PAL_BOX = 80 };
/* Glyphs (tools/font.py) */
enum { G_BAR = 0, G_TRACK = 9, G_COLUMN = 15, G_CELL = 127 };

enum { P_BACKGROUND, P_BOX, P_TITLE, P_SUBTITLE, P_STORY, P_NEXT, P_ATT_TITLE, P_ATT, P_RATE, P_STATS, P_SPARK, P_COUNT };

typedef struct {
    int kind, x0, y0, w, h, shift, cols, rows, off;
} panel_t;

static struct {
    int on, frames;
    unsigned int *fb;
    panel_t panel[P_COUNT];
    uint8_t owner[LLM_TILES_Y][LLM_TILES_X];
    uint8_t dirty[LLM_TILES_Y][LLM_TILES_X];
    uint8_t text[LLM_TEXT_BYTES], attr[LLM_TEXT_BYTES];
    uint8_t shown_text[LLM_TEXT_BYTES], shown_attr[LLM_TEXT_BYTES];
    int used;
    /* the story so far: one byte and its token number each */
    char story[16384];
    uint16_t story_tok[16384];
    int story_len, tokens;
    int prompt_done, prompt_n; /* the prompt's progress, under the question; 0 once answering */
    /* speed */
    uint64_t t_last, t_hist[8];
    float rate_hist[48];
    int rate_n;
    uint64_t render_us;
    uint32_t weight_bytes;
    const char *model;
    uint32_t clock_khz; /* the GPU clock from INFO_CLOCK; 0 in the simulator */
} disp;

static uint32_t lerp_rgb(uint32_t a, uint32_t b, int t, int n)
{
    int r = (int)(a >> 16 & 255) + ((int)(b >> 16 & 255) - (int)(a >> 16 & 255)) * t / n;
    int g = (int)(a >> 8 & 255) + ((int)(b >> 8 & 255) - (int)(a >> 8 & 255)) * t / n;
    int bl = (int)(a & 255) + ((int)(b & 255) - (int)(a & 255)) * t / n;
    return RGB(r, g, bl);
}

static uint32_t heat_rgb(int i, int n) /* dark blue, magenta, orange, yellow */
{
    static const uint32_t stop[4] = {RGB(16, 18, 48), RGB(120, 30, 140), RGB(240, 110, 40), RGB(255, 240, 120)};
    int t = i * 300 / n; /* 0..300 over three segments */
    int s = t / 100 < 2 ? t / 100 : 2;
    return lerp_rgb(stop[s], stop[s + 1], t - 100 * s, 100);
}

/* ---- Panels and cells -------------------------------------------------- */

static void add_panel(int id, int kind, int x0, int y0, int w, int h, int shift)
{
    panel_t *p = &disp.panel[id];
    p->kind = kind, p->x0 = x0, p->y0 = y0, p->w = w, p->h = h, p->shift = shift;
    if ((kind & PANEL_KIND) == PANEL_TEXT) {
        p->cols = (w + (8 << shift) - 1) / (8 << shift);
        p->rows = (h + (16 << shift) - 1) / (16 << shift);
        p->off = disp.used;
        disp.used += p->cols * p->rows;
    }
    for (int ty = y0 / LLM_TILE_H; ty < (y0 + h) / LLM_TILE_H; ty++)
        for (int tx = x0 / LLM_TILE_W; tx < (x0 + w) / LLM_TILE_W; tx++)
            disp.owner[ty][tx] = (uint8_t)id;
}

static void clear_panel(int id, int bg)
{
    panel_t *p = &disp.panel[id];
    memset(disp.text + p->off, ' ', (size_t)(p->cols * p->rows));
    memset(disp.attr + p->off, bg << 4 | C_WHITE, (size_t)(p->cols * p->rows));
}

static void put(int id, int col, int row, int ch, int attr)
{
    panel_t *p = &disp.panel[id];
    if (col < 0 || col >= p->cols || row < 0 || row >= p->rows)
        return;
    disp.text[p->off + row * p->cols + col] = (uint8_t)ch;
    disp.attr[p->off + row * p->cols + col] = (uint8_t)attr;
}

static int printable(int c) { return c >= 32 && c < 127 ? c : '?'; }

static void puts_at(int id, int col, int row, const char *s, int attr)
{
    for (; *s; s++, col++)
        put(id, col, row, printable((unsigned char)*s), attr);
}

/* ---- Setup ------------------------------------------------------------- */

static void display_setup(void)
{
    uint32_t pal[LLM_PALETTE_WORDS] = {0};
    const uint32_t white = RGB(230, 235, 255), dim = RGB(110, 120, 160), cyan = RGB(90, 230, 255);
    const uint32_t magenta = RGB(255, 80, 200), amber = RGB(255, 190, 70);
    uint32_t *fg = pal + PAL_TEXT_FG, *bg = pal + PAL_TEXT_BG;
    fg[C_WHITE] = white, fg[C_DIM] = dim, fg[C_CYAN] = cyan, fg[C_MAGENTA] = magenta, fg[C_AMBER] = amber;
    for (int a = 1; a <= 4; a++)
        fg[C_AGE1 + a - 1] = lerp_rgb(magenta, white, a - 1, 4);
    fg[C_TRACK] = RGB(30, 34, 70);
    for (int r = 1; r <= 4; r++)
        fg[C_BAR1 + r - 1] = lerp_rgb(magenta, cyan, r - 1, 3);
    bg[B_PANEL] = RGB(16, 18, 44), bg[B_HIGHLIGHT] = RGB(90, 50, 20), bg[B_HEADER] = RGB(14, 16, 40);
    pal[PAL_HEAT_FG + 0] = dim, pal[PAL_HEAT_FG + 1] = white;
    for (int i = 2; i < 16; i++)
        pal[PAL_HEAT_FG + i] = heat_rgb(i - 2, 13);
    for (int i = 0; i < 16; i++) {
        pal[PAL_SPARK_FG + i] = lerp_rgb(cyan, magenta, i, 15);
        pal[PAL_GRAD + i] = lerp_rgb(cyan, magenta, i, 15);
    }
    pal[PAL_BOX] = bg[B_PANEL];
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_palette, pal, sizeof pal, 0));

    uint32_t rows[LLM_FB_HEIGHT];
    for (int y = 0; y < LLM_FB_HEIGHT; y++)
        rows[y] = y < 94 ? RGB(14, 16, 40) : y < 96 ? RGB(60, 70, 140)
                                                     : RGB(10 + 8 * y / 720, 12 + 4 * y / 720, 28 + 18 * y / 720);
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_rows, rows, sizeof rows, 0));

    /* Layout (1280 x 720, tiles of 32 x 16) */
    memset(disp.owner, P_BACKGROUND, sizeof disp.owner);
    disp.used = 0;
    add_panel(P_BACKGROUND, PANEL_FILL_ROWS, 0, 0, LLM_FB_WIDTH, LLM_FB_HEIGHT, 0);
    add_panel(P_BOX, PANEL_FILL, 832, 112, 416, 592, 0);
    add_panel(P_TITLE, PANEL_TEXT | PANEL_GRADIENT, 32, 16, 448, 64, 2);
    add_panel(P_SUBTITLE, PANEL_TEXT, 800, 16, 352, 64, 1);
    add_panel(P_STORY, PANEL_TEXT, 32, 112, 768, 592, 1);
    add_panel(P_NEXT, PANEL_TEXT, 832, 112, 416, 224, 1);
    add_panel(P_ATT_TITLE, PANEL_TEXT, 832, 336, 416, 32, 1);
    int att_rows = L < LLM_DISPLAY_MAX_LAYERS ? L : LLM_DISPLAY_MAX_LAYERS; /* evenly spaced layers */
    int y = 368, att_h = 16 * (att_rows + 1);
    add_panel(P_ATT, PANEL_TEXT, 832, y, 416, att_h, 0);
    y += att_h + 16;
    add_panel(P_RATE, PANEL_TEXT, 832, y, 416, 32, 1);
    add_panel(P_STATS, PANEL_TEXT, 832, y + 32, 416, 48, 0);
    add_panel(P_SPARK, PANEL_TEXT, 832, y + 96, 416, 32, 0);

    llm_panel_t dev[LLM_MAX_PANELS];
    memset(dev, 0, sizeof dev);
    uint32_t text = (uint32_t)(uintptr_t)sym(llm_sym_llm_text), attr = (uint32_t)(uintptr_t)sym(llm_sym_llm_attr);
    uint32_t pals = (uint32_t)(uintptr_t)sym(llm_sym_llm_palette);
    for (int i = 0; i < P_COUNT; i++) {
        panel_t *p = &disp.panel[i];
        int heat = i == P_ATT, spark = i == P_SPARK, box = i == P_BOX;
        dev[i] = (llm_panel_t){(uint32_t)p->kind, p->x0, p->y0, (uint32_t)p->cols, (uint32_t)p->shift,
                               text + (uint32_t)p->off, attr + (uint32_t)p->off,
                               pals + 4u * (heat ? PAL_HEAT_FG : spark ? PAL_SPARK_FG : PAL_TEXT_FG),
                               pals + 4u * (box ? PAL_BOX : PAL_TEXT_BG), pals + 4u * PAL_GRAD};
    }
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_panels, dev, sizeof dev, 0));
    llm_screen_t sc = {(uint32_t)(uintptr_t)disp.fb, (uint32_t)(uintptr_t)sym(llm_sym_llm_font),
                       (uint32_t)(uintptr_t)sym(llm_sym_llm_rows), (uint32_t)(uintptr_t)sym(llm_sym_llm_panels),
                       (uint32_t)(uintptr_t)sym(llm_sym_llm_tiles)};
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_screen, &sc, sizeof sc, 0));

    /* Static text */
    clear_panel(P_TITLE, B_HEADER);
    puts_at(P_TITLE, 0, 0, "LLAMA ON GPGPU", B_HEADER << 4 | C_WHITE);
    clear_panel(P_SUBTITLE, B_HEADER);
    char line[48];
    snprintf(line, sizeof line, strlen(disp.model) > 12 ? "%s int8" : "%s  int8  Q16", disp.model);
    puts_at(P_SUBTITLE, 0, 0, line, B_HEADER << 4 | C_WHITE);
    const unsigned mhz = (unsigned)((disp.clock_khz + 5) / 1000), hundredths = (unsigned)((disp.clock_khz + 5) / 10 % 100);
    if (disp.clock_khz == 0)
        snprintf(line, sizeof line, "GPGPU (simulator)");
    else if (hundredths == 0)
        snprintf(line, sizeof line, "GPGPU @ %u MHz", mhz);
    else
        snprintf(line, sizeof line, "GPGPU @ %u.%02u MHz", mhz, hundredths);
    puts_at(P_SUBTITLE, 0, 1, line, B_HEADER << 4 | C_DIM);
    clear_panel(P_ATT_TITLE, B_PANEL);
    puts_at(P_ATT_TITLE, 1, 0, "ATTENTION", C_CYAN);
    memset(disp.shown_text, 0, sizeof disp.shown_text); /* everything is drawn the first time */
    memset(disp.dirty, 1, sizeof disp.dirty);
}

/* ---- Per token --------------------------------------------------------- */

#define STORY_FIXED 0xFFFFu /* story_tok of text that is not a generated token */

static void story_text(const char *s) /* the question: cyan, not a token */
{
    for (; *s && disp.story_len < (int)sizeof disp.story; s++) {
        disp.story[disp.story_len] = *s;
        disp.story_tok[disp.story_len++] = STORY_FIXED;
    }
}

static void story_add(int prev, int tok)
{
    const uint32_t *offs = (const uint32_t *)DEV(LLM_WEIGHTS + hdr[H_TOK]);
    const char *p = (const char *)(offs + V + 1) + offs[tok];
    int n = (int)(offs[tok + 1] - offs[tok]);
    if (prev == (int)hdr[H_BOS] && n > 0 && p[0] == ' ')
        p++, n--;
    for (int i = 0; i < n && disp.story_len < (int)sizeof disp.story; i++) {
        disp.story[disp.story_len] = p[i];
        disp.story_tok[disp.story_len++] = (uint16_t)disp.tokens;
    }
    disp.tokens++;
}

/* The story, word-wrapped to the panel; the last lines that fit, newest
 * token highlighted and the few before it cooling down. */
static void layout_story(void)
{
    panel_t *p = &disp.panel[P_STORY];
    const int width = p->cols - 2, rows = p->rows - 1;
    static int start[2048], end[2048];
    int n = 0, s = 0, last_space = -1, len = 0;

    for (int i = 0; i < disp.story_len && n < 2047; i++) {
        char c = disp.story[i];
        if (c == '\n') {
            start[n] = s, end[n++] = i;
            s = i + 1, len = 0, last_space = -1;
            continue;
        }
        if (len == width) {
            if (last_space > s) {
                start[n] = s, end[n++] = last_space;
                s = last_space + 1;
            } else {
                start[n] = s, end[n++] = i;
                s = i;
            }
            len = i - s, last_space = -1;
        }
        if (c == ' ')
            last_space = i;
        len++;
    }
    start[n] = s, end[n++] = disp.story_len;

    clear_panel(P_STORY, B_PANEL);
    int first = n > rows ? n - rows : 0, newest = disp.tokens - 1;
    for (int r = 0; r < n - first; r++) {
        for (int i = start[first + r], c = 1; i < end[first + r]; i++, c++) {
            int age = newest - disp.story_tok[i];
            int attr = disp.story_tok[i] == STORY_FIXED ? C_CYAN
                     : age == 0                         ? (B_HIGHLIGHT << 4 | C_AMBER)
                     : age <= 4                         ? C_AGE1 + age - 1
                                                        : C_WHITE;
            put(P_STORY, c, r, printable((unsigned char)disp.story[i]), attr);
        }
    }
    int r = n - first - 1, c = 1 + end[n - 1] - start[n - 1];
    if (disp.prompt_n > 0) { /* Processing prompt [#####.....] 5/16 */
        char count[16];
        const int bar = 16, done = disp.prompt_done * bar / disp.prompt_n;
        puts_at(P_STORY, c, r, "Processing prompt", C_DIM);
        for (int b = 0; b < bar; b++)
            put(P_STORY, c + 18 + b, r, G_CELL, b < done ? C_CYAN : C_TRACK);
        snprintf(count, sizeof count, "%d/%d", disp.prompt_done, disp.prompt_n);
        puts_at(P_STORY, c + 19 + bar, r, count, C_DIM);
    } else {
        put(P_STORY, c, r, G_CELL, C_CYAN); /* the cursor */
    }
}

static void layout_next(const int32_t *top)
{
    const uint32_t *offs = (const uint32_t *)DEV(LLM_WEIGHTS + hdr[H_TOK]);
    char word[16];
    clear_panel(P_NEXT, B_PANEL);
    puts_at(P_NEXT, 1, 0, "NEXT TOKEN", C_CYAN);
    for (int k = 0; k < 5; k++) {
        const char *p = (const char *)(offs + V + 1) + offs[top[k]];
        int n = (int)(offs[top[k] + 1] - offs[top[k]]), w = 0;
        if (n == 1 && p[0] == '\n')
            snprintf(word, sizeof word, "<newline>");
        else {
            while (n > 0 && *p == ' ')
                p++, n--;
            for (; w < n && w < 9; w++)
                word[w] = p[w];
            word[w] = 0;
            if (w == 0)
                snprintf(word, sizeof word, "<space>");
        }
        puts_at(P_NEXT, 1, 1 + k, word, k ? C_WHITE : C_AMBER);
        /* bar of 12 cells, relative to the top candidate, in eighths */
        int eighths = top[10] ? (int)((int64_t)top[10 + k] * 96 / top[10]) : 0;
        for (int c = 0; c < 12; c++) {
            int fill = eighths - 8 * c;
            int glyph = fill >= 8 ? G_BAR + 8 : fill > 0 ? G_BAR + fill : G_TRACK;
            put(P_NEXT, 10 + c, 1 + k, glyph, fill > 0 ? (k ? C_BAR1 + k - 1 : C_AMBER) : C_TRACK);
        }
        int pct = (int)(((int64_t)top[10 + k] * 100 + 32768) >> 16);
        snprintf(word, sizeof word, "%2d%%", pct);
        puts_at(P_NEXT, 23, 1 + k, word, C_DIM);
    }
}

static void layout_att(const int32_t *heat, int pos)
{
    char lab[8];
    clear_panel(P_ATT, B_PANEL);
    puts_at(P_ATT, 2, 0, "layer x position", 0); /* heat palette: 0 dim, 1 white */
    snprintf(lab, sizeof lab, "%d", pos + 1);
    puts_at(P_ATT, 48, 0, lab, 0);
    int rows = L < LLM_DISPLAY_MAX_LAYERS ? L : LLM_DISPLAY_MAX_LAYERS;
    for (int r = 0; r < rows; r++) {
        int l = r * L / rows;
        const int32_t *h = heat + l * LLM_HEAT_BINS;
        int32_t mx = 1;
        for (int b = 0; b < LLM_HEAT_BINS; b++)
            mx = h[b] > mx ? h[b] : mx;
        snprintf(lab, sizeof lab, "L%d", l);
        puts_at(P_ATT, 0, 1 + r, lab, 0);
        for (int b = 0; b < LLM_HEAT_BINS; b++) {
            /* square root for contrast: shades 2..15 */
            float v = (float)h[b] / (float)mx;
            float s = v > 0 ? __builtin_sqrtf(v) : 0;
            put(P_ATT, 4 + b, 1 + r, G_CELL, 2 + (int)(s * 13.0f + 0.5f));
        }
    }
}

static void layout_stats(int pos)
{
    char line[64];
    float rate = 0;
    int k = disp.frames < 8 ? disp.frames : 8;
    if (k > 1) {
        uint64_t dt = disp.t_hist[(disp.frames - 1) % 8] - disp.t_hist[(disp.frames - k) % 8];
        rate = dt ? (float)(k - 1) * 1e6f / (float)dt : 0;
    }
    int r100 = (int)(rate * 100.0f + 0.5f);
    clear_panel(P_RATE, B_PANEL);
    snprintf(line, sizeof line, "%d.%02d tok/s", r100 / 100, r100 % 100);
    puts_at(P_RATE, 1, 0, line, C_AMBER);
    clear_panel(P_STATS, B_PANEL);
    int mbs = (int)(rate * (float)disp.weight_bytes / 1e6f + 0.5f);
    int rus = (int)(disp.render_us / 100);
    snprintf(line, sizeof line, "%d MB/s weights   display %d.%d ms/token", mbs, rus / 10, rus % 10);
    puts_at(P_STATS, 2, 0, line, C_WHITE);
    /* embed, 14 per layer, final norm, classifier, then topk, heat and draw */
    snprintf(line, sizeof line, "pos %d/%d   %d kernels/token   d: display", pos + 1, S, 1 + 14 * L + 2 + 3);
    puts_at(P_STATS, 2, 1, line, C_WHITE);
    snprintf(line, sizeof line, "%d layers  %d heads  dim %d  vocab %d", L, NH, D, V);
    puts_at(P_STATS, 2, 2, line, C_DIM);

    if (rate > 0) {
        if (disp.rate_n < 48)
            disp.rate_hist[disp.rate_n++] = rate;
        else {
            memmove(disp.rate_hist, disp.rate_hist + 1, 47 * sizeof(float));
            disp.rate_hist[47] = rate;
        }
    }
    clear_panel(P_SPARK, B_PANEL);
    float mx = 0;
    for (int i = 0; i < disp.rate_n; i++)
        mx = disp.rate_hist[i] > mx ? disp.rate_hist[i] : mx;
    for (int i = 0; i < disp.rate_n; i++) {
        /* 80 % to 100 % of the fastest token over 2 to 32 pixels */
        float v = mx > 0 ? (disp.rate_hist[i] / mx - 0.8f) * 5.0f : 0;
        int h = 2 + (int)((v < 0 ? 0 : v) * 30.0f + 0.5f);
        int col = 2 + i, color = i * 15 / 47;
        if (h > 16)
            put(P_SPARK, col, 0, G_COLUMN + h - 16, color);
        put(P_SPARK, col, 1, h >= 16 ? G_COLUMN + 16 : h > 0 ? G_COLUMN + h : ' ', color);
    }
}

/* Upload what changed and draw its tiles */
static void display_flush(void)
{
    static uint32_t tiles[LLM_TILES_X * LLM_TILES_Y];
    int n = 0;
    for (int id = 0; id < P_COUNT; id++) {
        panel_t *p = &disp.panel[id];
        if ((p->kind & PANEL_KIND) != PANEL_TEXT)
            continue;
        int cw = 8 << p->shift, chh = 16 << p->shift;
        for (int r = 0; r < p->rows; r++)
            for (int c = 0; c < p->cols; c++) {
                int i = p->off + r * p->cols + c;
                if (disp.text[i] == disp.shown_text[i] && disp.attr[i] == disp.shown_attr[i])
                    continue;
                int x = p->x0 + c * cw, y = p->y0 + r * chh;
                for (int ty = y / LLM_TILE_H; ty <= (y + chh - 1) / LLM_TILE_H && ty < LLM_TILES_Y; ty++)
                    for (int tx = x / LLM_TILE_W; tx <= (x + cw - 1) / LLM_TILE_W && tx < LLM_TILES_X; tx++)
                        disp.dirty[ty][tx] = 1;
            }
    }
    for (int ty = 0; ty < LLM_TILES_Y; ty++)
        for (int tx = 0; tx < LLM_TILES_X; tx++)
            if (disp.dirty[ty][tx]) {
                tiles[n++] = (uint32_t)tx | (uint32_t)ty << 8 | (uint32_t)disp.owner[ty][tx] << 16;
                disp.dirty[ty][tx] = 0;
            }
    memcpy(disp.shown_text, disp.text, (size_t)disp.used);
    memcpy(disp.shown_attr, disp.attr, (size_t)disp.used);
    if (n == 0)
        return;
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_text, disp.text, (size_t)disp.used, 0));
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_attr, disp.attr, (size_t)disp.used, 0));
    GPGPU_CHECK(gpgpu_memcpy_to_symbol(llm_sym_llm_tiles, tiles, 4u * (uint32_t)n, 0));
    GPGPU_CHECK(gpgpu_launch(llm_draw, gpgpu_dim3((uint32_t)n), (const llm_screen_t *)sym(llm_sym_llm_screen)));
}

#endif /* LLM_DISPLAY_H */
