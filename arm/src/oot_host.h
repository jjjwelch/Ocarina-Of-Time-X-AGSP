/* oot_host.h -- between the console's C files and Ship of Harkinian's C++ (oot_host.cpp). */
#ifndef OOT_HOST_H
#define OOT_HOST_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- what the display lists name: resources of the archives */
typedef struct OotTex {                 /* a texture of an archive */
    const uint8_t *data;
    uint32_t size;
    uint16_t w, h;
    uint8_t type;                       /* libultraship's TextureType: 1 rgba32, 2 rgba16, 3 ci4, 4 ci8, 5 i4, 6 i8, 7 ia4, 8 ia8, 9 ia16 */
    uint8_t raw;                        /* rgba32 texels to be shown as they are, stretched over what the list thinks it loads */
    float hbyte, vpix;
} OotTex;
int oot_tex_named(const char *path, OotTex *t);         /* "__OTR__..." */
int oot_tex_hashed(uint64_t hash, OotTex *t);
const void *oot_data_named(const char *path);           /* a display list, vertices, a matrix */
const void *oot_data_hashed(uint64_t hash);

/* ---- one tick's pictures */
typedef struct OotMtx { float m[4][4]; } OotMtx;
const float *oot_mtx_between(const void *mtx);          /* the matrix to use in place of the one at that address, or none */

/* ---- the game */
int SDL_main(int argc, char **argv);    /* soh/src/code/main.c: does not return while the game runs */
void oot_flush_saves(void);

/* ---- pads (arm_pads.c): N64 buttons and the stick, -80..80; the right stick, -1..1 with up positive */
typedef struct OotPad { uint16_t buttons; int8_t x, y; float rx, ry; } OotPad;
void arm_pad_read(OotPad *p);

/* ---- the drawing (gfx_arm.c) */
void gfx_picture(const void *list, float between);      /* describes it and hands it over; between: 0 the last tick, 1 this one */
void gfx_wrote(const void *addr);                       /* the texels there have changed */
void gfx_forget(void);                                  /* all textures: a scene goes */
int gfx_frame_buffer(int w, int h, int resize);         /* a picture to draw into, that can be drawn: its number */
void gfx_blended(const char *name, const uint8_t *mask, const uint8_t *instead);        /* texels taken from another texture where the mask says so */
void gfx_depth_ask(float x, float y);                   /* the depth there is wanted (N64 pixels) */
uint16_t gfx_depth(float x, float y);
void gfx_size(int *w, int *h);
#ifdef __cplusplus
}
#endif
#endif
