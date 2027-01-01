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
#include "tex_hd.h"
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
static int sWideOn = 1;                 /* oot.ini widescreen; 0: only the 4:3 picture in the middle is drawn */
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
void gfx_size(int *w, int *h) { gpu_screen(w, h); if (!sWideOn && *w * 3 > *h * 4) *w = *h * 4 / 3; }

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

static const Gfx *sAtGfx;              /* the command that is being done */
static const void *data_hashed(uint64_t hash)
{
    unsigned i = res_at(hash);
    const void *p;

    for (; sResData[i].hash; i = (i + 1) & (RES_HASH - 1)) if (sResData[i].hash == hash) return sResData[i].p;
    p = oot_data_hashed(hash);
    if (p == NULL) arm_log("gfx: no data %08x%08x (for %08x %08x)\n", (unsigned)(hash >> 32), (unsigned)hash, (unsigned)sAtGfx->words.w0, (unsigned)sAtGfx->words.w1);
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
    uint8_t over;                       /* a finer picture: past its edge the chip repeats it after all, 1 across, 2 down */
    uint32_t size;                      /* a finer picture's bytes */
    uint8_t lead;                       /* (tex_crc) */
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

static GpuUpload *sUpLast;             /* the last one that was asked for */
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
        q[qn].tex = tex; q[qn].w = (uint16_t)w; q[qn].h = (uint16_t)h; q[qn].format = format; q[qn].type = type; q[qn].data = data; q[qn].levels = q[qn].keep = 0;
        sUpLast = &q[qn++];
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

/* what there is of `n` bytes of a palette, the rest clear */
static void palette_copy(uint8_t *to, int first, uint32_t n)
{
    const uint32_t at = sTlut[first].at, end = sTlut[first].end, have = !THERE(at) ? 0 : end == 0 || at + n <= end ? n : end > at ? end - at : 0;

    memcpy(to, (const void *)at, have);
    memset(to + have, 0, n - have);
}

/* Where a palette is: as it lies in the memory if it does so in one piece. One of 256 colours can be two halves from different places (the two skies that
 * fade into each other have one each). */
static uint32_t palette_at(int n, int four)
{
    static struct { uint32_t a, b, pic; uint8_t bytes[512]; } made[32];
    const uint32_t a = sTlut[n].at, b = four ? 0 : sTlut[8].at, want = four ? 32 : 512;
    int i, old = 0;

    if (!THERE(a) && !THERE(b)) return 0;
    if (THERE(a) && (four || b == a + 256) && (sTlut[n].end == 0 || a + want <= sTlut[n].end)) return a;
    for (i = 0; i < 32; i++)
    {
        if (made[i].a == a && made[i].b == b) break;
        if (sPic - made[i].pic > sPic - made[old].pic) old = i;
    }
    if (i == 32) { i = old; made[i].pic = sPic - 1; made[i].a = a; made[i].b = b; }
    if (made[i].pic != sPic)
    {
        made[i].pic = sPic;
        palette_copy(made[i].bytes, n, four ? 32 : 256);
        if (!four) palette_copy(made[i].bytes + 256, 8, 256);
    }
    return (uint32_t)made[i].bytes;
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

/* The finer pictures are many times as large: once they come to a lot, those that nothing has used for a while go. (Between two pictures.) */
#define FINE_MOST (40u << 20)
static uint32_t sFineMost;              /* (for the log) */

static void tex_trim(void)
{
    uint32_t all = 0, age;
    int i;

    for (i = 0; i < sTexN; i++) all += sTex[i].size;
    if (all > sFineMost + (4u << 20)) arm_log("hd: %u MB of finer pictures at once\n", (sFineMost = all) >> 20);
    for (age = 900; all > FINE_MOST && age >= 30; age /= 3)
        for (i = sTexN - 1; i >= 0; i--)
            if (sTex[i].size && sPic - sTex[i].used > age)
            {
                all -= sTex[i].size;
                tex_let_go(sTex[i].gpu);
                sTex[i] = sTex[--sTexN];
                sTexGen++;
            }
    tex_rehash();
}

static int sHd, sTexLog;                /* how many finer pictures there are (tex_hd.h); the ini's texlog */

/* a finer picture for it, if there is one; then that goes to the chip */
static int finer(Tex *x)
{
    const uint8_t *s = (const uint8_t *)x->addr;
    const int over = (x->w != x->mw) | (x->h != x->mh) << 1;
    uint32_t crc, pal;
    int there;
    HdPic p, q;

    if (x->raw || x->masked || ((over & 1) && !is_pot(x->mw)) || ((over & 2) && !is_pot(x->mh))) return 0;
    crc = tex_crc(s, x->lead, x->siz, x->mw, x->mh, (int)x->stride, 0);
    pal = x->fmt == G_IM_FMT_CI ? tex_crc_palette(s, x->siz, x->mw, x->mh, (int)x->stride, (const uint8_t *)x->tlut) : 0;
    there = hd_find(crc, pal, x->fmt, x->siz, &p);
    if (sTexLog) arm_log("tex: %08X %d %d %dx%d %08X stride %d%s%s\n", crc, x->fmt, x->siz, x->mw, x->mh, pal, (int)x->stride, over ? " over" : "", there ? " there" : "");
    if (sTexLog >= 2 && !there && (sTexLog == 2 || x->mw == 320)) { int i; char b[80]; for (i = 0; i < (int)x->stride * x->mh && i < (sTexLog == 3 ? 160000 : 8192); i++) { sprintf(b + i % 32 * 2, "%02x", s[i]); if (i % 32 == 31) arm_log("raw %s\n", b); } }
    if (!there || p.kind == HD_ROW8) return 0;
    if (p.kind > HD_ROW8)
    {
        if (!hd_join(&p, 1, 0, &q)) return 0;
        upload(x->gpu, q.w, q.h, q.format, q.type, (void *)q.data);
        if (sUpLast) sUpLast->levels = q.levels;
        x->size = q.bytes;
    }
    else
    {
        upload(x->gpu, p.w, p.h, p.format, p.type, (void *)p.data);
        if (sUpLast) { sUpLast->levels = p.levels; sUpLast->keep = 1; }
        x->size = p.bytes;
    }
    x->over = (uint8_t)over;
    return 1;
}

static void tex_scale(Tex *x)
{
    x->iu = 1.0f / (float)(x->over & 1 ? x->mw : x->w);
    x->iv = 1.0f / (float)(x->over & 2 ? x->mh : x->h);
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
    x->over = 0;
    x->size = 0;
    if ((sHd || sTexLog) && finer(x)) { free(d); tex_scale(x); gGfxMade++; return 1; }
    tex_scale(x);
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
        if (sFb[sTexFb].wide && !sWideOn && sW * 3 > sH * 4)    /* (the 4:3 picture's part of the screen's) */
        {
            const float k = (float)(sH * 4) / (float)(sW * 3);

            fb.iu *= k;
            l->u0 = l->u0 * k + (1.0f - k) * 0.5f;
        }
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
            k.lead = (k.addr - o->img.addr) & 3;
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
    sTexN++;
    sTexAt[h] = (uint16_t)sTexN;
have:
    x->used = sPic;
    l->t = x;
    if (x->over & 1) l->wu = (t->cs & G_TX_MIRROR) != 0;
    if (x->over & 2) l->wv = (t->ct & G_TX_MIRROR) != 0;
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

/* ================================================================================================ the state, and what it makes of triangles */
static int sTexTile;
static uint32_t sGeo, sGeoX;            /* the geometry mode, and Ship of Harkinian's additions to it */
static int16_t sFogMul, sFogOfs;
static float sPrimZ;                    /* a depth for all of a triangle, -1..1 */
static float sVpSx, sVpSy, sVpTx, sVpTy;                /* the viewport */
static float sScis[4], sVpClip[4];                      /* the scissor, and the viewport's own edges: nothing is drawn outside both */
static uint32_t sMade = 1;                              /* counts the materials: what was written for one is not another's */

typedef struct Place { float ax, bx, ay, by; } Place;   /* clip space of the game's viewport to the screen's: x * ax + w * bx */

/* N64 pixels to clip space, for what lies flat on the screen: x * ax + bx, y * ay + by. The 4:3 picture is in the middle; the game gives numbers left and
 * right of it for what goes to a wide screen's edges. */
static void pixel_place(Place *p)
{
    const float k = aspect();

    p->ax = 2.0f / into_w() * k;
    p->bx = -k;
    p->ay = -2.0f / into_h();
    p->by = 1.0f;
}

/* the viewport's: it is drawn out over a wide screen, and what is in it kept as wide as it was */
static void view_place(Place *p)
{
    const float w = 2.0f / into_w(), h = 2.0f / into_h();

    p->ax = sVpSx * w * aspect();
    p->bx = sVpTx * w - 1.0f;
    p->ay = sVpSy * h;
    p->by = 1.0f - sVpTy * h;
}

static float fmax2(float a, float b) { return a > b ? a : b; }
static float fmin2(float a, float b) { return a < b ? a : b; }

/* the part of the screen that is drawn to; 0 when there is none. (Rectangles don't know of the viewport.) */
static int scissor(int flat, int16_t *out)
{
    const float iw = into_w(), ih = into_h();
    const int rw = sInto ? sFb[sInto].realW : sW, rh = sInto ? sFb[sInto].realH : sH;
    const float xs = (float)rw / iw, ys = (float)rh / ih;
    float x0 = flat ? sScis[0] : fmax2(sScis[0], sVpClip[0]), y0 = flat ? sScis[1] : fmax2(sScis[1], sVpClip[1]);
    float x1 = flat ? sScis[2] : fmin2(sScis[2], sVpClip[2]), y1 = flat ? sScis[3] : fmin2(sScis[3], sVpClip[3]);
    int l, t, r, b;

    l = (int)floorf(x0 * xs + 0.5f); r = (int)floorf(x1 * xs + 0.5f);
    t = (int)floorf(y0 * ys + 0.5f); b = (int)floorf(y1 * ys + 0.5f);
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (!sWideOn && sInto == 0 && sW * 3 > sH * 4)
    {
        const int bar = (sW - sH * 4 / 3) / 2;

        if (l < bar) l = bar;
        if (r > sW - bar) r = sW - bar;
    }
    if (r > rw) r = rw;
    if (b > rh) b = rh;
    if (r <= l || b <= t) return 0;
    out[0] = (int16_t)l; out[1] = (int16_t)t; out[2] = (int16_t)(r - l); out[3] = (int16_t)(b - t);
    return 1;
}

/* ---- materials: each once a picture */
#define MAT_HASH 4096
static uint16_t sMatOf[MAT_HASH];
static uint32_t sMatPic[MAT_HASH];

static struct {
    const Comb *comb;
    const Tex *tex;                     /* the first texture, or none */
    int persp;
    int fog;                            /* 0 none, 1 by depth, 2 the vertices' alpha, 3 one for all */
    int bake;                           /* the fog's colour is mixed into the vertices' two, not into every pixel */
    uint32_t fogCol, fogAll;
    unsigned needs;                     /* the GPU_FOGGED... that make a difference to how it is drawn */
    int far, flat, primz;               /* the backdrop's depth; no depth; one depth for all */
    uint16_t mi;                        /* its number in the picture */
    GpuMat *m;                          /* none: nothing is drawn (the scissor is empty) */
    float iu, iv, u0, v0;               /* what a vertex's texture coordinate (1/32 texel) becomes: s * iu + u0 */
    uint32_t gen;
} sM;

static GpuMat *mat_use(const GpuMat *want, uint16_t *mi)
{
    uint32_t h = (uint32_t)want->tex * 2654435761u, k;
    const uint32_t *p = (const uint32_t *)want;
    GpuMat *m;

    for (k = 0; k < sizeof(*want) / 4; k++) h = (h ^ p[k]) * 16777619u;
    for (h = (h ^ h >> 15) & (MAT_HASH - 1); sMatPic[h] == sPic; h = (h + 1) & (MAT_HASH - 1))
        if (memcmp(&sF->mat[sMatOf[h]], want, sizeof(*want)) == 0) { *mi = sMatOf[h]; return &sF->mat[*mi]; }
    if (sF->nmat >= MAT_HASH * 3 / 4) { gGfxDropped++; return NULL; }
    sMatPic[h] = sPic;
    sMatOf[h] = *mi = (uint16_t)sF->nmat++;
    m = &sF->mat[*mi];
    *m = *want;
    return m;
}

/* ---- the order things are drawn in (gpu_arm.h GPU_LOOSE...). A phase ends where something opaque comes that may not go before what was drawn without a
 * look at the depth. */
static struct { int n, loose, order, blocked; } sPh;
#define AREAS 16
static int16_t sArea[AREAS][5];         /* the parts of the screen something has been drawn to with a depth */
static int sAreas;

static int overlaps(const int16_t *a)
{
    int i;

    for (i = 0; i < sAreas; i++)
        if (sArea[i][4] == sInto && a[0] < sArea[i][0] + sArea[i][2] && sArea[i][0] < a[0] + a[2] && a[1] < sArea[i][1] + sArea[i][3] && sArea[i][1] < a[1] + a[3]) return 1;
    return 0;
}

static void phase_next(void) { if (sPh.n < 255) sPh.n++; sPh.loose = sPh.order = sPh.blocked = 0; }

static void placed(GpuMat *w)
{
    int16_t at[5] = { w->sc[0], w->sc[1], w->sc[2], w->sc[3], (int16_t)w->into };

    if (w->test && w->write && w->list != GPU_BLENDED && !w->decal)
    {
        if (sPh.blocked) phase_next();
        w->place = GPU_LOOSE;
        sPh.loose = 1;
        if (sAreas == 0 || memcmp(sArea[sAreas - 1], at, sizeof(at)) != 0) { if (sAreas < AREAS) memcpy(sArea[sAreas++], at, sizeof(at)); }
        return;
    }
    if (!w->test && !w->write)
    {
        /* before anything with a depth: the backdrop */
        if (!overlaps(w->sc) && sAreas < AREAS)
        {
            if (sPh.loose || sPh.order) phase_next();
            w->place = GPU_BACK;
            w->test = 1;
            return;
        }
        sPh.blocked = 1;
    }
    w->place = GPU_ORDER;
    sPh.order = 1;
}

static float sSpan[4];                  /* a rectangle's texture coordinates, in texels: s from, to, t from, to */

/* for looking into it (tools/arm/test): what the materials of a picture are made of */
int gGfxPick;
static struct { uint32_t cc0, cc1, ml, mh, geo, prim, env, addr, w, h; int fmt, siz, stage; } sPick[GPU_MAX_MATS];

/* the material for the state as it is, and the rest of sM. `flat`: a rectangle (no depth, no fog) */
static void material(int persp, int flat, int tile)
{
    GpuMat w;
    const uint32_t ml = sModeL, cycle = sModeH & (3 << G_MDSFT_CYCLETYPE);
    const int prim = (ml & G_ZS_PRIM) != 0, zb = (!flat && (sGeo & G_ZBUFFER) != 0) || prim;
    const int two = cycle == G_CYC_2CYCLE, bs = two ? 16 : 18;  /* the last cycle's blender inputs: p at bs + 12, a at + 8, m at + 4, b at + 0 */
    const Comb *c;
    Look l0, l1;
    const Tex *t0 = NULL, *t1 = NULL;
    int blend, ref = 0, need0, need1, alpha, solid;

    memset(&w, 0, sizeof(w));
    sM.persp = persp;
    sM.tex = NULL;
    sM.gen = sTexGen;
    sM.m = NULL;
    sMade++;
    sDirty = 0;
    w.into = (uint8_t)sInto;
    if (!scissor(flat, w.sc)) return;
    w.test = zb && (ml & Z_CMP);
    w.write = zb && (ml & Z_UPD);
    w.decal = w.test && (ml & ZMODE_DEC) == ZMODE_DEC;
    blend = (ml & FORCE_BL) && (ml >> (bs + 4) & 3) == G_BL_CLR_MEM && ((ml >> bs & 3) == G_BL_1MA || (ml >> bs & 3) == G_BL_1);
    w.add = blend && (ml >> bs & 3) == G_BL_1;
    w.hide = (ml >> (bs + 4) & 3) == G_BL_CLR_MEM && (ml >> (bs + 8) & 3) == G_BL_0;
    if (flat && cycle == G_CYC_COPY)            /* a copy: as it is, or without its clear texels */
    {
        blend = 0;
        if ((ml & 3 << G_MDSFT_ALPHACOMPARE) != G_AC_NONE) ref = 128;
    }
    else if (ml & CVG_X_ALPHA) ref = blend ? 8 : 128;
    if ((ml & 3 << G_MDSFT_ALPHACOMPARE) == G_AC_THRESHOLD && !ref) { ref = (int)(sBlendCol >> 24); if (ref < 1) ref = 1; }
    if (w.hide) blend = 0;
    /* fog: from the first cycle's blender */
    w.fog = !flat && ((ml >> 30) == G_BL_CLR_FOG || (ml >> 30) == G_BL_CLR_BL) && (ml >> 22 & 3) == G_BL_CLR_IN;
    sM.fog = !w.fog ? 0 : (ml >> 26 & 3) == G_BL_A_FOG || (ml >> 30) == G_BL_CLR_BL ? 3 : sGeo & G_FOG ? 1 : 2;
    sM.fogAll = sFogCol >> 24;
    if (w.fog) w.fogCol = ((ml >> 30) == G_BL_CLR_BL ? sBlendCol : sFogCol) & 0xFFFFFFu;
    if (sM.fog == 3 && sM.fogAll == 0) { w.fog = 0; sM.fog = 0; }
    alpha = blend || ref;
    c = comb_of(two, sM.fog == 1 || sM.fog == 2, alpha);
    if (c->stage == GPU_X_LIT) gGfxLit++;
    sM.comb = c;
    need0 = c->stage != GPU_X_NONE;
    need1 = c->stage >= GPU_X_MIX;
    if (need0)
    {
        const int second = sTexTile >= 2 && !flat ? tile : tile + 1;    /* (tiles past the first two are the smaller copies of a texture) */
        const int n0 = c->swap ? second : tile, n1 = c->swap ? tile : second;

        if (tile_look(n0, &l0)) t0 = l0.t;
        if (t0 && need1 && tile_look(n1, &l1))
        {
            t1 = l1.t;
            if (sM.gen != sTexGen && tile_look(n0, &l0)) t0 = l0.t;
        }
        sM.gen = sTexGen;
        if (t0 == NULL || (need1 && t1 == NULL)) { gGfxDropped += 0; if (t0 == NULL) return; }
    }
    sM.tex = t0;
    solid = 0;
    if (t0)
    {
        w.stage = c->stage;
        w.a0 = c->a0 && !(t0->fmt == G_IM_FMT_I);
        w.a1 = t1 && c->a1 && !(t1->fmt == G_IM_FMT_I);
        w.tex = t0->gpu;
        if (need1 && t1 == NULL) { w.stage = GPU_X_ONE; }
        solid = t0->opaque && (t1 == NULL || t1->opaque);
        w.nota = c->nota || (solid && c->stage != GPU_X_LIT);
        w.texa = c->texa;
        w.filter = (sModeH & (3 << G_MDSFT_TEXTFILT)) != G_TF_POINT && cycle != G_CYC_COPY;
        w.wu = l0.wu;
        w.wv = l0.wv;
        sM.iu = t0->iu * l0.shiftS * (1.0f / 32.0f);
        sM.iv = t0->iv * l0.shiftT * (1.0f / 32.0f);
        sM.u0 = l0.u0;
        sM.v0 = l0.v0;
        if (w.filter && !flat) { sM.u0 += 0.5f * t0->iu; sM.v0 += 0.5f * t0->iv; }      /* (the middle of a texel is at a whole number on the N64) */
        if (flat)                       /* a rectangle that stays inside its texture: nothing of the other side shows at its edges */
        {
            const float a = sSpan[0] * t0->iu + l0.u0, b = sSpan[1] * t0->iu + l0.u0, c0 = sSpan[2] * t0->iv + l0.v0, d = sSpan[3] * t0->iv + l0.v0;

            if (fmin2(a, b) > -0.01f && fmax2(a, b) < 1.01f) w.wu = 2;
            if (fmin2(c0, d) > -0.01f && fmax2(c0, d) < 1.01f) w.wv = 2;
        }
        if (t1)
        {
            float u1 = l1.u0, v1 = l1.v0;

            if (w.filter && !flat) { u1 += 0.5f * t1->iu; v1 += 0.5f * t1->iv; }
            w.tex2 = t1->gpu;
            w.wu2 = l1.wu;
            w.wv2 = l1.wv;
            w.su2 = t1->iu * l1.shiftS / (t0->iu * l0.shiftS);
            w.sv2 = t1->iv * l1.shiftT / (t0->iv * l0.shiftT);
            w.ou2 = u1 - sM.u0 * w.su2;
            w.ov2 = v1 - sM.v0 * w.sv2;
            if (l1.wu == 0) w.ou2 -= floorf(w.ou2);
            if (l1.wv == 0) w.ov2 -= floorf(w.ov2);
        }
        if (w.stage != GPU_X_ONE && w.stage != GPU_X_PROD && w.stage != GPU_X_VMIX)
        {
            memcpy(w.k0, c->k0, sizeof(w.k0));
            if (w.stage != GPU_X_MIX) { memcpy(w.k1, c->k1, sizeof(w.k1)); memcpy(w.k2, c->k2, sizeof(w.k2)); }
        }
        if (w.stage == GPU_X_LIT) { w.cc0 = sCc0 & 0xFFFFFF; w.cc1 = sCc1; w.ccTwo = (uint32_t)two; }
        if (w.texa && w.nota) { w.texa = w.nota = w.filter = w.wu = w.wv = w.stage = w.a0 = w.a1 = 0; w.tex = w.tex2 = 0; w.su2 = w.sv2 = w.ou2 = w.ov2 = 0; memset(w.k0, 0, 48); t0 = NULL; }
    }
    sM.fogCol = w.fogCol;
    sM.bake = w.fog && w.stage != GPU_X_LIT;
    if (sM.bake) { w.fog = 0; w.fogCol = 0; }
    if (w.nota || !w.stage) { if (ref && c->alpha >= ref) ref = 0; }
    w.ref = (uint8_t)(ref > 255 ? 255 : ref);
    w.gray = sGrayOn != 0;
    if (w.gray) w.grayCol = sGray;
    if (blend && !w.write && w.ref <= 16) w.ref = 0;    /* (what is that faint and only blended isn't worth a test) */
    w.list = blend || w.hide ? GPU_BLENDED : ref ? GPU_CUTOUT : GPU_OPAQUE;
    placed(&w);
    sM.far = w.place == GPU_BACK;
    sM.flat = !w.test && !w.write;
    sM.primz = prim && !sM.far && !sM.flat;
    sM.needs = (w.fog ? GPU_FOGGED : 0) | (w.stage && !w.texa ? GPU_TINTED | GPU_OFFSET : 0) | (alpha ? GPU_FAINT : 0);
    if (w.stage == GPU_X_LIT) sM.needs |= GPU_FAINT;
    sM.m = mat_use(&w, &sM.mi);
    if (UNLIKELY(gGfxPick) && sM.m)
    {
        sPick[sM.mi].cc0 = sCc0; sPick[sM.mi].cc1 = sCc1; sPick[sM.mi].ml = sModeL; sPick[sM.mi].mh = sModeH; sPick[sM.mi].geo = sGeo; sPick[sM.mi].prim = sPrim; sPick[sM.mi].env = sEnv;
        sPick[sM.mi].addr = t0 ? t0->addr : 0; sPick[sM.mi].w = t0 ? t0->w : 0; sPick[sM.mi].h = t0 ? t0->h : 0; sPick[sM.mi].fmt = t0 ? t0->fmt : -1; sPick[sM.mi].siz = t0 ? t0->siz : -1;
        sPick[sM.mi].stage = c->stage;
    }
}

/* what a vertex needs of the shader (GPU_FOGGED...) */
static inline unsigned needs_of(uint32_t col, uint32_t ofs)
{
    return ((ofs >> 24 ? GPU_FOGGED : 0) | ((col & 0xFFFFFF) != 0xFFFFFF ? GPU_TINTED : 0) | (col >> 24 != 255 ? GPU_FAINT : 0) | (ofs & 0xFFFFFF ? GPU_OFFSET : 0)) & sM.needs;
}

/* the run of triangles that more can be added to. Where the order is free, triangles that need less are kept from those that need more. */
static GpuRun *run_get(unsigned needs)
{
    GpuRun *r = sF->nrun ? &sF->run[sF->nrun - 1] : NULL;

    if (r && r->mat == sM.mi && r->phase == sPh.n && r->place == sM.m->place)
    {
        if (r->place != GPU_LOOSE) r->needs |= needs;
        if (r->needs == needs || r->place != GPU_LOOSE) return r;
    }
    if (sF->nrun >= GPU_MAX_RUNS) { gGfxDropped++; return NULL; }
    r = &sF->run[sF->nrun++];
    r->first = sF->ni;
    r->count = 0;
    r->mat = sM.mi;
    r->place = sM.m->place;
    r->phase = (uint8_t)sPh.n;
    r->needs = (uint8_t)needs;
    r->z = 2.0f;
    return r;
}

/* ================================================================================================ matrices, lights, vertices */
#define VERTS 128
#define STACK 32
static float32x4_t sModel[STACK][4], sProj[4], sBoth[4], sClip[VERTS];
static int sDepth, sSkipped, sBothDirty, sPerspNow;     /* sSkipped: pushes past the stack's end, for their pops */
static uint32_t sCol[VERTS], sUv[VERTS];
static uint8_t sOut[VERTS];     /* outside the view's planes: 1 right, 2 top, 4 far, 16 left, 32 bottom, 64 behind the near one */
#define BEHIND 64
static uint32_t sTexScale;      /* G_TEXTURE's, s << 16 | t */
typedef struct Lamp { uint8_t col[3], k3, col2[3], k7; union { int8_t dir[3]; int16_t pos[3]; }; uint8_t kE, pad; } Lamp;
static Lamp sLight[10], sLook[2];
static int sLights;             /* the ambient one is in it, the last */

/* a: applied first */
static void mtx_mul(float32x4_t *out, const float32x4_t *a, const float32x4_t *b)
{
    float32x4_t r[4];
    int i;

    for (i = 0; i < 4; i++)
    {
        const float32x2_t l = vget_low_f32(a[i]), h = vget_high_f32(a[i]);

        r[i] = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(vmulq_lane_f32(b[0], l, 0), b[1], l, 1), b[2], h, 0), b[3], h, 1);
    }
    for (i = 0; i < 4; i++) out[i] = r[i];
}

static void mtx_read(float32x4_t *m, uint32_t at)
{
    const uint32_t *p = (const uint32_t *)at;
    int i;

    for (i = 0; i < 4; i++)             /* 16 whole parts, then 16 fractions, two to a word, the first in its upper half */
    {
        const uint16x4_t w = vrev32_u16(vreinterpret_u16_u32(vld1_u32(p + i * 2))), f = vrev32_u16(vreinterpret_u16_u32(vld1_u32(p + 8 + i * 2)));

        m[i] = vcvtq_n_f32_s32(vreinterpretq_s32_u32(vorrq_u32(vshll_n_u16(w, 16), vmovl_u16(f))), 16);
    }
}

static void matrix(uint32_t par, uint32_t at)
{
    float32x4_t m[4];
    const float *between;

    if (!THERE(at)) return;
    between = oot_mtx_between((const void *)at);
    if (between) { int i; for (i = 0; i < 4; i++) m[i] = vld1q_f32(between + i * 4); }
    else mtx_read(m, at);
    sBothDirty = 1;
    if (par & G_MTX_PROJECTION)
    {
        if (par & G_MTX_LOAD) memcpy(sProj, m, sizeof(m));
        else mtx_mul(sProj, m, sProj);
        sPerspNow = vgetq_lane_f32(sProj[3], 3) < 0.5f;
        return;
    }
    if (par & G_MTX_PUSH)
    {
        if (sDepth < STACK - 1) { memcpy(sModel[sDepth + 1], sModel[sDepth], sizeof(m)); sDepth++; }
        else sSkipped++;
    }
    if (par & G_MTX_LOAD) memcpy(sModel[sDepth], m, sizeof(m));
    else mtx_mul(sModel[sDepth], m, sModel[sDepth]);
}

static void pop(uint32_t n)
{
    while (n--)
    {
        if (sSkipped) sSkipped--;
        else if (sDepth) sDepth--;
    }
    sBothDirty = 1;
}

/* a direction of the world, as the model lies: what a normal's product with it is taken with */
static float32x4_t turned(const float *dir)
{
    const float32x4_t *m = sModel[sDepth];
    const float32x4_t d = vld1q_f32(dir);
    float r[4];
    int i;

    for (i = 0; i < 3; i++)
    {
        const float32x4_t p = vmulq_f32(d, m[i]);

        r[i] = vgetq_lane_f32(p, 0) + vgetq_lane_f32(p, 1) + vgetq_lane_f32(p, 2);
    }
    r[3] = 0.0f;
    {
        const float k = r[0] * r[0] + r[1] * r[1] + r[2] * r[2];

        return vmulq_n_f32(vld1q_f32(r), k > 0.0f ? 1.0f / (sqrtf(k) * 127.0f) : 0.0f);
    }
}

static inline float dot3(float32x4_t a, float32x4_t b)
{
    const float32x4_t p = vmulq_f32(a, b);

    return vgetq_lane_f32(p, 0) + vgetq_lane_f32(p, 1) + vgetq_lane_f32(p, 2);
}

/* a light that is somewhere (Majora's Mask): how much of it a vertex gets; numbers as in libultraship, which has them from GLideN64 */
static float lit_from(const Lamp *l, const float *at, float32x4_t nrm)
{
    const float d[4] = { l->pos[0] - at[0], l->pos[1] - at[1], l->pos[2] - at[2], 0 };
    const float sq = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] * 2.0f, dist = floorf(sqrtf(sq));
    const float32x4_t *m = sModel[sDepth];
    const float32x4_t v = vld1q_f32(d);
    float n[4], sum = 0;
    int i;

    if (sq < 1.0f) return 0;
    vst1q_f32(n, nrm);
    for (i = 0; i < 3; i++)
    {
        float k = 4.0f * dot3(v, m[i]) / sq;

        k = k < -1.0f ? -1.0f : k > 1.0f ? 1.0f : k;
        sum += k * n[i];
    }
    if (sum > 1.0f) sum = 1.0f;
    return sum / ((dist * l->k7 * 2.0f + dist * dist * l->kE / 8.0f) / 65535.0f + 1.0f);
}

static void light_up(const Vtx *v, int at, int n)
{
    const int gen = (sGeo & G_TEXTURE_GEN) != 0, linear = (sGeo & G_TEXTURE_GEN_LINEAR) != 0, places = (sGeo & G_LIGHTING_POSITIONAL) != 0;
    const Lamp *amb = &sLight[sLights > 0 ? sLights - 1 : 0];
    const float base[4] = { amb->col[0], amb->col[1], amb->col[2], 0 };
    float32x4_t dir[9], col[9], x = vdupq_n_f32(0), y = x;
    int i, k, nd = 0;

    for (k = 0; k < sLights - 1 && k < 9; k++)
    {
        const float d[4] = { sLight[k].dir[0], sLight[k].dir[1], sLight[k].dir[2], 0 }, c[4] = { sLight[k].col[0], sLight[k].col[1], sLight[k].col[2], 0 };

        dir[k] = turned(d);
        col[k] = vld1q_f32(c);
        nd++;
    }
    if (gen)
    {
        const float ex[4] = { sLook[0].dir[0], sLook[0].dir[1], sLook[0].dir[2], 0 }, ey[4] = { sLook[1].dir[0], sLook[1].dir[1], sLook[1].dir[2], 0 };

        x = turned(ex);
        y = turned(ey);
    }
    for (i = 0; i < n; i++)
    {
        const float32x4_t nrm = vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(vld1_s8((const int8_t *)v[i].n.n)))));
        float32x4_t c = vld1q_f32(base);
        uint16x4_t h;

        for (k = 0; k < nd; k++)
        {
            float d;

            if (places && sLight[k].k3)
            {
                float32x4_t w = vmlaq_n_f32(vmlaq_n_f32(vmlaq_n_f32(sModel[sDepth][3], sModel[sDepth][0], v[i].v.ob[0]), sModel[sDepth][1], v[i].v.ob[1]), sModel[sDepth][2], v[i].v.ob[2]);
                float p[4];

                vst1q_f32(p, w);
                d = lit_from(&sLight[k], p, nrm);
            }
            else d = dot3(nrm, dir[k]);
            if (d > 0.0f) c = vmlaq_n_f32(c, col[k], d);
        }
        h = vqmovn_u32(vcvtq_u32_f32(c));
        sCol[at + i] = (vget_lane_u32(vreinterpret_u32_u8(vqmovn_u16(vcombine_u16(h, h))), 0) & 0xFFFFFFu) | (uint32_t)v[i].v.cn[3] << 24;
        if (gen)
        {
            float a = dot3(nrm, x), b = dot3(nrm, y);

            a = a < -1.0f ? -1.0f : a > 1.0f ? 1.0f : a;
            b = b < -1.0f ? -1.0f : b > 1.0f ? 1.0f : b;
            if (linear) { a = acosf(-a) * 0.15915494f; b = acosf(-b) * 0.15915494f; }
            else { a = a * 0.25f + 0.25f; b = b * 0.25f + 0.25f; }
            sUv[at + i] = ((uint32_t)(a * (float)(sTexScale >> 16)) & 0xFFFF) | (uint32_t)(b * (float)(sTexScale & 0xFFFF)) << 16;
        }
    }
}

static uint32_t sVtxGen[VERTS];         /* the material a slot was written out for (tri); none after a load */

static void vertices(uint32_t from, int n, int at)
{
    static const uint32_t bitsLo[4] = { 1, 2, 4, 0 }, bitsHi[4] = { 16, 32, 64, 0 };
    const Vtx *v = (const Vtx *)from;
    const float seenx[4] = { aspect(), 1.0f, 1.0f, 1.0f };
    const float32x4_t seen = vld1q_f32(seenx);
    int i;
    const uint32x4_t lo = vld1q_u32(bitsLo), hi = vld1q_u32(bitsHi);
    const int32x2_t scale = { (int32_t)(sTexScale >> 16), (int32_t)(sTexScale & 0xFFFF) };
    const int whole = sTexScale == 0xFFFFFFFFu;
    float32x4_t m0, m1, m2, m3;

    if (!THERE(from) || at < 0 || at >= VERTS) return;
    if (at + n > VERTS) n = VERTS - at;
    if (sBothDirty) { mtx_mul(sBoth, sModel[sDepth], sProj); sBothDirty = 0; }
    m0 = sBoth[0]; m1 = sBoth[1]; m2 = sBoth[2]; m3 = sBoth[3];
    for (i = 0; i < n; i++)
    {
        const int16x4_t p = vld1_s16((const int16_t *)&v[i]), tc = vld1_s16((const int16_t *)&v[i] + 4);
        const float32x4_t f = vcvtq_f32_s32(vmovl_s16(p));
        const float32x4_t c = vmlaq_lane_f32(vmlaq_lane_f32(vmlaq_lane_f32(m3, m0, vget_low_f32(f), 0), m1, vget_low_f32(f), 1), m2, vget_high_f32(f), 0);
        const float32x4_t w = vdupq_lane_f32(vget_high_f32(c), 1);
        const float32x4_t e = vmulq_f32(c, seen);
        const uint32x4_t o = vorrq_u32(vandq_u32(vcgtq_f32(e, w), lo), vandq_u32(vcltq_f32(e, vnegq_f32(w)), hi));
        const uint32x2_t o2 = vorr_u32(vget_low_u32(o), vget_high_u32(o));

        sClip[at + i] = c;
        sOut[at + i] = (uint8_t)vget_lane_u32(vorr_u32(o2, vrev64_u32(o2)), 0);
        sVtxGen[at + i] = 0;
        memcpy(&sCol[at + i], v[i].v.cn, 4);
        if (whole) memcpy(&sUv[at + i], v[i].v.tc, 4);
        else
        {
            const int32x2_t uv = vshr_n_s32(vmul_s32(vget_low_s32(vmovl_s16(tc)), scale), 16);

            sUv[at + i] = (uint32_t)(vget_lane_s32(uv, 0) & 0xFFFF) | (uint32_t)vget_lane_s32(uv, 1) << 16;
        }
    }
    if (sGeo & G_LIGHTING) light_up(v, at, n);
}

static Place sAt;
static float32x4_t sAtMul, sAtAdd;      /* the same for all four of a vertex's coordinates */

static void at_set(void)
{
    const float mul[4] = { sAt.ax, sAt.ay, 1.0f, 1.0f }, add[4] = { sAt.bx, sAt.by, 0.0f, 0.0f };

    sAtMul = vld1q_f32(mul);
    sAtAdd = vld1q_f32(add);
}

static inline uint32_t fog_of(float32x4_t c, uint32_t col)
{
    float f;

    if (sM.fog == 2) return col >> 24;
    if (sM.fog == 3) return sM.fogAll;
    f = vgetq_lane_f32(c, 2) / vgetq_lane_f32(c, 3) * sFogMul + sFogOfs;
    return f <= 0.0f ? 0 : f >= 255.0f ? 255 : (uint32_t)f;
}

static inline unsigned vertex_put(float32x4_t c, float u, float v, uint32_t col, uint32_t ofs)
{
    const unsigned n = sF->nv;
    GpuVtx *o = &sF->v[n];
    const float w = vgetq_lane_f32(c, 3);
    float32x4_t p = vmlaq_n_f32(vmulq_f32(c, sAtMul), sAtAdd, w);

    if (sM.far) p = vsetq_lane_f32(w * 0.9999998f, p, 2);
    else if (sM.flat) p = vsetq_lane_f32(0.0f, p, 2);
    else if (sM.primz) p = vsetq_lane_f32(w * sPrimZ, p, 2);
    vst1q_f32(&o->x, p);
    o->u = u;
    o->v = v;
    o->col = col;
    o->ofs = ofs;
    if (LIKELY(n < GPU_MAX_VERTS - 1)) sF->nv = n + 1;
    else gGfxDropped++;
    return n;
}

/* so much of the fog's colour (0..255) on a vertex */
static inline void fogged(uint32_t *col, uint32_t *ofs, uint32_t f)
{
    if (!sM.bake) { *ofs = (*ofs & 0xFFFFFFu) | f << 24; return; }
    if (f)
    {
        /* what a white texel gives and what a black one does, both that much on their way to the fog: the texel goes between them as before */
        const uint8x8_t c = vreinterpret_u8_u32(vset_lane_u32(*ofs, vdup_n_u32(*col), 1)), g = vdup_n_u8((uint8_t)f);
        const uint16x8_t m = vmlal_u8(vmull_u8(c, vmvn_u8(g)), vreinterpret_u8_u32(vdup_n_u32(sM.fogCol)), g);
        const uint32x2_t r = vreinterpret_u32_u8(vrshrn_n_u16(vrsraq_n_u16(m, m, 8), 8));

        *col = (*col & 0xFF000000u) | (vget_lane_u32(r, 0) & 0xFFFFFFu);
        if (sM.m->stage && !sM.m->texa) *ofs = (*ofs & 0xFF000000u) | (vget_lane_u32(r, 1) & 0xFFFFFFu);
    }
}

/* a vertex colour through the combiner */
static inline void shade(uint32_t in, uint32_t *col, uint32_t *ofs)
{
    const Comb *c = sM.comb;

    *ofs = 0;
    if (c->stage == GPU_X_LIT) { *col = sM.fog == 1 || sM.fog == 2 ? in | 0xFF000000u : in; return; }
    if (c->pass) *col = sM.fog == 1 || sM.fog == 2 ? in | 0xFF000000u : in;
    else if (c->constant) *col = c->col;
    else
    {
        const uint16x8_t b = vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(in)));
        const float32x4_t s = vmulq_n_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(b))), 1.0f / 255.0f);
        const float32x4_t a = vdupq_lane_f32(vget_high_f32(s), 1);

        *col = to_bytes(vmlaq_f32(vmlaq_f32(c->c0[0], c->c2[0], a), s, vmlaq_f32(c->c1[0], c->c3[0], a)));
        if (!c->black && sM.m->stage)
            *ofs = to_bytes(vmlaq_f32(vmlaq_f32(c->c0[1], c->c2[1], a), s, vmlaq_f32(c->c1[1], c->c3[1], a))) & 0xFFFFFFu;
    }
    if (c->stage == GPU_X_VMIX) *ofs |= in & 0xFF000000u;
}

/* ================================================================================================ triangles */
typedef struct Cut { float32x4_t c; float u, v; float32x4_t col, ofs; uint32_t raw; } Cut;

static inline float32x4_t from_bytes(uint32_t v) { return vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(v)))))); }

/* a triangle that reaches behind the near plane (z = -w, and w = 1 for what has none): its part in front */
static void triangle_cut(const Cut *t)
{
    Cut p[2][8];
    int n = 3, at = 0, plane, i;
    unsigned id[8], needs = 0;
    uint32_t col[8], ofs[8];
    GpuRun *r;

    gGfxCut++;
    p[0][0] = t[0]; p[0][1] = t[1]; p[0][2] = t[2];
    for (plane = 0; plane < 2; plane++)
    {
        const Cut *a = p[at];
        Cut *o = p[at ^ 1];
        int m = 0;

        for (i = 0; i < n; i++)
        {
            const Cut *x = &a[i], *y = &a[(i + 1) % n];
            const float dx = plane ? vgetq_lane_f32(x->c, 3) - 1.0f : vgetq_lane_f32(x->c, 2) + vgetq_lane_f32(x->c, 3);
            const float dy = plane ? vgetq_lane_f32(y->c, 3) - 1.0f : vgetq_lane_f32(y->c, 2) + vgetq_lane_f32(y->c, 3);

            if (dx >= 0.0f) o[m++] = *x;
            if ((dx >= 0.0f) != (dy >= 0.0f))
            {
                const float k = dx / (dx - dy);

                o[m].c = vmlaq_n_f32(x->c, vsubq_f32(y->c, x->c), k);
                o[m].u = x->u + (y->u - x->u) * k;
                o[m].v = x->v + (y->v - x->v) * k;
                o[m].col = vmlaq_n_f32(x->col, vsubq_f32(y->col, x->col), k);
                o[m].ofs = vmlaq_n_f32(x->ofs, vsubq_f32(y->ofs, x->ofs), k);
                o[m].raw = x->raw;
                m++;
            }
        }
        if (m < 3) return;
        n = m;
        at ^= 1;
    }
    for (i = 0; i < n; i++)
    {
        const Cut *x = &p[at][i];

        col[i] = to_bytes(vmulq_n_f32(x->col, 1.0f / 255.0f));
        ofs[i] = to_bytes(vmulq_n_f32(x->ofs, 1.0f / 255.0f)) & 0xFFFFFFu;
        if (sM.fog) fogged(&col[i], &ofs[i], fog_of(x->c, x->raw));
        needs |= needs_of(col[i], ofs[i]);
    }
    if (sF->ni + 3 * 8 > GPU_MAX_IDX || sF->nv + 8 > GPU_MAX_VERTS || (r = run_get(needs)) == NULL) { gGfxDropped++; return; }
    for (i = 0; i < n; i++) id[i] = vertex_put(p[at][i].c, p[at][i].u, p[at][i].v, col[i], ofs[i]);
    for (i = 2; i < n; i++)
    {
        uint16_t *o = &sF->idx[sF->ni];

        o[0] = (uint16_t)id[0]; o[1] = (uint16_t)id[i - 1]; o[2] = (uint16_t)id[i];
        sF->ni += 3;
        r->count += 3;
    }
    r->z = -1.0f;                       /* it reaches the camera */
}

/* one triangle of the slots a, b, c */
static void tri(unsigned a, unsigned b, unsigned c)
{
    static uint32_t col[VERTS], ofs[VERTS];
    static uint16_t id[VERTS];
    static uint8_t need[VERTS];
    const unsigned v[3] = { a &= VERTS - 1, b &= VERTS - 1, c &= VERTS - 1 };
    const unsigned any = sOut[a] | sOut[b] | sOut[c];
    unsigned k, needs;
    uint16_t *o;
    GpuRun *r;

    gGfxTris++;
    if (sOut[a] & sOut[b] & sOut[c]) { gGfxOff++; return; }
    if (sGeo & G_CULL_BOTH)
    {
        const float *p = (const float *)&sClip[a], *q = (const float *)&sClip[b], *s = (const float *)&sClip[c];
        float d = p[0] * (q[1] * s[3] - s[1] * q[3]) - p[1] * (q[0] * s[3] - s[0] * q[3]) + p[3] * (q[0] * s[1] - s[0] * q[1]);

        if ((sVpSx < 0.0f) != (sVpSy < 0.0f)) d = -d;
        if (sGeoX & G_EX_INVERT_CULLING) d = -d;
        if (((sGeo & G_CULL_BACK) && d <= 0.0f) || ((sGeo & G_CULL_FRONT) && d >= 0.0f)) { gGfxAway++; return; }
    }
    if (sDirty || sM.persp != sPerspNow || sM.gen != sTexGen)
    {
        material(sPerspNow, 0, sTexTile);
        view_place(&sAt);
        at_set();
    }
    if (sM.m == NULL) return;
    for (k = 0; k < 3; k++)
    {
        const unsigned x = v[k];

        if (sVtxGen[x] != sMade)
        {
            sVtxGen[x] = sMade;
            id[x] = 0xFFFF;
            shade(sCol[x], &col[x], &ofs[x]);
            if (sM.fog && !(sOut[x] & BEHIND)) fogged(&col[x], &ofs[x], fog_of(sClip[x], sCol[x]));
            need[x] = (uint8_t)needs_of(col[x], ofs[x]);
        }
    }
    if (UNLIKELY(any & BEHIND))
    {
        Cut z[3];

        for (k = 0; k < 3; k++)
        {
            z[k].c = sClip[v[k]];
            z[k].u = (float)(int16_t)sUv[v[k]] * sM.iu + sM.u0;
            z[k].v = (float)((int32_t)sUv[v[k]] >> 16) * sM.iv + sM.v0;
            z[k].col = from_bytes(col[v[k]]);
            z[k].ofs = from_bytes(ofs[v[k]]);
            z[k].raw = sCol[v[k]];
        }
        triangle_cut(z);
        return;
    }
    if (sM.m->list == GPU_BLENDED && !sM.m->write && sM.m->stage != GPU_X_LIT && !(col[a] >> 24 | col[b] >> 24 | col[c] >> 24)) { gGfxOff++; return; }  /* nothing of it is seen */
    needs = need[a] | need[b] | need[c];
    if (UNLIKELY(sF->ni + 3 > GPU_MAX_IDX) || (r = run_get(needs)) == NULL) { gGfxDropped++; return; }
    o = &sF->idx[sF->ni];
    for (k = 0; k < 3; k++)
    {
        const unsigned x = v[k];

        if (id[x] == 0xFFFF)
            id[x] = (uint16_t)vertex_put(sClip[x], (float)(int16_t)sUv[x] * sM.iu + sM.u0, (float)((int32_t)sUv[x] >> 16) * sM.iv + sM.v0, col[x], ofs[x]);
        o[k] = id[x];
    }
    if (r->count == 0) { const GpuVtx *z = &sF->v[o[0]]; r->z = z->z / z->w; }
    sF->ni += 3;
    r->count += 3;
}

/* ================================================================================================ rectangles */
static uint32_t sCimg, sZimg;

static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, int flip, int tile)
{
    GpuRun *r;
    uint16_t *o;
    uint32_t col, ofs;
    unsigned n;
    const int fill = (sModeH & (3 << G_MDSFT_CYCLETYPE)) == G_CYC_FILL;
    Place at;

    pixel_place(&at);
    if (x1 <= x0 || y1 <= y0 || x1 * at.ax + at.bx <= -1.0f || x0 * at.ax + at.bx >= 1.0f || y0 >= into_h() || y1 <= 0.0f) return;
    if (tile < 0 && sF->nrun == 0 && sF->ni == 0 && sInto == 0)
    {
        /* the background, before anything else, over all of the screen: what the picture is cleared to, not a layer of pixels */
        const Comb *c = comb_of((sModeH & (3 << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE, 0, 1);
        const uint32_t v = fill ? sFillCol | 0xFF000000u : c->col;
        int16_t sc[4];
        int k;

        if (x0 * at.ax + at.bx <= -0.99f && x1 * at.ax + at.bx >= 0.99f && y0 <= 0.0f && y1 >= SCREEN_H240 - 1.0f && scissor(1, sc) && sc[2] >= sW - 4 && sc[3] >= sH - 4 &&
            (fill || (c->constant && c->stage == GPU_X_NONE && v >> 24 == 255)))
        {
            for (k = 0; k < 3; k++) sF->bg[k] = (float)(v >> (8 * k) & 255) / 255.0f;
            return;
        }
    }
    sSpan[0] = u0; sSpan[1] = u1; sSpan[2] = v0; sSpan[3] = v1;
    {
        /* a fill is the fill colour, whatever the combiner says */
        const uint32_t c0 = sCc0, c1 = sCc1;

        if (fill) { sCc0 = GCCc0w0(15, 31, 7, 7); sCc1 = GCCc0w1(15, G_CCMUX_SHADE, 7, G_ACMUX_SHADE); }
        material(0, 1, tile < 0 ? 0 : tile);
        sCc0 = c0;
        sCc1 = c1;
    }
    sDirty = 1;                         /* (triangles make their own again) */
    if (sM.m == NULL) return;
    shade(tile < 0 ? sFillCol | 0xFF000000u : 0xFFFFFFFFu, &col, &ofs);                     /* (a rectangle has no vertices' colour) */
    if (sM.m->list == GPU_BLENDED && sM.m->stage != GPU_X_LIT && col >> 24 == 0) return;     /* nothing of it is seen */
    if (sF->ni + 6 > GPU_MAX_IDX || sF->nv + 4 > GPU_MAX_VERTS || (r = run_get(needs_of(col, ofs))) == NULL) { gGfxDropped++; return; }
    sAt = at;
    at_set();
    {
        const float a[4] = { x0, y0, 0, 1 }, b[4] = { x1, y0, 0, 1 }, c[4] = { x0, y1, 0, 1 }, d[4] = { x1, y1, 0, 1 };

        u0 = u0 * 32.0f * sM.iu + sM.u0; u1 = u1 * 32.0f * sM.iu + sM.u0;
        v0 = v0 * 32.0f * sM.iv + sM.v0; v1 = v1 * 32.0f * sM.iv + sM.v0;
        n = vertex_put(vld1q_f32(a), u0, v0, col, ofs);
        if (flip) { vertex_put(vld1q_f32(b), u0, v1, col, ofs); vertex_put(vld1q_f32(c), u1, v0, col, ofs); }
        else { vertex_put(vld1q_f32(b), u1, v0, col, ofs); vertex_put(vld1q_f32(c), u0, v1, col, ofs); }
        vertex_put(vld1q_f32(d), u1, v1, col, ofs);
    }
    o = &sF->idx[sF->ni];
    o[0] = (uint16_t)n; o[1] = (uint16_t)(n + 1); o[2] = (uint16_t)(n + 2); o[3] = (uint16_t)(n + 1); o[4] = (uint16_t)(n + 2); o[5] = (uint16_t)(n + 3);
    sF->ni += 6;
    r->count += 6;
}

/* a rectangle of a texture, the corners in pixels; s, t in 1/32 texels, ds, dt in 1/1024 texels a pixel */
static void texrect(float x0, float y0, float x1, float y1, int tile, float s0, float t0, float ds, float dt, int flip)
{
    const uint32_t c0 = sCc0, c1 = sCc1;
    float s1, t1;

    s0 *= 1.0f / 32.0f; t0 *= 1.0f / 32.0f; ds *= 1.0f / 1024.0f; dt *= 1.0f / 1024.0f;
    if ((sModeH & (3 << G_MDSFT_CYCLETYPE)) == G_CYC_COPY)
    {
        x1 += 1.0f; y1 += 1.0f;         /* (its last corner is in it) */
        ds *= 0.25f;                    /* four texels a step */
        sCc0 = GCCc0w0(15, 31, 7, 7);   /* the texel as it is */
        sCc1 = GCCc0w1(15, G_CCMUX_TEXEL0, 7, G_ACMUX_TEXEL0);
    }
    if (flip) { s1 = s0 + (y1 - y0) * ds; t1 = t0 + (x1 - x0) * dt; }
    else { s1 = s0 + (x1 - x0) * ds; t1 = t0 + (y1 - y0) * dt; }
    quad(x0, y0, x1, y1, s0, t0, s1, t1, flip, tile);
    sCc0 = c0;
    sCc1 = c1;
}

/* six corners of a rectangle of the screen, x and y from the top in real pixels, at the very back: the depth buffer is wiped there */
static void depth_wipe(float x0, float y0, float x1, float y1)
{
    static const Comb plain = { .pass = 1, .black = 1 };
    GpuMat w;
    GpuRun *r;
    uint16_t *o;
    unsigned n;
    int k;
    Place at;

    pixel_place(&at);
    memset(&w, 0, sizeof(w));
    w.into = (uint8_t)sInto;
    if (!scissor(1, w.sc) || sF->ni + 6 > GPU_MAX_IDX || sF->nv + 4 > GPU_MAX_VERTS) return;
    phase_next();
    w.write = w.hide = 1;
    w.list = GPU_BLENDED;
    w.place = GPU_ORDER;
    sPh.order = sPh.blocked = 1;
    sM.comb = &plain;
    sM.far = sM.flat = sM.primz = 0;
    sDirty = 1;
    if ((sM.m = mat_use(&w, &sM.mi)) == NULL || (r = run_get(0)) == NULL) return;
    n = sF->nv;
    for (k = 0; k < 4; k++)
    {
        GpuVtx *v = &sF->v[sF->nv++];

        v->x = (k & 1 ? x1 : x0) * at.ax + at.bx;
        v->y = (k >> 1 ? y1 : y0) * at.ay + at.by;
        v->z = v->w = 1.0f;
        v->u = v->v = 0.0f;
        v->col = 0xFFFFFFFFu;
        v->ofs = 0;
    }
    o = &sF->idx[sF->ni];
    o[0] = (uint16_t)n; o[1] = (uint16_t)(n + 1); o[2] = (uint16_t)(n + 2); o[3] = (uint16_t)(n + 1); o[4] = (uint16_t)(n + 2); o[5] = (uint16_t)(n + 3);
    sF->ni += 6;
    r->count += 6;
}

static void fillrect(float x0, float y0, float x1, float y1)
{
    const uint32_t cycle = sModeH & (3 << G_MDSFT_CYCLETYPE);

    if (sCimg == sZimg)                 /* the depth buffer: all of it is cleared with the picture */
    {
        if (x0 <= 0.0f && y0 <= 0.0f && x1 >= SCREEN_W320 - 1.0f && y1 >= SCREEN_H240 - 1.0f) return;
        depth_wipe(x0, y0, x1 + 1.0f, y1 + 1.0f);
        return;
    }
    if (x0 == 0.0f && y0 == 0.0f && x1 == SCREEN_W320 - 1.0f && y1 == SCREEN_H240 - 1.0f) { x0 = -256.0f; x1 = 512.0f; y0 = -10.0f; y1 = 250.0f; }      /* (to a wide screen's edges) */
    if (cycle == G_CYC_FILL || cycle == G_CYC_COPY) { x1 += 1.0f; y1 += 1.0f; }     /* (its last corner is in it) */
    quad(x0, y0, x1, y1, 0, 0, 0, 0, 0, -1);
}

/* something for the drawing side to do between triangles */
static void op(int what, int fb, void *to)
{
    GpuMat w;
    GpuRun *r;

    phase_next();
    memset(&w, 0, sizeof(w));
    w.op = (uint8_t)what;
    w.into = (uint8_t)fb;
    w.place = GPU_ORDER;
    w.sc[0] = (int16_t)sFb[fb].realW; w.sc[1] = (int16_t)sFb[fb].realH;
    w.cc0 = (uint32_t)to;
    if ((sM.m = mat_use(&w, &sM.mi)) == NULL || (r = run_get(0)) == NULL) return;
    r->count = 0;
    phase_next();
    sDirty = 1;
}

/* ================================================================================================ the list */
static inline uint32_t rgba(uint32_t w) { return __builtin_bswap32(w); }
#define SLOT(w, at) (((w) >> (at) & 255) >> 1)
#define FLOAT(x) ({ union { uint32_t w; float f; } u_; u_.w = (uint32_t)(x); u_.f; })
#define WIDE24(x) ((float)((int32_t)((x) << 8) >> 8) * 0.25f)

static void image(uint32_t w0, const OotTex *t, uint32_t at)
{
    memset(&sTimg, 0, sizeof(sTimg));
    sTimg.siz = w0 >> 19 & 3;
    sTimg.width = (uint16_t)((w0 & 0xFFF) + 1);
    sTimg.hb = sTimg.vp = 1.0f;
    sTexFb = 0;
    if (t)
    {
        sTimg.addr = (uint32_t)t->data; sTimg.size = t->size; sTimg.raw = t->raw && t->type != 3 && t->type != 4;
        sTimg.rw = t->w; sTimg.rh = t->h; sTimg.hb = t->hbyte; sTimg.vp = t->vpix;
    }
    else sTimg.addr = at;
}

static Load *load_slot(unsigned tmem)
{
    if (sLoad[(sLoadAt - 1) & 7].tmem == tmem) sLoadAt--;       /* over the last one */
    memset(&sLoad[sLoadAt & 7], 0, sizeof(Load));
    sLoad[sLoadAt & 7].tmem = (uint16_t)tmem;
    sLoad[sLoadAt & 7].img = sTimg;
    sLoad[sLoadAt & 7].addr = sTimg.addr;
    sLoad[sLoadAt & 7].fixed = sTimg.size != 0;
    sLoad[sLoadAt & 7].end = sTimg.size ? sTimg.addr + sTimg.size : 0;
    sTexFb = 0;
    sDirty = 1;
    return &sLoad[sLoadAt++ & 7];
}

static void load_block(int tile, uint32_t texels)
{
    Load *l = load_slot(sTile[tile].tmem);

    l->bytes = texels << sTimg.siz >> 1;
}

static void load_tile(uint32_t w0, uint32_t w1)
{
    Tile *t = &sTile[w1 >> 24 & 7];
    const uint32_t s = w0 >> 14 & 0x3FF, r = w0 >> 2 & 0x3FF;
    Load *l = load_slot(t->tmem);

    l->stride = (uint32_t)sTimg.width << sTimg.siz >> 1;
    l->img.siz = sTimg.siz;
    if (sTimg.raw) { l->ox = (uint16_t)s; l->oy = (uint16_t)r; l->addr += r * 64 + s; }        /* (only to tell them apart) */
    else l->addr += r * l->stride + (s << sTimg.siz >> 1);
    t->uls = w0 >> 12 & 0xFFF; t->ult = w0 & 0xFFF; t->lrs = w1 >> 12 & 0xFFF; t->lrt = w1 & 0xFFF;
}

static void load_tlut(uint32_t w1)
{
    const unsigned first = ((unsigned)sTile[w1 >> 24 & 7].tmem - 256u) >> 4, n = ((w1 >> 14 & 0x3FF) + 1 + 15) >> 4;
    unsigned i;

    for (i = 0; i < n && first + i < 16; i++)
    {
        sTlut[first + i].at = sTimg.addr + i * 32;
        sTlut[first + i].end = sTimg.size ? sTimg.addr + sTimg.size : 0;
    }
    sDirty = 1;
}

/* a picture for the background (S2DEX) */
static void background(const uObjBg *bg, int copy)
{
    const float w = bg->b.imageW * 0.25f, h = bg->b.imageH * 0.25f, x = bg->b.frameX * 0.25f, y = bg->b.frameY * 0.25f;
    const float fw = copy ? w : bg->b.frameW * 0.25f, fh = copy ? h : bg->b.frameH * 0.25f;
    float s0 = bg->b.imageX * (1.0f / 32.0f), s1 = s0 + fw, t0 = bg->b.imageY * (1.0f / 32.0f);
    const char *p = (const char *)bg->b.imagePtr;
    const OotTex *t = is_name(p) ? tex_named(p) : NULL;
    const uint32_t c0 = sCc0, c1 = sCc1;
    const Tile was = sTile[0];
    Load *l;

    if (t == NULL && (!THERE((uint32_t)p) || is_name(p))) return;
    if (bg->b.imageFlip & 1) { s0 = w - s0; s1 = s0 - fw; }
    image((uint32_t)bg->b.imageSiz << 19, t, (uint32_t)p);
    l = load_slot(0);
    l->bytes = (uint32_t)(w * h) << bg->b.imageSiz >> 1;
    memset(&sTile[0], 0, sizeof(sTile[0]));
    sTile[0].fmt = bg->b.imageFmt; sTile[0].siz = bg->b.imageSiz; sTile[0].pal = (uint8_t)bg->b.imagePal;
    sTile[0].line = (uint16_t)((((int)w << bg->b.imageSiz >> 1) + 7) >> 3);
    if (bg->b.imageSiz == G_IM_SIZ_32b) sTile[0].line /= 2;
    sTile[0].lrs = bg->b.imageW - 4.0f; sTile[0].lrt = bg->b.imageH - 4.0f;
    if (copy)
    {
        sCc0 = GCCc0w0(15, 31, 7, 7);
        sCc1 = GCCc0w1(15, G_CCMUX_TEXEL0, 7, G_ACMUX_TEXEL0);
    }
    quad(x, y, x + fw, y + fh, s0, t0, s1, t0 + fh, 0, 0);
    sCc0 = c0;
    sCc1 = c1;
    sTile[0] = was;
}

static int sS2dex, sMarker;
static float sBetween;                  /* 0 the last tick, 1 this one */
static int sIndex, sIndexWant;          /* which of a tick's pictures this is; the one the next commands of their own are for */

static void run_list(const Gfx *g, int depth)
{
    if (!THERE((uint32_t)g) || depth > 40) return;
    for (;; g++)
    {
        const uint32_t w0 = g->words.w0, w1 = g->words.w1;

        sAtGfx = g;
        switch (w0 >> 24)
        {
            case G_VTX: if (!sS2dex) { const int n = w0 >> 12 & 255; vertices(seg(w1), n, (int)(w0 >> 1 & 127) - n); } break;
            case 0x48: { const int n = w0 >> 12 & 255; vertices(seg(w1), n, (int)(w0 >> 1 & 127) - n); break; }
            case 0x32:                  /* vertices of an archive: how far into them, or where they are */
            {
                const uint64_t hash = (uint64_t)g[1].words.w0 << 32 | g[1].words.w1;
                const int n = w0 >> 12 & 255;
                const char *v = w1 > 0xFFFFF ? (const char *)w1 : (const char *)data_hashed(hash);

                if (v && w1 <= 0xFFFFF) v += w1;
                vertices((uint32_t)v, n, (int)(w0 >> 1 & 127) - n);
                g++;
                break;
            }
            case 0x24:
            {
                const char *v = THERE(w1) ? (const char *)oot_data_named((const char *)w1) : NULL;

                if (v) vertices((uint32_t)(v + (g[1].words.w1 & 0xFFFF) * sizeof(Vtx)), (int)g[1].words.w0, (int)(g[1].words.w1 >> 16));
                g++;
                break;
            }
            case (u8)G_MODIFYVTX:
                if (!sS2dex && (w0 >> 16 & 255) == G_MWO_POINT_ST && (w0 >> 1 & 0x7FFF) < VERTS)
                {
                    sUv[w0 >> 1 & 0x7FFF] = w1 >> 16 | w1 << 16;
                    sVtxGen[w0 >> 1 & 0x7FFF] = 0;
                }
                break;
            case (u8)G_TRI1: case 0x49: tri(SLOT(w0, 16), SLOT(w0, 8), SLOT(w0, 0)); break;
            case (u8)G_TRI2: case (u8)G_QUAD: tri(SLOT(w0, 16), SLOT(w0, 8), SLOT(w0, 0)); tri(SLOT(w1, 16), SLOT(w1, 8), SLOT(w1, 0)); break;
            case 0x26: tri(w0 & 0xFF, w1 >> 16 & 0xFF, w1 & 0xFF); break;
            case (u8)G_MTX: matrix((w0 & 255) ^ G_MTX_PUSH, seg(w1)); break;
            case 0x36: matrix((w0 & 255) ^ G_MTX_PUSH, (uint32_t)data_hashed((uint64_t)g[1].words.w0 << 32 | g[1].words.w1)); g++; break;
            case 0x29: if (THERE(w1)) matrix((w0 & 255) ^ G_MTX_PUSH, (uint32_t)oot_data_named((const char *)w1)); break;
            case (u8)G_POPMTX: pop(w1 / 64); break;
            case (u8)G_TEXTURE:
                sTexScale = w1;
                if (sTexTile != (int)(w0 >> 8 & 7)) { sTexTile = (int)(w0 >> 8 & 7); sDirty = 1; }
                break;
            case (u8)G_MOVEWORD:
                switch (w0 >> 16 & 255)
                {
                    case G_MW_NUMLIGHT: sLights = (int)(w1 / 24) + 1; if (sLights > 10) sLights = 10; break;
                    case G_MW_FOG: sFogMul = (int16_t)(w1 >> 16); sFogOfs = (int16_t)w1; sDirty = 1; break;
                    case G_MW_SEGMENT: sSegment[(w0 & 0xFFFF) / 4 & 255] = w1; break;
                    case G_MW_SEGMENT_INTERP: if ((int)((w0 & 0xFFFF) / 16) == sIndex) sSegment[(w0 & 0xFFFF) % 16] = w1; break;
                }
                break;
            case (u8)G_MOVEMEM:
            case 0x42:
            {
                const int own = w0 >> 24 == (u8)G_MOVEMEM;
                const unsigned what = own ? w0 & 255 : w1 >> 24, ofs = own ? (w0 >> 8 & 255) * 8 : (w1 >> 16 & 255) * 8;
                const uint32_t at = own ? seg(w1) : (uint32_t)data_hashed((uint64_t)g[1].words.w0 << 32 | g[1].words.w1);

                if (!own) g++;
                if (!THERE(at)) break;
                if (what == G_MV_VIEWPORT)
                {
                    const Vp *vp = (const Vp *)at;
                    float w, h;

                    sVpSx = vp->vp.vscale[0] / 4.0f; sVpSy = vp->vp.vscale[1] / 4.0f;
                    sVpTx = vp->vp.vtrans[0] / 4.0f; sVpTy = vp->vp.vtrans[1] / 4.0f;
                    w = fabsf(sVpSx);
                    h = fabsf(sVpSy);
                    sVpClip[0] = sVpTx - w; sVpClip[2] = sVpTx + w; sVpClip[1] = sVpTy - h; sVpClip[3] = sVpTy + h;
                    sDirty = 1;
                }
                else if (what == G_MV_LIGHT)
                {
                    const int n = (int)(ofs / 24) - 2;

                    if (n >= 0 && n < 10) memcpy(&sLight[n], (const void *)at, 16);
                    else if (n < 0) memcpy(&sLook[n + 2], (const void *)at, 12);
                }
                break;
            }
            case (u8)G_DL:
            case 0x3d:
            {
                uint32_t to = w1;

                if (w0 >> 24 == 0x3d) to = (w1 & 0xFF000000u) | ((w1 & 0xFFFFFF) * sizeof(Gfx) + 1);
                if ((w0 >> 16 & 1) == G_DL_NOPUSH)
                {
                    g = (const Gfx *)seg(to);
                    if (!THERE((uint32_t)g)) return;
                    g--;
                }
                else run_list((const Gfx *)seg(to), depth + 1);
                break;
            }
            case 0x31: run_list(data_hashed((uint64_t)g[1].words.w0 << 32 | g[1].words.w1), depth + 1); g++; break;
            case 0x27:
            {
                const Gfx *to = THERE(w1) ? oot_data_named((const char *)w1) : NULL;

                if (w0 >> 16 & 1) { if (to == NULL) return; g = to - 1; }
                else run_list(to, depth + 1);
                break;
            }
            case 0x35:                  /* only if that vertex is near enough */
            {
                const unsigned x = w0 & 0xFFF;

                if (x < VERTS && (vgetq_lane_f32(sClip[x], 2) <= (float)w1 || (sGeoX & G_EX_ALWAYS_EXECUTE_BRANCH)))
                {
                    const Gfx *to = data_hashed((uint64_t)g[1].words.w0 << 32 | g[1].words.w1);

                    if (to) { g = to - 1; break; }
                }
                g++;
                break;
            }
            case 0x33: sMarker = 1; g++; break;
            case (u8)G_LOAD_UCODE: sS2dex = (w0 & 0xFFFFFF) == 5; if (!sS2dex) sFogMul = sFogOfs = 0; break;
            case 0x09: background((const uObjBg *)w1, 0); break;
            case 0x0a: if (!sMarker) background((const uObjBg *)w1, 1); break;

            case (u8)G_SETTIMG:
            {
                const uint32_t at = seg(w1);

                if (!THERE(at)) break;
                if (is_name((const char *)at))
                {
                    const OotTex *t = tex_named((const char *)at);

                    if (t) image(w0, t, 0);
                }
                else image(w0, NULL, at);
                break;
            }
            case 0x20:
            {
                const OotTex *t = tex_hashed((uint64_t)g[1].words.w0 << 32 | g[1].words.w1);

                if (t) image(w0, t, 0);
                g++;
                break;
            }
            case 0x25: if (THERE(w1)) { const OotTex *t = tex_named((const char *)w1); if (t) image(w0, t, 0); } break;
            case 0x23: sTexFb = w1 < (uint32_t)sFbN ? (int)w1 : 0; sDirty = 1; break;
            case 0x34: if (w1 == 0) { int i; for (i = 0; i < sTexN; i++) sTex[i].stale = 1; sDirty = 1; } else gfx_wrote((const void *)w1); break;
            case 0x3f: if (is_name((const char *)w1)) gfx_blended((const char *)w1, (const uint8_t *)g[1].words.w0, (const uint8_t *)g[1].words.w1); g++; sDirty = 1; break;
            case (u8)G_SETCIMG: sCimg = seg(w1); break;
            case (u8)G_SETZIMG: sZimg = seg(w1); break;
            case 0x21: sInto = w1 < (uint32_t)sFbN ? (int)w1 : 0; if (sInto) op(GPU_OP_BEGIN, sInto, NULL); else phase_next(); sDirty = 1; break;
            case 0x22: sInto = 0; phase_next(); sDirty = 1; break;
            case 0x3b:
            {
                uint8_t *done = (uint8_t *)w1;
                const int to = w0 >> 11 & 0x7FF;

                if ((w0 >> 22 & 1) && done && *done) break;
                if (to > 0 && to < sFbN) op(GPU_OP_COPY, to, NULL);
                if (done) *done = 1;
                break;
            }
            case 0x3e: if ((w0 & 255) < (uint32_t)sFbN) op(GPU_OP_READ, (int)(w0 & 255), (void *)w1); g++; break;
            case (u8)G_SETTILE:
            {
                Tile n = sTile[w1 >> 24 & 7];

                n.fmt = w0 >> 21 & 7; n.siz = w0 >> 19 & 3; n.line = w0 >> 9 & 0x1FF; n.tmem = w0 & 0x1FF;
                n.pal = w1 >> 20 & 15; n.ct = w1 >> 18 & 3; n.mt = w1 >> 14 & 15; n.st = w1 >> 10 & 15;
                n.cs = w1 >> 8 & 3; n.ms = w1 >> 4 & 15; n.ss = w1 & 15;
                if (memcmp(&n, &sTile[w1 >> 24 & 7], sizeof(n)) != 0) { sTile[w1 >> 24 & 7] = n; sDirty = 1; }
                break;
            }
            case (u8)G_SETTILESIZE:
            {
                Tile *t = &sTile[w1 >> 24 & 7];
                const float a = w0 >> 12 & 0xFFF, b = w0 & 0xFFF, c = w1 >> 12 & 0xFFF, d = w1 & 0xFFF;

                if (t->uls != a || t->ult != b || t->lrs != c || t->lrt != d) { t->uls = a; t->ult = b; t->lrs = c; t->lrt = d; sDirty = 1; }
                break;
            }
            case 0x45:
                if (sIndex == sIndexWant)
                {
                    Tile *t = &sTile[w1 >> 24 & 7];

                    t->uls = FLOAT(g[1].words.w0); t->ult = FLOAT(g[1].words.w1); t->lrs = FLOAT(g[2].words.w0); t->lrt = FLOAT(g[2].words.w1);
                    sDirty = 1;
                }
                g += 2;
                break;
            case 0x46: sIndexWant = (int)w1; break;
            case 0x4a:                  /* one that slides from one tick to the next */
            {
                Tile *t = &sTile[w1 >> 24 & 7];
                float c[8];
                int i;

                for (i = 0; i < 8; i++) c[i] = i & 1 ? FLOAT(g[1 + i / 2].words.w1) : FLOAT(g[1 + i / 2].words.w0);
                t->uls = c[0] + sBetween * (c[4] - c[0]); t->ult = c[1] + sBetween * (c[5] - c[1]);
                t->lrs = c[2] + sBetween * (c[6] - c[2]); t->lrt = c[3] + sBetween * (c[7] - c[3]);
                g += 4;
                sDirty = 1;
                break;
            }
            case (u8)G_LOADBLOCK: load_block(w1 >> 24 & 7, (w1 >> 12 & 0xFFF) + 1); break;
            case 0x47: load_block(w0 & 7, w1 + 1); g++; break;
            case (u8)G_LOADTILE: load_tile(w0, w1); break;
            case (u8)G_LOADTLUT: load_tlut(w1); break;
            case (u8)G_TEXRECT:
            case (u8)G_TEXRECTFLIP:
                texrect((w1 >> 12 & 0xFFF) * 0.25f, (w1 & 0xFFF) * 0.25f, (w0 >> 12 & 0xFFF) * 0.25f, (w0 & 0xFFF) * 0.25f, w1 >> 24 & 7,
                        (int16_t)(g[1].words.w1 >> 16), (int16_t)g[1].words.w1, (int16_t)(g[2].words.w1 >> 16), (int16_t)g[2].words.w1, w0 >> 24 == (u8)G_TEXRECTFLIP);
                g += 2;
                break;
            case 0x37:
                texrect(WIDE24(g[1].words.w0), WIDE24(g[1].words.w1), WIDE24(w0), WIDE24(w1), w1 >> 24 & 7,
                        (int16_t)(g[2].words.w0 >> 16), (int16_t)g[2].words.w0, (int16_t)(g[2].words.w1 >> 16), (int16_t)g[2].words.w1, 0);
                g += 2;
                break;
            case 0x3c:                  /* a whole picture (a frame buffer's) */
            {
                const int tile = w0 & 7;
                const float iw = (float)(w1 >> 16), ih = (float)(w1 & 0xFFFF);
                const uint32_t a0 = g[1].words.w0, a1 = g[1].words.w1, b0 = g[2].words.w0, b1 = g[2].words.w1;
                Tile *t = &sTile[tile];

                t->fmt = G_IM_FMT_RGBA; t->siz = G_IM_SIZ_16b; t->cs = t->ct = G_TX_CLAMP; t->ms = t->mt = t->ss = t->st = 0;
                t->uls = t->ult = 0; t->lrs = (iw - 1.0f) * 4.0f; t->lrt = (ih - 1.0f) * 4.0f;
                sDirty = 1;
                if (sTexFb && iw > 0 && ih > 0)
                    quad((int16_t)(a0 >> 16) * 0.25f, (int16_t)a0 * 0.25f, (int16_t)(b0 >> 16) * 0.25f, (int16_t)b0 * 0.25f,
                         (int16_t)(a1 >> 16), (int16_t)a1, (int16_t)(b1 >> 16), (int16_t)b1, 0, tile);
                g += 2;
                break;
            }
            case (u8)G_FILLRECT: fillrect((w1 >> 12 & 0xFFF) * 0.25f, (w1 & 0xFFF) * 0.25f, (w0 >> 12 & 0xFFF) * 0.25f, (w0 & 0xFFF) * 0.25f); break;
            case 0x38: fillrect(WIDE24(g[1].words.w0), WIDE24(g[1].words.w1), WIDE24(w0), WIDE24(w1)); g++; break;
            case (u8)G_SETSCISSOR:
                sScis[0] = (w0 >> 12 & 0xFFF) * 0.25f; sScis[1] = (w0 & 0xFFF) * 0.25f;
                sScis[2] = (w1 >> 12 & 0xFFF) * 0.25f; sScis[3] = (w1 & 0xFFF) * 0.25f;
                sDirty = 1;
                break;
            case (u8)G_GEOMETRYMODE:
            {
                const uint32_t now = (sGeo & w0 & 0xFFFFFF) | w1;

                if ((now ^ sGeo) & (G_ZBUFFER | G_FOG)) sDirty = 1;
                sGeo = now;
                break;
            }
            case 0x3a: sGeoX = (sGeoX & w0 & 0xFFFFFF) | w1; break;
            case (u8)G_SETCOMBINE: if (sCc0 != w0 || sCc1 != w1) { sCc0 = w0; sCc1 = w1; sDirty = 1; } break;
            case (u8)G_SETPRIMCOLOR: if (sPrim != rgba(w1) || sPrimLod != (w0 & 255)) { sPrim = rgba(w1); sPrimLod = (uint8_t)w0; sDirty = 1; } break;
            case (u8)G_SETENVCOLOR: if (sEnv != rgba(w1)) { sEnv = rgba(w1); sDirty = 1; } break;
            case (u8)G_SETFOGCOLOR: if (sFogCol != rgba(w1)) { sFogCol = rgba(w1); sDirty = 1; } break;
            case (u8)G_SETBLENDCOLOR: if (sBlendCol != rgba(w1)) { sBlendCol = rgba(w1); sDirty = 1; } break;
            case (u8)G_SETFILLCOLOR:
            {
                const unsigned r = w1 >> 11 & 31, gr = w1 >> 6 & 31, b = w1 >> 1 & 31;

                sFillCol = (r << 3 | r >> 2) | (gr << 3 | gr >> 2) << 8 | (b << 3 | b >> 2) << 16 | 0xFF000000u;
                break;
            }
            case 0x39: if (sGrayOn != (w1 != 0)) { sGrayOn = w1 != 0; sDirty = 1; } break;
            case 0x40: if (sGray != rgba(w1)) { sGray = rgba(w1); sDirty = 1; } break;
            case (u8)G_SETPRIMDEPTH: sPrimZ = (float)(w1 >> 16 & 0x7FFF) * (2.0f / 32767.0f) - 1.0f; sDirty = 1; break;
            case (u8)G_SETCONVERT:
            {
                const int k4 = (int32_t)(w1 << 14) >> 23, k5 = (int32_t)(w1 << 23) >> 23;

                sKey[0] = (float)k4 / 255.0f; sKey[1] = (float)k5 / 255.0f;
                memset(sCombs, 0, sizeof(sCombs));
                sDirty = 1;
                break;
            }
            case (u8)G_SETOTHERMODE_H:
            case (u8)G_SETOTHERMODE_L:
            {
                const unsigned n = (w0 & 255) + 1, at = 32 - (w0 >> 8 & 255) - n;
                const uint32_t mask = n >= 32 ? 0xFFFFFFFFu : ((1u << n) - 1) << at;
                uint32_t *m = w0 >> 24 == (u8)G_SETOTHERMODE_H ? &sModeH : &sModeL;
                const uint32_t v = (*m & ~mask) | w1;

                if (*m != v) { *m = v; sDirty = 1; }
                break;
            }
            case (u8)G_RDPSETOTHERMODE:
                if (sModeH != (w0 & 0xFFFFFF) || sModeL != w1) { sModeH = w0 & 0xFFFFFF; sModeL = w1; sDirty = 1; }
                break;
            case (u8)G_ENDDL: sMarker = 0; return;
            default: break;
        }
    }
}

/* ================================================================================================ a picture */
static const GpuFrame *sLast;           /* the last one made, for gfx_depth */

void gfx_picture(const void *list, float between)
{
    static const float whole[4] = { 0.0f, 0.0f, SCREEN_W320, SCREEN_H240 };
    double t0 = now_s(), t1;
    int i;

    gpu_frame_wait();
    sF = gpu_frame_get();
    t1 = now_s();
    gGfxWaited += t1 - t0;
    sPic++;
    tex_gone();
    if (sHd && (sPic & 15) == 0) tex_trim();
    sF->bg[0] = sF->bg[1] = sF->bg[2] = 0.0f;
    memset(&sPh, 0, sizeof(sPh));
    sAreas = 0;
    sDepth = sSkipped = 0;
    sBothDirty = 1;
    memset(sLoad, 0, sizeof(sLoad));
    for (i = 0; i < 8; i++) sLoad[i].tmem = 0xFFFF;
    sLoadAt = 1;
    sLights = 2;
    memset(sLook, 0, sizeof(sLook));
    sLook[0].dir[1] = sLook[1].dir[0] = 127;
    sTexScale = 0xFFFFFFFFu;
    sGeo = sGeoX = 0;
    sCimg = 1;
    sZimg = 0;
    sInto = sTexFb = 0;
    sS2dex = sMarker = 0;
    sGrayOn = 0;
    if (between < sBetween || sBetween == 1.0f) sIndex = 0; else sIndex++;
    sBetween = between;
    memcpy(sScis, whole, sizeof(whole));
    memcpy(sVpClip, whole, sizeof(whole));
    sVpSx = sVpTx = SCREEN_W320 / 2; sVpSy = sVpTy = SCREEN_H240 / 2;
    sDirty = 1;
    run_list(list, 0);
    upload(0, 0, 0, 0, 0, NULL);
    sLast = sF;
    gpu_frame_put(sF);
    sF = NULL;
    gGfxMs += (now_s() - t1) * 1000.0;
}

/* The depth of the last picture there (N64 pixels, y from the bottom), 0..65532: is the sun, or a torch, behind something? The chip can't be asked; the
 * triangles are still here. */
uint16_t gfx_depth(float x, float y)
{
    const float px = (x / 160.0f - 1.0f) * aspect(), py = y / 120.0f - 1.0f;
    float best = 1.0f;
    uint32_t i, k;

    if (sLast == NULL) return 65532;
    for (i = 0; i < sLast->nrun; i++)
    {
        const GpuRun *r = &sLast->run[i];
        const GpuMat *m = &sLast->mat[r->mat];

        if (!m->test || !m->write || m->into || m->list == GPU_BLENDED || m->place != GPU_LOOSE) continue;
        for (k = r->first; k < r->first + r->count; k += 3)
        {
            const GpuVtx *a = &sLast->v[sLast->idx[k]], *b = &sLast->v[sLast->idx[k + 1]], *c = &sLast->v[sLast->idx[k + 2]];
            const float ax = a->x - px * a->w, bx = b->x - px * b->w, cx = c->x - px * c->w;
            float ay, by, cy, ea, eb, ec, s, z;

            if ((ax < 0) == (bx < 0) && (bx < 0) == (cx < 0)) continue;
            ay = a->y - py * a->w; by = b->y - py * b->w; cy = c->y - py * c->w;
            if ((ay < 0) == (by < 0) && (by < 0) == (cy < 0)) continue;
            ea = bx * cy - by * cx; eb = cx * ay - cy * ax; ec = ax * by - ay * bx;
            if (!((ea >= 0 && eb >= 0 && ec >= 0) || (ea <= 0 && eb <= 0 && ec <= 0))) continue;
            s = ea * a->w + eb * b->w + ec * c->w;
            if (s == 0.0f) continue;
            z = (ea * a->z + eb * b->z + ec * c->z) / s;
            if (z < best) best = z;
        }
    }
    best = best * 0.5f + 0.5f;
    return best <= 0.0f ? 0 : best >= 1.0f ? 65532 : (uint16_t)(best * 65532.0f);
}
/* what is drawn at that place of the screen (0..1 from the left, from the top), into the log */
void gfx_pick(float x, float y, const char *(*named)(const void *))
{
    const float px = x * 2.0f - 1.0f, py = 1.0f - y * 2.0f;
    uint32_t i, k;

    for (i = 0; sLast && i < sLast->nrun; i++)
    {
        const GpuRun *r = &sLast->run[i];
        const GpuMat *m = &sLast->mat[r->mat];

        for (k = r->first; k < r->first + r->count; k += 3)
        {
            const GpuVtx *v[3] = { &sLast->v[sLast->idx[k]], &sLast->v[sLast->idx[k + 1]], &sLast->v[sLast->idx[k + 2]] };
            float e[3], z;
            int n;

            for (n = 0; n < 3; n++)
            {
                const GpuVtx *b = v[(n + 1) % 3], *c = v[(n + 2) % 3];

                e[n] = (b->x - px * b->w) * (c->y - py * c->w) - (b->y - py * b->w) * (c->x - px * c->w);
            }
            if (!((e[0] >= 0 && e[1] >= 0 && e[2] >= 0) || (e[0] <= 0 && e[1] <= 0 && e[2] <= 0))) continue;
            z = e[0] * v[0]->w + e[1] * v[1]->w + e[2] * v[2]->w;
            z = z != 0 ? (e[0] * v[0]->z + e[1] * v[1]->z + e[2] * v[2]->z) / z : 0;
            arm_log("PICK z %.5f run %u phase %d place %d list %d stage %d(%d) tex %d %s %ux%u fmt %d/%d | cc %06x %08x ml %08x mh %06x geo %06x prim %08x env %08x | col %08x %08x %08x ofs %08x needs %d ref %d test %d write %d decal %d nota %d texa %d a0 %d fog %d k0 %.2f %.2f %.2f %.2f uv %.2f %.2f\n", z, (unsigned)i, r->phase, r->place, m->list, m->stage,
                    sPick[r->mat].stage, m->tex, sPick[r->mat].addr ? named((const void *)sPick[r->mat].addr) : "-", (unsigned)sPick[r->mat].w, (unsigned)sPick[r->mat].h, sPick[r->mat].fmt, sPick[r->mat].siz, (unsigned)sPick[r->mat].cc0 & 0xFFFFFF,
                    (unsigned)sPick[r->mat].cc1, (unsigned)sPick[r->mat].ml, (unsigned)sPick[r->mat].mh, (unsigned)sPick[r->mat].geo, (unsigned)sPick[r->mat].prim, (unsigned)sPick[r->mat].env,
                    (unsigned)v[0]->col, (unsigned)v[1]->col, (unsigned)v[2]->col, (unsigned)v[0]->ofs, r->needs, m->ref, m->test, m->write, m->decal, m->nota, m->texa, m->a0, m->fog, m->k0[0], m->k0[1], m->k0[2], m->k0[3], v[0]->u, v[0]->v);
        }
    }
}
void gfx_depth_ask(float x, float y) { (void)x; (void)y; }

void gfx_init(void) { gpu_screen(&sW, &sH); sWideOn = arm_cfg_int("widescreen", 1);
    sTexLog = arm_cfg_int("texlog", 0);
    if (arm_cfg_int("hdtextures", 1) && (sHd = hd_open("oothd.dat")) != 0) arm_log("hd: %d finer pictures\n", sHd);
}
