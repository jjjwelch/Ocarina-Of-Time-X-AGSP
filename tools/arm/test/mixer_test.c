/* mixer_test.c -- the NEON mixer (arm/include/mixer_neon.h) against mixer.c's own plain loops, on made-up sound. mixer_test.sh builds and runs it. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define PASTE_(a, b) a##b
#define PASTE(a, b) PASTE_(a, b)
#ifdef SIDE
/* one of the two: mixer.c with its names changed */
#define aADPCMdecImpl PASTE(SIDE, dec)
#define aResampleImpl PASTE(SIDE, res)
#define aEnvMixerImpl PASTE(SIDE, env)
#define aMixImpl PASTE(SIDE, mix)
#define aAddMixerImpl PASTE(SIDE, add)
#define aInterleaveImpl PASTE(SIDE, inter)
#define aFilterImpl PASTE(SIDE, filt)
#define aLoadBufferImpl PASTE(SIDE, load)
#define aSaveBufferImpl PASTE(SIDE, save)
#define aLoadADPCMImpl PASTE(SIDE, book)
#define aSetBufferImpl PASTE(SIDE, setb)
#define aSetLoopImpl PASTE(SIDE, loop)
#define aEnvSetup1Impl PASTE(SIDE, es1)
#define aEnvSetup2Impl PASTE(SIDE, es2)
#define aClearBufferImpl PASTE(SIDE, clr)
#define aDMEMMoveImpl PASTE(SIDE, mv)
#define aS8DecImpl PASTE(SIDE, s8)
#define aDuplicateImpl PASTE(SIDE, dup)
#define aResampleZohImpl PASTE(SIDE, zoh)
#define aInterlImpl PASTE(SIDE, il)
#define aHiLoGainImpl PASTE(SIDE, hl)
#define aUnkCmd3Impl PASTE(SIDE, u3)
#define aUnkCmd19Impl PASTE(SIDE, u19)
#include "../../../Shipwright/soh/soh/mixer.c"
#else
#include <stdbool.h>
#define SIDES(x) \
    void x##dec(uint8_t, int16_t*); void x##res(uint8_t, uint16_t, int16_t*); void x##env(uint16_t, uint16_t, bool, bool, bool, bool, bool, int32_t, uint32_t); \
    void x##mix(uint16_t, int16_t, uint16_t, uint16_t); void x##add(uint16_t, uint16_t, uint16_t); void x##inter(uint16_t, uint16_t, uint16_t, uint16_t); \
    void x##filt(uint8_t, uint16_t, int16_t*); void x##load(const void*, uint16_t, uint16_t); void x##save(uint16_t, int16_t*, uint16_t); void x##book(int, const int16_t*); \
    void x##setb(uint8_t, uint16_t, uint16_t, uint16_t); void x##loop(int16_t*); void x##es1(uint8_t, uint16_t, uint16_t, uint16_t); void x##es2(uint16_t, uint16_t);
SIDES(ref)
SIDES(neon)
static int16_t rnd(void) { return (int16_t)(rand() ^ rand() << 5); }
#define BASE 0x3C0
#define SIZE 0xC00
static int16_t in[SIZE / 2], a[SIZE / 2], b[SIZE / 2], s0[16], s1[16];
static int bad;
static void fill(int quiet) { for (int i = 0; i < SIZE / 2; i++) in[i] = quiet ? rnd() / 8 : rnd(); refload(in, BASE, SIZE); neonload(in, BASE, SIZE); }
static void same(const char* what, int n) {
    refsave(BASE, a, SIZE); neonsave(BASE, b, SIZE);
    for (int i = 0; i < SIZE / 2; i++) if (a[i] != b[i]) { if (bad++ < 12) printf("%s %d: at %d: %d, not %d\n", what, n, i, b[i], a[i]); return; }
    if (memcmp(s0, s1, sizeof(s0)) != 0 && bad++ < 12) printf("%s %d: the state\n", what, n);
}
int main(void) {
    int16_t book[8 * 2 * 8], loop[16];
    for (int n = 0; n < 2000; n++) {
        const int quiet = n & 1;
        for (int i = 0; i < 128; i++) book[i] = rnd() / (n & 2 ? 16 : 1);
        for (int i = 0; i < 16; i++) { s0[i] = s1[i] = rnd(); loop[i] = rnd(); }
        refbook(256, book); neonbook(256, book); refloop(loop); neonloop(loop);
        fill(quiet);
        for (int i = 0x600; i < SIZE; i += n % 4 == 3 ? 5 : 9) ((uint8_t*)in)[i] = (uint8_t)((rand() % 13) << 4 | (rand() & 7));
        refload(in, BASE, SIZE); neonload(in, BASE, SIZE);
        refsetb(0, BASE + 0x600, BASE, 0x180); neonsetb(0, BASE + 0x600, BASE, 0x180);
        refdec(n % 4 == 3 ? 4 : n % 3, s0); neondec(n % 4 == 3 ? 4 : n % 3, s1); same("decode", n);
        fill(quiet); s0[5] = s1[5] = (n & 4) ? 0 : -8 - (n & 7);
        refsetb(0, BASE + 0x100, BASE + 0x800, 0x180); neonsetb(0, BASE + 0x100, BASE + 0x800, 0x180);
        { const uint16_t p = (uint16_t)rand(); refres(n & 1, p, s0); neonres(n & 1, p, s1); } same("pitch", n);
        fill(quiet);
        { const uint16_t w = rnd(), x = rnd(), y = rnd(), u = rnd(), v = rnd(); refes1((uint8_t)n, w, x, y); neones1((uint8_t)n, w, x, y); refes2(u, v); neones2(u, v); }
        refenv(BASE, 176, n & 1, n & 2, n & 4, n & 8, n & 16, 0x60708090, 0); neonenv(BASE, 176, n & 1, n & 2, n & 4, n & 8, n & 16, 0x60708090, 0); same("volume", n);
        { const int16_t g = n % 10 == 0 ? -0x8000 : rnd(); refmix(0x18, g, BASE, BASE + 0x200); neonmix(0x18, g, BASE, BASE + 0x200); } same("mix", n);
        refadd(0x180, BASE, BASE + 0x400); neonadd(0x180, BASE, BASE + 0x400); same("add", n);
        refinter(BASE + 0x600, BASE, BASE + 0x200, 0x180); neoninter(BASE + 0x600, BASE, BASE + 0x200, 0x180); same("interleave", n);
        fill(quiet); reffilt(2, 0x180, loop); neonfilt(2, 0x180, loop); reffilt(n & 1, BASE, s0); neonfilt(n & 1, BASE, s1); same("filter", n);
    }
    printf("%s: %d differences\n", bad ? "NOT THE SAME" : "the same", bad);
    return bad != 0;
}
#endif
