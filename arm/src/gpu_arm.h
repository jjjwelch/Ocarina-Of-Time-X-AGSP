/* gpu_arm.h -- the console's renderer. The game's display lists describe a picture into a GpuFrame (gfx_arm.c, on the game's thread): vertices in clip
 * space, each once, the triangles that use them, and what each is drawn with. gpu_draw_arm.c draws it with OpenGL ES 2 and shows it, on a thread of its
 * own. */
#ifndef GPU_ARM_H
#define GPU_ARM_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
typedef struct GpuVtx {
    float x, y, z, w;                   /* clip space */
    float u, v;
    uint32_t col, ofs;                  /* bytes r g b a: what a white texel gives; what a black one does, and in its a how much of the fog's colour is */
} GpuVtx;                               /* 32 bytes, sent as they are */

enum { GPU_OPAQUE, GPU_CUTOUT, GPU_BLENDED };
/* where a run of triangles goes among the others of its phase */
enum {
    GPU_LOOSE,                          /* anywhere: nearer wins, depth written, nothing blended. Drawn first, by material, near ones first */
    GPU_BACK,                           /* the backdrop: drawn where nothing else is, after the loose ones, in order */
    GPU_ORDER                           /* in its order, after both */
};
/* what the textures make before the vertices' colours come to it */
enum {
    GPU_X_NONE,
    GPU_X_ONE,                          /* the texel */
    GPU_X_MIX,                          /* from the first texture's to the second's by k0 */
    GPU_X_PROD,                         /* one times the other */
    GPU_X_VMIX,                         /* from the first to the second by the vertices' alpha (in the offset's) */
    GPU_X_SUM,                          /* k0 times the first, k1 times the second, k2 times both */
    GPU_X_LIT                           /* the N64's colour combiner as it stands: cc0, cc1; k0 the primitive colour, k1 the environment's, k2.x the primitive LOD fraction */
};
enum { GPU_OP_DRAW, GPU_OP_BEGIN, GPU_OP_COPY, GPU_OP_READ };   /* triangles; begin drawing into frame buffer `into`, clear; copy the screen to it; read it into memory */

/* what triangles are drawn with */
typedef struct GpuMat {
    uint8_t list, place, op, into;      /* into: 0 the screen, or a frame buffer's number */
    uint8_t test, write, decal;         /* depth: nearer or equal only; written; a little nearer than it is */
    uint8_t stage, a0, a1;              /* GPU_X_*; only the alpha of that texture is used */
    uint8_t nota, texa;                 /* the texel's alpha isn't used; only it is */
    uint8_t fog, gray, hide, add;       /* gray: the picture's grey times grayCol, by its alpha; hide: only the depth is drawn; add: light, over what is there */
    uint8_t filter, wu, wv;             /* filter 1 linear; wrap 0 repeat, 1 mirror, 2 clamp */
    uint8_t ref, wu2, wv2;              /* below this alpha: not drawn */
    int32_t tex, tex2;                  /* textures' numbers */
    float su2, sv2, ou2, ov2;           /* the second one's coordinates: the first's times su2, and ou2 */
    float k0[4], k1[4], k2[4];
    uint32_t fogCol, grayCol, cc0, cc1; /* (cc1's cycle: bit 0 of ccTwo) */
    uint32_t ccTwo;
    int16_t sc[4];                      /* the part of the screen that is drawn to: x, y (from the top), w, h */
} GpuMat;

/* what the vertices of a run need, or a pixel costs less: a colour, an offset and the fog are each fetched for every pixel */
#define GPU_FOGGED 1                    /* some of the fog's colour */
#define GPU_TINTED 2                    /* a colour that isn't white */
#define GPU_FAINT  4                    /* an alpha that isn't 1 */
#define GPU_OFFSET 8                    /* a colour for a black texel */
typedef struct GpuRun { uint32_t first, count; uint16_t mat; uint8_t place, phase, needs; float z; } GpuRun;
/* no data: away with it. levels: the smaller copies are in the data too, so many in all (0: there are none); format GPU_ETC1: that. keep: the data stays
 * where it is */
#define GPU_ETC1 0x8D64
typedef struct GpuUpload { int32_t tex; uint16_t w, h; uint32_t format, type; void *data; uint8_t levels, keep; } GpuUpload;

#define GPU_MAX_VERTS 60000
#define GPU_MAX_IDX   (3 * 40000)
#define GPU_MAX_RUNS  16384
#define GPU_MAX_MATS  4096
#define GPU_MAX_TEX   4096
#define GPU_FBS       8                 /* the first numbers of textures are the frame buffers' */

typedef struct GpuFrame {
    GpuVtx *v;
    uint16_t *idx;
    GpuRun *run;
    GpuMat *mat;
    GpuUpload *up;
    uint32_t nv, ni, nrun, nmat, nup, upMax;
    float bg[3];
} GpuFrame;

/* ---- the drawing side (gpu_draw_arm.c) */
int gpu_draw_start(void);               /* the window is there and the picture's size set */
GpuFrame *gpu_frame_get(void);          /* the next one to fill in, empty; waits for it */
void gpu_frame_put(GpuFrame *f);        /* filled in: drawn and shown when its turn comes */
void gpu_frame_wait(void);              /* until there is room for another */
void gpu_screen(int *w, int *h);
void gpu_perf(double *draw, double *swap, double *wait, unsigned *pics);
void gpu_ask_ms(void);                  /* time one of the next pictures, */
void gpu_forget_ms(void);
double gpu_last_ms(void);               /* what the chip took for it; 0 before the first */
#ifdef __cplusplus
}
#endif
#endif
