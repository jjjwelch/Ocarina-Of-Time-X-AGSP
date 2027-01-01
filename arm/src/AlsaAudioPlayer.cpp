// AlsaAudioPlayer.cpp -- the console's sound: what the game makes (32000 samples a second) goes into a ring; a thread of its own brings it to the
// device's 48000 and waits for the device to take it, so neither the game nor its sound thread ever does.
#include "AlsaAudioPlayer.h"

#include <algorithm>
#include <arm_neon.h>
#include <atomic>
#include <cmath>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "arm.h"

namespace Ship {
namespace {
typedef struct snd_pcm snd_pcm_t;
int (*p_open)(snd_pcm_t**, const char*, int, int);
int (*p_set_params)(snd_pcm_t*, int fmt, int access, unsigned ch, unsigned rate, int resample, unsigned latency);
long (*p_writei)(snd_pcm_t*, const void*, unsigned long);
int (*p_close)(snd_pcm_t*);
int (*p_recover)(snd_pcm_t*, int err, int silent);
int (*p_get_params)(snd_pcm_t*, unsigned long*, unsigned long*);
snd_pcm_t* sPcm;

constexpr unsigned kRing = 16384; // half a second of the game's samples
constexpr int kIn = 256, kOut = kIn * 3 / 2, kTaps = 16;
int16_t sRing[kRing * 2];
std::atomic<unsigned> sPut, sGot;
std::atomic<int> sEmpty; // times the ring ran out
std::atomic<int> sLoudest; // of what the device was given, since it was last asked

int Open() {
    static const char* const names[] = { "default", "plughw:0,0", "hw:0,0" };
    static int16_t quiet[1024 * 2];
    static void* lib;
    static bool told;
    if (!lib) {
        lib = dlopen("libasound.so.2", RTLD_NOW);
        if (!lib) lib = dlopen("libasound.so", RTLD_NOW);
        if (!lib) return -1;
        *(void**)&p_open = dlsym(lib, "snd_pcm_open");
        *(void**)&p_set_params = dlsym(lib, "snd_pcm_set_params");
        *(void**)&p_writei = dlsym(lib, "snd_pcm_writei");
        *(void**)&p_close = dlsym(lib, "snd_pcm_close");
        *(void**)&p_recover = dlsym(lib, "snd_pcm_recover");
        *(void**)&p_get_params = dlsym(lib, "snd_pcm_get_params");
    }
    if (!p_open || !p_set_params || !p_writei || !p_recover) return -1;
    for (const char* name : names) {
        snd_pcm_t* h = nullptr;
        unsigned long buffer = 0, period = 0;
        if (p_open(&h, name, 0, 0) < 0 || h == nullptr) {
            if (!told) arm_log("audio: cannot open \"%s\"\n", name);
            continue;
        }
        if (p_set_params(h, 2 /* S16_LE */, 3 /* interleaved */, 2, 48000, 1, (unsigned)arm_cfg_int("audiolatency", 60) * 1000) < 0) {
            arm_log("audio: \"%s\" refused 48000 Hz stereo\n", name);
            continue;
        }
        sPcm = h;
        if (p_get_params) p_get_params(h, &buffer, &period);
        arm_log("audio: opened \"%s\" at 48000 Hz: it holds %lu ms and takes %lu at a time\n", name, buffer / 48, period / 48);
        p_writei(h, quiet, 1024);
        return 0;
    }
    told = true;
    return -1;
}

// two samples in, three out: a windowed sinc for each of the three places between two samples
float sFir[3][kTaps];
void MakeFir() {
    for (int p = 0; p < 3; p++) {
        float sum = 0;
        for (int k = 0; k < kTaps; k++) {
            const double x = (k - (kTaps / 2 - 1)) - p * 2.0 / 3.0 + (p == 2 ? 1.0 : 0.0), t = x / (kTaps / 2);
            const double s = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x * 0.94) / (M_PI * x * 0.94);
            const double w = fabs(t) >= 1.0 ? 0.0 : 0.42 + 0.5 * cos(M_PI * t) + 0.08 * cos(2 * M_PI * t);
            sFir[p][k] = (float)(s * w);
            sum += sFir[p][k];
        }
        for (int k = 0; k < kTaps; k++) sFir[p][k] /= sum;
    }
}
void Resample(const float* l, const float* r, int16_t* out) { // l, r: kTaps - 1 old samples, then kIn new ones
    for (int i = 0; i < kIn; i += 2) {
        static const int from[3] = { 0, 0, 1 };
        for (int p = 0; p < 3; p++, out += 2) {
            const float *a = l + i + from[p], *b = r + i + from[p], *f = sFir[p];
            float32x4_t sa = vmulq_f32(vld1q_f32(a), vld1q_f32(f)), sb = vmulq_f32(vld1q_f32(b), vld1q_f32(f));
            for (int k = 4; k < kTaps; k += 4) {
                sa = vmlaq_f32(sa, vld1q_f32(a + k), vld1q_f32(f + k));
                sb = vmlaq_f32(sb, vld1q_f32(b + k), vld1q_f32(f + k));
            }
            const float32x2_t s = vpadd_f32(vadd_f32(vget_low_f32(sa), vget_high_f32(sa)), vadd_f32(vget_low_f32(sb), vget_high_f32(sb)));
            const int16x4_t v = vqmovn_s32(vcvtq_s32_f32(vcombine_f32(s, s)));
            vst1_lane_s16(out, v, 0);
            vst1_lane_s16(out + 1, v, 1);
        }
    }
}

void* Feed(void*) {
    static float l[kTaps - 1 + kIn], r[kTaps - 1 + kIn];
    static int16_t out[kOut * 2];
    const struct timespec piece = { 0, kIn * 1000000000l / 32000 };
    uint64_t next = 0;
    const int boost = arm_cfg_int("audioprio", -12);
    if (boost) setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), boost);
    MakeFir();
    // The television's side of the sound doesn't always come up with a device that was opened while the picture was only just there: all plays, and
    // nothing is heard until the next start. So it is opened once more a little later, before the game has made a sound.
    const int again = arm_cfg_int("audioagain", 1500);
    uint64_t opened = 0;
    bool heard = false;
    for (;;) {
        if (!sPcm) {
            const uint64_t now = arm_now_ms();
            if (now >= next) {
                next = now + 1000;
                if (Open() == 0 && !opened) opened = now;
            }
        } else if (opened && again > 0 && !heard && p_close && arm_now_ms() - opened >= (uint64_t)again) {
            opened = 0;
            heard = true;
            p_close(sPcm);
            sPcm = nullptr;
            if (Open() != 0) next = arm_now_ms() + 1000;
        }
        const unsigned got = sGot.load(std::memory_order_relaxed), have = sPut.load(std::memory_order_acquire) - got;
        const int n = have < (unsigned)kIn ? (int)have : kIn;
        for (int i = 0; i < n; i++) {
            const int16_t* s = sRing + ((got + i) % kRing) * 2;
            l[kTaps - 1 + i] = s[0];
            r[kTaps - 1 + i] = s[1];
        }
        if (n < kIn) { // nothing made: silence, coming down gently from the last sample
            if (n > 0 || l[kTaps - 2] != 0.0f) sEmpty++;
            float a = n ? l[kTaps - 2 + n] : l[kTaps - 2], b = n ? r[kTaps - 2 + n] : r[kTaps - 2];
            for (int i = n; i < kIn; i++) {
                a *= 0.95f, b *= 0.95f;
                if (fabsf(a) < 1.0f) a = 0.0f;
                if (fabsf(b) < 1.0f) b = 0.0f;
                l[kTaps - 1 + i] = a;
                r[kTaps - 1 + i] = b;
            }
        }
        sGot.store(got + (unsigned)n, std::memory_order_release);
        if (!sPcm) {
            nanosleep(&piece, NULL);
            continue;
        }
        Resample(l, r, out);
        memmove(l, l + kIn, sizeof(float) * (kTaps - 1));
        memmove(r, r + kIn, sizeof(float) * (kTaps - 1));
        {
            int16x8_t top = vdupq_n_s16(0);
            for (int i = 0; i < kOut * 2; i += 8) top = vmaxq_s16(top, vqabsq_s16(vld1q_s16(out + i)));
            int16_t t[8];
            vst1q_s16(t, top);
            const int loud = *std::max_element(t, t + 8);
            if (loud > 0) heard = true;
            if (loud > sLoudest.load(std::memory_order_relaxed)) sLoudest.store(loud, std::memory_order_relaxed);
        }
        long w = p_writei(sPcm, out, kOut);
        if (w < 0) {
            p_recover(sPcm, (int)w, 1);
            w = p_writei(sPcm, out, kOut);
            if (w < 0) p_recover(sPcm, (int)w, 1);
        }
    }
    return nullptr;
}
} // namespace

bool AlsaAudioPlayer::DoInit() {
    static bool started;
    if (started) return true;
    started = true;
    pthread_t th;
    if (pthread_create(&th, NULL, Feed, NULL) == 0) pthread_detach(th);
    return true;
}

int32_t AlsaAudioPlayer::Buffered() {
    return (int32_t)(sPut.load(std::memory_order_relaxed) - sGot.load(std::memory_order_acquire));
}

void AlsaAudioPlayer::DoPlay(const uint8_t* buf, size_t len) {
    const int16_t* in = (const int16_t*)buf;
    unsigned put = sPut.load(std::memory_order_relaxed), n = std::min<unsigned>((unsigned)(len / 4), kRing - (unsigned)Buffered());
    while (n > 0) {
        const unsigned at = put % kRing, m = std::min(n, kRing - at);
        memcpy(sRing + at * 2, in, m * 4);
        in += m * 2, put += m, n -= m;
    }
    sPut.store(put, std::memory_order_release);
}
} // namespace Ship

extern "C" int oot_audio_ran_out(void) { return Ship::sEmpty.exchange(0); }
extern "C" int oot_audio_loudest(void) { return Ship::sLoudest.exchange(0); }
