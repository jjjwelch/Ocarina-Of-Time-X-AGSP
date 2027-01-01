/* alsastub.c -- a made-up libasound.so.2 for run.sh: a device of SB_ALSA=BUFFER,PERIOD frames at 48000 Hz that takes a period at a time, by the clock.
 * What is played goes to SB_WAV (raw, 48000 Hz stereo) if that is set. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static long buf = 2880, per = 720, inbuf; static double t0; static long taken; static FILE* wav;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int snd_pcm_open(void** h, const char* n, int a, int b) { const char* e = getenv("SB_ALSA"); if (e) sscanf(e, "%ld,%ld", &buf, &per); if ((e = getenv("SB_WAV"))) wav = fopen(e, "ab"); *h = &buf; return 0; }
int snd_pcm_set_params(void* h, int a, int b, unsigned c, unsigned d, int e, unsigned f) { return 0; }
int snd_pcm_get_params(void* h, unsigned long* b, unsigned long* p) { *b = buf; *p = per; return 0; }
int snd_pcm_close(void* h) { t0 = 0; inbuf = 0; if (wav) fclose(wav); wav = 0; return 0; }
int snd_pcm_recover(void* h, int a, int b) { t0 = 0; inbuf = 0; return 0; }
static void drain(void) { long p = (long)((now() - t0) * 48000 / per); while (taken < p) { taken++; inbuf -= per; if (inbuf < 0) inbuf = 0; } }
long snd_pcm_writei(void* h, const void* d, unsigned long n) {
    if (!t0) { t0 = now(); taken = 0; }
    for (drain(); inbuf + (long)n > buf; drain()) { double w = t0 + (double)(taken + 1) * per / 48000 - now(); if (w > 0) { struct timespec t = { (time_t)w, (long)((w - (time_t)w) * 1e9) }; nanosleep(&t, 0); } }
    inbuf += n; if (wav) fwrite(d, 4, n, wav); return n; }
