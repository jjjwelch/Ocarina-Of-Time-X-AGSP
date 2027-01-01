/* gpu_draw_arm.c -- draws the pictures gfx_arm.c describes, on the Mali-400 (OpenGL ES 2), and shows them.
 *
 * What costs time on this chip, and what is done about it:
 *   pixels   opaque triangles near to far (one behind another costs nothing), the sky after them, by shaders that do only what the draw needs: a colour
 *            that is white in every vertex isn't multiplied, fog that is nowhere isn't mixed in, alpha that is 1 isn't blended. The textures' smaller
 *            copies are made for what is far away
 *   memory   the screen is cleared before it is drawn into (or the chip reads back what it held), the depth buffer isn't written out; the picture goes
 *            straight to the screen
 *   the CPU  the triangles of a material are one draw; vertices and indices are sent once a picture
 *   waiting  a thread of its own (oot.ini renderthread): the game works on the next step while this picture is drawn */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <GLES2/gl2.h>
#include "arm.h"
#include "arm_window.h"
#include "gpu_arm.h"

#ifndef GL_DEPTH_COMPONENT24_OES
#define GL_DEPTH_COMPONENT24_OES 0x81A6
#endif
extern void glDiscardFramebufferEXT(GLenum, GLsizei, const GLenum *);

static int sDispW, sDispH;              /* the screen */
static int sPicLines, sPicWide;         /* oot.ini renderheight, renderwidth */
static int sDiscard, sSwap;
typedef struct Target { GLuint fbo, tex, depth; int w, h; } Target;
static Target sPic;                     /* the picture, when it isn't drawn straight to the screen */
static Target sFbs[GPU_FBS];            /* the game's frame buffers */
static GLuint sBlit, sVbo[8], sIbo[8];
static unsigned sBuf;

/* ------------------------------------------------------------------------------------------------ textures, by the game side's numbers */
static GLuint sTex[GPU_MAX_TEX];
static uint8_t sSampler[GPU_MAX_TEX];           /* what is set on it: 1 | filter << 1 | wrap u << 2 | wrap v << 4 */
static uint8_t sMips[GPU_MAX_TEX];              /* it has its smaller copies */
static GLuint sBound[2];
static int sUnit;

static void bind_tex(int unit, GLuint t)
{
    if (sBound[unit] == t) return;
    if (sUnit != unit) { glActiveTexture(GL_TEXTURE0 + unit); sUnit = unit; }
    glBindTexture(GL_TEXTURE_2D, t);
    sBound[unit] = t;
}

static void use_tex(int unit, int32_t n, int filter, int wu, int wv)
{
    static const GLint wrap[4] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE };
    const uint8_t want = (uint8_t)(1 | filter << 1 | wu << 2 | wv << 4), have = sSampler[n];

    bind_tex(unit, sTex[n]);
    if (have == want) return;
    if (sUnit != unit) { glActiveTexture(GL_TEXTURE0 + unit); sUnit = unit; }
    if (!have || ((have ^ want) & 2))
    {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, sMips[n] ? (filter ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST) : filter ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter ? GL_LINEAR : GL_NEAREST);
    }
    if (!have || ((have ^ want) & 12)) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap[want >> 2 & 3]);
    if (!have || ((have ^ want) & 48)) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap[want >> 4 & 3]);
    sSampler[n] = want;
}

/* The smaller copies of a texture, for where it is far away. Without them the chip fetches texels from all over it for neighbouring pixels, and waits for
 * the memory. (They don't shimmer either.) What has holes keeps a little more than half of itself at each step, or a grating would dissolve. The texels are
 * given up for it. */
static int smaller(void *data, int w, int h, uint32_t format, uint32_t type)
{
    const int kind = type == GL_UNSIGNED_SHORT_5_5_5_1 ? 0 : format == GL_LUMINANCE_ALPHA ? 1 : format == GL_RGBA ? 2 : 3;
    int level, x, y, c;

    if (kind == 3 || w < 8 || h < 8 || (w & (w - 1)) || (h & (h - 1))) return 0;
    for (level = 1; w > 1 || h > 1; level++)
    {
        const int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1, dx = w > 1, dy = h > 1 ? w : 0;

        for (y = 0; y < nh; y++)
        {
            const int row = y * (h > 1 ? 2 : 1) * w;

            if (kind == 0)
            {
                const uint16_t *a = (const uint16_t *)data + row, *b = a + dy;
                uint16_t *to = (uint16_t *)data + y * nw;

                for (x = 0; x < nw; x++, a += dx * 2, b += dx * 2)
                {
                    const uint32_t t[4] = { a[0], a[dx], b[0], b[dx] };
                    uint32_t red = 0, green = 0, blue = 0, n = 0;

                    for (c = 0; c < 4; c++) if (t[c] & 1) { red += t[c] >> 11; green += t[c] >> 6 & 31; blue += t[c] >> 1 & 31; n++; }
                    if (n == 4) to[x] = (uint16_t)((red + 2) >> 2 << 11 | (green + 2) >> 2 << 6 | (blue + 2) >> 2 << 1 | 1);
                    else if (n == 0) to[x] = a[0];                      /* (clear: its colour still shows at an edge) */
                    else to[x] = (uint16_t)(red / n << 11 | green / n << 6 | blue / n << 1 | (n >= 2));
                }
            }
            else
            {
                const int bytes = kind == 1 ? 2 : 4;
                const uint8_t *a = (const uint8_t *)data + row * bytes, *b = a + dy * bytes;
                uint8_t *to = (uint8_t *)data + y * nw * bytes;

                for (x = 0; x < nw; x++, a += dx * 2 * bytes, b += dx * 2 * bytes, to += bytes)
                    for (c = 0; c < bytes; c++) to[c] = (uint8_t)((a[c] + a[c + dx * bytes] + b[c] + b[c + dx * bytes] + 2) >> 2);
            }
        }
        w = nw; h = nh;
        glTexImage2D(GL_TEXTURE_2D, level, format, w, h, 0, format, type, data);
    }
    return 1;
}

static void uploads(GpuFrame *f)
{
    uint32_t i;

    for (i = 0; i < f->nup; i++)
    {
        GpuUpload *u = &f->up[i];

        if (u->data == NULL)
        {
            if (sBound[0] == sTex[u->tex]) sBound[0] = 0;
            if (sBound[1] == sTex[u->tex]) sBound[1] = 0;
            glDeleteTextures(1, &sTex[u->tex]);
            sTex[u->tex] = 0;
            sSampler[u->tex] = 0;
            continue;
        }
        if (sTex[u->tex] == 0) { glGenTextures(1, &sTex[u->tex]); sSampler[u->tex] = 0; }
        bind_tex(0, sTex[u->tex]);
        if (sUnit != 0) { glActiveTexture(GL_TEXTURE0); sUnit = 0; }
        if (u->levels)                          /* a finer picture (tex_hd.h), with its smaller copies */
        {
            const uint8_t *p = u->data;
            int k, w = u->w, h = u->h;

            for (k = 0; k < u->levels; k++)
            {
                const int n = u->format == GPU_ETC1 ? (w + 3) / 4 * ((h + 3) / 4) * 8 : w * h * 2;

                if (u->format == GPU_ETC1) glCompressedTexImage2D(GL_TEXTURE_2D, k, GPU_ETC1, w, h, 0, n, p);
                else glTexImage2D(GL_TEXTURE_2D, k, u->format, w, h, 0, u->format, u->type, p);
                p += n;
                w = w > 1 ? w / 2 : 1; h = h > 1 ? h / 2 : 1;
            }
            if (sMips[u->tex] != (u->levels > 1 ? 1 : 2)) { sMips[u->tex] = u->levels > 1 ? 1 : 2; sSampler[u->tex] = 0; }
        }
        else
        {
        glTexImage2D(GL_TEXTURE_2D, 0, u->format, u->w, u->h, 0, u->format, u->type, u->data);
        {
            const uint8_t m = (uint8_t)smaller(u->data, u->w, u->h, u->format, u->type);

            if (m != sMips[u->tex]) { sMips[u->tex] = m; sSampler[u->tex] = 0; }
        }
        }
        if (!u->keep) free(u->data);
        u->data = NULL;
    }
    f->nup = 0;
}

/* ------------------------------------------------------------------------------------------------ shaders */
#define P_STAGE 7u              /* what the textures make (GPU_X_*) */
#define P_A0    8u              /* the first one's alpha for all of it */
#define P_A1    16u
#define P_LERP  32u             /* from the offset's colour to the vertices' by it, else their product */
#define P_NOTA  64u             /* its alpha isn't looked at */
#define P_TEXA  128u            /* only its alpha is, the colour is the vertices' */
#define P_ALPHA 256u            /* alpha comes out (else 1) */
#define P_TEST  512u            /* below the reference: not drawn */
#define P_CLEAR 1024u           /* clear: not drawn (blended, and depth is written) */
#define P_WHITE 2048u           /* the vertices' colour is white */
#define P_SOLID 4096u           /* the vertices' alpha is 1 */
#define P_FOG   8192u           /* the fog's colour is mixed in, by the offset's alpha */
#define P_GRAY  16384u          /* as grey, tinted */
#define P_TWO   32768u          /* (GPU_X_LIT) the combiner has two cycles */
typedef struct Key { uint32_t k, cc0, cc1; } Key;       /* (cc0, cc1: GPU_X_LIT's combiner) */
typedef struct Prog { struct Prog *next; Key key; GLuint id; GLint uFog, uRef, uGray, uUv2, uOf2, uK[3]; uint32_t fog, gray; float ref, k[3][4], uv2[4]; } Prog;
static Prog *sProgs, *sCur;
static int sMediump;

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
        char log[512] = "";

        glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
        arm_log("gpu: shader: %s\n%s\n", log, src);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link(GLuint v, GLuint f)
{
    GLuint p = glCreateProgram();
    GLint ok = 0;

    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
    glBindAttribLocation(p, 1, "aUV");
    glBindAttribLocation(p, 2, "aCol");
    glBindAttribLocation(p, 3, "aOfs");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { arm_log("gpu: a shader program did not link\n"); return 0; }
    return p;
}

/* the same picture from fewer steps */
static uint32_t simplest(uint32_t k)
{
    const unsigned stage = k & P_STAGE;

    if (stage == GPU_X_NONE)
    {
        k &= P_FOG | P_GRAY | P_ALPHA | P_TEST | P_CLEAR | P_SOLID;
        if (!(k & (P_ALPHA | P_TEST | P_CLEAR))) k |= P_SOLID;
        return k & P_SOLID ? k & ~(P_TEST | P_CLEAR) : k;
    }
    if (stage == GPU_X_LIT) return k & (P_STAGE | P_FOG | P_GRAY | P_ALPHA | P_TEST | P_CLEAR | P_TWO);
    k &= ~P_TWO;
    if (!(k & (P_ALPHA | P_TEST | P_CLEAR))) k = (k & ~P_SOLID) | P_NOTA;               /* alpha isn't used at all */
    if ((k & P_LERP) || (k & P_TEXA)) k &= ~P_WHITE;
    if (k & P_TEXA) k &= ~P_LERP;
    if ((k & P_NOTA) && (k & P_SOLID)) k &= ~(P_TEST | P_CLEAR);
    return k;
}

/* the N64's names for what goes into its combiner, as shader text. (In the second cycle the two textures change places; with one cycle they are one.) */
static const char *cc_text(unsigned m, int slot, int cyc, int two)
{
    const int same = (cyc && 1) || !two;

    switch (m)
    {
        case 0: return "c.rgb";
        case 1: return cyc ? "t2.rgb" : "t.rgb";
        case 2: return same ? "t.rgb" : "t2.rgb";
        case 3: return "uK0.rgb";
        case 4: return "vCol.rgb";
        case 5: return "uK1.rgb";
        case 6: return slot == 0 || slot == 3 ? "vec3(1.0)" : "vec3(0.0)";
    }
    if (slot == 0 && m == 7) return "vec3(0.5)";
    if (slot != 2) return "vec3(0.0)";
    switch (m)
    {
        case 7: return "vec3(c.a)";
        case 8: return cyc ? "vec3(t2.a)" : "vec3(t.a)";
        case 9: return same ? "vec3(t.a)" : "vec3(t2.a)";
        case 10: return "vec3(uK0.a)";
        case 11: return "vec3(vCol.a)";
        case 12: return "vec3(uK1.a)";
        case 13: return "vec3(1.0)";
        case 14: return "vec3(uK2.x)";
        default: return "vec3(0.0)";
    }
}
static const char *ca_text(unsigned m, int slot, int cyc, int two)
{
    const int same = cyc || !two;

    switch (m)
    {
        case 0: return slot == 2 ? "1.0" : "c.a";
        case 1: return cyc ? "t2.a" : "t.a";
        case 2: return same ? "t.a" : "t2.a";
        case 3: return "uK0.a";
        case 4: return "vCol.a";
        case 5: return "uK1.a";
        case 6: return slot == 2 ? "uK2.x" : "1.0";
        default: return "0.0";
    }
}

static Prog *program(Key key)
{
    Prog *p;
    char vs[900], fs[2600];
    int stage, two, white, solid, n, needCol, ofs, alpha, i;
    GLuint v, f;
    const uint32_t k = key.k;
    const char *hp = sMediump ? "mediump" : "highp", *c, *a;

    for (p = sProgs; p; p = p->next) if (memcmp(&p->key, &key, sizeof(key)) == 0) return p;
    stage = k & P_STAGE; white = (k & P_WHITE) != 0; solid = (k & P_SOLID) != 0;
    two = stage >= GPU_X_MIX;
    alpha = (k & (P_ALPHA | P_TEST | P_CLEAR)) != 0;
    if (stage == GPU_X_LIT) { c = "c.rgb"; a = "c.a"; }
    else if (!stage) { c = "vCol.rgb"; a = solid ? "1.0" : "vCol.a"; }
    else
    {
        c = k & P_TEXA ? "vCol.rgb" : k & P_LERP ? "vOfs.rgb + vCol.rgb * t.rgb" : white ? "t.rgb" : "vCol.rgb * t.rgb";
        a = k & P_NOTA ? (solid ? "1.0" : "vCol.a") : solid ? "t.a" : "vCol.a * t.a";
    }
    needCol = stage == GPU_X_LIT || strstr(c, "vCol") != NULL || (alpha && strstr(a, "vCol") != NULL);
    ofs = (k & P_FOG) || (stage && (k & P_LERP)) || stage == GPU_X_VMIX;
    n = snprintf(vs, sizeof(vs), "attribute vec4 aPos;\n");
    if (stage) n += snprintf(vs + n, sizeof(vs) - n, "attribute highp vec2 aUV;\nvarying %s vec2 vUV;\n", hp);
    if (two) n += snprintf(vs + n, sizeof(vs) - n, "varying %s vec2 vUV2;\nuniform highp vec4 uUv2;\n", hp);
    if (needCol) n += snprintf(vs + n, sizeof(vs) - n, "attribute lowp vec4 aCol;\nvarying %s vec4 vCol;\n", k & P_LERP ? "mediump" : "lowp");
    if (ofs) n += snprintf(vs + n, sizeof(vs) - n, "attribute lowp vec4 aOfs;\nvarying lowp vec4 vOfs;\n");
    snprintf(vs + n, sizeof(vs) - n, "void main() {\n gl_Position = aPos;\n%s%s%s%s}\n", stage ? " vUV = aUV;\n" : "", two ? " vUV2 = aUV * uUv2.xy + uUv2.zw;\n" : "", needCol ? (k & P_LERP ? " vCol = vec4(aCol.rgb - aOfs.rgb, aCol.a);\n" : " vCol = aCol;\n") : "", ofs ? " vOfs = aOfs;\n" : "");
    n = snprintf(fs, sizeof(fs), "precision mediump float;\n");
    if (stage) n += snprintf(fs + n, sizeof(fs) - n, "varying %s vec2 vUV;\nuniform sampler2D uTex;\n", hp);
    if (two) n += snprintf(fs + n, sizeof(fs) - n, "varying %s vec2 vUV2;\nuniform sampler2D uTex2;\n", hp);
    if (stage == GPU_X_MIX || stage >= GPU_X_SUM) n += snprintf(fs + n, sizeof(fs) - n, "uniform mediump vec4 uK0;\n");
    if (stage == GPU_X_MIX || stage >= GPU_X_SUM) n += snprintf(fs + n, sizeof(fs) - n, "uniform mediump vec4 uK1;\n");
    if (stage >= GPU_X_SUM) n += snprintf(fs + n, sizeof(fs) - n, "uniform mediump vec4 uK2;\n");
    if (needCol) n += snprintf(fs + n, sizeof(fs) - n, "varying %s vec4 vCol;\n", k & P_LERP ? "mediump" : "lowp");
    if (ofs) n += snprintf(fs + n, sizeof(fs) - n, "varying lowp vec4 vOfs;\n");
    if (k & P_FOG) n += snprintf(fs + n, sizeof(fs) - n, "uniform lowp vec3 uFog;\n");
    if (k & P_GRAY) n += snprintf(fs + n, sizeof(fs) - n, "uniform lowp vec4 uGray;\n");
    if (k & P_TEST) n += snprintf(fs + n, sizeof(fs) - n, "uniform mediump float uRef;\n");
    n += snprintf(fs + n, sizeof(fs) - n, "void main() {\n");
    if (stage) n += snprintf(fs + n, sizeof(fs) - n, " vec4 t = texture2D(uTex, vUV)%s;\n", k & P_A0 ? ".aaaa" : "");
    if (two) n += snprintf(fs + n, sizeof(fs) - n, " vec4 t2 = texture2D(uTex2, vUV2)%s;\n", k & P_A1 ? ".aaaa" : "");
    switch (stage)
    {
        case GPU_X_MIX: n += snprintf(fs + n, sizeof(fs) - n, " t = t * uK1 + t2 * uK0;\n"); break;
        case GPU_X_PROD: n += snprintf(fs + n, sizeof(fs) - n, " t *= t2;\n"); break;
        case GPU_X_VMIX: n += snprintf(fs + n, sizeof(fs) - n, " t = mix(t, t2, vOfs.a);\n"); break;
        case GPU_X_SUM: n += snprintf(fs + n, sizeof(fs) - n, " t = clamp(t * uK0 + t2 * (uK1 + t * uK2), 0.0, 1.0);\n"); break;
        case GPU_X_LIT:
            n += snprintf(fs + n, sizeof(fs) - n, " vec4 c = vec4(0.0);\n");
            for (i = 0; i < (k & P_TWO ? 2 : 1); i++)
            {
                const uint32_t x = key.cc0, y = key.cc1;
                const int t = (k & P_TWO) != 0;

                n += snprintf(fs + n, sizeof(fs) - n, " c = vec4((%s - %s) * %s + %s, (%s - %s) * %s + %s);\n",
                              cc_text(i ? x >> 5 & 15 : x >> 20 & 15, 0, i, t), cc_text(i ? y >> 24 & 15 : y >> 28 & 15, 1, i, t), cc_text(i ? x & 31 : x >> 15 & 31, 2, i, t),
                              cc_text(i ? y >> 6 & 7 : y >> 15 & 7, 3, i, t), ca_text(i ? y >> 21 & 7 : x >> 12 & 7, 0, i, t), ca_text(i ? y >> 3 & 7 : y >> 12 & 7, 1, i, t),
                              ca_text(i ? y >> 18 & 7 : x >> 9 & 7, 2, i, t), ca_text(i ? y & 7 : y >> 9 & 7, 3, i, t));
            }
            n += snprintf(fs + n, sizeof(fs) - n, " c = clamp(c, 0.0, 1.0);\n");
            break;
    }
    if (alpha) n += snprintf(fs + n, sizeof(fs) - n, " float a = %s;\n", a);
    if (k & P_TEST) n += snprintf(fs + n, sizeof(fs) - n, " if (a < uRef) discard;\n");
    else if (k & P_CLEAR) n += snprintf(fs + n, sizeof(fs) - n, " if (a < 0.004) discard;\n");
    n += snprintf(fs + n, sizeof(fs) - n, " vec3 o = %s;\n", c);
    if (k & P_FOG) n += snprintf(fs + n, sizeof(fs) - n, " o = mix(o, uFog, vOfs.a);\n");
    if (k & P_GRAY) n += snprintf(fs + n, sizeof(fs) - n, " o = mix(o, uGray.rgb * dot(o, vec3(0.3333)), uGray.a);\n");
    snprintf(fs + n, sizeof(fs) - n, " gl_FragColor = vec4(o, %s);\n}\n", k & P_ALPHA ? "a" : "1.0");
    v = compile(GL_VERTEX_SHADER, vs);
    f = compile(GL_FRAGMENT_SHADER, fs);
    if ((!v || !f) && !sMediump && stage) { arm_log("gpu: no highp texture coordinates here, mediump then\n"); sMediump = 1; return program(key); }
    p = calloc(1, sizeof(*p));
    p->key = key;
    p->id = v && f ? link(v, f) : 0;
    glUseProgram(p->id);
    sCur = p;
    if (stage) glUniform1i(glGetUniformLocation(p->id, "uTex"), 0);
    if (two) { glUniform1i(glGetUniformLocation(p->id, "uTex2"), 1); p->uUv2 = glGetUniformLocation(p->id, "uUv2"); }
    p->uK[0] = glGetUniformLocation(p->id, "uK0");
    p->uK[1] = glGetUniformLocation(p->id, "uK1");
    p->uK[2] = glGetUniformLocation(p->id, "uK2");
    p->uFog = glGetUniformLocation(p->id, "uFog");
    p->uGray = glGetUniformLocation(p->id, "uGray");
    p->uRef = glGetUniformLocation(p->id, "uRef");
    p->fog = p->gray = 0x01020304u;
    p->ref = -1.0f;
    memset(p->k, 0xFF, sizeof(p->k));
    memset(p->uv2, 0xFF, sizeof(p->uv2));
    p->next = sProgs;
    sProgs = p;
    return p;
}

/* what the places of the game use, built at the start: oot.log names one that isn't here */
static const Key kProgs[] = {
#include "gpu_programs.inc"
    { 0xFFFFFFFFu, 0, 0 }
};

/* ------------------------------------------------------------------------------------------------ targets */
static int target(Target *t, int w, int h)
{
    int k;

    if (t->tex && t->w == w && t->h == h) return 0;
    if (!t->tex) { glGenFramebuffers(1, &t->fbo); glGenRenderbuffers(1, &t->depth); glGenTextures(1, &t->tex); }
    bind_tex(0, t->tex);
    if (sUnit != 0) { glActiveTexture(GL_TEXTURE0); sUnit = 0; }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    for (k = 0; k < 2; k++)
    {
        glBindRenderbuffer(GL_RENDERBUFFER, t->depth);
        glRenderbufferStorage(GL_RENDERBUFFER, k ? GL_DEPTH_COMPONENT16 : GL_DEPTH_COMPONENT24_OES, w, h);
        while (glGetError() != GL_NO_ERROR) {}
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->tex, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, t->depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
        {
            t->w = w; t->h = h;
            arm_log("gpu: a %dx%d picture to draw into, %d-bit depth\n", w, h, k ? 16 : 24);
            return 0;
        }
    }
    arm_log("gpu: no %dx%d picture to draw into\n", w, h);
    t->w = 0;
    return -1;
}

/* a texture over all of what is drawn into */
static void whole(GLuint prog, GLuint tex)
{
    static const float quad[16] = { -1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1 };

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(prog);
    bind_tex(0, tex);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 16, quad);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ------------------------------------------------------------------------------------------------ the state */
static struct { int test, write, blend, decal, hide; int16_t sc[4]; } sGl;
static int sPicW, sPicH;                /* the picture's size as it is drawn */
static int sInto;                       /* what is drawn into: 0 the picture, or a frame buffer; -1 nothing yet */

static void gl_forget(void)
{
    sGl.test = sGl.write = sGl.blend = sGl.decal = sGl.hide = -1;
    sGl.sc[2] = -1;
    sCur = NULL;
}

static void set_state(const GpuMat *m, int blend)
{
    const int kind = !blend ? 0 : m->add ? 2 : m->into ? 3 : 1;

    if (sGl.test != m->test) { glDepthFunc(m->test ? GL_LEQUAL : GL_ALWAYS); sGl.test = m->test; }
    if (sGl.write != m->write) { glDepthMask(m->write ? GL_TRUE : GL_FALSE); sGl.write = m->write; }
    if (sGl.blend != kind)
    {
        if (!kind) glDisable(GL_BLEND);
        else
        {
            if (sGl.blend <= 0) glEnable(GL_BLEND);
            if (kind == 1) glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            else if (kind == 2) glBlendFunc(GL_SRC_ALPHA, GL_ONE);
            else glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        }
        sGl.blend = kind;
    }
    if (sGl.decal != m->decal) { if (m->decal) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(-2.0f, -2.0f); } else glDisable(GL_POLYGON_OFFSET_FILL); sGl.decal = m->decal; }
    if (sGl.hide != m->hide) { const GLboolean on = m->hide ? GL_FALSE : GL_TRUE; glColorMask(on, on, on, on); sGl.hide = m->hide; }
    if (memcmp(sGl.sc, m->sc, sizeof(sGl.sc)) != 0)
    {
        const int h = m->into ? sFbs[m->into].h : sDispH, iw = m->into ? sFbs[m->into].w : sPicW, ih = m->into ? h : sPicH;
        int x0 = m->sc[0], x1 = x0 + m->sc[2], y0 = h - m->sc[1] - m->sc[3], y1 = h - m->sc[1];

        memcpy(sGl.sc, m->sc, sizeof(sGl.sc));
        if (!m->into)
        {
            if (sPicW != sDispW) { x0 = x0 * sPicW / sDispW; x1 = (x1 * sPicW + sDispW - 1) / sDispW; }
            if (sPicH != sDispH) { y0 = y0 * sPicH / sDispH; y1 = (y1 * sPicH + sDispH - 1) / sDispH; }
        }
        if (x0 <= 0 && y0 <= 0 && x1 >= iw && y1 >= ih) glDisable(GL_SCISSOR_TEST);
        else { glEnable(GL_SCISSOR_TEST); glScissor(x0, y0, x1 - x0, y1 - y0); }
    }
}

static void colour(GLint at, uint32_t c, int four)
{
    const float r = (float)(c & 255) / 255.0f, g = (float)(c >> 8 & 255) / 255.0f, b = (float)(c >> 16 & 255) / 255.0f;

    if (four) glUniform4f(at, r, g, b, (float)(c >> 24) / 255.0f);
    else glUniform3f(at, r, g, b);
}

static void constant(Prog *p, int n, const float *v)
{
    if (memcmp(p->k[n], v, 16) == 0) return;
    memcpy(p->k[n], v, 16);
    glUniform4fv(p->uK[n], 1, v);
}

static void draw(const GpuMat *m, unsigned needs, uint32_t first, uint32_t count)
{
    uint32_t k = P_ALPHA | m->stage;
    int blend = m->list == GPU_BLENDED;
    Key key = { 0, 0, 0 };
    Prog *p;

    if (m->a0) k |= P_A0;
    if (m->a1) k |= P_A1;
    if (m->nota) k |= P_NOTA;
    if (m->fog && (needs & GPU_FOGGED)) k |= P_FOG;
    if (m->texa) k |= P_TEXA;
    if (needs & GPU_OFFSET) k |= P_LERP;
    if (m->ref) k |= P_TEST;
    if (m->gray) k |= P_GRAY;
    if (m->ccTwo) k |= P_TWO;
    if (!(needs & GPU_TINTED)) k |= P_WHITE;
    if (!(needs & GPU_FAINT)) k |= P_SOLID;
    /* blended with an alpha that is 1 everywhere: just drawn */
    if (blend && !m->add && !m->hide && (k & P_SOLID) && m->stage != GPU_X_LIT && (!m->stage || m->nota)) blend = 0;
    if (!blend || m->hide) k &= ~P_ALPHA;
    if (blend && m->write && !m->hide) k |= P_CLEAR;
    k = simplest(k);
    set_state(m, blend && !m->hide);
    key.k = k;
    if (m->stage == GPU_X_LIT) { key.cc0 = m->cc0; key.cc1 = m->cc1; }
    p = sCur;
    if (p == NULL || memcmp(&p->key, &key, sizeof(key)) != 0)
    {
        for (p = sProgs; p && memcmp(&p->key, &key, sizeof(key)) != 0; p = p->next) {}
        if (p == NULL)
        {
            p = program(key);
            arm_log("gpu: shader { %u, 0x%x, 0x%x } built during play\n", (unsigned)k, (unsigned)key.cc0, (unsigned)key.cc1);
        }
        glUseProgram(p->id);
        sCur = p;
    }
    if ((k & P_FOG) && p->fog != m->fogCol) { p->fog = m->fogCol; colour(p->uFog, p->fog, 0); }
    if ((k & P_GRAY) && p->gray != m->grayCol) { p->gray = m->grayCol; colour(p->uGray, p->gray, 1); }
    if ((k & P_TEST) && p->ref != m->ref) { p->ref = m->ref; glUniform1f(p->uRef, p->ref / 255.0f); }
    if (m->stage)
    {
        use_tex(0, m->tex, m->filter, m->wu, m->wv);
        if (m->stage >= GPU_X_MIX)
        {
            const float at[4] = { m->su2, m->sv2, m->ou2, m->ov2 };

            use_tex(1, m->tex2 ? m->tex2 : m->tex, m->filter, m->wu2, m->wv2);
            if (memcmp(p->uv2, at, 16) != 0) { memcpy(p->uv2, at, 16); glUniform4fv(p->uUv2, 1, at); }
            if (m->stage == GPU_X_MIX || m->stage >= GPU_X_SUM) constant(p, 0, m->k0);
            if (m->stage == GPU_X_MIX) { const float rest[4] = { 1.0f - m->k0[0], 1.0f - m->k0[1], 1.0f - m->k0[2], 1.0f - m->k0[3] }; constant(p, 1, rest); }
            else if (m->stage >= GPU_X_SUM) { constant(p, 1, m->k1); constant(p, 2, m->k2); }
        }
    }
    glDrawElements(GL_TRIANGLES, (GLsizei)count, GL_UNSIGNED_SHORT, (const void *)(uintptr_t)(first * 2));
}

/* ------------------------------------------------------------------------------------------------ a picture */
typedef struct Group { uint16_t mat; uint8_t place, phase, list, needs; float z; uint32_t count, first, no; } Group;
static Group *sGroup;
static uint32_t *sOf;           /* the group a run is in */
static uint16_t *sIdx;

static int group_cmp(const void *pa, const void *pb)
{
    const Group *a = pa, *b = pb;

    if (a->phase != b->phase) return a->phase < b->phase ? -1 : 1;
    if (a->place != b->place) return a->place < b->place ? -1 : 1;
    if (a->place != GPU_LOOSE) return a->no < b->no ? -1 : 1;
    if (a->list != b->list) return a->list < b->list ? -1 : 1;
    if (a->z != b->z) return a->z < b->z ? -1 : 1;          /* near before far */
    return a->no < b->no ? -1 : 1;
}

static GLuint sMain;                    /* what the picture is drawn into */
static int sBegun;

static void into(const GpuFrame *f, int fb)
{
    if (sInto == fb) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fb ? sFbs[fb].fbo : sMain);
    glViewport(0, 0, fb ? sFbs[fb].w : sPicW, fb ? sFbs[fb].h : sPicH);
    sGl.sc[2] = -1;
    sInto = fb;
    if (fb == 0 && !sBegun)
    {
        sBegun = 1;
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearDepthf(1.0f);
        glClearColor(f->bg[0], f->bg[1], f->bg[2], 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        gl_forget();
    }
}

/* what isn't drawing */
static void other(const GpuFrame *f, const GpuMat *m)
{
    const int n = m->into, w = m->sc[0], h = m->sc[1];

    if (m->op == GPU_OP_BEGIN)
    {
        if (target(&sFbs[n], w, h) != 0) return;
        sTex[n] = sFbs[n].tex;
        sSampler[n] = 0;
        sInto = -1;
        into(f, n);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearDepthf(1.0f);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        gl_forget();
    }
    else if (m->op == GPU_OP_COPY)
    {
        const int full = w == sDispW && h == sDispH;

        if (target(&sFbs[n], full ? sPicW : w, full ? sPicH : h) != 0) return;
        sTex[n] = sFbs[n].tex;
        sSampler[n] = 0;
        sInto = -1;
        into(f, 0);
        bind_tex(0, sTex[n]);
        if (sUnit != 0) { glActiveTexture(GL_TEXTURE0); sUnit = 0; }
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, sFbs[n].w, sFbs[n].h, 0);      /* (the screen may have no alpha, and then none can be asked of it) */
    }
    else if (m->op == GPU_OP_READ && sFbs[n].tex)
    {
        /* 5 bits each and one of alpha, the high byte first, the top row first */
        uint8_t *to = (uint8_t *)(uintptr_t)m->cc0, *all = malloc(w * h * 4);
        int x, y;

        if (all == NULL) return;
        into(f, n);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, all);
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
            {
                const uint8_t *p = all + ((h - 1 - y) * w + x) * 4;
                const unsigned v = (unsigned)(p[0] >> 3) << 11 | (unsigned)(p[1] >> 3) << 6 | (unsigned)(p[2] >> 3) << 1 | 1u;

                *to++ = (uint8_t)(v >> 8);
                *to++ = (uint8_t)v;
            }
        free(all);
    }
}

/* all of a picture's triangles */
static void pass(const GpuFrame *f, GLuint fbo, uint32_t ng)
{
    uint32_t i;

    sMain = fbo;
    sInto = -1;
    sBegun = 0;
    gl_forget();
    glEnable(GL_DEPTH_TEST);
    for (i = 0; i < ng; i++)
    {
        const GpuMat *m = &f->mat[sGroup[i].mat];

        if (m->op != GPU_OP_DRAW) { other(f, m); continue; }
        if (sGroup[i].count == 0) continue;
        into(f, m->into);
        draw(m, sGroup[i].needs, sGroup[i].first, sGroup[i].count);
    }
    into(f, 0);
    if (sGl.hide == 1) glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (sGl.decal == 1) glDisable(GL_POLYGON_OFFSET_FILL);
    if (sDiscard && fbo)                /* the depth isn't needed again: it needn't be written to memory */
    {
        static const GLenum what = GL_DEPTH_ATTACHMENT;

        glDiscardFramebufferEXT(GL_FRAMEBUFFER, 1, &what);
    }
    glDisable(GL_SCISSOR_TEST);
}

static void draw_frame(GpuFrame *f)
{
    static uint16_t last[GPU_MAX_MATS][16];
    uint32_t i, ng = 0, ni = 0;
    GLuint fbo = 0;
    int direct;

    uploads(f);
    sPicH = sPicLines > 0 && sPicLines < sDispH ? sPicLines : sDispH;
    sPicW = sPicWide > 0 && sPicWide < sDispW ? sPicWide : sPicH == sDispH ? sDispW : (int)((long)sDispW * sPicH / sDispH) & ~1;
    direct = sPicW == sDispW && sPicH == sDispH;
    if (!direct)
    {
        if (target(&sPic, sPicW, sPicH) == 0) fbo = sPic.fbo;
        else { direct = 1; sPicW = sDispW; sPicH = sDispH; }
    }

    /* the runs of a material together, where the order doesn't matter; the others only when they follow each other */
    memset(last, 0xFF, f->nmat * sizeof(last[0]));
    for (i = 0; i < f->nrun; i++)
    {
        const GpuRun *r = &f->run[i];
        uint16_t *const had = &last[r->mat][r->place == GPU_LOOSE ? r->needs & 15 : 0];
        uint32_t g = *had;

        if (g == 0xFFFF || sGroup[g].phase != r->phase || sGroup[g].place != r->place || (r->place != GPU_LOOSE && g != ng - 1))
        {
            g = ng++;
            *had = (uint16_t)g;
            sGroup[g].mat = r->mat; sGroup[g].place = r->place; sGroup[g].phase = r->phase; sGroup[g].list = f->mat[r->mat].list; sGroup[g].z = r->z;
            sGroup[g].count = 0; sGroup[g].no = g; sGroup[g].needs = 0;
        }
        else if (r->z < sGroup[g].z) sGroup[g].z = r->z;
        sGroup[g].count += r->count;
        sGroup[g].needs |= r->needs;
        sOf[i] = g;
    }
    if (ng > 1) qsort(sGroup, ng, sizeof(Group), group_cmp);
    {
        static uint32_t at[GPU_MAX_RUNS];

        for (i = 0; i < ng; i++) { at[sGroup[i].no] = ni; sGroup[i].first = ni; ni += sGroup[i].count; }
        for (i = 0; i < f->nrun; i++)
        {
            memcpy(&sIdx[at[sOf[i]]], &f->idx[f->run[i].first], f->run[i].count * 2);
            at[sOf[i]] += f->run[i].count;
        }
    }

    if (ni > 0)
    {
        sBuf = (sBuf + 1) & 7;
        glBindBuffer(GL_ARRAY_BUFFER, sVbo[sBuf]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(f->nv * sizeof(GpuVtx)), f->v, GL_STREAM_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sIbo[sBuf]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(ni * 2), sIdx, GL_STREAM_DRAW);
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, x));
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, u));
        glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, col));
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, ofs));
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);
        glEnableVertexAttribArray(3);
    }
    pass(f, fbo, ng);
    if (!direct)
    {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, sDispW, sDispH);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);     /* (or the chip reads back what the screen's buffer held) */
        whole(sBlit, sPic.tex);
    }
}

/* ------------------------------------------------------------------------------------------------ start, and the frames' way round */
#define FRAMES 3
static GpuFrame sFrame[FRAMES];
static int sThreaded;
static pthread_mutex_t sMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sCv = PTHREAD_COND_INITIALIZER;
static uint32_t sPut, sTaken, sDone;            /* pictures handed in / begun / finished with */
static double sDrawMs, sSwapMs, sWaitMs, sGpuMs;
static volatile int sAsk;
static uint32_t sPicN;

static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int gl_start(void)
{
    const char *e;
    unsigned i;
    double t0 = now_ms();

    sGroup = malloc(sizeof(Group) * GPU_MAX_RUNS);
    sOf = malloc(4 * GPU_MAX_RUNS);
    sIdx = malloc(2 * GPU_MAX_IDX);
    if (!sGroup || !sOf || !sIdx) return -1;
    arm_log("gpu: %s | %s\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
    e = (const char *)glGetString(GL_EXTENSIONS);
    sDiscard = e && strstr(e, "GL_EXT_discard_framebuffer") && arm_cfg_int("discard", 1);
    glDisable(GL_DITHER);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glEnableVertexAttribArray(0);
    glGenBuffers(8, sVbo);
    glGenBuffers(8, sIbo);
    {
        static const char *vs = "attribute vec4 aPos; varying mediump vec2 vUV;\nvoid main() { gl_Position = vec4(aPos.xy, 0.0, 1.0); vUV = aPos.zw; }\n";
        GLuint f = compile(GL_FRAGMENT_SHADER, "precision mediump float; varying mediump vec2 vUV; uniform sampler2D uTex;\nvoid main() { gl_FragColor = vec4(texture2D(uTex, vUV).rgb, 1.0); }\n");

        if (!f) return -1;
        sBlit = link(compile(GL_VERTEX_SHADER, vs), f);
        glUseProgram(sBlit);
        glUniform1i(glGetUniformLocation(sBlit, "uTex"), 0);
    }
    for (i = 0; kProgs[i].k != 0xFFFFFFFFu; i++) program(kProgs[i]);
    arm_log("gpu: %d lines (0: the screen's) on %dx%d, %u shaders built in %.0f ms%s\n", sPicLines, sDispW, sDispH, (unsigned)i, now_ms() - t0, sThreaded ? ", on a thread of its own" : "");
    return 0;
}

static void show(GpuFrame *f)
{
    double t0 = now_ms(), t1, t2;

    draw_frame(f);
    if (sAsk)                           /* how long the chip takes for all of it: only when there is time to wait for that */
    {
        double d;

        glFinish();
        d = now_ms() - t0;
        pthread_mutex_lock(&sMu);
        sAsk = 0;
        sGpuMs = sGpuMs <= 0 ? d : sGpuMs + (d - sGpuMs) * 0.5;
        pthread_mutex_unlock(&sMu);
    }
    t1 = now_ms();
    arm_window_swap();
    t2 = now_ms();
    if (sSwap && t2 - t1 > 1.0) arm_display_beat(t2 * 1e3);     /* it waited for the display: this is one of its beats */
    pthread_mutex_lock(&sMu);
    sDrawMs += t1 - t0; sSwapMs += t2 - t1; sPicN++;
    pthread_mutex_unlock(&sMu);
}

static void *draw_thread(void *arg)
{
    (void)arg;
    arm_window_own();
    if (gl_start() != 0) { arm_log("gpu: the renderer did not start\n"); arm_exit_now(); }
    for (;;)
    {
        GpuFrame *f;

        pthread_mutex_lock(&sMu);
        while (sTaken == sPut)
        {
            struct timespec ts;

            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50000000;
            if (ts.tv_nsec >= 1000000000) { ts.tv_nsec -= 1000000000; ts.tv_sec++; }
            pthread_cond_timedwait(&sCv, &sMu, &ts);
            if (sTaken == sPut) { pthread_mutex_unlock(&sMu); arm_window_quit_check(); pthread_mutex_lock(&sMu); }
        }
        f = &sFrame[sTaken % FRAMES];
        sTaken++;
        pthread_mutex_unlock(&sMu);
        arm_window_quit_check();
        show(f);
        pthread_mutex_lock(&sMu);
        sDone++;
        pthread_cond_broadcast(&sCv);
        pthread_mutex_unlock(&sMu);
    }
    return NULL;
}

int gpu_draw_start(void)
{
    int k;

    for (k = 0; k < FRAMES; k++)
    {
        GpuFrame *f = &sFrame[k];

        f->v = malloc(sizeof(GpuVtx) * GPU_MAX_VERTS);
        f->idx = malloc(2 * GPU_MAX_IDX);
        f->run = malloc(sizeof(GpuRun) * GPU_MAX_RUNS);
        f->mat = malloc(sizeof(GpuMat) * GPU_MAX_MATS);
        if (!f->v || !f->idx || !f->run || !f->mat) return -1;
    }
    if (arm_window_open(&sDispW, &sDispH) != 0) return -1;
    sPicLines = arm_cfg_int("renderheight", 720);
    if (sPicLines < 120 || sPicLines > sDispH) sPicLines = 0;
    sPicWide = arm_cfg_int("renderwidth", 0);
    if (sPicWide < 160) sPicWide = 0;
    sSwap = !arm_cfg_int("novsync", 0);
    sThreaded = arm_cfg_int("renderthread", 1);
    arm_window_loading();
    if (sThreaded)
    {
        pthread_t th;
        pthread_attr_t a;

        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 512 * 1024);
        arm_window_release();
        if (pthread_create(&th, &a, draw_thread, NULL) == 0) { pthread_detach(th); return 0; }
        sThreaded = 0;
    }
    arm_window_own();
    return gl_start();
}

GpuFrame *gpu_frame_get(void)
{
    GpuFrame *f = &sFrame[sPut % FRAMES];

    if (sThreaded)
    {
        pthread_mutex_lock(&sMu);
        while (sPut - sDone >= FRAMES) pthread_cond_wait(&sCv, &sMu);
        pthread_mutex_unlock(&sMu);
    }
    f->nv = f->ni = f->nrun = f->nmat = 0;
    return f;
}

void gpu_frame_put(GpuFrame *f)
{
    if (!sThreaded) { arm_window_quit_check(); show(f); sPut++; return; }
    pthread_mutex_lock(&sMu);
    sPut++;
    pthread_cond_broadcast(&sCv);
    pthread_mutex_unlock(&sMu);
}

/* One picture may be waiting or being drawn while the game makes the next: no more, or what the pad does would show later */
void gpu_frame_wait(void)
{
    double t0;

    if (!sThreaded) return;
    t0 = now_ms();
    pthread_mutex_lock(&sMu);
    while (sPut - sDone >= 2) pthread_cond_wait(&sCv, &sMu);
    pthread_mutex_unlock(&sMu);
    sWaitMs += now_ms() - t0;
}

void gpu_ask_ms(void) { sAsk = 1; }
void gpu_forget_ms(void) { pthread_mutex_lock(&sMu); sGpuMs = 0; pthread_mutex_unlock(&sMu); }
double gpu_last_ms(void)
{
    double r;

    pthread_mutex_lock(&sMu);
    r = sGpuMs;
    pthread_mutex_unlock(&sMu);
    return r;
}

void gpu_screen(int *w, int *h) { *w = sDispW; *h = sDispH; }

/* for the log, every ten seconds: per picture, drawing it / showing it / the game waiting */
void gpu_perf(double *draw, double *swap, double *wait, unsigned *pics)
{
    pthread_mutex_lock(&sMu);
    {
        const double n = sPicN ? sPicN : 1;

        *draw = sDrawMs / n; *swap = sSwapMs / n; *wait = sWaitMs / n; *pics = sPicN;
        sDrawMs = sSwapMs = sWaitMs = 0;
        sPicN = 0;
    }
    pthread_mutex_unlock(&sMu);
}
