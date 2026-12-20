#include "PitchShifter.hpp"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
    #ifdef _MSC_VER
        #include <immintrin.h>
        #include <intrin.h>
    #else
        #include <cpuid.h>
    #endif
#elif defined(__aarch64__) || defined(_M_ARM64)
    #include <arm_neon.h>
#endif

namespace pitch_simd {
#if defined(__x86_64__) || defined(_M_X64)
namespace avx {
void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, size_t size,
    float const* window, float const* r4Cos, float const* r4Sin, float const* r2cCos,
    float const* r2cSin
);
void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, size_t size, float const* scaledWindow, float const* r4Cos,
    float const* r4InvSin, float const* r2cCos, float const* r2cSin
);
void analyzeBins(
    float const* re, float const* im, float* lastPhase, float* magnitude, float* frequency,
    size_t magCount, size_t count
);
void synthesizeBins(
    float const* shiftedMagnitude, float const* shiftedFrequency, float* phaseSum, float* outRe,
    float* outIm, size_t count
);
bool channelsIdentical(float const* stereo, size_t frames);
double scrubAndAbsSum(float* stereo, size_t frames, size_t channel, bool mono);
}

namespace avx2 {
void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, size_t size,
    float const* window, float const* r4Cos, float const* r4Sin, float const* r2cCos,
    float const* r2cSin
);
void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, size_t size, float const* scaledWindow, float const* r4Cos,
    float const* r4InvSin, float const* r2cCos, float const* r2cSin
);
void analyzeBins(
    float const* re, float const* im, float* lastPhase, float* magnitude, float* frequency,
    size_t magCount, size_t count
);
void synthesizeBins(
    float const* shiftedMagnitude, float const* shiftedFrequency, float* phaseSum, float* outRe,
    float* outIm, size_t count
);
bool channelsIdentical(float const* stereo, size_t frames);
double scrubAndAbsSum(float* stereo, size_t frames, size_t channel, bool mono);
}
#endif

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kHalfPi = 1.57079632679489661923f;
constexpr float kThreeHalfPi = 4.71238898038468985769f;
constexpr float kInvTwoPi = 0.15915494309189533577f;
constexpr float kTwoOverPi = 0.63661977236758134308f;

namespace portable {
template <bool Inverse>
bool stockhamFft(
    float* reA, float* imA, float* reB, float* imB, size_t m, float const* r4Cos, float const* r4Sin
) {
    unsigned log2m = 0;
    while ((size_t(1) << log2m) < m)
        ++log2m;
    float* sRe = reA;
    float* sIm = imA;
    float* dRe = reB;
    float* dIm = imB;
    size_t s = 1;
    if (log2m & 1u) {
        size_t const q = m / 2;
        for (size_t j = 0; j < q; ++j) {
            float const a0r = sRe[j], a1r = sRe[j + q];
            float const a0i = sIm[j], a1i = sIm[j + q];
            dRe[2 * j] = a0r + a1r;
            dIm[2 * j] = a0i + a1i;
            dRe[2 * j + 1] = a0r - a1r;
            dIm[2 * j + 1] = a0i - a1i;
        }
        std::swap(sRe, dRe);
        std::swap(sIm, dIm);
        s = 2;
    }
    size_t twOff = 0;
    for (; s < m; s *= 4) {
        size_t const q = m / (4 * s);
        size_t const stride = q * s;
        if (s == 1) {
            for (size_t j = 0; j < q; ++j) {
                float const a0r = sRe[j], a1r = sRe[j + q], a2r = sRe[j + 2 * q],
                            a3r = sRe[j + 3 * q];
                float const a0i = sIm[j], a1i = sIm[j + q], a2i = sIm[j + 2 * q],
                            a3i = sIm[j + 3 * q];
                float const u0r = a0r + a2r, u0i = a0i + a2i;
                float const u1r = a0r - a2r, u1i = a0i - a2i;
                float const u2r = a1r + a3r, u2i = a1i + a3i;
                float const u3r = a1r - a3r, u3i = a1i - a3i;
                dRe[4 * j] = u0r + u2r;
                dIm[4 * j] = u0i + u2i;
                dRe[4 * j + 2] = u0r - u2r;
                dIm[4 * j + 2] = u0i - u2i;
                dRe[4 * j + 1] = Inverse ? u1r - u3i : u1r + u3i;
                dIm[4 * j + 1] = Inverse ? u1i + u3r : u1i - u3r;
                dRe[4 * j + 3] = Inverse ? u1r + u3i : u1r - u3i;
                dIm[4 * j + 3] = Inverse ? u1i - u3r : u1i + u3r;
            }
        }
        else {
            float const* c1 = r4Cos + twOff;
            float const* c2 = c1 + s;
            float const* c3 = c2 + s;
            float const* s1 = r4Sin + twOff;
            float const* s2 = s1 + s;
            float const* s3 = s2 + s;
            twOff += 3 * s;
            for (size_t j = 0; j < q; ++j) {
                for (size_t k = 0; k < s; ++k) {
                    size_t const src = j * s + k;
                    float const a0r = sRe[src], a0i = sIm[src];
                    float const a1r = sRe[src + stride], a1i = sIm[src + stride];
                    float const a2r = sRe[src + 2 * stride], a2i = sIm[src + 2 * stride];
                    float const a3r = sRe[src + 3 * stride], a3i = sIm[src + 3 * stride];
                    float const t1r = a1r * c1[k] - a1i * s1[k], t1i = a1r * s1[k] + a1i * c1[k];
                    float const t2r = a2r * c2[k] - a2i * s2[k], t2i = a2r * s2[k] + a2i * c2[k];
                    float const t3r = a3r * c3[k] - a3i * s3[k], t3i = a3r * s3[k] + a3i * c3[k];
                    float const u0r = a0r + t2r, u0i = a0i + t2i;
                    float const u1r = a0r - t2r, u1i = a0i - t2i;
                    float const u2r = t1r + t3r, u2i = t1i + t3i;
                    float const u3r = t1r - t3r, u3i = t1i - t3i;
                    size_t const dst = 4 * j * s + k;
                    dRe[dst] = u0r + u2r;
                    dIm[dst] = u0i + u2i;
                    dRe[dst + 2 * s] = u0r - u2r;
                    dIm[dst + 2 * s] = u0i - u2i;
                    dRe[dst + s] = Inverse ? u1r - u3i : u1r + u3i;
                    dIm[dst + s] = Inverse ? u1i + u3r : u1i - u3r;
                    dRe[dst + 3 * s] = Inverse ? u1r + u3i : u1r - u3i;
                    dIm[dst + 3 * s] = Inverse ? u1i - u3r : u1i + u3r;
                }
            }
        }
        std::swap(sRe, dRe);
        std::swap(sIm, dIm);
    }
    return sRe == reA;
}

void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, Plan const& plan
) {
    size_t const m = plan.size / 2;
    for (size_t i = 0; i < m; ++i) {
        specRe[i] = input[2 * i] * plan.window[2 * i];
        specIm[i] = input[2 * i + 1] * plan.window[2 * i + 1];
    }
    bool const inA = stockhamFft<false>(specRe, specIm, tmpRe, tmpIm, m, plan.r4Cos, plan.r4Sin);
    float const* zRe = inA ? specRe : tmpRe;
    float const* zIm = inA ? specIm : tmpIm;
    float const z0r = zRe[0], z0i = zIm[0];
    specRe[0] = z0r + z0i;
    specIm[0] = 0.f;
    specRe[m] = z0r - z0i;
    specIm[m] = 0.f;
    size_t const halfM = m / 2;
    for (size_t k = 1; k < halfM; ++k) {
        size_t const mk = m - k;
        float const zr = zRe[k], zi = zIm[k], ur = zRe[mk], ui = zIm[mk];
        float const er = .5f * (zr + ur), ei = .5f * (zi - ui);
        float const or_ = .5f * (zi + ui), oi = .5f * (ur - zr);
        float const ck = plan.r2cCos[k], sk = plan.r2cSin[k];
        float const tr = or_ * ck - oi * sk, ti = or_ * sk + oi * ck;
        specRe[k] = er + tr;
        specIm[k] = ei + ti;
        specRe[mk] = er - tr;
        specIm[mk] = ti - ei;
    }
    specRe[halfM] = zRe[halfM];
    specIm[halfM] = -zIm[halfM];
}

void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, Plan const& plan
) {
    size_t const m = plan.size / 2;
    size_t const halfM = m / 2;
    re[0] = inRe[0] + inRe[m];
    im[0] = inRe[0] - inRe[m];
    for (size_t k = 1; k < halfM; ++k) {
        size_t const mk = m - k;
        float const sr = inRe[k], si = inIm[k], ur = inRe[mk], ui = inIm[mk];
        float const ar = .5f * (sr + ur), ai = .5f * (si - ui);
        float const dr = .5f * (sr - ur), di = .5f * (si + ui);
        float const ck = plan.r2cCos[k], sk = plan.r2cSin[k];
        float const br = dr * sk - di * ck, bi = dr * ck + di * sk;
        re[k] = ar + br;
        im[k] = ai + bi;
        re[mk] = ar - br;
        im[mk] = bi - ai;
    }
    re[halfM] = inRe[halfM];
    im[halfM] = -inIm[halfM];
    bool const inA = stockhamFft<true>(re, im, tmpRe, tmpIm, m, plan.r4Cos, plan.r4InvSin);
    float const* yRe = inA ? re : tmpRe;
    float const* yIm = inA ? im : tmpIm;
    for (size_t i = 0; i < m; ++i) {
        accumulator[2 * i] += plan.scaledWindow[2 * i] * yRe[i];
        accumulator[2 * i + 1] += plan.scaledWindow[2 * i + 1] * yIm[i];
    }
}

void analyzeBins(
    float const* re, float const* im, float* lastPhase, float* magnitude, float* frequency,
    size_t magCount, size_t count
) {
    static constexpr float kPhaseStep[4] = {0.f, kHalfPi, kPi, kThreeHalfPi};
    for (size_t k = 0; k < count; ++k) {
        float const xr = re[k], xi = im[k];
        if (k < magCount) magnitude[k] = std::sqrt(xr * xr + xi * xi);
        float const ph = std::atan2(xi, xr);
        float delta = (ph - lastPhase[k]) - kPhaseStep[k & 3u];
        lastPhase[k] = ph;
        delta -= std::round(delta * kInvTwoPi) * kTwoPi;
        frequency[k] = float(k) + delta * kTwoOverPi;
    }
}

void synthesizeBins(
    float const* shiftedMagnitude, float const* shiftedFrequency, float* phaseSum, float* outRe,
    float* outIm, size_t count
) {
    for (size_t k = 0; k < count; ++k) {
        float const sf = shiftedFrequency[k];
        float const frac = sf - std::nearbyint(sf * .25f) * 4.f;
        float p = phaseSum[k] + frac * kHalfPi;
        p -= std::nearbyint(p * kInvTwoPi) * kTwoPi;
        phaseSum[k] = p;
        float const mag = shiftedMagnitude[k];
        if (mag == 0.f) {
            outRe[k] = 0.f;
            outIm[k] = 0.f;
            continue;
        }
        outRe[k] = mag * std::cos(p);
        outIm[k] = mag * std::sin(p);
    }
}

bool channelsIdentical(float const* stereo, size_t frames) {
    for (size_t i = 0; i < frames; ++i) {
        uint32_t l = 0, r = 0;
        std::memcpy(&l, stereo + i * 2, sizeof(l));
        std::memcpy(&r, stereo + i * 2 + 1, sizeof(r));
        if (l != r) return false;
    }
    return true;
}

double scrubAndAbsSum(float* stereo, size_t frames, size_t channel, bool) {
    double sum = 0;
    for (size_t i = 0; i < frames; ++i) {
        auto& sample = stereo[i * 2 + channel];
        if (!(std::abs(sample) <= 1e6f)) sample = 0.f;
        sum += std::abs(sample);
    }
    return sum;
}

Ops const kOps{forwardR2C, inverseC2R, analyzeBins, synthesizeBins, channelsIdentical, scrubAndAbsSum};
} // namespace portable

#if defined(__x86_64__) || defined(_M_X64)
namespace avx_wrap {
void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, Plan const& plan
) {
    avx::forwardR2C(
        input,
        specRe,
        specIm,
        tmpRe,
        tmpIm,
        plan.size,
        plan.window,
        plan.r4Cos,
        plan.r4Sin,
        plan.r2cCos,
        plan.r2cSin
    );
}

void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, Plan const& plan
) {
    avx::inverseC2R(
        inRe,
        inIm,
        re,
        im,
        tmpRe,
        tmpIm,
        accumulator,
        plan.size,
        plan.scaledWindow,
        plan.r4Cos,
        plan.r4InvSin,
        plan.r2cCos,
        plan.r2cSin
    );
}

Ops const kOps{
    forwardR2C,
    inverseC2R,
    avx::analyzeBins,
    avx::synthesizeBins,
    avx::channelsIdentical,
    avx::scrubAndAbsSum
};
}

namespace avx2_wrap {
void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, Plan const& plan
) {
    avx2::forwardR2C(
        input,
        specRe,
        specIm,
        tmpRe,
        tmpIm,
        plan.size,
        plan.window,
        plan.r4Cos,
        plan.r4Sin,
        plan.r2cCos,
        plan.r2cSin
    );
}

void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, Plan const& plan
) {
    avx2::inverseC2R(
        inRe,
        inIm,
        re,
        im,
        tmpRe,
        tmpIm,
        accumulator,
        plan.size,
        plan.scaledWindow,
        plan.r4Cos,
        plan.r4InvSin,
        plan.r2cCos,
        plan.r2cSin
    );
}

Ops const kOps{
    forwardR2C,
    inverseC2R,
    avx2::analyzeBins,
    avx2::synthesizeBins,
    avx2::channelsIdentical,
    avx2::scrubAndAbsSum
};
}

struct CpuFeatures {
    bool avx = false;
    bool avx2Fma = false;
};

CpuFeatures detectCpu() {
    static CpuFeatures const features = [] {
        CpuFeatures f;
    #ifdef _MSC_VER
        int info0[4]{};
        __cpuid(info0, 0);
        int const maxLeaf = info0[0];
        if (maxLeaf < 1) return f;
        int info1[4]{};
        __cpuid(info1, 1);
        unsigned const ecx1 = unsigned(info1[2]);
    #else
        unsigned const maxLeaf = __get_cpuid_max(0, nullptr);
        if (maxLeaf < 1) return f;
        unsigned a = 0, b = 0, ecx1 = 0, d = 0;
        if (!__get_cpuid(1, &a, &b, &ecx1, &d)) return f;
    #endif
        if (!(ecx1 & (1u << 27)) || !(ecx1 & (1u << 28))) return f;
    #ifdef _MSC_VER
        unsigned long long const xcr0 = _xgetbv(0);
    #else
        unsigned low = 0, high = 0;
        __asm__("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        unsigned long long const xcr0 = low | (static_cast<unsigned long long>(high) << 32);
    #endif
        if ((xcr0 & 6) != 6) return f;
        f.avx = true;
        bool const hasFma = (ecx1 & (1u << 12)) != 0;
        if (hasFma && maxLeaf >= 7) {
    #ifdef _MSC_VER
            int info7[4]{};
            __cpuidex(info7, 7, 0);
            unsigned const ebx7 = unsigned(info7[1]);
    #else
            unsigned a7 = 0, ebx7 = 0, c7 = 0, d7 = 0;
            __cpuid_count(7, 0, a7, ebx7, c7, d7);
    #endif
            f.avx2Fma = (ebx7 & (1u << 5)) != 0;
        }
        return f;
    }();
    return features;
}
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
namespace neon {
constexpr float kPiOver2Hi = 1.5707962512969970703125f;
constexpr float kPiOver2Lo = 7.549790126e-08f;

inline float32x4_t reverse4(float32x4_t v) {
    float32x4_t const r = vrev64q_f32(v);
    return vextq_f32(r, r, 2);
}

inline void radix2Pass1(float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m) {
    size_t const q = m / 2;
    for (size_t j = 0; j < q; j += 4) {
        float32x4_t const a0r = vld1q_f32(srcRe + j), a1r = vld1q_f32(srcRe + j + q);
        float32x4_t const a0i = vld1q_f32(srcIm + j), a1i = vld1q_f32(srcIm + j + q);
        float32x4_t const y0r = vaddq_f32(a0r, a1r), y1r = vsubq_f32(a0r, a1r);
        float32x4_t const y0i = vaddq_f32(a0i, a1i), y1i = vsubq_f32(a0i, a1i);
        vst1q_f32(dstRe + 2 * j, vzip1q_f32(y0r, y1r));
        vst1q_f32(dstRe + 2 * j + 4, vzip2q_f32(y0r, y1r));
        vst1q_f32(dstIm + 2 * j, vzip1q_f32(y0i, y1i));
        vst1q_f32(dstIm + 2 * j + 4, vzip2q_f32(y0i, y1i));
    }
}

inline void store4x4(float* dst, float32x4_t v0, float32x4_t v1, float32x4_t v2, float32x4_t v3) {
    float32x4_t const t0 = vtrn1q_f32(v0, v1), t1 = vtrn2q_f32(v0, v1);
    float32x4_t const t2 = vtrn1q_f32(v2, v3), t3 = vtrn2q_f32(v2, v3);
    vst1q_f32(dst, vcombine_f32(vget_low_f32(t0), vget_low_f32(t2)));
    vst1q_f32(dst + 4, vcombine_f32(vget_low_f32(t1), vget_low_f32(t3)));
    vst1q_f32(dst + 8, vcombine_f32(vget_high_f32(t0), vget_high_f32(t2)));
    vst1q_f32(dst + 12, vcombine_f32(vget_high_f32(t1), vget_high_f32(t3)));
}

template <bool Inverse>
inline void radix4Pass1(float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m) {
    size_t const q = m / 4;
    for (size_t j = 0; j < q; j += 4) {
        float32x4_t const a0r = vld1q_f32(srcRe + j);
        float32x4_t const a1r = vld1q_f32(srcRe + j + q);
        float32x4_t const a2r = vld1q_f32(srcRe + j + 2 * q);
        float32x4_t const a3r = vld1q_f32(srcRe + j + 3 * q);
        float32x4_t const a0i = vld1q_f32(srcIm + j);
        float32x4_t const a1i = vld1q_f32(srcIm + j + q);
        float32x4_t const a2i = vld1q_f32(srcIm + j + 2 * q);
        float32x4_t const a3i = vld1q_f32(srcIm + j + 3 * q);

        float32x4_t const u0r = vaddq_f32(a0r, a2r), u0i = vaddq_f32(a0i, a2i);
        float32x4_t const u1r = vsubq_f32(a0r, a2r), u1i = vsubq_f32(a0i, a2i);
        float32x4_t const u2r = vaddq_f32(a1r, a3r), u2i = vaddq_f32(a1i, a3i);
        float32x4_t const u3r = vsubq_f32(a1r, a3r), u3i = vsubq_f32(a1i, a3i);

        float32x4_t const y0r = vaddq_f32(u0r, u2r), y0i = vaddq_f32(u0i, u2i);
        float32x4_t const y2r = vsubq_f32(u0r, u2r), y2i = vsubq_f32(u0i, u2i);
        float32x4_t const y1r = Inverse ? vsubq_f32(u1r, u3i) : vaddq_f32(u1r, u3i);
        float32x4_t const y1i = Inverse ? vaddq_f32(u1i, u3r) : vsubq_f32(u1i, u3r);
        float32x4_t const y3r = Inverse ? vaddq_f32(u1r, u3i) : vsubq_f32(u1r, u3i);
        float32x4_t const y3i = Inverse ? vsubq_f32(u1i, u3r) : vaddq_f32(u1i, u3r);

        store4x4(dstRe + 4 * j, y0r, y1r, y2r, y3r);
        store4x4(dstIm + 4 * j, y0i, y1i, y2i, y3i);
    }
}

template <bool Inverse>
inline void radix4Pass2(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m,
    float const* r4Cos, float const* r4Sin
) {
    size_t const q = m / 8;
    size_t const stride = q * 2;
    auto loadPair = [](float const* p) {
        float32x2_t const v = vld1_f32(p);
        return vcombine_f32(v, v);
    };
    float32x4_t const w1r = loadPair(r4Cos), w1i = loadPair(r4Sin);
    float32x4_t const w2r = loadPair(r4Cos + 2), w2i = loadPair(r4Sin + 2);
    float32x4_t const w3r = loadPair(r4Cos + 4), w3i = loadPair(r4Sin + 4);
    for (size_t j = 0; j < q; j += 2) {
        size_t const off = j * 2;
        float32x4_t const a0r = vld1q_f32(srcRe + off);
        float32x4_t const a1r = vld1q_f32(srcRe + off + stride);
        float32x4_t const a2r = vld1q_f32(srcRe + off + 2 * stride);
        float32x4_t const a3r = vld1q_f32(srcRe + off + 3 * stride);
        float32x4_t const a0i = vld1q_f32(srcIm + off);
        float32x4_t const a1i = vld1q_f32(srcIm + off + stride);
        float32x4_t const a2i = vld1q_f32(srcIm + off + 2 * stride);
        float32x4_t const a3i = vld1q_f32(srcIm + off + 3 * stride);

        float32x4_t const t1r = vfmsq_f32(vmulq_f32(a1r, w1r), a1i, w1i);
        float32x4_t const t1i = vfmaq_f32(vmulq_f32(a1i, w1r), a1r, w1i);
        float32x4_t const t2r = vfmsq_f32(vmulq_f32(a2r, w2r), a2i, w2i);
        float32x4_t const t2i = vfmaq_f32(vmulq_f32(a2i, w2r), a2r, w2i);
        float32x4_t const t3r = vfmsq_f32(vmulq_f32(a3r, w3r), a3i, w3i);
        float32x4_t const t3i = vfmaq_f32(vmulq_f32(a3i, w3r), a3r, w3i);

        float32x4_t const u0r = vaddq_f32(a0r, t2r), u0i = vaddq_f32(a0i, t2i);
        float32x4_t const u1r = vsubq_f32(a0r, t2r), u1i = vsubq_f32(a0i, t2i);
        float32x4_t const u2r = vaddq_f32(t1r, t3r), u2i = vaddq_f32(t1i, t3i);
        float32x4_t const u3r = vsubq_f32(t1r, t3r), u3i = vsubq_f32(t1i, t3i);

        float32x4_t const y0r = vaddq_f32(u0r, u2r), y0i = vaddq_f32(u0i, u2i);
        float32x4_t const y2r = vsubq_f32(u0r, u2r), y2i = vsubq_f32(u0i, u2i);
        float32x4_t const y1r = Inverse ? vsubq_f32(u1r, u3i) : vaddq_f32(u1r, u3i);
        float32x4_t const y1i = Inverse ? vaddq_f32(u1i, u3r) : vsubq_f32(u1i, u3r);
        float32x4_t const y3r = Inverse ? vaddq_f32(u1r, u3i) : vsubq_f32(u1r, u3i);
        float32x4_t const y3i = Inverse ? vsubq_f32(u1i, u3r) : vaddq_f32(u1i, u3r);

        size_t const dOff = j * 8;
        vst1q_f32(dstRe + dOff, vcombine_f32(vget_low_f32(y0r), vget_low_f32(y1r)));
        vst1q_f32(dstRe + dOff + 4, vcombine_f32(vget_low_f32(y2r), vget_low_f32(y3r)));
        vst1q_f32(dstRe + dOff + 8, vcombine_f32(vget_high_f32(y0r), vget_high_f32(y1r)));
        vst1q_f32(dstRe + dOff + 12, vcombine_f32(vget_high_f32(y2r), vget_high_f32(y3r)));
        vst1q_f32(dstIm + dOff, vcombine_f32(vget_low_f32(y0i), vget_low_f32(y1i)));
        vst1q_f32(dstIm + dOff + 4, vcombine_f32(vget_low_f32(y2i), vget_low_f32(y3i)));
        vst1q_f32(dstIm + dOff + 8, vcombine_f32(vget_high_f32(y0i), vget_high_f32(y1i)));
        vst1q_f32(dstIm + dOff + 12, vcombine_f32(vget_high_f32(y2i), vget_high_f32(y3i)));
    }
}

template <bool Inverse>
inline void radix4PassGeneral(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m, size_t s,
    float const* r4Cos, float const* r4Sin
) {
    size_t const q = m / (4 * s);
    size_t const stride = q * s;
    float const* c1 = r4Cos;
    float const* c2 = c1 + s;
    float const* c3 = c2 + s;
    float const* s1 = r4Sin;
    float const* s2 = s1 + s;
    float const* s3 = s2 + s;
    for (size_t j = 0; j < q; ++j) {
        float const* sr0 = srcRe + j * s;
        float const* sr1 = sr0 + stride;
        float const* sr2 = sr1 + stride;
        float const* sr3 = sr2 + stride;
        float const* si0 = srcIm + j * s;
        float const* si1 = si0 + stride;
        float const* si2 = si1 + stride;
        float const* si3 = si2 + stride;
        float* dr0 = dstRe + 4 * j * s;
        float* dr1 = dr0 + s;
        float* dr2 = dr1 + s;
        float* dr3 = dr2 + s;
        float* di0 = dstIm + 4 * j * s;
        float* di1 = di0 + s;
        float* di2 = di1 + s;
        float* di3 = di2 + s;
        for (size_t k = 0; k < s; k += 4) {
            float32x4_t const a0r = vld1q_f32(sr0 + k), a0i = vld1q_f32(si0 + k);
            float32x4_t const a1r = vld1q_f32(sr1 + k), a1i = vld1q_f32(si1 + k);
            float32x4_t const a2r = vld1q_f32(sr2 + k), a2i = vld1q_f32(si2 + k);
            float32x4_t const a3r = vld1q_f32(sr3 + k), a3i = vld1q_f32(si3 + k);
            float32x4_t const w1r = vld1q_f32(c1 + k), w1i = vld1q_f32(s1 + k);
            float32x4_t const w2r = vld1q_f32(c2 + k), w2i = vld1q_f32(s2 + k);
            float32x4_t const w3r = vld1q_f32(c3 + k), w3i = vld1q_f32(s3 + k);

            float32x4_t const t1r = vfmsq_f32(vmulq_f32(a1r, w1r), a1i, w1i);
            float32x4_t const t1i = vfmaq_f32(vmulq_f32(a1i, w1r), a1r, w1i);
            float32x4_t const t2r = vfmsq_f32(vmulq_f32(a2r, w2r), a2i, w2i);
            float32x4_t const t2i = vfmaq_f32(vmulq_f32(a2i, w2r), a2r, w2i);
            float32x4_t const t3r = vfmsq_f32(vmulq_f32(a3r, w3r), a3i, w3i);
            float32x4_t const t3i = vfmaq_f32(vmulq_f32(a3i, w3r), a3r, w3i);

            float32x4_t const u0r = vaddq_f32(a0r, t2r), u0i = vaddq_f32(a0i, t2i);
            float32x4_t const u1r = vsubq_f32(a0r, t2r), u1i = vsubq_f32(a0i, t2i);
            float32x4_t const u2r = vaddq_f32(t1r, t3r), u2i = vaddq_f32(t1i, t3i);
            float32x4_t const u3r = vsubq_f32(t1r, t3r), u3i = vsubq_f32(t1i, t3i);

            vst1q_f32(dr0 + k, vaddq_f32(u0r, u2r));
            vst1q_f32(di0 + k, vaddq_f32(u0i, u2i));
            vst1q_f32(dr2 + k, vsubq_f32(u0r, u2r));
            vst1q_f32(di2 + k, vsubq_f32(u0i, u2i));
            vst1q_f32(dr1 + k, Inverse ? vsubq_f32(u1r, u3i) : vaddq_f32(u1r, u3i));
            vst1q_f32(di1 + k, Inverse ? vaddq_f32(u1i, u3r) : vsubq_f32(u1i, u3r));
            vst1q_f32(dr3 + k, Inverse ? vaddq_f32(u1r, u3i) : vsubq_f32(u1r, u3i));
            vst1q_f32(di3 + k, Inverse ? vsubq_f32(u1i, u3r) : vaddq_f32(u1i, u3r));
        }
    }
}

template <bool Inverse>
inline bool stockhamFft(
    float* reA, float* imA, float* reB, float* imB, size_t m, float const* r4Cos, float const* r4Sin
) {
    unsigned log2m = 0;
    while ((size_t(1) << log2m) < m)
        ++log2m;
    float* sRe = reA;
    float* sIm = imA;
    float* dRe = reB;
    float* dIm = imB;
    size_t s = 1;
    if (log2m & 1u) {
        radix2Pass1(sRe, sIm, dRe, dIm, m);
        std::swap(sRe, dRe);
        std::swap(sIm, dIm);
        s = 2;
    }
    size_t twOff = 0;
    for (; s < m; s *= 4) {
        if (s == 1) {
            radix4Pass1<Inverse>(sRe, sIm, dRe, dIm, m);
        }
        else if (s == 2) {
            radix4Pass2<Inverse>(sRe, sIm, dRe, dIm, m, r4Cos + twOff, r4Sin + twOff);
            twOff += 3 * s;
        }
        else {
            radix4PassGeneral<Inverse>(sRe, sIm, dRe, dIm, m, s, r4Cos + twOff, r4Sin + twOff);
            twOff += 3 * s;
        }
        std::swap(sRe, dRe);
        std::swap(sIm, dIm);
    }
    return sRe == reA;
}

inline float32x4_t fastAtan2Vec(float32x4_t y, float32x4_t x) {
    float32x4_t const zero = vdupq_n_f32(0.f);
    float32x4_t const one = vdupq_n_f32(1.f);
    float32x4_t const halfPi = vdupq_n_f32(kHalfPi);
    float32x4_t const pi = vdupq_n_f32(kPi);
    float32x4_t const ax = vabsq_f32(x), ay = vabsq_f32(y);
    float32x4_t const mx = vmaxq_f32(ax, ay), mn = vminq_f32(ax, ay);
    uint32x4_t const zeroMask = vceqq_f32(mx, zero);
    float32x4_t const denom = vbslq_f32(zeroMask, one, mx);
    float32x4_t const z = vdivq_f32(mn, denom);
    float32x4_t const z2 = vmulq_f32(z, z);
    float32x4_t const z4 = vmulq_f32(z2, z2);
    float32x4_t const z8 = vmulq_f32(z4, z4);

    float32x4_t const p01 =
        vfmaq_f32(vdupq_n_f32(-3.333326578e-01f), vdupq_n_f32(1.999346763e-01f), z2);
    float32x4_t const p23 =
        vfmaq_f32(vdupq_n_f32(-1.417642981e-01f), vdupq_n_f32(1.039426178e-01f), z2);
    float32x4_t const p45 =
        vfmaq_f32(vdupq_n_f32(-6.689080596e-02f), vdupq_n_f32(2.985226363e-02f), z2);
    float32x4_t const p03 = vfmaq_f32(p01, p23, z4);
    float32x4_t const p46 = vfmaq_f32(p45, vdupq_n_f32(-6.343974266e-03f), z4);
    float32x4_t const poly = vfmaq_f32(p03, p46, z8);
    float32x4_t a = vfmaq_f32(z, vmulq_f32(z, z2), poly);

    uint32x4_t const swap = vcgtq_f32(ay, ax);
    a = vbslq_f32(swap, vsubq_f32(halfPi, a), a);
    uint32x4_t const xNeg = vcltq_s32(vreinterpretq_s32_f32(x), vdupq_n_s32(0));
    a = vbslq_f32(xNeg, vsubq_f32(pi, a), a);
    uint32x4_t const ySign = vandq_u32(vreinterpretq_u32_f32(y), vdupq_n_u32(0x80000000u));
    return vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(a), ySign));
}

inline void fastSinCosVec(float32x4_t p, float32x4_t& sv, float32x4_t& cv) {
    float32x4_t const qf = vrndnq_f32(vmulq_f32(p, vdupq_n_f32(kTwoOverPi)));
    int32x4_t const q = vcvtq_s32_f32(qf);
    float32x4_t r = vfmsq_f32(p, qf, vdupq_n_f32(kPiOver2Hi));
    r = vfmsq_f32(r, qf, vdupq_n_f32(kPiOver2Lo));
    float32x4_t const r2 = vmulq_f32(r, r);
    float32x4_t const r3 = vmulq_f32(r, r2);
    float32x4_t const r4 = vmulq_f32(r2, r2);

    float32x4_t sp = vfmaq_f32(vdupq_n_f32(8.332747966e-03f), vdupq_n_f32(-1.958789071e-04f), r2);
    sp = vfmaq_f32(vdupq_n_f32(-1.666666418e-01f), sp, r2);
    float32x4_t const s = vfmaq_f32(r, r3, sp);

    float32x4_t cp = vfmaq_f32(vdupq_n_f32(-1.388830249e-03f), vdupq_n_f32(2.454794230e-05f), r2);
    cp = vfmaq_f32(vdupq_n_f32(4.166666418e-02f), cp, r2);
    float32x4_t const c = vfmaq_f32(vfmsq_f32(vdupq_n_f32(1.f), vdupq_n_f32(.5f), r2), r4, cp);

    uint32x4_t const qu = vreinterpretq_u32_s32(q);
    uint32x4_t const swap = vtstq_u32(qu, vdupq_n_u32(1u));
    uint32x4_t const twoU = vdupq_n_u32(2u);
    uint32x4_t const sSign = vshlq_n_u32(vandq_u32(qu, twoU), 30);
    uint32x4_t const q1u = vreinterpretq_u32_s32(vaddq_s32(q, vdupq_n_s32(1)));
    uint32x4_t const cSign = vshlq_n_u32(vandq_u32(q1u, twoU), 30);
    sv = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(vbslq_f32(swap, c, s)), sSign));
    cv = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(vbslq_f32(swap, s, c)), cSign));
}

void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, Plan const& plan
) {
    size_t const m = plan.size / 2;
    for (size_t i = 0; i < m; i += 4) {
        float32x4_t const v0 = vmulq_f32(vld1q_f32(input + 2 * i), vld1q_f32(plan.window + 2 * i));
        float32x4_t const v1 =
            vmulq_f32(vld1q_f32(input + 2 * i + 4), vld1q_f32(plan.window + 2 * i + 4));
        vst1q_f32(specRe + i, vuzp1q_f32(v0, v1));
        vst1q_f32(specIm + i, vuzp2q_f32(v0, v1));
    }
    bool const inA = stockhamFft<false>(specRe, specIm, tmpRe, tmpIm, m, plan.r4Cos, plan.r4Sin);
    float const* zRe = inA ? specRe : tmpRe;
    float const* zIm = inA ? specIm : tmpIm;
    float const z0r = zRe[0], z0i = zIm[0];
    specRe[0] = z0r + z0i;
    specIm[0] = 0.f;
    specRe[m] = z0r - z0i;
    specIm[m] = 0.f;
    float32x4_t const half = vdupq_n_f32(.5f);
    size_t const halfM = m / 2;
    size_t k = 1;
    for (; k + 3 < halfM; k += 4) {
        size_t const mk = m - k - 3;
        float32x4_t const zr = vld1q_f32(zRe + k), zi = vld1q_f32(zIm + k);
        float32x4_t const ur = reverse4(vld1q_f32(zRe + mk));
        float32x4_t const ui = reverse4(vld1q_f32(zIm + mk));
        float32x4_t const er = vmulq_f32(half, vaddq_f32(zr, ur));
        float32x4_t const ei = vmulq_f32(half, vsubq_f32(zi, ui));
        float32x4_t const or_ = vmulq_f32(half, vaddq_f32(zi, ui));
        float32x4_t const oi = vmulq_f32(half, vsubq_f32(ur, zr));
        float32x4_t const ck = vld1q_f32(plan.r2cCos + k), sk = vld1q_f32(plan.r2cSin + k);
        float32x4_t const tr = vfmsq_f32(vmulq_f32(or_, ck), oi, sk);
        float32x4_t const ti = vfmaq_f32(vmulq_f32(oi, ck), or_, sk);
        vst1q_f32(specRe + k, vaddq_f32(er, tr));
        vst1q_f32(specIm + k, vaddq_f32(ei, ti));
        vst1q_f32(specRe + mk, reverse4(vsubq_f32(er, tr)));
        vst1q_f32(specIm + mk, reverse4(vsubq_f32(ti, ei)));
    }
    for (; k < halfM; ++k) {
        size_t const mk = m - k;
        float const zr = zRe[k], zi = zIm[k], ur = zRe[mk], ui = zIm[mk];
        float const er = .5f * (zr + ur), ei = .5f * (zi - ui);
        float const or_ = .5f * (zi + ui), oi = .5f * (ur - zr);
        float const ck = plan.r2cCos[k], sk = plan.r2cSin[k];
        float const tr = or_ * ck - oi * sk, ti = or_ * sk + oi * ck;
        specRe[k] = er + tr;
        specIm[k] = ei + ti;
        specRe[mk] = er - tr;
        specIm[mk] = ti - ei;
    }
    specRe[halfM] = zRe[halfM];
    specIm[halfM] = -zIm[halfM];
}

void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, Plan const& plan
) {
    size_t const m = plan.size / 2;
    size_t const halfM = m / 2;
    re[0] = inRe[0] + inRe[m];
    im[0] = inRe[0] - inRe[m];
    float32x4_t const half = vdupq_n_f32(.5f);
    size_t k = 1;
    for (; k + 3 < halfM; k += 4) {
        size_t const mk = m - k - 3;
        float32x4_t const sr = vld1q_f32(inRe + k), si = vld1q_f32(inIm + k);
        float32x4_t const ur = reverse4(vld1q_f32(inRe + mk));
        float32x4_t const ui = reverse4(vld1q_f32(inIm + mk));
        float32x4_t const ar = vmulq_f32(half, vaddq_f32(sr, ur));
        float32x4_t const ai = vmulq_f32(half, vsubq_f32(si, ui));
        float32x4_t const dr = vmulq_f32(half, vsubq_f32(sr, ur));
        float32x4_t const di = vmulq_f32(half, vaddq_f32(si, ui));
        float32x4_t const ck = vld1q_f32(plan.r2cCos + k), sk = vld1q_f32(plan.r2cSin + k);
        float32x4_t const br = vfmsq_f32(vmulq_f32(dr, sk), di, ck);
        float32x4_t const bi = vfmaq_f32(vmulq_f32(di, sk), dr, ck);
        vst1q_f32(re + k, vaddq_f32(ar, br));
        vst1q_f32(im + k, vaddq_f32(ai, bi));
        vst1q_f32(re + mk, reverse4(vsubq_f32(ar, br)));
        vst1q_f32(im + mk, reverse4(vsubq_f32(bi, ai)));
    }
    for (; k < halfM; ++k) {
        size_t const mk = m - k;
        float const sr = inRe[k], si = inIm[k], ur = inRe[mk], ui = inIm[mk];
        float const ar = .5f * (sr + ur), ai = .5f * (si - ui);
        float const dr = .5f * (sr - ur), di = .5f * (si + ui);
        float const ck = plan.r2cCos[k], sk = plan.r2cSin[k];
        float const br = dr * sk - di * ck, bi = dr * ck + di * sk;
        re[k] = ar + br;
        im[k] = ai + bi;
        re[mk] = ar - br;
        im[mk] = bi - ai;
    }
    re[halfM] = inRe[halfM];
    im[halfM] = -inIm[halfM];
    bool const inA = stockhamFft<true>(re, im, tmpRe, tmpIm, m, plan.r4Cos, plan.r4InvSin);
    float const* yRe = inA ? re : tmpRe;
    float const* yIm = inA ? im : tmpIm;
    for (size_t i = 0; i < m; i += 4) {
        float32x4_t const yr = vld1q_f32(yRe + i), yi = vld1q_f32(yIm + i);
        float32x4_t const o0 = vzip1q_f32(yr, yi), o1 = vzip2q_f32(yr, yi);
        float32x4_t const w0 = vld1q_f32(plan.scaledWindow + 2 * i);
        float32x4_t const w1 = vld1q_f32(plan.scaledWindow + 2 * i + 4);
        vst1q_f32(accumulator + 2 * i, vfmaq_f32(vld1q_f32(accumulator + 2 * i), o0, w0));
        vst1q_f32(accumulator + 2 * i + 4, vfmaq_f32(vld1q_f32(accumulator + 2 * i + 4), o1, w1));
    }
}

void analyzeBins(
    float const* re, float const* im, float* lastPhase, float* magnitude, float* frequency,
    size_t magCount, size_t count
) {
    float const kExpArr[4] = {0.f, kHalfPi, kPi, kThreeHalfPi};
    float32x4_t const kExp = vld1q_f32(kExpArr);
    float32x4_t const invTwoPi = vdupq_n_f32(kInvTwoPi);
    float32x4_t const twoPi = vdupq_n_f32(kTwoPi);
    float32x4_t const twoOverPi = vdupq_n_f32(kTwoOverPi);
    float32x4_t const four = vdupq_n_f32(4.f);
    float const kInit[4] = {0.f, 1.f, 2.f, 3.f};
    float32x4_t kv = vld1q_f32(kInit);
    size_t k = 0;
    for (; k + 4 <= count; k += 4) {
        float32x4_t const xr = vld1q_f32(re + k), xi = vld1q_f32(im + k);
        if (k + 4 <= magCount) {
            vst1q_f32(magnitude + k, vsqrtq_f32(vfmaq_f32(vmulq_f32(xi, xi), xr, xr)));
        }
        else if (k < magCount) {
            float tmp[4];
            vst1q_f32(tmp, vsqrtq_f32(vfmaq_f32(vmulq_f32(xi, xi), xr, xr)));
            for (size_t j = 0; k + j < magCount; ++j)
                magnitude[k + j] = tmp[j];
        }
        float32x4_t const ph = fastAtan2Vec(xi, xr);
        float32x4_t const lp = vld1q_f32(lastPhase + k);
        vst1q_f32(lastPhase + k, ph);
        float32x4_t delta = vsubq_f32(vsubq_f32(ph, lp), kExp);
        float32x4_t const turns = vrndaq_f32(vmulq_f32(delta, invTwoPi));
        delta = vfmsq_f32(delta, turns, twoPi);
        vst1q_f32(frequency + k, vfmaq_f32(kv, delta, twoOverPi));
        kv = vaddq_f32(kv, four);
    }
    for (; k < count; ++k) {
        float const xr = re[k], xi = im[k];
        if (k < magCount) magnitude[k] = std::sqrt(xr * xr + xi * xi);
        float const ph = vgetq_lane_f32(fastAtan2Vec(vdupq_n_f32(xi), vdupq_n_f32(xr)), 0);
        float delta = (ph - lastPhase[k]) - kExpArr[k & 3u];
        lastPhase[k] = ph;
        delta -= std::round(delta * kInvTwoPi) * kTwoPi;
        frequency[k] = float(k) + delta * kTwoOverPi;
    }
}

void synthesizeBins(
    float const* shiftedMagnitude, float const* shiftedFrequency, float* phaseSum, float* outRe,
    float* outIm, size_t count
) {
    float32x4_t const quarter = vdupq_n_f32(.25f);
    float32x4_t const four = vdupq_n_f32(4.f);
    float32x4_t const halfPi = vdupq_n_f32(kHalfPi);
    float32x4_t const invTwoPi = vdupq_n_f32(kInvTwoPi);
    float32x4_t const twoPi = vdupq_n_f32(kTwoPi);
    float32x4_t const zero = vdupq_n_f32(0.f);
    size_t k = 0;
    for (; k + 4 <= count; k += 4) {
        float32x4_t const sf = vld1q_f32(shiftedFrequency + k);
        float32x4_t const ps = vld1q_f32(phaseSum + k);
        float32x4_t const frac = vfmsq_f32(sf, vrndnq_f32(vmulq_f32(sf, quarter)), four);
        float32x4_t p = vfmaq_f32(ps, frac, halfPi);
        p = vfmsq_f32(p, vrndnq_f32(vmulq_f32(p, invTwoPi)), twoPi);
        vst1q_f32(phaseSum + k, p);
        float32x4_t const mag = vld1q_f32(shiftedMagnitude + k);
        if (vminvq_u32(vceqq_f32(mag, zero)) != 0) {
            vst1q_f32(outRe + k, zero);
            vst1q_f32(outIm + k, zero);
            continue;
        }
        float32x4_t sv, cv;
        fastSinCosVec(p, sv, cv);
        vst1q_f32(outRe + k, vmulq_f32(mag, cv));
        vst1q_f32(outIm + k, vmulq_f32(mag, sv));
    }
    for (; k < count; ++k) {
        float const sf = shiftedFrequency[k];
        float const frac = sf - std::nearbyint(sf * .25f) * 4.f;
        float p = phaseSum[k] + frac * kHalfPi;
        p -= std::nearbyint(p * kInvTwoPi) * kTwoPi;
        phaseSum[k] = p;
        float const mag = shiftedMagnitude[k];
        if (mag == 0.f) {
            outRe[k] = 0.f;
            outIm[k] = 0.f;
            continue;
        }
        float32x4_t sv, cv;
        fastSinCosVec(vdupq_n_f32(p), sv, cv);
        outRe[k] = mag * vgetq_lane_f32(cv, 0);
        outIm[k] = mag * vgetq_lane_f32(sv, 0);
    }
}

bool channelsIdentical(float const* stereo, size_t frames) {
    size_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        float32x4x2_t const lr = vld2q_f32(stereo + i * 2);
        uint32x4_t const diff =
            veorq_u32(vreinterpretq_u32_f32(lr.val[0]), vreinterpretq_u32_f32(lr.val[1]));
        if (vmaxvq_u32(diff) != 0) return false;
    }
    for (; i < frames; ++i) {
        uint32_t l = 0, r = 0;
        std::memcpy(&l, stereo + i * 2, sizeof(l));
        std::memcpy(&r, stereo + i * 2 + 1, sizeof(r));
        if (l != r) return false;
    }
    return true;
}

double scrubAndAbsSum(float* stereo, size_t frames, size_t channel, bool) {
    float32x4_t const limit = vdupq_n_f32(1e6f);
    float64x2_t sumLo = vdupq_n_f64(0.0), sumHi = vdupq_n_f64(0.0);
    size_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        float32x4x2_t const lr = vld2q_f32(stereo + i * 2);
        float32x4_t const x = channel == 0 ? lr.val[0] : lr.val[1];
        float32x4_t absX = vabsq_f32(x);
        uint32x4_t const ok = vcleq_f32(absX, limit);
        if (vminvq_u32(ok) == 0) {
            uint32_t mask[4];
            vst1q_u32(mask, ok);
            for (size_t j = 0; j < 4; ++j)
                if (!mask[j]) stereo[(i + j) * 2 + channel] = 0.f;
            absX = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(absX), ok));
        }
        sumLo = vaddq_f64(sumLo, vcvt_f64_f32(vget_low_f32(absX)));
        sumHi = vaddq_f64(sumHi, vcvt_high_f64_f32(absX));
    }
    double sum = vaddvq_f64(vaddq_f64(sumLo, sumHi));
    for (; i < frames; ++i) {
        auto& sample = stereo[i * 2 + channel];
        if (!(std::abs(sample) <= 1e6f)) sample = 0.f;
        sum += std::abs(sample);
    }
    return sum;
}

Ops const kOps{forwardR2C, inverseC2R, analyzeBins, synthesizeBins, channelsIdentical, scrubAndAbsSum};
} // namespace neon
#endif
} // namespace

Backend activeBackend() {
#if defined(__x86_64__) || defined(_M_X64)
    auto const f = detectCpu();
    if (f.avx2Fma) return Backend::Avx2;
    if (f.avx) return Backend::Avx;
    return Backend::Portable;
#elif defined(__aarch64__) || defined(_M_ARM64)
    return Backend::Neon;
#else
    return Backend::Portable;
#endif
}

bool hasBackend(Backend backend) {
    switch (backend) {
        case Backend::Auto:
        case Backend::Portable: return true;
        case Backend::Avx:
#if defined(__x86_64__) || defined(_M_X64)
            return detectCpu().avx;
#else
            return false;
#endif
        case Backend::Avx2:
#if defined(__x86_64__) || defined(_M_X64)
            return detectCpu().avx2Fma;
#else
            return false;
#endif
        case Backend::Neon:
#if defined(__aarch64__) || defined(_M_ARM64)
            return true;
#else
            return false;
#endif
    }
    return false;
}

bool available() {
    return activeBackend() != Backend::Portable;
}

Ops const& opsFor(Backend backend) {
    if (backend == Backend::Auto) backend = activeBackend();
    switch (backend) {
        case Backend::Avx2:
#if defined(__x86_64__) || defined(_M_X64)
            if (detectCpu().avx2Fma) return avx2_wrap::kOps;
#endif
            break;
        case Backend::Avx:
#if defined(__x86_64__) || defined(_M_X64)
            if (detectCpu().avx) return avx_wrap::kOps;
#endif
            break;
        case Backend::Neon:
#if defined(__aarch64__) || defined(_M_ARM64)
            return neon::kOps;
#endif
            break;
        case Backend::Auto:
        case Backend::Portable: break;
    }
    return portable::kOps;
}
} // namespace pitch_simd
