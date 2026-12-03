// Button prompts in the controller's own style (Settings > Button icons; Auto follows the controller in use).
//
// Luigi's Mansion 2 HD draws its button prompts from pictures of round buttons, light body, dark label (A, B, X, Y,
// +, -): textures of one button each (128x128 / 256x256 BC3, the dialogue box's A), and sheets of small pictures
// (1024x1024 BC3: the Skip prompt's +, the map's -). The game uploads them by a buffer to texture copy
// (nvnCommandBufferCopyBufferToTexture), one level at a time; the bytes never sit in the texture's own memory. They
// have no debug names, and no list of them ships with the recomp, so a glyph is recognised by its look as its first
// level is copied: a round shape (the whole picture, or a separate shape on a mostly see-through sheet) with a dark
// label inside that reads as one of the Switch's button names (compared with the same names drawn here). The
// texture's later levels get the same glyphs, scaled.
//
// A recognised glyph keeps the game's button shape and colours; only its label is redrawn (as Link's Awakening's
// recomp did with its own glyphs: its runtime/nvn/texpatch.c, whose label code this is): the old label is painted over
// with the body colour and the new one (Xbox letters, PlayStation symbols, drawn with a system font / simple
// geometry) composited in its place. Changed 4x4 blocks are re-encoded as BC3. Labels follow the controller
// bindings (runtime/hle/bindings.c): each Switch button's glyph names the controller button now driving it.
// The levels as the game copied them are kept, so a change of style (another controller, the setting) redraws them.
#include "glyphs.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../input_bind.h"
#include "../paths.h"
#include "../platform.h"
#include "../settings.h"

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../../third_party/imgui/imstb_truetype.h"

enum { R_NONE, R_A, R_B, R_X, R_Y, R_L, R_R, R_ZL, R_ZR, R_PLUS, R_MINUS, N_ROLES };
enum { STYLE_NINTENDO, STYLE_XBOX, STYLE_PS };
enum { L_LS = 32, L_RS, L_DUP, L_DDOWN, L_DLEFT, L_DRIGHT, L_OTHER };  // labels other than a role's own
#define MAX_LEVELS 11
#define MAX_PARTS 32

typedef struct { int16_t x, y, w, h; int8_t role; } Part;  // a glyph in the picture (level 0 texels)

typedef struct {
    NvnTexture *t;
    int nparts;
    Part part[MAX_PARTS];            // one covering the picture (a glyph of its own), or a sheet's glyphs
    uint32_t gen;                    // the style it was last drawn in
    uint8_t *lv[MAX_LEVELS];         // each level as the game copied it (linear BC3 blocks)
    uint32_t w[MAX_LEVELS], h[MAX_LEVELS];
} Glyph;

static Glyph g_glyphs[64];
static int g_nglyphs;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

// ------------------------------------------------------------------ style and labels
static int prompt_style(void) {
    // LARECOMP_PROMPTS=nintendo|xbox|playstation: test override, until frame LARECOMP_PROMPTS_UNTIL (then the setting)
    static int env = -2;
    static long until;
    if (env == -2) {
        const char *e = getenv("LARECOMP_PROMPTS");
        env = !e ? -1 : !strcmp(e, "xbox") ? PROMPTS_XBOX : !strcmp(e, "playstation") ? PROMPTS_PLAYSTATION :
              !strcmp(e, "nintendo") ? PROMPTS_NINTENDO : PROMPTS_AUTO;
        until = getenv("LARECOMP_PROMPTS_UNTIL") ? atol(getenv("LARECOMP_PROMPTS_UNTIL")) : -1;
    }
    extern uint64_t renderer_present_count(void);
    int p = env >= 0 && (until < 0 || (long)renderer_present_count() < until) ? env : g_settings.prompts;
    if (p == PROMPTS_XBOX) return STYLE_XBOX;
    if (p == PROMPTS_PLAYSTATION) return STYLE_PS;
    if (p == PROMPTS_NINTENDO) return STYLE_NINTENDO;
    extern int input_pad_family(void);  // runtime/hle/input.c: the controller SDL reports
    int f = input_pad_family();
    return f == 1 ? STYLE_XBOX : f == 2 ? STYLE_PS : STYLE_NINTENDO;
}

// The label a glyph of `role` gets: whichever button is bound to that Switch input now
static int prompt_label(int role) {
    static const int8_t slot[] = {[R_A] = BIND_A, [R_B] = BIND_B, [R_X] = BIND_X, [R_Y] = BIND_Y, [R_L] = BIND_L,
                                  [R_R] = BIND_R, [R_ZL] = BIND_ZL, [R_ZR] = BIND_ZR, [R_PLUS] = BIND_PLUS,
                                  [R_MINUS] = BIND_MINUS};
    if (role < R_A || role > R_MINUS) return role;
    switch (bind_prompt_host(slot[role])) {
    case 1 /* east */: return R_A;
    case 0 /* south */: return R_B;
    case 3 /* north */: return R_X;
    case 2 /* west */: return R_Y;
    case 9 /* left shoulder */: return R_L;
    case 10 /* right shoulder */: return R_R;
    case PADB_LTRIGGER: return R_ZL;
    case PADB_RTRIGGER: return R_ZR;
    case 6 /* start */: return R_PLUS;
    case 4 /* back */: return R_MINUS;
    case 7: return L_LS;
    case 8: return L_RS;
    case 11: return L_DUP;
    case 12: return L_DDOWN;
    case 13: return L_DLEFT;
    case 14: return L_DRIGHT;
    default: return L_OTHER;
    }
}

static uint32_t style_gen(void) {
    uint32_t h = 1 + (uint32_t)prompt_style();
    for (int r = R_A; r <= R_MINUS; r++) h = h * 41 + (uint32_t)(prompt_label(r) - r + 64);
    return h;
}

// (a Nintendo-style glyph is only redrawn when its button was remapped)
static bool restyled(int role, int style) { return style != STYLE_NINTENDO || prompt_label(role) != role; }

// ------------------------------------------------------------------ BC3 blocks (BC4 alpha + BC1 colour, 4-colour mode)
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void bc4_decode(const uint8_t *b, uint8_t out[16]) {
    int e0 = b[0], e1 = b[1], pal[8] = {e0, e1};
    if (e0 > e1) for (int i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * e0 + i * e1 + 3) / 7;
    else { for (int i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * e0 + i * e1 + 2) / 5; pal[6] = 0; pal[7] = 255; }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)pal[(bits >> (3 * i)) & 7];
}

static void bc4_encode(const uint8_t v[16], uint8_t *b) {
    int lo = 255, hi = 0;
    for (int i = 0; i < 16; i++) { if (v[i] < lo) lo = v[i]; if (v[i] > hi) hi = v[i]; }
    uint64_t bits = 0;
    if (hi == lo) { b[0] = b[1] = (uint8_t)hi; }
    else {
        int pal[8] = {hi, lo};
        for (int i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * hi + i * lo + 3) / 7;
        b[0] = (uint8_t)hi; b[1] = (uint8_t)lo;
        for (int i = 0; i < 16; i++) {
            int best = 0, be = 1 << 30;
            for (int k = 0; k < 8; k++) { int e = abs(pal[k] - v[i]); if (e < be) { be = e; best = k; } }
            bits |= (uint64_t)best << (3 * i);
        }
    }
    for (int i = 0; i < 6; i++) b[2 + i] = (uint8_t)(bits >> (8 * i));
}

static void rgb565(uint16_t c, int o[3]) {
    int r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    o[0] = r << 3 | r >> 2; o[1] = g << 2 | g >> 4; o[2] = b << 3 | b >> 2;
}

static void bc1_decode4(const uint8_t *b, uint8_t out[16][4]) {
    int c[4][3];
    rgb565(rd16(b), c[0]); rgb565(rd16(b + 2), c[1]);
    for (int k = 0; k < 3; k++) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3; }
    uint32_t idx = rd32(b + 4);
    for (int i = 0; i < 16; i++) for (int k = 0; k < 3; k++) out[i][k] = (uint8_t)c[(idx >> (2 * i)) & 3][k];
}

static uint16_t to565(const uint8_t *p) { return (uint16_t)((p[0] >> 3) << 11 | (p[1] >> 2) << 5 | p[2] >> 3); }

static void bc1_encode4(const uint8_t px[16][4], uint8_t *b) {
    int bi = 0, bj = 0, bd = -1;  // the two most distant colours of the block as endpoints
    for (int i = 0; i < 16; i++)
        for (int j = i + 1; j < 16; j++) {
            int d = 0;
            for (int k = 0; k < 3; k++) d += (px[i][k] - px[j][k]) * (px[i][k] - px[j][k]);
            if (d > bd) { bd = d; bi = i; bj = j; }
        }
    uint16_t c0 = to565(px[bi]), c1 = to565(px[bj]);
    if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    int c[4][3];
    rgb565(c0, c[0]); rgb565(c1, c[1]);
    for (int k = 0; k < 3; k++) { c[2][k] = (2 * c[0][k] + c[1][k]) / 3; c[3][k] = (c[0][k] + 2 * c[1][k]) / 3; }
    uint32_t idx = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0, be = 1 << 30;
        for (int s = 0; s < 4; s++) {
            int e = 0;
            for (int k = 0; k < 3; k++) e += (c[s][k] - px[i][k]) * (c[s][k] - px[i][k]);
            if (e < be) { be = e; best = s; }
        }
        if (c0 == c1) best = 0;
        idx |= (uint32_t)best << (2 * i);
    }
    b[0] = (uint8_t)c0; b[1] = (uint8_t)(c0 >> 8); b[2] = (uint8_t)c1; b[3] = (uint8_t)(c1 >> 8);
    for (int i = 0; i < 4; i++) b[4 + i] = (uint8_t)(idx >> (8 * i));
}

static void decode_bc3(const uint8_t *src, uint32_t row, uint32_t W, uint32_t H, uint8_t *img) {
    uint32_t bw = (W + 3) / 4, bh = (H + 3) / 4;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *b = src + by * row + bx * 16;
            uint8_t px[16][4], a[16];
            bc4_decode(b, a); bc1_decode4(b + 8, px);
            for (int i = 0; i < 16; i++) {
                px[i][3] = a[i];
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < W && y < H) memcpy(img + (y * W + x) * 4, px[i], 4);
            }
        }
}

static void encode_bc3(const uint8_t *img, const uint8_t *dirty, uint32_t W, uint32_t H, uint8_t *dst, uint32_t row) {
    uint32_t bw = (W + 3) / 4, bh = (H + 3) / 4;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            if (!dirty[by * bw + bx]) continue;
            uint8_t px[16][4], a[16], *b = dst + by * row + bx * 16;
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x >= W) x = W - 1;
                if (y >= H) y = H - 1;
                memcpy(px[i], img + (y * W + x) * 4, 4);
                a[i] = px[i][3];
            }
            bc4_encode(a, b); bc1_encode4(px, b + 8);
        }
}

// ------------------------------------------------------------------ labels
static stbtt_fontinfo g_font;
static bool g_font_ok;
static uint8_t *g_font_data;

static void try_font(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_font_data = malloc((size_t)n);
    if (fread(g_font_data, 1, (size_t)n, f) == (size_t)n &&
        stbtt_InitFont(&g_font, g_font_data, stbtt_GetFontOffsetForIndex(g_font_data, 0)))
        g_font_ok = true;
    else { free(g_font_data); g_font_data = NULL; }
    fclose(f);
}

static void load_font(void) {  // a bold system font for the letters (none of the game's fonts are needed)
    static const char *const paths[] = {
        "/System/Library/Fonts/Supplemental/Arial Rounded Bold.ttf", "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/Library/Fonts/Arial Bold.ttf", "C:/Windows/Fonts/arialbd.ttf", "C:/Windows/Fonts/segoeuib.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
    };
    for (unsigned i = 0; i < sizeof paths / sizeof *paths && !g_font_ok; i++) try_font(paths[i]);
    char own[1100];  // none of the system's: the bundled DejaVu Sans Bold (third_party/fonts/DejaVu, in every release)
    if (!g_font_ok && rt_resource("DejaVuSans-Bold.ttf", "third_party/fonts/DejaVu/DejaVuSans-Bold.ttf", own, sizeof own))
        try_font(own);
    if (!g_font_ok) LOG("[glyphs] no font for the button letters: the prompts keep Nintendo's\n");
}

#define CV 256  // label canvas (drawn large, then fitted into the glyph)

static float sat(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static float seg_dist(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
    float t = sat((wx * vx + wy * vy) / (vx * vx + vy * vy + 1e-6f));
    float dx = wx - t * vx, dy = wy - t * vy;
    return sqrtf(dx * dx + dy * dy);
}

typedef struct { float ax, ay, bx, by; } Seg;

static void draw_segs(float *cv, const Seg *s, int n, float r) {  // round-capped strokes
    for (int y = 0; y < CV; y++)
        for (int x = 0; x < CV; x++) {
            float d = 1e9f;
            for (int i = 0; i < n; i++) {
                float e = seg_dist(x + 0.5f, y + 0.5f, s[i].ax, s[i].ay, s[i].bx, s[i].by);
                if (e < d) d = e;
            }
            float a = sat(r - d + 0.5f);
            if (a > cv[y * CV + x]) cv[y * CV + x] = a;
        }
}

static void draw_ring(float *cv, float cx, float cy, float rad, float th) {
    for (int y = 0; y < CV; y++)
        for (int x = 0; x < CV; x++) {
            float d = hypotf(x + 0.5f - cx, y + 0.5f - cy);
            float a = sat(th / 2 - fabsf(d - rad) + 0.5f);
            if (a > cv[y * CV + x]) cv[y * CV + x] = a;
        }
}

static void draw_rect(float *cv, float x0, float y0, float x1, float y1, float th) {
    Seg s[4] = {{x0, y0, x1, y0}, {x1, y0, x1, y1}, {x1, y1, x0, y1}, {x0, y1, x0, y0}};
    draw_segs(cv, s, 4, th / 2);
}

static bool draw_text(float *cv, const char *text) {
    if (!g_font_ok) return false;
    float sc = stbtt_ScaleForPixelHeight(&g_font, 200);
    float x = 8;
    for (const char *p = text; *p; p++) {
        int adv, lsb, x0, y0, x1, y1;
        stbtt_GetCodepointHMetrics(&g_font, *p, &adv, &lsb);
        stbtt_GetCodepointBitmapBox(&g_font, *p, sc, sc, &x0, &y0, &x1, &y1);
        int w = x1 - x0, h = y1 - y0, ox = (int)x + x0, oy = 200 + y0;
        if (w > 0 && h > 0) {
            unsigned char *bm = malloc((size_t)w * h);
            stbtt_MakeCodepointBitmap(&g_font, bm, w, h, w, sc, sc, *p);
            for (int yy = 0; yy < h; yy++)
                for (int xx = 0; xx < w; xx++) {
                    int X = ox + xx, Y = oy + yy;
                    if (X >= 0 && X < CV && Y >= 0 && Y < CV) {
                        float a = bm[yy * w + xx] / 255.0f;
                        if (a > cv[Y * CV + X]) cv[Y * CV + X] = a;
                    }
                }
            free(bm);
        }
        x += adv * sc;
        if (p[1]) x += stbtt_GetCodepointKernAdvance(&g_font, p[0], p[1]) * sc;
    }
    return true;
}

// The new label `role` (R_* / L_*, canvas coverage). symbol = true: a square pictogram (fitted by its size, not cap
// height).
static bool draw_label(int role, int style, float *cv, bool *symbol) {
    memset(cv, 0, sizeof(float) * CV * CV);
    *symbol = role == R_PLUS || role == R_MINUS || (style == STYLE_PS && role <= R_Y) || role >= L_DUP;
    if (role >= L_DUP && role <= L_DRIGHT) {  // d-pad: an arrow (drawn pointing up, then turned)
        static const float up[3][4] = {{128, 228, 128, 40}, {128, 34, 46, 116}, {128, 34, 210, 116}};
        Seg s[3];
        for (int i = 0; i < 3; i++) {
            float p[4];
            for (int k = 0; k < 4; k += 2) {
                float x = up[i][k] - 128, y = up[i][k + 1] - 128;
                float rx = role == L_DUP ? x : role == L_DDOWN ? -x : role == L_DLEFT ? y : -y;
                float ry = role == L_DUP ? y : role == L_DDOWN ? -y : role == L_DLEFT ? -x : x;
                p[k] = rx + 128, p[k + 1] = ry + 128;
            }
            s[i] = (Seg){p[0], p[1], p[2], p[3]};
        }
        draw_segs(cv, s, 3, 16);
        return true;
    }
    if (role == L_OTHER) { draw_ring(cv, 128, 128, 40, 80); return true; }  // a paddle / extra button: a dot
    if (role == L_LS || role == L_RS)
        return draw_text(cv, style == STYLE_PS ? (role == L_LS ? "L3" : "R3") : (role == L_LS ? "LS" : "RS"));
    if (style == STYLE_NINTENDO && role == R_PLUS) {
        Seg s[2] = {{128, 40, 128, 216}, {40, 128, 216, 128}};
        draw_segs(cv, s, 2, 18);
        return true;
    }
    if (style == STYLE_NINTENDO && role == R_MINUS) {
        Seg s[1] = {{40, 128, 216, 128}};
        draw_segs(cv, s, 1, 18);
        return true;
    }
    if (role == R_PLUS) {  // Menu / Options: three bars
        Seg s[3] = {{48, 64, 208, 64}, {48, 128, 208, 128}, {48, 192, 208, 192}};
        draw_segs(cv, s, 3, 15);
        return true;
    }
    if (role == R_MINUS) {
        if (style == STYLE_XBOX) {  // View: two overlapping windows
            draw_rect(cv, 92, 40, 220, 140, 22);
            for (int y = 104; y < 228; y++) for (int x = 24; x < 164; x++) cv[y * CV + x] = 0;  // (the front one hides it)
            draw_rect(cv, 36, 116, 152, 216, 22);
        } else {  // Create / Share: three rays
            Seg s[3] = {{128, 40, 128, 140}, {48, 92, 104, 164}, {208, 92, 152, 164}};
            draw_segs(cv, s, 3, 15);
            Seg d[1] = {{128, 206, 128, 206}};
            draw_segs(cv, d, 1, 20);
        }
        return true;
    }
    if (style == STYLE_PS && role <= R_Y) {
        if (role == R_A) draw_ring(cv, 128, 128, 96, 26);  // east: circle
        else if (role == R_B) { Seg s[2] = {{44, 44, 212, 212}, {212, 44, 44, 212}}; draw_segs(cv, s, 2, 14); }  // south: cross
        else if (role == R_X) { Seg s[3] = {{128, 30, 226, 200}, {226, 200, 30, 200}, {30, 200, 128, 30}}; draw_segs(cv, s, 3, 13); }  // north: triangle
        else draw_rect(cv, 44, 44, 212, 212, 26);  // west: square
        return true;
    }
    static const char *const xbox[] = {"", "B", "A", "Y", "X", "LB", "RB", "LT", "RT"};
    static const char *const ps[] = {"", "", "", "", "", "L1", "R1", "L2", "R2"};
    static const char *const nin[] = {"", "A", "B", "X", "Y", "L", "R", "ZL", "ZR"};
    if (role > R_ZR) return false;
    return draw_text(cv, style == STYLE_XBOX ? xbox[role] : style == STYLE_PS ? ps[role] : nin[role]);
}

// A glyph's parts: S its shape (alpha > half, holes filled), I the shape 2 pixels in from its edge, L its label (the
// pixels inside that clearly differ from the body colour); body / lab their colours; bounding boxes. false: no shape
// with a label in it.
typedef struct {
    int w, h;
    uint8_t *S, *I, *L;
    float body[4], lab[4];
    int sx0, sy0, sx1, sy1, lx0, ly0, lx1, ly1, area, nlabel;
} Parts;

static void parts_free(Parts *p) { free(p->S); free(p->I); free(p->L); }

static bool parts_of(const uint8_t *px, int w, int h, Parts *P) {
    int n = w * h;
    memset(P, 0, sizeof *P);
    P->w = w, P->h = h;
    P->S = calloc((size_t)n, 1), P->I = calloc((size_t)n, 1), P->L = calloc((size_t)n, 1);
    uint8_t *out = calloc((size_t)n, 1);
    int *stack = malloc(sizeof(int) * (size_t)n * 4), sp = 0;
    bool ok = false;
    for (int i = 0; i < n; i++) {
        int x = i % w, y = i / w;
        if ((x == 0 || y == 0 || x == w - 1 || y == h - 1) && px[i * 4 + 3] <= 127) { out[i] = 1; stack[sp++] = i; }
    }
    while (sp) {
        int i = stack[--sp], x = i % w, y = i / w;
        const int nb[4] = {x > 0 ? i - 1 : -1, x < w - 1 ? i + 1 : -1, y > 0 ? i - w : -1, y < h - 1 ? i + w : -1};
        for (int k = 0; k < 4; k++)
            if (nb[k] >= 0 && !out[nb[k]] && px[nb[k] * 4 + 3] <= 127) { out[nb[k]] = 1; stack[sp++] = nb[k]; }
    }
    P->sx0 = w, P->sy0 = h, P->sx1 = -1, P->sy1 = -1;
    for (int i = 0; i < n; i++)
        if (!out[i]) {
            P->S[i] = 1, P->area++;
            int x = i % w, y = i / w;
            if (x < P->sx0) P->sx0 = x;
            if (x > P->sx1) P->sx1 = x;
            if (y < P->sy0) P->sy0 = y;
            if (y > P->sy1) P->sy1 = y;
        }
    if (P->area < 30) goto done;
    for (int i = 0; i < n; i++) {
        int x = i % w, y = i / w, in = P->S[i];
        for (int dy = -2; dy <= 2 && in; dy++)
            for (int dx = -2; dx <= 2 && in; dx++) {
                int xx = x + dx, yy = y + dy;
                in = xx >= 0 && yy >= 0 && xx < w && yy < h && P->S[yy * w + xx];
            }
        P->I[i] = (uint8_t)in;
    }
    {   // body colour = the most common colour inside, label colour = the most common one that clearly differs
        // (the body from the middle of the shape: a thick dark rim can outnumber a shaded face)
        static __thread uint16_t hist[1 << 16];
        int best = -1, bc = 0, nb = 0;
        float mcx = (P->sx0 + P->sx1) / 2.0f, mcy = (P->sy0 + P->sy1) / 2.0f;
        float mr = 0.6f * fminf(P->sx1 - P->sx0 + 1, P->sy1 - P->sy0 + 1) / 2;
        memset(hist, 0, sizeof hist);
        for (int i = 0; i < n; i++)
            if (P->I[i] && hypotf(i % w + 0.5f - mcx, i / w + 0.5f - mcy) < mr) {
                const uint8_t *p = px + i * 4;
                int q = (p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4;
                if (++hist[q] > bc) { bc = hist[q]; best = q; }
            }
        if (best < 0) goto done;
        for (int i = 0; i < n; i++) {
            const uint8_t *p = px + i * 4;
            if (P->I[i] && ((p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4) == best) {
                for (int k = 0; k < 4; k++) P->body[k] += p[k];
                nb++;
            }
        }
        for (int k = 0; k < 4; k++) P->body[k] /= nb;
        memset(hist, 0, sizeof hist);
        best = -1, bc = 0;
        P->lx0 = w, P->ly0 = h, P->lx1 = -1, P->ly1 = -1;
        for (int i = 0; i < n; i++) {
            const uint8_t *p = px + i * 4;
            // (the label: clearly darker than the body - the game's labels are dark, and a shine on the button isn't one)
            float d = (P->body[0] + P->body[1] + P->body[2] - p[0] - p[1] - p[2]) / 3;
            if (!P->I[i] || d < 48 || p[3] < 128) continue;
            P->L[i] = 1, P->nlabel++;
            int x = i % w, y = i / w;
            if (x < P->lx0) P->lx0 = x;
            if (x > P->lx1) P->lx1 = x;
            if (y < P->ly0) P->ly0 = y;
            if (y > P->ly1) P->ly1 = y;
            int q = (p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4;
            if (++hist[q] > bc) { bc = hist[q]; best = q; }
        }
        if (best < 0) goto done;
        // the button's rim (an outline, a shade along the edge) differs from the body too: what of it connects to the
        // shape's edge is not the label
        {
            int rp = 0;
            for (int i = 0; i < n; i++)
                if (P->L[i]) {
                    int x = i % w, y = i / w, edge = 0;
                    for (int dy = -1; dy <= 1 && !edge; dy++)
                        for (int dx = -1; dx <= 1 && !edge; dx++) {
                            int xx = x + dx, yy = y + dy;
                            edge = xx < 0 || yy < 0 || xx >= w || yy >= h || !P->I[yy * w + xx];
                        }
                    if (edge) P->L[i] = 2, stack[rp++] = i;
                }
            while (rp) {
                int i = stack[--rp], x = i % w, y = i / w;
                const int nb[4] = {x > 0 ? i - 1 : -1, x < w - 1 ? i + 1 : -1, y > 0 ? i - w : -1, y < h - 1 ? i + w : -1};
                for (int k = 0; k < 4; k++)
                    if (nb[k] >= 0 && P->L[nb[k]] == 1) { P->L[nb[k]] = 2; stack[rp++] = nb[k]; }
            }
            P->nlabel = 0, P->lx0 = w, P->ly0 = h, P->lx1 = -1, P->ly1 = -1;
            memset(hist, 0, sizeof hist);
            best = -1, bc = 0;
            for (int i = 0; i < n; i++) {
                if (P->L[i] == 2) { P->L[i] = 0; continue; }
                if (!P->L[i]) continue;
                P->nlabel++;
                int x = i % w, y = i / w;
                if (x < P->lx0) P->lx0 = x;
                if (x > P->lx1) P->lx1 = x;
                if (y < P->ly0) P->ly0 = y;
                if (y > P->ly1) P->ly1 = y;
                const uint8_t *p = px + i * 4;
                int q = (p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4;
                if (++hist[q] > bc) { bc = hist[q]; best = q; }
            }
            if (best < 0) goto done;
        }
        int nl = 0;
        for (int i = 0; i < n; i++) {
            const uint8_t *p = px + i * 4;
            if (P->L[i] && ((p[0] >> 4) << 12 | (p[1] >> 4) << 8 | (p[2] >> 4) << 4 | p[3] >> 4) == best) {
                for (int k = 0; k < 4; k++) P->lab[k] += p[k];
                nl++;
            }
        }
        for (int k = 0; k < 4; k++) P->lab[k] /= nl;
        ok = true;
    }
done:
    free(out); free(stack);
    if (!ok) parts_free(P);
    return ok;
}

// ------------------------------------------------------------------ recognising a glyph
#define CMP 24  // labels are compared as CMP x CMP masks of their bounding boxes

static void mask_of_canvas(const float *cv, uint8_t m[CMP * CMP], float *aspect) {
    int x0 = CV, y0 = CV, x1 = -1, y1 = -1;
    for (int i = 0; i < CV * CV; i++)
        if (cv[i] > 0.5f) {
            int x = i % CV, y = i / CV;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    memset(m, 0, CMP * CMP);
    if (x1 < 0) { *aspect = 0; return; }
    *aspect = (float)(x1 - x0 + 1) / (float)(y1 - y0 + 1);
    for (int y = 0; y < CMP; y++)
        for (int x = 0; x < CMP; x++) {
            int u = x0 + (int)((x + 0.5f) * (x1 - x0 + 1) / CMP), v = y0 + (int)((y + 0.5f) * (y1 - y0 + 1) / CMP);
            m[y * CMP + x] = cv[v * CV + u] > 0.5f;
        }
}

static void mask_of_label(const Parts *P, uint8_t m[CMP * CMP], float *aspect) {
    int lw = P->lx1 - P->lx0 + 1, lh = P->ly1 - P->ly0 + 1;
    *aspect = (float)lw / (float)lh;
    for (int y = 0; y < CMP; y++)
        for (int x = 0; x < CMP; x++) {
            int u = P->lx0 + (int)((x + 0.5f) * lw / CMP), v = P->ly0 + (int)((y + 0.5f) * lh / CMP);
            m[y * CMP + x] = P->L[v * P->w + u];
        }
}

// The Switch's button names as masks, drawn the way the labels are (Nintendo style)
static uint8_t g_ref[N_ROLES][CMP * CMP];
static float g_ref_aspect[N_ROLES];
static void make_refs(void) {
    load_font();
    float *cv = malloc(sizeof(float) * CV * CV);
    for (int r = R_A; r <= R_MINUS; r++) {
        bool sym;
        if (draw_label(r, STYLE_NINTENDO, cv, &sym)) mask_of_canvas(cv, g_ref[r], &g_ref_aspect[r]);
    }
    free(cv);
}

// The role of a glyph picture (a level 0), or R_NONE: a round shape filling most of the picture with a label that
// matches one of the Switch's button names best and well
static int recognise(const uint8_t *img, int w, int h, bool quiet) {
    Parts P;
    if (!parts_of(img, w, h, &P)) return R_NONE;
    int role = R_NONE;
    float sw = (float)(P.sx1 - P.sx0 + 1), sh = (float)(P.sy1 - P.sy0 + 1);
    float fill = P.area / (sw * sh);  // a disc fills pi/4 of its box
    if (sw < w * 0.6f || sh < h * 0.6f || fabsf(sw / sh - 1) > 0.12f || fill < 0.70f || fill > 0.86f) goto done;
    if (P.nlabel < 20 || (P.lx1 - P.lx0) > sw * 0.8f || (P.ly1 - P.ly0) > sh * 0.8f) goto done;
    {   // the game's buttons are white / light grey with a darker label (its gold coin's "G" is not one)
        float lo = fminf(P.body[0], fminf(P.body[1], P.body[2])), hi = fmaxf(P.body[0], fmaxf(P.body[1], P.body[2]));
        float lab = (P.lab[0] + P.lab[1] + P.lab[2]) / 3;
        if (lo < 150 || hi - lo > 40 || lab > lo - 60 || P.lab[3] < 200) goto done;  // (opaque: not a font's hole)
    }
    {
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, make_refs);
        uint8_t m[CMP * CMP];
        float a;
        mask_of_label(&P, m, &a);
        float best = 0, second = 0;
        for (int r = R_A; r <= R_MINUS; r++) {
            if (g_ref_aspect[r] <= 0) continue;
            int inter = 0, uni = 0;
            for (int i = 0; i < CMP * CMP; i++) inter += m[i] & g_ref[r][i], uni += m[i] | g_ref[r][i];
            float iou = uni ? (float)inter / uni : 0;
            float ar = a > g_ref_aspect[r] ? g_ref_aspect[r] / a : a / g_ref_aspect[r];  // (box shape: "-" vs "+")
            float score = iou * (0.5f + 0.5f * ar);
            if (score > best) second = best, best = score, role = r;
            else if (score > second) second = score;
        }
        if (best < 0.5f || best - second < 0.08f) role = R_NONE;
        if (!quiet || role != R_NONE) LOG("[glyphs] %dx%d button glyph: %s (match %.2f, next %.2f)\n", w, h,
            role == R_NONE ? "not recognised" : (const char *[]){"", "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "-"}[role],
            best, second);
    }
done:
    parts_free(&P);
    return role;
}

// ------------------------------------------------------------------ relabelling
// Relabel one picture (W x H RGBA8) of `role` in `style`; marks the changed 4x4 blocks in dirty
static void relabel(uint8_t *img, int w, int h, int role, int style, uint8_t *dirty) {
    Parts P;
    if (!parts_of(img, w, h, &P)) return;
    float *cv = malloc(sizeof(float) * CV * CV);
    uint8_t *px = malloc((size_t)w * h * 4);
    memcpy(px, img, (size_t)w * h * 4);
    int n = w * h, bw = (w + 3) / 4;
    bool symbol;
    if (!draw_label(prompt_label(role), style, cv, &symbol)) goto done;
    // paint the old label (and its anti-aliased fringe) over with the body colour
    for (int i = 0; i < n; i++) {
        int x = i % w, y = i / w, near = 0, in = P.S[i];
        for (int dy = -2; dy <= 2 && !near; dy++)
            for (int dx = -2; dx <= 2 && !near; dx++) {
                int xx = x + dx, yy = y + dy;
                near = xx >= 0 && yy >= 0 && xx < w && yy < h && P.L[yy * w + xx];
            }
        for (int dy = -1; dy <= 1 && in; dy++)
            for (int dx = -1; dx <= 1 && in; dx++) {
                int xx = x + dx, yy = y + dy;
                in = xx >= 0 && yy >= 0 && xx < w && yy < h && P.S[yy * w + xx];
            }
        if (near && in) for (int k = 0; k < 4; k++) px[i * 4 + k] = (uint8_t)lroundf(P.body[k]);
    }
    // fit the new label: text at the old label's height (narrower than the shape), symbols by the old label's size
    {
        int cx0 = CV, cy0 = CV, cx1 = -1, cy1 = -1;
        for (int i = 0; i < CV * CV; i++)
            if (cv[i] > 0.02f) {
                int x = i % CV, y = i / CV;
                if (x < cx0) cx0 = x;
                if (x > cx1) cx1 = x;
                if (y < cy0) cy0 = y;
                if (y > cy1) cy1 = y;
            }
        if (cx1 < 0) goto done;
        float lw = (float)(P.lx1 - P.lx0 + 1), lh = (float)(P.ly1 - P.ly0 + 1);
        float iw = (float)(P.sx1 - P.sx0 + 1), ih = (float)(P.sy1 - P.sy0 + 1);
        float cw = (float)(cx1 - cx0 + 1), ch = (float)(cy1 - cy0 + 1);
        float tcx = (P.lx0 + P.lx1 + 1) / 2.0f, tcy = (P.ly0 + P.ly1 + 1) / 2.0f, th;
        if (symbol) {
            float s = fmaxf(lw, lh);
            if (role == R_PLUS || role == R_MINUS) s = lw;  // ("-" has almost no height)
            s = fminf(s, fminf(iw, ih) * 0.62f);
            th = s * ch / fmaxf(cw, ch);
            tcx = (P.sx0 + P.sx1 + 1) / 2.0f, tcy = (P.sy0 + P.sy1 + 1) / 2.0f;
        } else {
            th = role == R_PLUS || role == R_MINUS ? fminf(lw, ih * 0.6f) : lh;  // (remapped Plus / Minus: by "+"'s width)
            if (th * cw / ch > iw * 0.78f) th = iw * 0.78f * ch / cw;
        }
        float tw = th * cw / ch, k = ch / th;  // canvas pixels per glyph pixel
        float bx0 = tcx - tw / 2, by0 = tcy - th / 2;
        for (int y = (int)floorf(by0); y <= (int)ceilf(by0 + th); y++)
            for (int x = (int)floorf(bx0); x <= (int)ceilf(bx0 + tw); x++) {
                if (x < 0 || y < 0 || x >= w || y >= h || !P.S[y * w + x]) continue;
                float a = 0;  // 4x4 samples of the canvas over this pixel
                for (int sy = 0; sy < 4; sy++)
                    for (int sx = 0; sx < 4; sx++) {
                        float u = cx0 + (x + (sx + 0.5f) / 4 - bx0) * k, v = cy0 + (y + (sy + 0.5f) / 4 - by0) * k;
                        int iu = (int)u, iv = (int)v;
                        if (iu >= cx0 && iv >= cy0 && iu <= cx1 && iv <= cy1) a += cv[iv * CV + iu];
                    }
                a /= 16;
                if (a <= 0) continue;
                uint8_t *p = px + (y * w + x) * 4;
                for (int c = 0; c < 4; c++) p[c] = (uint8_t)lroundf(p[c] + (P.lab[c] - p[c]) * a);
            }
    }
    for (int i = 0; i < n; i++)
        if (memcmp(img + i * 4, px + i * 4, 4)) {
            memcpy(img + i * 4, px + i * 4, 4);
            dirty[(i / w / 4) * bw + (i % w) / 4] = 1;
        }
done:
    free(cv); free(px);
    parts_free(&P);
}

// ------------------------------------------------------------------ pictures and sheets
// A region of img (W wide) with a margin, as a picture of its own
static uint8_t *crop(const uint8_t *img, int W, int H, int x, int y, int w, int h, int *cx, int *cy, int *cw, int *ch) {
    int m = 3;
    *cx = x - m < 0 ? 0 : x - m, *cy = y - m < 0 ? 0 : y - m;
    *cw = (x + w + m > W ? W : x + w + m) - *cx, *ch = (y + h + m > H ? H : y + h + m) - *cy;
    uint8_t *c = malloc((size_t)*cw * *ch * 4);
    for (int r = 0; r < *ch; r++) memcpy(c + (size_t)r * *cw * 4, img + ((size_t)(*cy + r) * W + *cx) * 4, (size_t)*cw * 4);
    return c;
}

// The glyphs on a sheet of small pictures (the icons that go inside lines of text, the HUD's): its separate shapes of a
// glyph's size, each recognised as a picture of its own
static int scan_sheet(const uint8_t *img, int W, int H, Part *out, int max) {
    int n = W * H, np = 0;
    int *lab = calloc((size_t)n, sizeof(int)), *stack = malloc(sizeof(int) * (size_t)n);
    int next = 0;
    for (int i = 0; i < n && np < max; i++) {
        if (lab[i] || img[i * 4 + 3] <= 127) continue;
        int sp = 0, x0 = W, y0 = H, x1 = -1, y1 = -1, count = 0;
        lab[i] = ++next, stack[sp++] = i;
        while (sp) {
            int j = stack[--sp], x = j % W, y = j / W;
            count++;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, yy = y + dy, k = yy * W + xx;
                    if (xx >= 0 && yy >= 0 && xx < W && yy < H && !lab[k] && img[k * 4 + 3] > 127) lab[k] = next, stack[sp++] = k;
                }
        }
        int w = x1 - x0 + 1, h = y1 - y0 + 1;
        if (w < 16 || h < 16 || w > 128 || h > 128 || fabsf((float)w / h - 1) > 0.15f) continue;
        // (first a quick look: a disc - pi/4 of its box - mostly light, with some dark in it. A font sheet's thousands
        // of letters are white shapes and stop here: looked at in full, they took about a second a sheet)
        float fill = (float)count / (w * h);
        if (fill < 0.66f || fill > 0.9f) continue;
        int light = 0, dark = 0;
        for (int y = y0; y <= y1; y++)
            for (int x = x0; x <= x1; x++) {
                const uint8_t *p = img + ((size_t)y * W + x) * 4;
                if (lab[y * W + x] != next) continue;
                int l = p[0] + p[1] + p[2];
                light += l > 3 * 170, dark += l < 3 * 110;
            }
        if (light < count * 4 / 10 || dark < count / 40) continue;
        int cx, cy, cw, ch;
        uint8_t *c = crop(img, W, H, x0, y0, w, h, &cx, &cy, &cw, &ch);
        int role = recognise(c, cw, ch, true);
        free(c);
        if (role != R_NONE) out[np++] = (Part){(int16_t)x0, (int16_t)y0, (int16_t)w, (int16_t)h, (int8_t)role};
    }
    free(lab); free(stack);
    return np;
}

// (LARECOMP_GLYPHS_DUMP=1: each recognised picture's level 0, before and after, to build/glyphs/ of the data folder)
static void dump(const NvnTexture *t, const char *what, const uint8_t *img, uint32_t w, uint32_t h) {
#ifndef __APPLE__
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_GLYPHS_DUMP") != NULL;
    if (!on) return;
    extern void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
    char p[128];
    snprintf(p, sizeof p, "build/glyphs/%p_%ux%u_%s.png", (const void *)t, w, h, what);
    vk_save_png(p, img, w, h);
#else
    (void)t, (void)what, (void)img, (void)w, (void)h;
#endif
}

// One level of a glyph picture in `style`, from the game's blocks (src) into dst (both linear BC3, `row` bytes a row
// of blocks)
static void draw_level(const Glyph *g, int level, int style, const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h,
                       uint32_t row) {
    uint32_t bh = (h + 3) / 4;
    memcpy(dst, src, (size_t)row * bh);
    bool any = false;
    for (int i = 0; i < g->nparts; i++) any |= restyled(g->part[i].role, style);
    if (!any) return;
    uint8_t *img = malloc((size_t)w * h * 4), *dirty = calloc((size_t)((w + 3) / 4) * bh, 1);
    decode_bc3(src, row, w, h, img);
    if (level == 0) dump(g->t, "before", img, w, h);
    for (int i = 0; i < g->nparts; i++) {
        const Part *p = &g->part[i];
        int x = p->x >> level, y = p->y >> level, pw = p->w >> level, ph = p->h >> level;
        if (!restyled(p->role, style) || pw < 14 || ph < 14) continue;  // (too few pixels for a label)
        int cx, cy, cw, ch;
        uint8_t *c = crop(img, (int)w, (int)h, x, y, pw, ph, &cx, &cy, &cw, &ch);
        uint8_t *cd = calloc((size_t)((cw + 3) / 4) * ((ch + 3) / 4) + 1, 1);
        relabel(c, cw, ch, p->role, style, cd);
        for (int r = 0; r < ch; r++)
            for (int q = 0; q < cw; q++) {
                uint8_t *d = img + ((size_t)(cy + r) * w + cx + q) * 4, *s = c + ((size_t)r * cw + q) * 4;
                if (memcmp(d, s, 4)) memcpy(d, s, 4), dirty[((cy + r) / 4) * ((w + 3) / 4) + (cx + q) / 4] = 1;
            }
        free(c); free(cd);
    }
    if (level == 0) dump(g->t, "after", img, w, h);
    encode_bc3(img, dirty, w, h, dst, row);
    free(img); free(dirty);
}

// ------------------------------------------------------------------ the backend's calls
static Glyph *find(NvnTexture *t) {
    for (int i = 0; i < g_nglyphs; i++) if (g_glyphs[i].t == t) return &g_glyphs[i];
    return NULL;
}

static void forget_locked(NvnTexture *t) {
    Glyph *g = find(t);
    if (!g) return;
    for (int l = 0; l < MAX_LEVELS; l++) free(g->lv[l]);
    *g = g_glyphs[--g_nglyphs];
}

// A picture worth looking at: mostly see-through (a UI sheet, an icon), from its BC3 alpha blocks
static bool mostly_clear(const uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row) {
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, clear = 0;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t *b = blocks + by * row + bx * 16;
            clear += b[0] == 0 && b[1] == 0;
        }
    return clear * 10 >= bw * bh * 3;  // (30% of the blocks wholly transparent)
}

bool glyphs_on_copy(NvnTexture *t, int level, uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row) {
    static int off = -1;  // LARECOMP_NO_GLYPHS=1: the game's own prompts
    if (off < 0) off = getenv("LARECOMP_NO_GLYPHS") != NULL;
    if (off || t->format != 0x44 || t->width < 64 || t->height < 64 || t->width > 1024 || t->height > 1024 || level < 0 ||
        level >= MAX_LEVELS || row != ((w + 3) / 4) * 16u)
        return false;
    pthread_mutex_lock(&g_lock);
    Glyph *g = find(t);
    if (level == 0) {  // (a new picture: looked at again)
        if (g) forget_locked(t), g = NULL;
        if (w == t->width && h == t->height && mostly_clear(blocks, w, h, row) &&
            g_nglyphs < (int)(sizeof g_glyphs / sizeof *g_glyphs)) {
            static uint64_t spent;  // (the time spent looking: about 3 s over a session's loading, in the log)
            uint64_t t0 = plat_now_ns();
            uint8_t *img = malloc((size_t)w * h * 4);
            decode_bc3(blocks, row, w, h, img);
            Part parts[MAX_PARTS];
            int np = 0;
            if (w == h && w <= 256) {  // a glyph of its own
                int role = recognise(img, (int)w, (int)h, false);
                if (role != R_NONE) parts[np++] = (Part){0, 0, (int16_t)w, (int16_t)h, (int8_t)role};
            } else if (w >= 256 && h >= 256) {
                np = scan_sheet(img, (int)w, (int)h, parts, MAX_PARTS);
                if (np) LOG("[glyphs] %ux%u sheet: %d button glyph(s)\n", w, h, np);
            }
            free(img);
            uint64_t dt = plat_now_ns() - t0;
            if ((spent + dt) / 1000000000ull != spent / 1000000000ull)
                LOG("[glyphs] %.0f s spent looking for button glyphs so far\n", (spent + dt) / 1e9);
            spent += dt;
            if (np) {
                g = &g_glyphs[g_nglyphs++];
                memset(g, 0, sizeof *g);
                g->t = t, g->nparts = np;
                memcpy(g->part, parts, sizeof(Part) * (size_t)np);
            }
        }
    }
    bool changed = false;
    if (g) {
        size_t n = (size_t)row * ((h + 3) / 4);
        free(g->lv[level]);
        g->lv[level] = malloc(n);
        memcpy(g->lv[level], blocks, n);
        g->w[level] = w, g->h[level] = h;
        int style = prompt_style();
        g->gen = style_gen();
        draw_level(g, level, style, g->lv[level], blocks, w, h, row);
        changed = true;
    }
    pthread_mutex_unlock(&g_lock);
    return changed;
}

void glyphs_restyle(void (*upload)(NvnTexture *t, int level, const uint8_t *blocks, uint32_t w, uint32_t h)) {
    uint32_t gen = style_gen();
    pthread_mutex_lock(&g_lock);
    int style = prompt_style();
    for (int i = 0; i < g_nglyphs; i++) {
        Glyph *g = &g_glyphs[i];
        if (g->gen == gen) continue;
        g->gen = gen;
        for (int l = 0; l < MAX_LEVELS; l++) {
            if (!g->lv[l]) continue;
            uint32_t row = ((g->w[l] + 3) / 4) * 16, n = row * ((g->h[l] + 3) / 4);
            uint8_t *b = malloc(n);
            draw_level(g, l, style, g->lv[l], b, g->w[l], g->h[l], row);
            upload(g->t, l, b, g->w[l], g->h[l]);
            free(b);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void glyphs_forget(NvnTexture *t) {
    pthread_mutex_lock(&g_lock);
    forget_locked(t);
    pthread_mutex_unlock(&g_lock);
}
