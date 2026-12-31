/* gfx_arm.c -- the console's rendering, from the game's display lists to a picture for the graphics chip.
 *
 * What the N64's two graphics processors do with a display list is worked out here once per picture and handed over as plain triangles (gpu_arm.h):
 *
 *   vertices     are transformed (and lit) when the list loads them, and written once for all the triangles of a material that share them. The chip clips to
 *                the screen and divides by w; only triangles that reach behind the camera are cut here
 *   colours      the N64's colour combiner is a sum of products of the vertex colour, constant colours and the texels of two textures. It is multiplied out
 *                (comb_make) and put together again as few steps as there can be: what the textures make with each other, and from which colour to which that
 *                goes, which is worked out on the vertices
 *   textures     are sent as the N64 has them, 16 bits a texel, not blown up to 32
 *   the order    opaque triangles that the depth buffer settles can go in any order (by material, near ones first), the sky behind everything can go
 *                after them, where nothing else is; the rest keeps its order
 *
 * The lists are F3DEX2's with what Ship of Harkinian adds to them (resources by name or number, wide rectangles, frame buffers); what those mean is as in
 * libultraship's fast/interpreter.cpp. */
#include <arm_neon.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <GLES2/gl2.h>
#include <libultraship/libultra.h>
#include "arm.h"
#include "gpu_arm.h"
#include "oot_host.h"

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define SCREEN_W320 320.0f
#define SCREEN_H240 240.0f

/* what the list calls it -> where it is: an odd address is in a segment */
static uint32_t sSegment[256];
static inline uint32_t seg(uint32_t a) { return (a & 1) ? (sSegment[a >> 24] ? sSegment[a >> 24] + (a & 0x00FFFFFEu) : 0) : a; }
#define THERE(a) ((a) >= 0x10000u)

static GpuFrame *sF;                    /* the picture being described */
static uint32_t sPic;                   /* its number */
static int sW, sH;                      /* the screen */
unsigned gGfxMade, gGfxDropped, gGfxTris, gGfxCut, gGfxBehind, gGfxAway, gGfxOff, gGfxLit;
double gGfxMs, gGfxWaited;

static double now_s(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ================================================================================================ frame buffers */
static struct { int w, h, realW, realH, wide; } sFb[GPU_FBS];
static int sFbN = 1, sInto;             /* what is drawn into: 0 the screen */
static int sTexFb;                      /* the list has set a frame buffer as the texture */

int gfx_frame_buffer(int w, int h, int resize)
{
    if (sFbN >= GPU_FBS) { arm_log("gfx: too many frame buffers\n"); return 0; }
    sFb[sFbN].w = w;
    sFb[sFbN].h = h;
    sFb[sFbN].wide = resize && w == 320 && h == 240;
    if (sFb[sFbN].wide) gpu_screen(&sFb[sFbN].realW, &sFb[sFbN].realH);
    else { sFb[sFbN].realW = resize ? w * 4 : w; sFb[sFbN].realH = resize ? h * 4 : h; }
    return sFbN++;
}
void gfx_size(int *w, int *h) { gpu_screen(w, h); }

static float aspect(void) { return sInto == 0 || sFb[sInto].wide ? (float)(sH * 4) / (float)(sW * 3) : 1.0f; }      /* the 4:3 picture in the middle of a wide one */
static float into_w(void) { return sInto ? (float)sFb[sInto].w : SCREEN_W320; }
static float into_h(void) { return sInto ? (float)sFb[sInto].h : SCREEN_H240; }

/* ================================================================================================ resources of the archives, by number and by name */
#define RES_HASH 16384
static struct { uint64_t hash; OotTex t; } sResTex[RES_HASH];
static struct { uint64_t hash; const void *p; } sResData[RES_HASH];
static struct { const char *at; char *name; OotTex t; } sResName[4096];
static unsigned sResTexN, sResDataN, sResNameN;

static inline unsigned res_at(uint64_t h) { return (unsigned)((uint32_t)h ^ (uint32_t)(h >> 32) * 2654435761u) & (RES_HASH - 1); }

static const OotTex *tex_hashed(uint64_t hash)
{
    unsigned i = res_at(hash);
    OotTex t;

    for (; sResTex[i].hash; i = (i + 1) & (RES_HASH - 1)) if (sResTex[i].hash == hash) return sResTex[i].t.data ? &sResTex[i].t : NULL;
    memset(&t, 0, sizeof(t));
    if (!oot_tex_hashed(hash, &t)) { t.data = NULL; arm_log("gfx: no texture %08x%08x\n", (unsigned)(hash >> 32), (unsigned)hash); }
    if (sResTexN >= RES_HASH * 3 / 4) { memset(sResTex, 0, sizeof(sResTex)); sResTexN = 0; i = res_at(hash); }
    sResTexN++;
    sResTex[i].hash = hash;
    sResTex[i].t = t;
    return t.data ? &sResTex[i].t : NULL;
}

static const void *data_hashed(uint64_t hash)
{
    unsigned i = res_at(hash);
    const void *p;

    for (; sResData[i].hash; i = (i + 1) & (RES_HASH - 1)) if (sResData[i].hash == hash) return sResData[i].p;
    p = oot_data_hashed(hash);
    if (p == NULL) { arm_log("gfx: no data %08x%08x\n", (unsigned)(hash >> 32), (unsigned)hash); return NULL; }
    if (sResDataN >= RES_HASH * 3 / 4) { memset(sResData, 0, sizeof(sResData)); sResDataN = 0; i = res_at(hash); }
    sResDataN++;
    sResData[i].hash = hash;
    sResData[i].p = p;
    return p;
}

static int is_name(const char *p) { return THERE((uint32_t)p) && p[0] == '_' && memcmp(p, "__OTR__", 7) == 0; }

static const OotTex *tex_named(const char *name)
{
    unsigned i = ((uint32_t)name >> 2) * 2654435761u >> 20;
    OotTex t;

    for (; sResName[i].at; i = (i + 1) & 4095)
        if (sResName[i].at == name && strcmp(sResName[i].name, name) == 0) return sResName[i].t.data ? &sResName[i].t : NULL;
    memset(&t, 0, sizeof(t));
    if (!oot_tex_named(name, &t)) { t.data = NULL; arm_log("gfx: no texture %.80s\n", name); }
    if (sResNameN >= 3000)
    {
        for (i = 0; i < 4096; i++) free(sResName[i].name);
        memset(sResName, 0, sizeof(sResName));
        sResNameN = 0;
        i = ((uint32_t)name >> 2) * 2654435761u >> 20;
    }
    sResNameN++;
    sResName[i].at = name;
    sResName[i].name = strdup(name);
    sResName[i].t = t;
    return t.data ? &sResName[i].t : NULL;
}

/* textures whose texels are taken from another one where a mask says so (Gohma, King Dodongo's lava, the pause menu's map) */
static struct { const uint8_t *data, *mask, *instead; } sMasked[32];
static int sMaskedN;
void gfx_blended(const char *name, const uint8_t *mask, const uint8_t *instead)
{
    OotTex t;
    int i;

    if (!oot_tex_named(name, &t)) return;
    for (i = 0; i < sMaskedN && sMasked[i].data != t.data; i++) {}
    if (mask == NULL) { if (i < sMaskedN) sMasked[i] = sMasked[--sMaskedN]; return; }
    if (i == 32) return;
    if (i == sMaskedN) sMaskedN++;
    sMasked[i].data = t.data; sMasked[i].mask = mask; sMasked[i].instead = instead;
}

/* ================================================================================================ textures */
#define TEX_MAX 2048
#define TEX_HASH 4096
typedef struct Tex {
    uint32_t addr, end, tlut;           /* the texels it was made from, and the palette */
    uint32_t stride;                    /* bytes from one row to the next */
    uint16_t w, h;                      /* its size, and of that the texels there are: the rest repeats them */
    uint16_t mw, mh;
    uint8_t fmt, siz, mir, opaque;      /* mir: that repeat turns round, 1 across, 2 down */
    uint8_t stale, repeat, raw, fixed;  /* the game wrote something there; the chip repeats it; 32-bit texels as they are; an archive's: it stays as it is */
    uint8_t masked;                     /* sMasked's number + 1 */
    uint32_t sum, palSum, checked;      /* what the texels and the palette added up to; the picture that was last looked at */
    int32_t gpu;                        /* its number for the graphics chip */
    uint32_t used;                      /* the last picture that drew with it */
    float iu, iv;                       /* a texel -> 0..1 */
} Tex;
static Tex sTex[TEX_MAX];
static int sTexN;
static uint16_t sTexAt[TEX_HASH];       /* its place + 1; rebuilt when textures go */

/* the chip's numbers: one that is let go of comes back when the pictures that may name it are done */
static int32_t sFree[GPU_MAX_TEX];
static int sFreeN, sNext = GPU_FBS;
static struct { int32_t tex; uint32_t pic; } sGone[GPU_MAX_TEX];
static uint32_t sGoneAt, sGoneN;
#define KEEP 4

static void upload(int32_t tex, int w, int h, uint32_t format, uint32_t type, void *data)
{
    static GpuUpload *q;                /* (textures can be let go of between two pictures) */
    static uint32_t qn, qm;
    uint32_t i;

    if (tex != 0)
    {
        if (qn == qm)
        {
            GpuUpload *n = realloc(q, (qm ? qm * 2 : 256) * sizeof(*n));

            if (n == NULL) { free(data); return; }
            q = n;
            qm = qm ? qm * 2 : 256;
        }
        q[qn].tex = tex; q[qn].w = (uint16_t)w; q[qn].h = (uint16_t)h; q[qn].format = format; q[qn].type = type; q[qn].data = data;
        qn++;
        return;
    }
    /* tex 0: the picture is done, all of them go with it */
    if (sF->upMax < qn)
    {
        GpuUpload *n = realloc(sF->up, qm * sizeof(*n));

        if (n == NULL) return;
        sF->up = n;
        sF->upMax = qm;
    }
    for (i = 0; i < qn; i++) sF->up[i] = q[i];
    sF->nup = qn;
    qn = 0;
}

static void tex_let_go(int32_t t)
{
    uint32_t at = (sGoneAt + sGoneN) % GPU_MAX_TEX;

    if (t == 0 || sGoneN == GPU_MAX_TEX) return;
    sGone[at].tex = t;
    sGone[at].pic = sPic;
    sGoneN++;
}

static void tex_gone(void)
{
    while (sGoneN > 0 && sPic - sGone[sGoneAt].pic >= KEEP)
    {
        upload(sGone[sGoneAt].tex, 0, 0, 0, 0, NULL);
        sFree[sFreeN++] = sGone[sGoneAt].tex;
        sGoneAt = (sGoneAt + 1) % GPU_MAX_TEX;
        sGoneN--;
    }
}

static int32_t tex_number(void) { return sFreeN > 0 ? sFree[--sFreeN] : sNext < GPU_MAX_TEX ? sNext++ : 0; }

static uint32_t tex_hash(const Tex *t)
{
    uint32_t h = (t->addr >> 3) * 2654435761u;

    h = (h ^ (t->tlut >> 1)) * 16777619u;
    h = (h ^ ((uint32_t)t->w << 16 | t->h)) * 16777619u;
    h = (h ^ ((uint32_t)t->mw << 16 | t->mh)) * 16777619u;
    h = (h ^ ((uint32_t)t->fmt << 8 | (uint32_t)t->siz << 4 | t->mir | (uint32_t)t->repeat << 2) ^ t->stride << 12) * 16777619u;
    return (h ^ h >> 15) & (TEX_HASH - 1);
}

static void tex_rehash(void)
{
    int i;

    memset(sTexAt, 0, sizeof(sTexAt));
    for (i = 0; i < sTexN; i++)
    {
        uint32_t h = tex_hash(&sTex[i]);

        while (sTexAt[h]) h = (h + 1) & (TEX_HASH - 1);
        sTexAt[h] = (uint16_t)(i + 1);
    }
}

static uint32_t sTexGen;                /* counts the times textures went: what is bound is looked up again */
static int sDirty;                      /* anything a material is made of has changed */

/* the game wrote there: the textures made from it are looked at again before they are used */
void gfx_wrote(const void *addr)
{
    const uint32_t at = (uint32_t)addr;
    int i;

    for (i = 0; i < sTexN; i++) if (sTex[i].addr <= at && sTex[i].end > at) sTex[i].stale = 1;
    sDirty = 1;
}

/* another scene comes: what the last one drew with goes */
void gfx_forget(void)
{
    int i;

    for (i = 0; i < sTexN; i++) tex_let_go(sTex[i].gpu);
    sTexN = 0;
    tex_rehash();
    sTexGen++;
    memset(sResTex, 0, sizeof(sResTex));
    memset(sResData, 0, sizeof(sResData));
    sResTexN = sResDataN = 0;
    for (i = 0; i < 4096; i++) free(sResName[i].name);
    memset(sResName, 0, sizeof(sResName));
    sResNameN = 0;
}

/* the N64's texels as the graphics chip takes them; whether alpha is 1 everywhere */
static void *convert(const uint8_t *s, int fmt, int siz, int w, int h, int stride, const uint8_t *tlut, uint32_t *format, uint32_t *type, uint8_t *opaque)
{
    const int n = w * h;
    int i, y, x;
    unsigned all = 1;

    if (siz == G_IM_SIZ_32b)
    {
        uint32_t *d = malloc(n * 4), a = 0xFFFFFFFFu;

        if (d == NULL) return NULL;
        for (y = 0; y < h; y++) memcpy(d + y * w, s + y * stride, w * 4);
        for (i = 0; i < n; i++) a &= d[i];
        *opaque = a >> 24 == 255;
        *format = GL_RGBA;
        *type = GL_UNSIGNED_BYTE;
        return d;
    }
    {
        uint16_t *d = malloc(n * 2 + 32);

        if (d == NULL) return NULL;
        if (siz == G_IM_SIZ_16b && fmt != G_IM_FMT_IA)
        {
            for (y = 0; y < h; y++)
            {
                uint16x8_t each = vdupq_n_u16(0xFFFF);
                const uint8_t *p = s + y * stride;
                uint16_t *o = d + y * w, e[8];

                for (x = 0; x + 8 <= w; x += 8)
                {
                    const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(p + x * 2)));

                    vst1q_u16(o + x, v);
                    each = vandq_u16(each, v);
                }
                vst1q_u16(e, each);
                for (i = 0; i < 8; i++) all &= e[i];
                for (; x < w; x++) { o[x] = (uint16_t)(p[x * 2] << 8 | p[x * 2 + 1]); all &= o[x]; }
            }
            *opaque = all & 1;
            *format = GL_RGBA;
            *type = GL_UNSIGNED_SHORT_5_5_5_1;
            return d;
        }
        if (fmt == G_IM_FMT_CI)
        {
            uint16_t pal[256];
            const int four = siz == G_IM_SIZ_4b, np = four ? 16 : 256;

            for (i = 0; i < np; i += 8) vst1q_u16(pal + i, vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(tlut + i * 2))));
            for (y = 0; y < h; y++)
            {
                const uint8_t *p = s + y * stride;
                uint16_t *o = d + y * w;

                if (four) for (x = 0; x < w; x++) { o[x] = pal[x & 1 ? p[x >> 1] & 15 : p[x >> 1] >> 4]; all &= o[x]; }
                else for (x = 0; x < w; x++) { o[x] = pal[p[x]]; all &= o[x]; }
            }
            *opaque = all & 1;
            *format = GL_RGBA;
            *type = GL_UNSIGNED_SHORT_5_5_5_1;
            return d;
        }
        /* intensity and alpha, a byte each */
        {
            uint8_t *o = (uint8_t *)d;
            unsigned a = 255;

            for (y = 0; y < h; y++)
            {
                const uint8_t *p = s + y * stride;

                for (x = 0; x < w; x++, o += 2)
                {
                    unsigned v, l, al;

                    if (siz == G_IM_SIZ_16b) { l = p[x * 2]; al = p[x * 2 + 1]; }
                    else if (siz == G_IM_SIZ_8b)
                    {
                        v = p[x];
                        if (fmt == G_IM_FMT_IA) { l = (v >> 4) * 17; al = (v & 15) * 17; }
                        else l = al = v;
                    }
                    else
                    {
                        v = x & 1 ? p[x >> 1] & 15 : p[x >> 1] >> 4;
                        if (fmt == G_IM_FMT_IA) { l = v >> 1; l = l << 5 | l << 2 | l >> 1; al = v & 1 ? 255 : 0; }
                        else l = al = v * 17;
                    }
                    o[0] = (uint8_t)l;
                    o[1] = (uint8_t)al;
                    a &= al;
                }
            }
            *opaque = a == 255;
            *format = GL_LUMINANCE_ALPHA;
            *type = GL_UNSIGNED_BYTE;
        }
        return d;
    }
}

static int is_pot(int v) { return (v & (v - 1)) == 0; }

/* a texture that repeats and isn't a power of two wide or high: the chip can't repeat it so, it is drawn out to one */
static void *to_pot(void *data, int *w, int *h, int bytes)
{
    int pw = 1, ph = 1, x, y;
    uint8_t *d, *s = data;

    while (pw < *w) pw <<= 1;
    while (ph < *h) ph <<= 1;
    d = malloc(pw * ph * bytes);
    if (d == NULL) return data;
    for (y = 0; y < ph; y++)
        for (x = 0; x < pw; x++) memcpy(d + (y * pw + x) * bytes, s + ((y * *h / ph) * *w + x * *w / pw) * bytes, bytes);
    free(data);
    *w = pw;
    *h = ph;
    return d;
}

/* one that repeats a while and then stops at its edge, which the chip can't: its repeats are written out */
static void *repeated(void *data, int mw, int mh, int w, int h, int mir, int bytes)
{
    uint8_t *d = malloc(w * h * bytes + 32), *s = data;
    int x, y;

    if (d == NULL) return data;
    for (y = 0; y < h; y++)
    {
        const int fy = (mir & 2) && (y / mh & 1) ? mh - 1 - y % mh : y % mh;

        for (x = 0; x < w; x++)
        {
            const int fx = (mir & 1) && (x / mw & 1) ? mw - 1 - x % mw : x % mw;

            memcpy(d + (y * w + x) * bytes, s + (fy * mw + fx) * bytes, bytes);
        }
    }
    free(data);
    return d;
}

/* ---- what the list says about textures: the tiles, what was loaded where in texture memory, and the palettes */
typedef struct Tile { uint8_t fmt, siz, pal, cs, ct, ms, mt, ss, st; uint16_t line, tmem; float uls, ult, lrs, lrt; } Tile;
static Tile sTile[8];
typedef struct Img { uint32_t addr; uint32_t size; uint8_t siz, raw; uint16_t width, rw, rh; float hb, vp; } Img;       /* size: of an archive's; 0: not known */
static Img sTimg;
static struct { uint32_t at, end; } sTlut[16];
typedef struct Load { uint32_t addr, stride, bytes, end; uint16_t tmem, ox, oy; uint8_t fixed; Img img; } Load;
static Load sLoad[8];
static unsigned sLoadAt;

/* what a tile is drawn as */
typedef struct Look { const Tex *t; float u0, v0; uint8_t wu, wv; float shiftS, shiftT; } Look;

static uint32_t added_up(const uint8_t *p, uint32_t n)
{
    uint32x4_t a = vdupq_n_u32(0x811C9DC5u);
    const uint32x4_t m = vdupq_n_u32(16777619u);
    uint32x2_t b;
    uint32_t i;

    for (i = 0; i + 16 <= n; i += 16) a = vmulq_u32(veorq_u32(a, vreinterpretq_u32_u8(vld1q_u8(p + i))), m);
    for (; i < n; i++) a = vmulq_n_u32(veorq_u32(a, vdupq_n_u32(p[i] + i)), 16777619u);
    a = veorq_u32(a, vextq_u32(a, a, 1));
    b = veor_u32(vget_low_u32(a), vshr_n_u32(vget_high_u32(a), 7));
    return vget_lane_u32(b, 0) * 31u + vget_lane_u32(b, 1);
}

/* a palette's sum, worked out once a picture */
static uint32_t palette_sum(uint32_t tlut, int four)
{
    static struct { uint32_t tlut, pic, sum; } was[64];
    const unsigned at = (tlut >> 5 ^ tlut >> 11) & 63;

    if (was[at].tlut != tlut + (uint32_t)four || was[at].pic != sPic)
    {
        was[at].tlut = tlut + (uint32_t)four;
        was[at].pic = sPic;
        was[at].sum = added_up((const uint8_t *)tlut, four ? 32 : 512);
    }
    return was[at].sum;
}

/* a palette that may be shorter than what is read of it */
static uint32_t palette_at(int n, int four)
{
    static uint8_t copy[16][512];
    const uint32_t at = sTlut[n].at, want = four ? 32 : 512;

    if (!THERE(at) || sTlut[n].end == 0 || at + want <= sTlut[n].end) return at;
    memset(copy[n], 0, want);
    memcpy(copy[n], (const void *)at, sTlut[n].end > at ? sTlut[n].end - at : 0);
    return (uint32_t)copy[n];
}

static Load sRaw;                       /* what a texture of 32-bit texels as they are is made from (tex_make) */

/* a part of a big picture of 32-bit texels, made smaller: the game draws it in strips */
static void *raw_part(Tex *x, int *w, int *h)
{
    const Img *m = &sRaw.img;
    /* the N64's texels there are of them: `kx` of its own to one */
    const float kx = m->hb * (m->siz ? (float)(1 << (m->siz - 1)) : 0.5f) / 4.0f, ky = m->vp;
    int x0 = (int)(sRaw.ox * kx), y0 = (int)(sRaw.oy * ky), pw = (int)(x->mw * kx), ph = (int)(x->mh * ky), step = 1, i, j, c, k, l;
    const uint8_t *s = (const uint8_t *)m->addr;
    uint8_t *d;

    while (pw / step > 1024 || (kx / (float)step > 6.0f && ky / (float)step > 6.0f)) step *= 2;
    if (x0 + pw > m->rw) pw = m->rw - x0;
    if (y0 + ph > m->rh) ph = m->rh - y0;
    *w = pw / step; *h = ph / step;
    if (*w <= 0 || *h <= 0 || (d = malloc(*w * *h * 4)) == NULL) return NULL;
    for (j = 0; j < *h; j++)
        for (i = 0; i < *w; i++)
            for (c = 0; c < 4; c++)
            {
                unsigned v = 0;

                for (l = 0; l < step; l++) for (k = 0; k < step; k++) v += s[((y0 + j * step + l) * m->rw + x0 + i * step + k) * 4 + c];
                d[(j * *w + i) * 4 + c] = (uint8_t)(v / (unsigned)(step * step));
            }
    x->opaque = 0;
    return d;
}

static int tex_make(Tex *x)
{
    uint32_t format = GL_RGBA, type = GL_UNSIGNED_BYTE;
    const uint8_t *s = (const uint8_t *)x->addr;
    int w = x->mw, h = x->mh, bytes;
    void *d;

    if (x->raw) d = raw_part(x, &w, &h);
    else d = convert(s, x->fmt, x->siz, w, h, (int)x->stride, (const uint8_t *)x->tlut, &format, &type, &x->opaque);
    bytes = type == GL_UNSIGNED_BYTE && format == GL_RGBA ? 4 : 2;
    if (d && x->masked)
    {
        const int k = x->masked - 1;
        const int mw = (int)(x->stride * 2 >> x->siz) > 0 ? (int)(x->stride * 2 >> x->siz) : w;        /* (a mask's byte is a texel; its row is the tile's) */
        uint32_t f2, t2;
        uint8_t o2, *a = d, *b = sMasked[k].instead ? convert(sMasked[k].instead, x->fmt, x->siz, w, h, (int)x->stride, (const uint8_t *)x->tlut, &f2, &t2, &o2) : NULL;
        int i, y;

        for (y = 0; y < h; y++)
            for (i = 0; i < w; i++)
                if (sMasked[k].mask[y * mw + i])
                {
                    if (b) memcpy(a + (y * w + i) * bytes, b + (y * w + i) * bytes, bytes);
                    else memset(a + (y * w + i) * bytes, 0, bytes);
                }
        if (b == NULL || !o2) x->opaque = 0;
        free(b);
    }
    x->gpu = d ? tex_number() : 0;
    if (x->gpu == 0) { free(d); return 0; }
    if (!x->raw && (x->w != x->mw || x->h != x->mh)) { d = repeated(d, w, h, x->w, x->h, x->mir, bytes); w = x->w; h = x->h; }
    if (x->repeat && (!is_pot(w) || !is_pot(h))) d = to_pot(d, &w, &h, bytes);
    upload(x->gpu, w, h, format, type, d);
    gGfxMade++;
    return 1;
}

/* how a tile's texture goes on past its edge: the chip's way (0 repeats, 1 turning round, 2 stops), its size, and how much of that there is of it */
static int wrap_of(int c, int mask, int size, int *n, int *have)
{
    const int m = 1 << mask;

    if (mask == 0) { *n = *have = size; return 2; }                     /* (no mask: it can't repeat) */
    if ((c & G_TX_CLAMP) && size <= m) { *n = *have = size; return 2; }
    if ((c & G_TX_CLAMP) && size <= 512) { *n = size; *have = m; return 2; }
    *n = *have = m;
    return c & G_TX_MIRROR ? 1 : 0;
}

static int across(float from, float to) { const int n = (int)((to - from) * 0.25f + 1.01f); return n < 1 ? 1 : n; }

static int tile_look(int number, Look *l)
{
    const Tile *t = &sTile[number & 7];
    int tw = across(t->uls, t->lrs), th = across(t->ult, t->lrt);
    const Load *from = NULL;
    Tex k, *x;
    uint32_t h;
    int i, w, hh, mw, mh;

    memset(l, 0, sizeof(*l));
    l->shiftS = t->ss == 0 ? 1.0f : t->ss <= 10 ? 1.0f / (float)(1 << t->ss) : (float)(1 << (16 - t->ss));
    l->shiftT = t->st == 0 ? 1.0f : t->st <= 10 ? 1.0f / (float)(1 << t->st) : (float)(1 << (16 - t->st));
    if (sTexFb)
    {
        static Tex fb;

        fb.gpu = sTexFb;
        fb.opaque = sFb[sTexFb].wide;
        fb.iu = 1.0f / (float)tw;
        fb.iv = -1.0f / (float)th;      /* (it is drawn the right way up: its first row is the lowest) */
        l->t = &fb;
        l->u0 = -t->uls * 0.25f * fb.iu;
        l->v0 = 1.0f - t->ult * 0.25f * fb.iv;
        l->wu = l->wv = 2;
        return 1;
    }
    memset(&k, 0, sizeof(k));
    for (i = 0; i < 8; i++)             /* the latest first */
    {
        const Load *o = &sLoad[(sLoadAt - 1 - i) & 7];
        const uint32_t in = (uint32_t)(t->tmem - o->tmem) * 8;

        if (o->addr && t->tmem >= o->tmem && (in == 0 || (in < o->bytes && o->stride == 0)))
        {
            k.addr = o->addr + in;
            k.stride = o->stride ? o->stride : t->line * (t->siz == G_IM_SIZ_32b ? 16u : 8u);
            k.raw = o->img.raw;
            k.fixed = o->fixed;
            from = o;
            break;
        }
    }
    if (!THERE(k.addr) || k.stride == 0) return 0;
    l->wu = (uint8_t)wrap_of(t->cs, t->ms, tw, &w, &mw);
    l->wv = (uint8_t)wrap_of(t->ct, t->mt, th, &hh, &mh);
    if (w > 1024 || hh > 1024) return 0;
    if (!k.raw)
    {
        /* no more rows, and no longer ones, than there are bytes */
        const uint32_t end = from->end ? from->end : from->stride ? 0 : from->addr + from->bytes;
        const int most = (int)(t->siz == G_IM_SIZ_4b ? k.stride * 2 : k.stride >> (t->siz - 1));

        if (mw > most && l->wu == 2) { mw = most; if (w == tw) { w = most; } }
        if (end && k.addr + k.stride * (uint32_t)mh > end)
        {
            const int rows = (int)((end - k.addr) / k.stride);

            if (rows < 1) return 0;
            if (rows < mh) { if (l->wv == 2 && hh == mh) hh = rows; mh = rows; }
        }
        k.end = k.addr + k.stride * (uint32_t)mh;
    }
    else k.end = k.addr + 64;
    if (w < mw) w = mw;
    if (hh < mh) hh = mh;
    k.w = (uint16_t)w; k.h = (uint16_t)hh; k.mw = (uint16_t)mw; k.mh = (uint16_t)mh; k.fmt = t->fmt; k.siz = t->siz;
    if (w != mw && (t->cs & G_TX_MIRROR)) k.mir |= 1;
    if (hh != mh && (t->ct & G_TX_MIRROR)) k.mir |= 2;
    k.repeat = l->wu != 2 || l->wv != 2;
    if (t->fmt == G_IM_FMT_CI && t->siz <= G_IM_SIZ_8b && !k.raw)
    {
        k.tlut = palette_at(t->siz == G_IM_SIZ_4b ? t->pal : 0, t->siz == G_IM_SIZ_4b);
        if (!THERE(k.tlut)) return 0;
        k.palSum = palette_sum(k.tlut, t->siz == G_IM_SIZ_4b);
    }
    for (i = 0; i < sMaskedN; i++)
        if (k.addr >= (uint32_t)sMasked[i].data && k.addr < (uint32_t)sMasked[i].data + 64 && k.fixed)
        {
            k.masked = (uint8_t)(i + 1);
            k.palSum ^= added_up(sMasked[i].mask, (uint32_t)(mw * mh)) ^ (sMasked[i].instead ? added_up(sMasked[i].instead, k.stride * (uint32_t)mh) * 3u : 1u) ^ 0x5A5A5A5Au;
        }
    h = tex_hash(&k);
    for (; sTexAt[h]; h = (h + 1) & (TEX_HASH - 1))
    {
        x = &sTex[sTexAt[h] - 1];
        if (x->addr == k.addr && x->tlut == k.tlut && x->stride == k.stride && x->w == k.w && x->h == k.h && x->mw == k.mw && x->mh == k.mh && x->fmt == k.fmt &&
            x->siz == k.siz && x->mir == k.mir && x->repeat == k.repeat)
        {
            const int look = x->stale || (!x->fixed && x->checked != sPic);

            if (look || x->palSum != k.palSum)
            {
                const uint32_t sum = look ? added_up((const uint8_t *)x->addr, x->end - x->addr) : x->sum;

                x->stale = 0;
                x->checked = sPic;
                if (sum != x->sum || x->palSum != k.palSum)
                {
                    x->sum = sum;
                    x->palSum = k.palSum;
                    x->masked = k.masked;
                    tex_let_go(x->gpu);
                    sRaw = *from;
                    if (!tex_make(x)) return 0;
                }
            }
            goto have;
        }
    }
    if (sTexN == TEX_MAX)               /* the one that has gone unused the longest */
    {
        int old = 0;

        for (i = 1; i < sTexN; i++) if (sPic - sTex[i].used > sPic - sTex[old].used) old = i;
        tex_let_go(sTex[old].gpu);
        sTex[old] = sTex[--sTexN];
        tex_rehash();
        sTexGen++;
        for (h = tex_hash(&k); sTexAt[h]; h = (h + 1) & (TEX_HASH - 1)) {}
    }
    x = &sTex[sTexN];
    *x = k;
    x->checked = sPic;
    x->sum = added_up((const uint8_t *)x->addr, x->end - x->addr);
    sRaw = *from;
    if (!tex_make(x)) return 0;
    x->iu = 1.0f / (float)w;
    x->iv = 1.0f / (float)hh;
    sTexN++;
    sTexAt[h] = (uint16_t)sTexN;
have:
    x->used = sPic;
    l->t = x;
    l->u0 = -t->uls * 0.25f * x->iu;
    l->v0 = -t->ult * 0.25f * x->iv;
    return 1;
}

/* ================================================================================================ the colour combiner
 * Both its cycles are multiplied out to a sum of products of the vertex colour S, its alpha A and the two texels' colours and alphas; then sorted by what the
 * texels have to do with it. */
enum { V_S = 1, V_A = 2, V_T0 = 4, V_A0 = 8, V_T1 = 16, V_A1 = 32 };
typedef struct Term { unsigned m; float v[3]; } Term;
typedef struct Poly { int n, bad; Term t[40]; } Poly;           /* bad: something times itself, or too long */

/* what a vertex's colour comes to for a white texel ([0]) and a black one ([1]): c0 + c1 S + c2 A + c3 S A in r, g and b; alpha is the fourth, a function of A
 * alone (its S is A) */
typedef struct Comb {
    float32x4_t c0[2], c1[2], c2[2], c3[2];
    uint32_t key[7];
    uint32_t used;
    uint8_t stage, a0, a1, swap;                        /* GPU_X_*; a texture's alpha for its colour; the second texture is the first */
    uint8_t pass, black, nota, texa, constant, blackS;  /* pass: the vertex colour as it is; black: nothing comes of a black texel; constant: S and A aren't used */
    int16_t alpha;                                      /* what alpha always is with a white texel, or -1 */
    float k0[4], k1[4], k2[4];
    uint32_t col;
} Comb;
static uint32_t sCc0, sCc1, sModeH, sModeL, sPrim, sEnv, sFogCol, sBlendCol, sFillCol, sGray;     /* (colours: bytes r g b a) */
static uint8_t sPrimLod, sGrayOn;
static float sKey[8];                   /* K4, K5, the key's centre and scale */

#define CH(c, i) (((c) >> (8 * (i)) & 255) * (1.0f / 255.0f))

static void add(Poly *p, unsigned m, const float *v, float k)
{
    int i, c;

    for (i = 0; i < p->n; i++) if (p->t[i].m == m) { for (c = 0; c < 3; c++) p->t[i].v[c] += v[c] * k; return; }
    if (p->n == 40) { p->bad = 1; return; }
    p->t[p->n].m = m;
    for (c = 0; c < 3; c++) p->t[p->n].v[c] = v[c] * k;
    p->n++;
}

/* (a - b) * c + d */
static void cycle(Poly *o, const Poly *a, const Poly *b, const Poly *c, const Poly *d)
{
    Poly s;
    int i, j, k;

    s.n = 0;
    s.bad = a->bad | b->bad;
    for (i = 0; i < a->n; i++) add(&s, a->t[i].m, a->t[i].v, 1.0f);
    for (i = 0; i < b->n; i++) add(&s, b->t[i].m, b->t[i].v, -1.0f);
    o->n = 0;
    o->bad = s.bad | c->bad | d->bad;
    for (i = 0; i < s.n; i++)
    {
        if (fabsf(s.t[i].v[0]) + fabsf(s.t[i].v[1]) + fabsf(s.t[i].v[2]) < 1e-5f) continue;
        for (j = 0; j < c->n; j++)
        {
            float v[3];

            for (k = 0; k < 3; k++) v[k] = s.t[i].v[k] * c->t[j].v[k];
            if (s.t[i].m & c->t[j].m) o->bad = 1;
            add(o, s.t[i].m | c->t[j].m, v, 1.0f);
        }
    }
    for (i = 0; i < d->n; i++) add(o, d->t[i].m, d->t[i].v, 1.0f);
}

static void is_const(Poly *p, uint32_t col) { float v[3] = { CH(col, 0), CH(col, 1), CH(col, 2) }; p->n = p->bad = 0; add(p, 0, v, 1.0f); }
static void is_all(Poly *p, float x) { float v[3] = { x, x, x }; p->n = p->bad = 0; if (x != 0.0f) add(p, 0, v, 1.0f); }
static void is_var(Poly *p, unsigned m) { static const float one[3] = { 1, 1, 1 }; p->n = p->bad = 0; add(p, m, one, 1.0f); }

/* slot: 0 a, 1 b, 2 c, 3 d; second: the texels change places in the second cycle, and are the same one when there is only one cycle */
static void cc_in(Poly *p, unsigned m, int slot, int cyc, int two, int fogged, const Poly *comb, const Poly *combA)
{
    const unsigned t0 = cyc ? V_T1 : V_T0, t1 = cyc ? V_T0 : two ? V_T1 : V_T0;

    switch (m)
    {
        case G_CCMUX_COMBINED: *p = *comb; return;
        case G_CCMUX_TEXEL0: is_var(p, t0); return;
        case G_CCMUX_TEXEL1: is_var(p, t1); return;
        case G_CCMUX_PRIMITIVE: is_const(p, sPrim); return;
        case G_CCMUX_SHADE: is_var(p, V_S); return;
        case G_CCMUX_ENVIRONMENT: is_const(p, sEnv); return;
        case 6: if (slot == 1 || slot == 2) { p->n = p->bad = 0; add(p, 0, slot == 1 ? &sKey[2] : &sKey[5], 1.0f); } else is_all(p, 1.0f); return;
    }
    if (slot == 0 && m == G_CCMUX_NOISE) { is_all(p, 0.5f); return; }
    if (slot == 1 && m == G_CCMUX_K4) { is_all(p, sKey[0]); return; }
    if (slot != 2) { is_all(p, 0.0f); return; }
    switch (m)
    {
        case G_CCMUX_COMBINED_ALPHA: *p = *combA; return;
        case G_CCMUX_TEXEL0_ALPHA: is_var(p, t0 << 1); return;
        case G_CCMUX_TEXEL1_ALPHA: is_var(p, t1 << 1); return;
        case G_CCMUX_PRIMITIVE_ALPHA: is_all(p, CH(sPrim, 3)); return;
        case G_CCMUX_SHADE_ALPHA: if (fogged) is_all(p, 1.0f); else is_var(p, V_A); return;
        case G_CCMUX_ENV_ALPHA: is_all(p, CH(sEnv, 3)); return;
        case G_CCMUX_LOD_FRACTION: is_all(p, 1.0f); return;
        case G_CCMUX_PRIM_LOD_FRAC: is_all(p, sPrimLod * (1.0f / 255.0f)); return;
        case G_CCMUX_K5: is_all(p, sKey[1]); return;
        default: is_all(p, 0.0f); return;
    }
}
static void cc_alpha(Poly *p, unsigned m, int slot, int cyc, int two, int fogged, const Poly *comb)
{
    const unsigned t0 = cyc ? V_A1 : V_A0, t1 = cyc ? V_A0 : two ? V_A1 : V_A0;

    switch (m)
    {
        case G_ACMUX_COMBINED: if (slot == 2) is_all(p, 1.0f); else *p = *comb; return;        /* (the LOD fraction in c) */
        case G_ACMUX_TEXEL0: is_var(p, t0); return;
        case G_ACMUX_TEXEL1: is_var(p, t1); return;
        case G_ACMUX_PRIMITIVE: is_all(p, CH(sPrim, 3)); return;
        case G_ACMUX_SHADE: if (fogged) is_all(p, 1.0f); else is_var(p, V_A); return;
        case G_ACMUX_ENVIRONMENT: is_all(p, CH(sEnv, 3)); return;
        case G_ACMUX_1: is_all(p, slot == 2 ? sPrimLod * (1.0f / 255.0f) : 1.0f); return;
        default: is_all(p, 0.0f); return;
    }
}

static inline uint32_t to_bytes(float32x4_t v)
{
    const uint16x4_t n = vqmovn_u32(vcvtq_u32_f32(vaddq_f32(vmulq_n_f32(v, 255.0f), vdupq_n_f32(0.5f))));   /* (negative: 0) */

    return vget_lane_u32(vreinterpret_u32_u8(vqmovn_u16(vcombine_u16(n, n))), 0);
}

#define NONE(x) (fabsf(x) < 2e-3f)

/* For one channel: r[which texels][1, S, A, S A] -> g[4] and how much of it each texel gets, so that all of them white make 1. 0: it isn't so. */
static int factor(const float r[4][4], float *g, float *k)
{
    int m, i, ref = 0;
    float most = 0, sum = 0;

    k[1] = k[2] = k[3] = 0;
    for (m = 1; m < 4; m++) for (i = 0; i < 4; i++) if (fabsf(r[m][i]) > most) { most = fabsf(r[m][i]); ref = m; }
    for (i = 0; i < 4; i++) g[i] = 0;
    if (NONE(most)) return 1;
    for (m = 1; m < 4; m++)
    {
        float a = 0, b = 0;

        for (i = 0; i < 4; i++) { a += r[m][i] * r[ref][i]; b += r[ref][i] * r[ref][i]; }
        k[m] = a / b;
        for (i = 0; i < 4; i++) if (!NONE(r[m][i] - k[m] * r[ref][i])) return 0;
        if (NONE(k[m])) k[m] = 0;
        sum += k[m];
    }
    if (sum < 0.06f) return 0;
    for (m = 1; m < 4; m++) k[m] /= sum;
    for (i = 0; i < 4; i++) g[i] = r[ref][i] * sum;
    return 1;
}

static void comb_lit(Comb *c)
{
    int i;

    c->stage = GPU_X_LIT;
    c->pass = c->black = 1;
    c->a0 = c->a1 = c->swap = c->nota = c->texa = c->constant = 0;
    for (i = 0; i < 4; i++) { c->k0[i] = CH(sPrim, i); c->k1[i] = CH(sEnv, i); c->k2[i] = 0; }
    c->k2[0] = sPrimLod * (1.0f / 255.0f);
}

static void comb_make(Comb *c, int two, int fogged, int alpha)
{
    Poly comb, combA, in[4], o, oa;
    float col[3][4][4], al[4][4], g[4][4], k[4][4], black[4][4];
    unsigned both0 = 0, both1 = 0;
    int cyc, i, j, m, usedC = 0, usedA = 0, lit = 0, vmix = 0;

    is_all(&comb, 0.0f);
    is_all(&combA, 0.0f);
    for (cyc = 0; cyc < (two ? 2 : 1); cyc++)
    {
        const uint32_t x = sCc0, y = sCc1;
        const unsigned sel[4] = { cyc ? x >> 5 & 15 : x >> 20 & 15, cyc ? y >> 24 & 15 : y >> 28 & 15, cyc ? x & 31 : x >> 15 & 31, cyc ? y >> 6 & 7 : y >> 15 & 7 };
        const unsigned sea[4] = { cyc ? y >> 21 & 7 : x >> 12 & 7, cyc ? y >> 3 & 7 : y >> 12 & 7, cyc ? y >> 18 & 7 : x >> 9 & 7, cyc ? y & 7 : y >> 9 & 7 };

        for (i = 0; i < 4; i++) cc_in(&in[i], i == 3 && sel[i] == 7 ? 31 : sel[i], i, cyc, two, fogged, &comb, &combA);
        cycle(&o, &in[0], &in[1], &in[2], &in[3]);
        for (i = 0; i < 4; i++) cc_alpha(&in[i], sea[i], i, cyc, two, fogged, &combA);
        cycle(&oa, &in[0], &in[1], &in[2], &in[3]);
        comb = o;
        combA = oa;
    }
    memset(col, 0, sizeof(col));
    memset(al, 0, sizeof(al));
    if (!alpha) is_all(&combA, 1.0f);
    for (i = 0; i < comb.n; i++)
    {
        const unsigned v = comb.t[i].m;
        int any = 0;

        for (j = 0; j < 3; j++) any |= !NONE(comb.t[i].v[j]);
        if (!any) continue;
        both0 |= v & (V_T0 | V_A0);
        both1 |= v & (V_T1 | V_A1);
        m = (v & (V_T0 | V_A0) ? 1 : 0) | (v & (V_T1 | V_A1) ? 2 : 0);
        if ((v & (V_T0 | V_A0)) == (V_T0 | V_A0) || (v & (V_T1 | V_A1)) == (V_T1 | V_A1)) lit = 1;
        usedC |= 1 << m;
        for (j = 0; j < 3; j++) col[j][m][v & 3] += comb.t[i].v[j];
    }
    for (i = 0; i < combA.n; i++)
    {
        const unsigned v = combA.t[i].m;

        if (NONE(combA.t[i].v[0])) continue;
        m = (v & V_A0 ? 1 : 0) | (v & V_A1 ? 2 : 0);
        usedA |= 1 << m;
        al[m][v & 2] += combA.t[i].v[0];
    }
    usedC &= ~1; usedA &= ~1;
    if (comb.bad || combA.bad || both0 == (V_T0 | V_A0) || both1 == (V_T1 | V_A1)) lit = 1;
    c->a0 = both0 == V_A0;
    c->a1 = both1 == V_A1;
    c->nota = !usedA;
    c->texa = !usedC && usedA;
    if (usedA) for (i = 0; i < 4; i++) if (!NONE(al[0][i])) lit = 1;            /* (an alpha for a black texel) */
    memset(g, 0, sizeof(g));
    memset(k, 0, sizeof(k));
    if (!lit)
    {
        int ok = 1;

        for (j = 0; j < 3 && usedC; j++) ok &= factor((const float (*)[4])col[j], g[j], k[j]);
        if (usedA) ok &= factor((const float (*)[4])al, g[3], k[3]);
        if (!ok && !fogged && !usedA && usedC == ((1 << 1) | (1 << 2)))
        {
            /* from one texture to the other by the vertices' alpha? */
            int way;

            for (way = 0; way < 2 && !vmix; way++)
            {
                int fits = 1;

                for (j = 0; j < 3; j++)
                {
                    const float *p = col[j][way ? 2 : 1], *q = col[j][way ? 1 : 2];

                    if (!NONE(p[2] + p[0]) || !NONE(p[3] + p[1]) || !NONE(q[0]) || !NONE(q[1]) || !NONE(q[2] - p[0]) || !NONE(q[3] - p[1])) fits = 0;
                    g[j][0] = p[0]; g[j][1] = p[1]; g[j][2] = g[j][3] = 0;
                }
                if (fits) { vmix = 1; c->swap = (uint8_t)way; }
            }
            if (!vmix) lit = 1;
        }
        else if (!ok) lit = 1;
    }
    if (lit) { comb_lit(c); if (!alpha) c->nota = 1; }
    else
    {
        /* a channel no texel has a say in goes along with the others */
        int from = -1, one = 1, twoOnly = 1, prod = 1, mix = 1;

        for (j = 0; j < 4; j++) if (k[j][1] != 0 || k[j][2] != 0 || k[j][3] != 0) from = j;
        for (j = 0; j < 4 && from >= 0; j++) if (k[j][1] == 0 && k[j][2] == 0 && k[j][3] == 0) memcpy(k[j], k[from], sizeof(k[j]));
        for (j = 0; j < 4; j++)
        {
            if (k[j][2] != 0 || k[j][3] != 0) one = 0;
            if (k[j][1] != 0 || k[j][3] != 0) twoOnly = 0;
            if (k[j][1] != 0 || k[j][2] != 0) prod = 0;
            if (k[j][3] != 0) mix = 0;
        }
        if (vmix) c->stage = GPU_X_VMIX;
        else if (from < 0) c->stage = GPU_X_NONE;
        else if (one) c->stage = GPU_X_ONE;
        else if (twoOnly) { c->stage = GPU_X_ONE; c->swap = 1; }
        else if (prod) c->stage = GPU_X_PROD;
        else if (mix) { c->stage = GPU_X_MIX; for (j = 0; j < 4; j++) c->k0[j] = k[j][2]; }
        else { c->stage = GPU_X_SUM; for (j = 0; j < 4; j++) { c->k0[j] = k[j][1]; c->k1[j] = k[j][2]; c->k2[j] = k[j][3]; } }
        if (c->swap) { const uint8_t a = c->a0; c->a0 = c->a1; c->a1 = a; }
        for (j = 0; j < 3; j++) memcpy(black[j], col[j][0], sizeof(black[j]));
        memcpy(black[3], al[0], sizeof(black[3]));
        {
            float w[4][4], b[4][4];

            for (i = 0; i < 4; i++) for (j = 0; j < 4; j++) { b[i][j] = usedC && j < 3 ? black[j][i] : 0; w[i][j] = black[j][i] + g[j][i]; }
            c->c0[0] = vld1q_f32(w[0]); c->c1[0] = vld1q_f32(w[1]); c->c2[0] = vld1q_f32(w[2]); c->c3[0] = vld1q_f32(w[3]);
            c->c0[1] = vld1q_f32(b[0]); c->c1[1] = vld1q_f32(b[1]); c->c2[1] = vld1q_f32(b[2]); c->c3[1] = vld1q_f32(b[3]);
            /* (alpha's A is the fourth of S: what multiplies it goes with S) */
            w[1][3] += w[2][3]; w[2][3] = 0;
            c->c1[0] = vld1q_f32(w[1]); c->c2[0] = vld1q_f32(w[2]);
            c->pass = c->constant = c->black = 1;
            for (j = 0; j < 4; j++)
            {
                if (!NONE(w[0][j]) || !NONE(w[1][j] - 1.0f) || !NONE(w[2][j]) || !NONE(w[3][j])) c->pass = 0;
                if (!NONE(w[1][j]) || !NONE(w[2][j]) || !NONE(w[3][j])) c->constant = 0;
                if (!NONE(b[0][j]) || !NONE(b[1][j]) || !NONE(b[2][j]) || !NONE(b[3][j])) c->black = 0;
            }
            if (!c->black) c->constant = 0;
            c->col = to_bytes(c->c0[0]);
            c->alpha = NONE(w[1][3]) ? (int16_t)(c->col >> 24) : -1;
        }
        return;
    }
    c->alpha = alpha ? -1 : 255;
    c->col = 0xFFFFFFFFu;
}

#define COMBS 256
static Comb sCombs[COMBS];
static const Comb *comb_of(int two, int fogged, int alpha)
{
    const uint32_t key[7] = { sCc0, sCc1, (uint32_t)two | (uint32_t)fogged << 1 | (uint32_t)alpha << 2 | (uint32_t)sPrimLod << 8, sPrim, sEnv, 0, 0 };
    uint32_t h = 0;
    Comb *c;
    int i;

    for (i = 0; i < 5; i++) h = (h ^ key[i]) * 16777619u;
    c = &sCombs[(h ^ h >> 13 ^ h >> 21) & (COMBS - 1)];
    if (c->used && memcmp(c->key, key, sizeof(key)) == 0) return c;
    memset(c, 0, sizeof(*c));
    memcpy(c->key, key, sizeof(key));
    c->used = 1;
    comb_make(c, two, fogged, alpha);
    return c;
}
