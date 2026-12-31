/* mixer_neon.h -- the sound's busiest steps (soh/soh/mixer.c), eight samples at a time on the console's NEON: decoding, the pitch, the volumes, the mix.
 * To the sample what the plain loops in mixer.c make (tools/arm/test/mixer_test.c). Included by mixer.c after its state. */
#include <arm_neon.h>

void aADPCMdecImpl(uint8_t flags, ADPCM_STATE state) {
    const uint8_t* in = BUF_U8(rspa.in);
    int16_t* out = BUF_S16(rspa.out);
    int nbytes = ROUND_UP_32(rspa.nbytes);
    const int16x8_t zero = vdupq_n_s16(0);

    if (flags & A_INIT) {
        memset(out, 0, 16 * sizeof(int16_t));
    } else {
        memcpy(out, (flags & A_LOOP) ? (void*)rspa.adpcm_loop_state : (void*)state, 16 * sizeof(int16_t));
    }
    out += 16;
    for (; nbytes > 0; nbytes -= 16 * sizeof(int16_t)) {
        const int shift = *in >> 4;
        const int16_t(*tbl)[8] = rspa.adpcm_table[*in++ & 0xf];
        const int16x8_t t0 = vld1q_s16(tbl[0]), t1 = vld1q_s16(tbl[1]);
        /* the second row moved along: what each sample adds to the ones after it */
        const int16x8_t r1 = vextq_s16(zero, t1, 7), r2 = vextq_s16(zero, t1, 6), r3 = vextq_s16(zero, t1, 5), r4 = vextq_s16(zero, t1, 4),
                        r5 = vextq_s16(zero, t1, 3), r6 = vextq_s16(zero, t1, 2), r7 = vextq_s16(zero, t1, 1);

        for (int i = 0; i < 2; i++) {
            int16x8_t ins;
            if (flags & 4) {
                int16_t v[8];
                for (int j = 0; j < 8; j++) {
                    v[j] = (int16_t)(((int8_t)(in[j >> 2] << ((j & 3) * 2))) >> 6);
                }
                in += 2;
                ins = vld1q_s16(v);
            } else {
                uint32_t four;
                memcpy(&four, in, 4);
                const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(four));
                const int8x8_t z = vreinterpret_s8_u8(vzip_u8(b, vshl_n_u8(b, 4)).val[0]); /* a nibble at the top of each byte */
                in += 4;
                ins = vmovl_s8(vshr_n_s8(z, 4));
            }
            ins = vshlq_s16(ins, vdupq_n_s16((int16_t)shift));
            {
                const int16x4_t a = vget_low_s16(ins), b = vget_high_s16(ins);
                int32x4_t lo = vshll_n_s16(a, 11), hi = vshll_n_s16(b, 11);
                const int16x4_t p = vld1_s16(out - 4); /* p[3] the last, p[2] the one before */
#define ROW(t, v, n)                                  \
    lo = vmlal_lane_s16(lo, vget_low_s16(t), v, n);   \
    hi = vmlal_lane_s16(hi, vget_high_s16(t), v, n);
                ROW(t0, p, 2)
                ROW(t1, p, 3)
                ROW(r1, a, 0)
                ROW(r2, a, 1)
                ROW(r3, a, 2)
                hi = vmlal_lane_s16(hi, vget_high_s16(r4), a, 3);
                hi = vmlal_lane_s16(hi, vget_high_s16(r5), b, 0);
                hi = vmlal_lane_s16(hi, vget_high_s16(r6), b, 1);
                hi = vmlal_lane_s16(hi, vget_high_s16(r7), b, 2);
#undef ROW
                vst1q_s16(out, vcombine_s16(vqshrn_n_s32(lo, 11), vqshrn_n_s32(hi, 11)));
            }
            out += 8;
        }
    }
    memcpy(state, out - 16, 16 * sizeof(int16_t));
}

void aResampleImpl(uint8_t flags, uint16_t pitch, RESAMPLE_STATE state) {
    int16_t tmp[16];
    int16_t* in_initial = BUF_S16(rspa.in);
    int16_t* in = in_initial;
    int16_t* out = BUF_S16(rspa.out);
    int nbytes = ROUND_UP_16(rspa.nbytes);
    uint32_t pos;
    const uint32_t step = (uint32_t)pitch << 1;
    int i;

    if (flags & A_INIT) {
        memset(tmp, 0, 5 * sizeof(int16_t));
    } else {
        memcpy(tmp, state, 16 * sizeof(int16_t));
    }
    if (flags & 2) {
        memcpy(in - 8, tmp + 8, 8 * sizeof(int16_t));
        in -= tmp[5] / sizeof(int16_t);
    }
    in -= 4;
    pos = (uint16_t)tmp[4];
    memcpy(in, tmp, 4 * sizeof(int16_t));

    do {
        int16x4_t v[8];
        for (i = 0; i < 8; i++) {
            /* a rounded product of each of the four samples and its weight, as (a * b + 0x4000) >> 15 */
            v[i] = vqrdmulh_s16(vld1_s16(in), vld1_s16(resample_table[pos >> 10]));
            pos += step;
            in += pos >> 16;
            pos &= 0xFFFF;
        }
        {
            const int32x4_t a = vpaddlq_s16(vcombine_s16(v[0], v[1])), b = vpaddlq_s16(vcombine_s16(v[2], v[3]));
            const int32x4_t c = vpaddlq_s16(vcombine_s16(v[4], v[5])), d = vpaddlq_s16(vcombine_s16(v[6], v[7]));
            const int32x4_t e = vcombine_s32(vpadd_s32(vget_low_s32(a), vget_high_s32(a)), vpadd_s32(vget_low_s32(b), vget_high_s32(b)));
            const int32x4_t f = vcombine_s32(vpadd_s32(vget_low_s32(c), vget_high_s32(c)), vpadd_s32(vget_low_s32(d), vget_high_s32(d)));
            vst1q_s16(out, vcombine_s16(vqmovn_s32(e), vqmovn_s32(f)));
        }
        out += 8;
        nbytes -= 8 * sizeof(int16_t);
    } while (nbytes > 0);

    state[4] = (int16_t)pos;
    memcpy(state, in, 4 * sizeof(int16_t));
    i = (in - in_initial + 4) & 7;
    in -= i;
    if (i != 0) {
        i = -8 - i;
    }
    state[5] = i;
    memcpy(state + 8, in, 8 * sizeof(int16_t));
}

/* x * vol >> 16, vol without a sign */
static inline int16x8_t scaled(int16x8_t x, uint16_t vol) {
    const int16x4_t v = vdup_n_s16((int16_t)vol);
    const int16x8_t h = vcombine_s16(vshrn_n_s32(vmull_s16(vget_low_s16(x), v), 16), vshrn_n_s32(vmull_s16(vget_high_s16(x), v), 16));
    return (vol & 0x8000) ? vaddq_s16(h, x) : h;
}

void aEnvMixerImpl(uint16_t in_addr, uint16_t n_samples, bool swap_reverb, bool neg_3, bool neg_2, bool neg_left,
                   bool neg_right, int32_t wet_dry_addr, u32 unk) {
    const int16_t* in = BUF_S16(in_addr);
    int16_t* dry0 = BUF_S16(((wet_dry_addr >> 24) & 0xFF) << 4);
    int16_t* dry1 = BUF_S16(((wet_dry_addr >> 16) & 0xFF) << 4);
    int16_t* wet0 = BUF_S16(((wet_dry_addr >> 8) & 0xFF) << 4);
    int16_t* wet1 = BUF_S16(((wet_dry_addr)&0xFF) << 4);
    const int16x8_t n0 = vdupq_n_s16(neg_left ? -1 : 0), n1 = vdupq_n_s16(neg_right ? -1 : 0);
    const int16x8_t n2 = vdupq_n_s16(neg_3 ? -4 : 0), n3 = vdupq_n_s16(neg_2 ? -2 : 0);
    int n = ROUND_UP_16(n_samples);
    uint16_t vol0 = rspa.vol[0], vol1 = rspa.vol[1], vol_wet = rspa.vol_wet;

    do {
        const int16x8_t x = vld1q_s16(in);
        const int16x8_t l = veorq_s16(scaled(x, vol0), n0), r = veorq_s16(scaled(x, vol1), n1);
        vst1q_s16(dry0, vqaddq_s16(vld1q_s16(dry0), l));
        vst1q_s16(dry1, vqaddq_s16(vld1q_s16(dry1), r));
        vst1q_s16(wet0, vqaddq_s16(vld1q_s16(wet0), veorq_s16(scaled(swap_reverb ? r : l, vol_wet), n2)));
        vst1q_s16(wet1, vqaddq_s16(vld1q_s16(wet1), veorq_s16(scaled(swap_reverb ? l : r, vol_wet), n3)));
        in += 8, dry0 += 8, dry1 += 8, wet0 += 8, wet1 += 8;
        vol0 += rspa.rate[0];
        vol1 += rspa.rate[1];
        vol_wet += rspa.rate_wet;
        n -= 8;
    } while (n > 0);
}

void aMixImpl(uint16_t count, int16_t gain, uint16_t in_addr, uint16_t out_addr) {
    int nbytes = ROUND_UP_32(ROUND_DOWN_16(count << 4));
    const int16_t* in = BUF_S16(in_addr);
    int16_t* out = BUF_S16(out_addr);

    for (; nbytes > 0; nbytes -= 8 * sizeof(int16_t), in += 8, out += 8) {
        const int16x8_t a = vld1q_s16(out), b = vld1q_s16(in);
        if (gain == -0x8000) {
            vst1q_s16(out, vqsubq_s16(a, b));
        } else {
            const int32x4_t lo = vmlal_n_s16(vmull_n_s16(vget_low_s16(a), 0x7FFF), vget_low_s16(b), gain);
            const int32x4_t hi = vmlal_n_s16(vmull_n_s16(vget_high_s16(a), 0x7FFF), vget_high_s16(b), gain);
            vst1q_s16(out, vcombine_s16(vqrshrn_n_s32(lo, 15), vqrshrn_n_s32(hi, 15)));
        }
    }
}

void aAddMixerImpl(uint16_t count, uint16_t in_addr, uint16_t out_addr) {
    const int16_t* in = BUF_S16(in_addr);
    int16_t* out = BUF_S16(out_addr);
    int nbytes = ROUND_UP_64(ROUND_DOWN_16(count));

    do {
        vst1q_s16(out, vqaddq_s16(vld1q_s16(out), vld1q_s16(in)));
        in += 8, out += 8;
        nbytes -= 8 * sizeof(int16_t);
    } while (nbytes > 0);
}

void aInterleaveImpl(uint16_t dest, uint16_t left, uint16_t right, uint16_t c) {
    int count = ROUND_UP_8(c) / sizeof(int16_t) / 4;
    const int16_t* l = BUF_S16(left);
    const int16_t* r = BUF_S16(right);
    int16_t* d = BUF_S16(dest);

    for (; count > 0; count--, l += 4, r += 4, d += 8) {
        const int16x4x2_t v = { { vld1_s16(l), vld1_s16(r) } };
        vst2_s16(d, v);
    }
}

void aFilterImpl(uint8_t flags, uint16_t count_or_buf, int16_t* state_or_filter) {
    if (flags > A_INIT) {
        rspa.filter_count = ROUND_UP_16(count_or_buf);
        memcpy(rspa.filter, state_or_filter, sizeof(rspa.filter));
    } else {
        int16_t tmp[16], tmp2[8], back[8];
        int count = rspa.filter_count;
        int16_t* buf = BUF_S16(count_or_buf);

        if (flags == A_INIT) {
            memset(tmp, 0, 8 * sizeof(int16_t));
            memset(tmp2, 0, 8 * sizeof(int16_t));
        } else {
            memcpy(tmp, state_or_filter, 8 * sizeof(int16_t));
            memcpy(tmp2, state_or_filter + 8, 8 * sizeof(int16_t));
        }
        for (int i = 0; i < 8; i++) {
            rspa.filter[i] = (tmp2[i] + rspa.filter[i]) / 2;
        }
        for (int i = 0; i < 8; i++) {
            back[i] = rspa.filter[7 - i];
        }
        {
            const int16x4_t f0 = vld1_s16(back), f1 = vld1_s16(back + 4);
            do {
                memcpy(tmp + 8, buf, 8 * sizeof(int16_t));
                for (int i = 0; i < 8; i++) {
                    int32x4_t s = vmull_s16(vld1_s16(tmp + i), f0);
                    int64x2_t t;

                    t = vpaddlq_s32(s);
                    t = vpadalq_s32(t, vmull_s16(vld1_s16(tmp + i + 4), f1));
                    buf[i] = clamp16((int32_t)((vgetq_lane_s64(t, 0) + vgetq_lane_s64(t, 1) + 0x4000) >> 15));
                }
                memcpy(tmp, tmp + 8, 8 * sizeof(int16_t));
                buf += 8;
                count -= 8 * sizeof(int16_t);
            } while (count > 0);
        }
        memcpy(state_or_filter, tmp, 8 * sizeof(int16_t));
        memcpy(state_or_filter + 8, rspa.filter, 8 * sizeof(int16_t));
    }
}
