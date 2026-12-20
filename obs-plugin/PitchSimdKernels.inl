#include <cstddef>
#include <cstdint>
#include <immintrin.h>

namespace pitch_simd {
namespace PITCH_SIMD_NS {
namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kHalfPi = 1.57079632679489661923f;
constexpr float kThreeHalfPi = 4.71238898038468985769f;
constexpr float kInvTwoPi = 0.15915494309189533577f;
constexpr float kTwoOverPi = 0.63661977236758134308f;
constexpr float kPiOver2Hi = 1.5707962512969970703125f;
constexpr float kPiOver2Lo = 7.549790126e-08f;

PITCH_SIMD_ATTR inline __m256 fmadd(__m256 a, __m256 b, __m256 c) {
#if PITCH_USE_AVX2_FMA
    return _mm256_fmadd_ps(a, b, c);
#else
    return _mm256_add_ps(_mm256_mul_ps(a, b), c);
#endif
}

PITCH_SIMD_ATTR inline __m256 fmsub(__m256 a, __m256 b, __m256 c) {
#if PITCH_USE_AVX2_FMA
    return _mm256_fmsub_ps(a, b, c);
#else
    return _mm256_sub_ps(_mm256_mul_ps(a, b), c);
#endif
}

PITCH_SIMD_ATTR inline __m256 fnmadd(__m256 a, __m256 b, __m256 c) {
#if PITCH_USE_AVX2_FMA
    return _mm256_fnmadd_ps(a, b, c);
#else
    return _mm256_sub_ps(c, _mm256_mul_ps(a, b));
#endif
}

PITCH_SIMD_ATTR inline __m256 reverse8(__m256 v) {
#if PITCH_USE_AVX2_FMA
    return _mm256_permutevar8x32_ps(v, _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0));
#else
    __m256 const r = _mm256_permute_ps(v, _MM_SHUFFLE(0, 1, 2, 3));
    return _mm256_permute2f128_ps(r, r, 0x01);
#endif
}

PITCH_SIMD_ATTR inline __m256i addEpi32(__m256i a, __m256i b) {
#if PITCH_USE_AVX2_FMA
    return _mm256_add_epi32(a, b);
#else
    __m128i const lo = _mm_add_epi32(_mm256_castsi256_si128(a), _mm256_castsi256_si128(b));
    __m128i const hi = _mm_add_epi32(_mm256_extractf128_si256(a, 1), _mm256_extractf128_si256(b, 1));
    return _mm256_insertf128_si256(_mm256_castsi128_si256(lo), hi, 1);
#endif
}

PITCH_SIMD_ATTR inline __m256i andSi256(__m256i a, __m256i b) {
#if PITCH_USE_AVX2_FMA
    return _mm256_and_si256(a, b);
#else
    return _mm256_castps_si256(_mm256_and_ps(_mm256_castsi256_ps(a), _mm256_castsi256_ps(b)));
#endif
}

template <int Shift>
PITCH_SIMD_ATTR inline __m256i slliEpi32(__m256i a) {
#if PITCH_USE_AVX2_FMA
    return _mm256_slli_epi32(a, Shift);
#else
    __m128i const lo = _mm_slli_epi32(_mm256_castsi256_si128(a), Shift);
    __m128i const hi = _mm_slli_epi32(_mm256_extractf128_si256(a, 1), Shift);
    return _mm256_insertf128_si256(_mm256_castsi128_si256(lo), hi, 1);
#endif
}

PITCH_SIMD_ATTR inline void radix2Pass1(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m
) {
    size_t const q = m / 2;
    for (size_t j = 0; j < q; j += 8) {
        __m256 const a0r = _mm256_loadu_ps(srcRe + j);
        __m256 const a1r = _mm256_loadu_ps(srcRe + j + q);
        __m256 const a0i = _mm256_loadu_ps(srcIm + j);
        __m256 const a1i = _mm256_loadu_ps(srcIm + j + q);
        __m256 const y0r = _mm256_add_ps(a0r, a1r);
        __m256 const y1r = _mm256_sub_ps(a0r, a1r);
        __m256 const y0i = _mm256_add_ps(a0i, a1i);
        __m256 const y1i = _mm256_sub_ps(a0i, a1i);
        __m256 const lr0 = _mm256_unpacklo_ps(y0r, y1r);
        __m256 const lr1 = _mm256_unpackhi_ps(y0r, y1r);
        __m256 const li0 = _mm256_unpacklo_ps(y0i, y1i);
        __m256 const li1 = _mm256_unpackhi_ps(y0i, y1i);
        _mm256_storeu_ps(dstRe + 2 * j, _mm256_permute2f128_ps(lr0, lr1, 0x20));
        _mm256_storeu_ps(dstRe + 2 * j + 8, _mm256_permute2f128_ps(lr0, lr1, 0x31));
        _mm256_storeu_ps(dstIm + 2 * j, _mm256_permute2f128_ps(li0, li1, 0x20));
        _mm256_storeu_ps(dstIm + 2 * j + 8, _mm256_permute2f128_ps(li0, li1, 0x31));
    }
}

PITCH_SIMD_ATTR inline void store4x8(float* dst, __m256 v0, __m256 v1, __m256 v2, __m256 v3) {
    __m256 const t0 = _mm256_unpacklo_ps(v0, v1);
    __m256 const t1 = _mm256_unpackhi_ps(v0, v1);
    __m256 const t2 = _mm256_unpacklo_ps(v2, v3);
    __m256 const t3 = _mm256_unpackhi_ps(v2, v3);
    __m256 const p0 = _mm256_shuffle_ps(t0, t2, _MM_SHUFFLE(1, 0, 1, 0));
    __m256 const p1 = _mm256_shuffle_ps(t0, t2, _MM_SHUFFLE(3, 2, 3, 2));
    __m256 const p2 = _mm256_shuffle_ps(t1, t3, _MM_SHUFFLE(1, 0, 1, 0));
    __m256 const p3 = _mm256_shuffle_ps(t1, t3, _MM_SHUFFLE(3, 2, 3, 2));
    _mm256_storeu_ps(dst, _mm256_permute2f128_ps(p0, p1, 0x20));
    _mm256_storeu_ps(dst + 8, _mm256_permute2f128_ps(p2, p3, 0x20));
    _mm256_storeu_ps(dst + 16, _mm256_permute2f128_ps(p0, p1, 0x31));
    _mm256_storeu_ps(dst + 24, _mm256_permute2f128_ps(p2, p3, 0x31));
}

PITCH_SIMD_ATTR inline __m256 loadPair(float const* p) {
    return _mm256_castpd_ps(_mm256_broadcast_sd(reinterpret_cast<double const*>(p)));
}

PITCH_SIMD_ATTR inline void store4x4Pairs(float* dst, __m256 v0, __m256 v1, __m256 v2, __m256 v3) {
    __m256d const d0 = _mm256_castps_pd(v0), d1 = _mm256_castps_pd(v1);
    __m256d const d2 = _mm256_castps_pd(v2), d3 = _mm256_castps_pd(v3);
    __m256d const t0 = _mm256_unpacklo_pd(d0, d1);
    __m256d const t1 = _mm256_unpackhi_pd(d0, d1);
    __m256d const t2 = _mm256_unpacklo_pd(d2, d3);
    __m256d const t3 = _mm256_unpackhi_pd(d2, d3);
    _mm256_storeu_ps(dst, _mm256_castpd_ps(_mm256_permute2f128_pd(t0, t2, 0x20)));
    _mm256_storeu_ps(dst + 8, _mm256_castpd_ps(_mm256_permute2f128_pd(t1, t3, 0x20)));
    _mm256_storeu_ps(dst + 16, _mm256_castpd_ps(_mm256_permute2f128_pd(t0, t2, 0x31)));
    _mm256_storeu_ps(dst + 24, _mm256_castpd_ps(_mm256_permute2f128_pd(t1, t3, 0x31)));
}

PITCH_SIMD_ATTR inline __m256 loadQuad(float const* p) {
    __m128 const v = _mm_loadu_ps(p);
    return _mm256_insertf128_ps(_mm256_castps128_ps256(v), v, 1);
}

template <bool Inverse>
PITCH_SIMD_ATTR inline void radix4Pass1(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m
) {
    size_t const q = m / 4;
    for (size_t j = 0; j < q; j += 8) {
        __m256 const a0r = _mm256_loadu_ps(srcRe + j);
        __m256 const a1r = _mm256_loadu_ps(srcRe + j + q);
        __m256 const a2r = _mm256_loadu_ps(srcRe + j + 2 * q);
        __m256 const a3r = _mm256_loadu_ps(srcRe + j + 3 * q);
        __m256 const a0i = _mm256_loadu_ps(srcIm + j);
        __m256 const a1i = _mm256_loadu_ps(srcIm + j + q);
        __m256 const a2i = _mm256_loadu_ps(srcIm + j + 2 * q);
        __m256 const a3i = _mm256_loadu_ps(srcIm + j + 3 * q);

        __m256 const u0r = _mm256_add_ps(a0r, a2r), u0i = _mm256_add_ps(a0i, a2i);
        __m256 const u1r = _mm256_sub_ps(a0r, a2r), u1i = _mm256_sub_ps(a0i, a2i);
        __m256 const u2r = _mm256_add_ps(a1r, a3r), u2i = _mm256_add_ps(a1i, a3i);
        __m256 const u3r = _mm256_sub_ps(a1r, a3r), u3i = _mm256_sub_ps(a1i, a3i);

        __m256 const y0r = _mm256_add_ps(u0r, u2r), y0i = _mm256_add_ps(u0i, u2i);
        __m256 const y2r = _mm256_sub_ps(u0r, u2r), y2i = _mm256_sub_ps(u0i, u2i);
        __m256 const y1r = Inverse ? _mm256_sub_ps(u1r, u3i) : _mm256_add_ps(u1r, u3i);
        __m256 const y1i = Inverse ? _mm256_add_ps(u1i, u3r) : _mm256_sub_ps(u1i, u3r);
        __m256 const y3r = Inverse ? _mm256_add_ps(u1r, u3i) : _mm256_sub_ps(u1r, u3i);
        __m256 const y3i = Inverse ? _mm256_sub_ps(u1i, u3r) : _mm256_add_ps(u1i, u3r);

        store4x8(dstRe + 4 * j, y0r, y1r, y2r, y3r);
        store4x8(dstIm + 4 * j, y0i, y1i, y2i, y3i);
    }
}

template <bool Inverse>
PITCH_SIMD_ATTR inline void radix4Pass2(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m,
    float const* r4Cos, float const* r4Sin
) {
    size_t const q = m / 8;
    size_t const stride = q * 2;
    __m256 const w1r = loadPair(r4Cos), w1i = loadPair(r4Sin);
    __m256 const w2r = loadPair(r4Cos + 2), w2i = loadPair(r4Sin + 2);
    __m256 const w3r = loadPair(r4Cos + 4), w3i = loadPair(r4Sin + 4);
    for (size_t j = 0; j < q; j += 4) {
        size_t const off = j * 2;
        __m256 const a0r = _mm256_loadu_ps(srcRe + off);
        __m256 const a1r = _mm256_loadu_ps(srcRe + off + stride);
        __m256 const a2r = _mm256_loadu_ps(srcRe + off + 2 * stride);
        __m256 const a3r = _mm256_loadu_ps(srcRe + off + 3 * stride);
        __m256 const a0i = _mm256_loadu_ps(srcIm + off);
        __m256 const a1i = _mm256_loadu_ps(srcIm + off + stride);
        __m256 const a2i = _mm256_loadu_ps(srcIm + off + 2 * stride);
        __m256 const a3i = _mm256_loadu_ps(srcIm + off + 3 * stride);

        __m256 const t1r = fmsub(a1r, w1r, _mm256_mul_ps(a1i, w1i));
        __m256 const t1i = fmadd(a1r, w1i, _mm256_mul_ps(a1i, w1r));
        __m256 const t2r = fmsub(a2r, w2r, _mm256_mul_ps(a2i, w2i));
        __m256 const t2i = fmadd(a2r, w2i, _mm256_mul_ps(a2i, w2r));
        __m256 const t3r = fmsub(a3r, w3r, _mm256_mul_ps(a3i, w3i));
        __m256 const t3i = fmadd(a3r, w3i, _mm256_mul_ps(a3i, w3r));

        __m256 const u0r = _mm256_add_ps(a0r, t2r), u0i = _mm256_add_ps(a0i, t2i);
        __m256 const u1r = _mm256_sub_ps(a0r, t2r), u1i = _mm256_sub_ps(a0i, t2i);
        __m256 const u2r = _mm256_add_ps(t1r, t3r), u2i = _mm256_add_ps(t1i, t3i);
        __m256 const u3r = _mm256_sub_ps(t1r, t3r), u3i = _mm256_sub_ps(t1i, t3i);

        __m256 const y0r = _mm256_add_ps(u0r, u2r), y0i = _mm256_add_ps(u0i, u2i);
        __m256 const y2r = _mm256_sub_ps(u0r, u2r), y2i = _mm256_sub_ps(u0i, u2i);
        __m256 const y1r = Inverse ? _mm256_sub_ps(u1r, u3i) : _mm256_add_ps(u1r, u3i);
        __m256 const y1i = Inverse ? _mm256_add_ps(u1i, u3r) : _mm256_sub_ps(u1i, u3r);
        __m256 const y3r = Inverse ? _mm256_add_ps(u1r, u3i) : _mm256_sub_ps(u1r, u3i);
        __m256 const y3i = Inverse ? _mm256_sub_ps(u1i, u3r) : _mm256_add_ps(u1i, u3r);

        store4x4Pairs(dstRe + j * 8, y0r, y1r, y2r, y3r);
        store4x4Pairs(dstIm + j * 8, y0i, y1i, y2i, y3i);
    }
}

template <bool Inverse>
PITCH_SIMD_ATTR inline void radix4Pass4(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m,
    float const* r4Cos, float const* r4Sin
) {
    size_t const q = m / 16;
    size_t const stride = q * 4;
    __m256 const w1r = loadQuad(r4Cos), w1i = loadQuad(r4Sin);
    __m256 const w2r = loadQuad(r4Cos + 4), w2i = loadQuad(r4Sin + 4);
    __m256 const w3r = loadQuad(r4Cos + 8), w3i = loadQuad(r4Sin + 8);
    for (size_t j = 0; j < q; j += 2) {
        size_t const off = j * 4;
        __m256 const a0r = _mm256_loadu_ps(srcRe + off);
        __m256 const a1r = _mm256_loadu_ps(srcRe + off + stride);
        __m256 const a2r = _mm256_loadu_ps(srcRe + off + 2 * stride);
        __m256 const a3r = _mm256_loadu_ps(srcRe + off + 3 * stride);
        __m256 const a0i = _mm256_loadu_ps(srcIm + off);
        __m256 const a1i = _mm256_loadu_ps(srcIm + off + stride);
        __m256 const a2i = _mm256_loadu_ps(srcIm + off + 2 * stride);
        __m256 const a3i = _mm256_loadu_ps(srcIm + off + 3 * stride);

        __m256 const t1r = fmsub(a1r, w1r, _mm256_mul_ps(a1i, w1i));
        __m256 const t1i = fmadd(a1r, w1i, _mm256_mul_ps(a1i, w1r));
        __m256 const t2r = fmsub(a2r, w2r, _mm256_mul_ps(a2i, w2i));
        __m256 const t2i = fmadd(a2r, w2i, _mm256_mul_ps(a2i, w2r));
        __m256 const t3r = fmsub(a3r, w3r, _mm256_mul_ps(a3i, w3i));
        __m256 const t3i = fmadd(a3r, w3i, _mm256_mul_ps(a3i, w3r));

        __m256 const u0r = _mm256_add_ps(a0r, t2r), u0i = _mm256_add_ps(a0i, t2i);
        __m256 const u1r = _mm256_sub_ps(a0r, t2r), u1i = _mm256_sub_ps(a0i, t2i);
        __m256 const u2r = _mm256_add_ps(t1r, t3r), u2i = _mm256_add_ps(t1i, t3i);
        __m256 const u3r = _mm256_sub_ps(t1r, t3r), u3i = _mm256_sub_ps(t1i, t3i);

        __m256 const y0r = _mm256_add_ps(u0r, u2r), y0i = _mm256_add_ps(u0i, u2i);
        __m256 const y2r = _mm256_sub_ps(u0r, u2r), y2i = _mm256_sub_ps(u0i, u2i);
        __m256 const y1r = Inverse ? _mm256_sub_ps(u1r, u3i) : _mm256_add_ps(u1r, u3i);
        __m256 const y1i = Inverse ? _mm256_add_ps(u1i, u3r) : _mm256_sub_ps(u1i, u3r);
        __m256 const y3r = Inverse ? _mm256_add_ps(u1r, u3i) : _mm256_sub_ps(u1r, u3i);
        __m256 const y3i = Inverse ? _mm256_sub_ps(u1i, u3r) : _mm256_add_ps(u1i, u3r);

        size_t const dOff = j * 16;
        _mm256_storeu_ps(dstRe + dOff, _mm256_permute2f128_ps(y0r, y1r, 0x20));
        _mm256_storeu_ps(dstRe + dOff + 8, _mm256_permute2f128_ps(y2r, y3r, 0x20));
        _mm256_storeu_ps(dstRe + dOff + 16, _mm256_permute2f128_ps(y0r, y1r, 0x31));
        _mm256_storeu_ps(dstRe + dOff + 24, _mm256_permute2f128_ps(y2r, y3r, 0x31));
        _mm256_storeu_ps(dstIm + dOff, _mm256_permute2f128_ps(y0i, y1i, 0x20));
        _mm256_storeu_ps(dstIm + dOff + 8, _mm256_permute2f128_ps(y2i, y3i, 0x20));
        _mm256_storeu_ps(dstIm + dOff + 16, _mm256_permute2f128_ps(y0i, y1i, 0x31));
        _mm256_storeu_ps(dstIm + dOff + 24, _mm256_permute2f128_ps(y2i, y3i, 0x31));
    }
}

template <bool Inverse>
PITCH_SIMD_ATTR inline void radix4PassGeneral(
    float const* srcRe, float const* srcIm, float* dstRe, float* dstIm, size_t m, size_t s,
    float const* r4Cos, float const* r4Sin
) {
    size_t const q = m / (4 * s);
    size_t const stride = q * s;
    float const* c1 = r4Cos;
    float const* c2 = r4Cos + s;
    float const* c3 = r4Cos + 2 * s;
    float const* s1 = r4Sin;
    float const* s2 = r4Sin + s;
    float const* s3 = r4Sin + 2 * s;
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
        for (size_t k = 0; k < s; k += 8) {
            __m256 const a0r = _mm256_loadu_ps(sr0 + k), a0i = _mm256_loadu_ps(si0 + k);
            __m256 const a1r = _mm256_loadu_ps(sr1 + k), a1i = _mm256_loadu_ps(si1 + k);
            __m256 const a2r = _mm256_loadu_ps(sr2 + k), a2i = _mm256_loadu_ps(si2 + k);
            __m256 const a3r = _mm256_loadu_ps(sr3 + k), a3i = _mm256_loadu_ps(si3 + k);
            __m256 const w1r = _mm256_loadu_ps(c1 + k), w1i = _mm256_loadu_ps(s1 + k);
            __m256 const w2r = _mm256_loadu_ps(c2 + k), w2i = _mm256_loadu_ps(s2 + k);
            __m256 const w3r = _mm256_loadu_ps(c3 + k), w3i = _mm256_loadu_ps(s3 + k);

            __m256 const t1r = fmsub(a1r, w1r, _mm256_mul_ps(a1i, w1i));
            __m256 const t1i = fmadd(a1r, w1i, _mm256_mul_ps(a1i, w1r));
            __m256 const t2r = fmsub(a2r, w2r, _mm256_mul_ps(a2i, w2i));
            __m256 const t2i = fmadd(a2r, w2i, _mm256_mul_ps(a2i, w2r));
            __m256 const t3r = fmsub(a3r, w3r, _mm256_mul_ps(a3i, w3i));
            __m256 const t3i = fmadd(a3r, w3i, _mm256_mul_ps(a3i, w3r));

            __m256 const u0r = _mm256_add_ps(a0r, t2r), u0i = _mm256_add_ps(a0i, t2i);
            __m256 const u1r = _mm256_sub_ps(a0r, t2r), u1i = _mm256_sub_ps(a0i, t2i);
            __m256 const u2r = _mm256_add_ps(t1r, t3r), u2i = _mm256_add_ps(t1i, t3i);
            __m256 const u3r = _mm256_sub_ps(t1r, t3r), u3i = _mm256_sub_ps(t1i, t3i);

            _mm256_storeu_ps(dr0 + k, _mm256_add_ps(u0r, u2r));
            _mm256_storeu_ps(di0 + k, _mm256_add_ps(u0i, u2i));
            _mm256_storeu_ps(dr2 + k, _mm256_sub_ps(u0r, u2r));
            _mm256_storeu_ps(di2 + k, _mm256_sub_ps(u0i, u2i));
            _mm256_storeu_ps(dr1 + k, Inverse ? _mm256_sub_ps(u1r, u3i) : _mm256_add_ps(u1r, u3i));
            _mm256_storeu_ps(di1 + k, Inverse ? _mm256_add_ps(u1i, u3r) : _mm256_sub_ps(u1i, u3r));
            _mm256_storeu_ps(dr3 + k, Inverse ? _mm256_add_ps(u1r, u3i) : _mm256_sub_ps(u1r, u3i));
            _mm256_storeu_ps(di3 + k, Inverse ? _mm256_sub_ps(u1i, u3r) : _mm256_add_ps(u1i, u3r));
        }
    }
}

template <bool Inverse>
PITCH_SIMD_ATTR inline bool stockhamFft(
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
        float* tr = sRe;
        sRe = dRe;
        dRe = tr;
        float* ti = sIm;
        sIm = dIm;
        dIm = ti;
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
        else if (s == 4) {
            radix4Pass4<Inverse>(sRe, sIm, dRe, dIm, m, r4Cos + twOff, r4Sin + twOff);
            twOff += 3 * s;
        }
        else {
            radix4PassGeneral<Inverse>(sRe, sIm, dRe, dIm, m, s, r4Cos + twOff, r4Sin + twOff);
            twOff += 3 * s;
        }
        float* tr = sRe;
        sRe = dRe;
        dRe = tr;
        float* ti = sIm;
        sIm = dIm;
        dIm = ti;
    }
    return sRe == reA;
}

PITCH_SIMD_ATTR inline __m256 roundHalfAwayVec(__m256 x) {
    __m256 const whole = _mm256_round_ps(x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    __m256 const frac = _mm256_sub_ps(x, whole);
    __m256 const half =
        _mm256_round_ps(_mm256_add_ps(frac, frac), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    return _mm256_add_ps(whole, half);
}

PITCH_SIMD_ATTR inline __m256 fastAtan2Vec(__m256 y, __m256 x) {
    __m256 const signBit = _mm256_set1_ps(-0.f);
    __m256 const zero = _mm256_setzero_ps();
    __m256 const one = _mm256_set1_ps(1.f);
    __m256 const halfPi = _mm256_set1_ps(kHalfPi);
    __m256 const pi = _mm256_set1_ps(kPi);
    __m256 const ax = _mm256_andnot_ps(signBit, x);
    __m256 const ay = _mm256_andnot_ps(signBit, y);
    __m256 const mx = _mm256_max_ps(ax, ay);
    __m256 const mn = _mm256_min_ps(ax, ay);
    __m256 const zeroMask = _mm256_cmp_ps(mx, zero, _CMP_EQ_OQ);
    __m256 const denom = _mm256_blendv_ps(mx, one, zeroMask);
    __m256 const z = _mm256_div_ps(mn, denom);
    __m256 const z2 = _mm256_mul_ps(z, z);
    __m256 const z4 = _mm256_mul_ps(z2, z2);
    __m256 const z8 = _mm256_mul_ps(z4, z4);

    __m256 const p01 = fmadd(_mm256_set1_ps(1.999346763e-01f), z2, _mm256_set1_ps(-3.333326578e-01f));
    __m256 const p23 = fmadd(_mm256_set1_ps(1.039426178e-01f), z2, _mm256_set1_ps(-1.417642981e-01f));
    __m256 const p45 = fmadd(_mm256_set1_ps(2.985226363e-02f), z2, _mm256_set1_ps(-6.689080596e-02f));
    __m256 const p03 = fmadd(p23, z4, p01);
    __m256 const p46 = fmadd(_mm256_set1_ps(-6.343974266e-03f), z4, p45);
    __m256 const poly = fmadd(p46, z8, p03);
    __m256 a = fmadd(_mm256_mul_ps(z, z2), poly, z);

    __m256 const swap = _mm256_cmp_ps(ay, ax, _CMP_GT_OQ);
    a = _mm256_blendv_ps(a, _mm256_sub_ps(halfPi, a), swap);
    a = _mm256_blendv_ps(a, _mm256_sub_ps(pi, a), x);
    return _mm256_xor_ps(a, _mm256_and_ps(y, signBit));
}

PITCH_SIMD_ATTR inline void fastSinCosVec(__m256 p, __m256& sv, __m256& cv) {
    __m256 const qf = _mm256_round_ps(
        _mm256_mul_ps(p, _mm256_set1_ps(kTwoOverPi)), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC
    );
    __m256i const q = _mm256_cvtps_epi32(qf);
    __m256 r = fnmadd(qf, _mm256_set1_ps(kPiOver2Hi), p);
    r = fnmadd(qf, _mm256_set1_ps(kPiOver2Lo), r);
    __m256 const r2 = _mm256_mul_ps(r, r);
    __m256 const r3 = _mm256_mul_ps(r, r2);
    __m256 const r4 = _mm256_mul_ps(r2, r2);

    __m256 sp = fmadd(_mm256_set1_ps(-1.958789071e-04f), r2, _mm256_set1_ps(8.332747966e-03f));
    sp = fmadd(sp, r2, _mm256_set1_ps(-1.666666418e-01f));
    __m256 const s = fmadd(r3, sp, r);

    __m256 cp = fmadd(_mm256_set1_ps(2.454794230e-05f), r2, _mm256_set1_ps(-1.388830249e-03f));
    cp = fmadd(cp, r2, _mm256_set1_ps(4.166666418e-02f));
    __m256 const c = fmadd(r4, cp, fnmadd(_mm256_set1_ps(.5f), r2, _mm256_set1_ps(1.f)));

    __m256 const swap = _mm256_castsi256_ps(slliEpi32<31>(q));
    __m256 const twoI = _mm256_castsi256_ps(_mm256_set1_epi32(2));
    __m256i const twoIv = _mm256_castps_si256(twoI);
    __m256 const sSign = _mm256_castsi256_ps(slliEpi32<30>(andSi256(q, twoIv)));
    __m256 const cSign =
        _mm256_castsi256_ps(slliEpi32<30>(andSi256(addEpi32(q, _mm256_set1_epi32(1)), twoIv)));
    sv = _mm256_xor_ps(_mm256_blendv_ps(s, c, swap), sSign);
    cv = _mm256_xor_ps(_mm256_blendv_ps(c, s, swap), cSign);
}
} // namespace

PITCH_SIMD_ATTR void forwardR2C(
    float const* input, float* specRe, float* specIm, float* tmpRe, float* tmpIm, size_t size,
    float const* window, float const* r4Cos, float const* r4Sin, float const* r2cCos,
    float const* r2cSin
) {
    size_t const m = size / 2;
    for (size_t i = 0; i < m; i += 8) {
        __m256 const v0 =
            _mm256_mul_ps(_mm256_loadu_ps(input + 2 * i), _mm256_loadu_ps(window + 2 * i));
        __m256 const v1 =
            _mm256_mul_ps(_mm256_loadu_ps(input + 2 * i + 8), _mm256_loadu_ps(window + 2 * i + 8));
        __m256 const lo = _mm256_permute2f128_ps(v0, v1, 0x20);
        __m256 const hi = _mm256_permute2f128_ps(v0, v1, 0x31);
        _mm256_storeu_ps(specRe + i, _mm256_shuffle_ps(lo, hi, _MM_SHUFFLE(2, 0, 2, 0)));
        _mm256_storeu_ps(specIm + i, _mm256_shuffle_ps(lo, hi, _MM_SHUFFLE(3, 1, 3, 1)));
    }
    bool const inA = stockhamFft<false>(specRe, specIm, tmpRe, tmpIm, m, r4Cos, r4Sin);
    float const* zRe = inA ? specRe : tmpRe;
    float const* zIm = inA ? specIm : tmpIm;
    float const z0r = zRe[0], z0i = zIm[0];
    specRe[0] = z0r + z0i;
    specIm[0] = 0.f;
    specRe[m] = z0r - z0i;
    specIm[m] = 0.f;

    __m256 const half = _mm256_set1_ps(.5f);
    size_t const halfM = m / 2;
    size_t k = 1;
    for (; k + 7 < halfM; k += 8) {
        size_t const mk = m - k - 7;
        __m256 const zr = _mm256_loadu_ps(zRe + k), zi = _mm256_loadu_ps(zIm + k);
        __m256 const ur = reverse8(_mm256_loadu_ps(zRe + mk));
        __m256 const ui = reverse8(_mm256_loadu_ps(zIm + mk));
        __m256 const er = _mm256_mul_ps(half, _mm256_add_ps(zr, ur));
        __m256 const ei = _mm256_mul_ps(half, _mm256_sub_ps(zi, ui));
        __m256 const or_ = _mm256_mul_ps(half, _mm256_add_ps(zi, ui));
        __m256 const oi = _mm256_mul_ps(half, _mm256_sub_ps(ur, zr));
        __m256 const ck = _mm256_loadu_ps(r2cCos + k), sk = _mm256_loadu_ps(r2cSin + k);
        __m256 const tr = fmsub(or_, ck, _mm256_mul_ps(oi, sk));
        __m256 const ti = fmadd(or_, sk, _mm256_mul_ps(oi, ck));
        _mm256_storeu_ps(specRe + k, _mm256_add_ps(er, tr));
        _mm256_storeu_ps(specIm + k, _mm256_add_ps(ei, ti));
        _mm256_storeu_ps(specRe + mk, reverse8(_mm256_sub_ps(er, tr)));
        _mm256_storeu_ps(specIm + mk, reverse8(_mm256_sub_ps(ti, ei)));
    }
    for (; k < halfM; ++k) {
        size_t const mk = m - k;
        float const zr = zRe[k], zi = zIm[k], ur = zRe[mk], ui = zIm[mk];
        float const er = .5f * (zr + ur), ei = .5f * (zi - ui);
        float const or_ = .5f * (zi + ui), oi = .5f * (ur - zr);
        float const ck = r2cCos[k], sk = r2cSin[k];
        float const tr = or_ * ck - oi * sk, ti = or_ * sk + oi * ck;
        specRe[k] = er + tr;
        specIm[k] = ei + ti;
        specRe[mk] = er - tr;
        specIm[mk] = ti - ei;
    }
    specRe[halfM] = zRe[halfM];
    specIm[halfM] = -zIm[halfM];
    _mm256_zeroupper();
}

PITCH_SIMD_ATTR void inverseC2R(
    float const* inRe, float const* inIm, float* re, float* im, float* tmpRe, float* tmpIm,
    float* accumulator, size_t size, float const* scaledWindow, float const* r4Cos,
    float const* r4InvSin, float const* r2cCos, float const* r2cSin
) {
    size_t const m = size / 2;
    size_t const halfM = m / 2;
    re[0] = inRe[0] + inRe[m];
    im[0] = inRe[0] - inRe[m];
    __m256 const half = _mm256_set1_ps(.5f);
    size_t k = 1;
    for (; k + 7 < halfM; k += 8) {
        size_t const mk = m - k - 7;
        __m256 const sr = _mm256_loadu_ps(inRe + k), si = _mm256_loadu_ps(inIm + k);
        __m256 const ur = reverse8(_mm256_loadu_ps(inRe + mk));
        __m256 const ui = reverse8(_mm256_loadu_ps(inIm + mk));
        __m256 const ar = _mm256_mul_ps(half, _mm256_add_ps(sr, ur));
        __m256 const ai = _mm256_mul_ps(half, _mm256_sub_ps(si, ui));
        __m256 const dr = _mm256_mul_ps(half, _mm256_sub_ps(sr, ur));
        __m256 const di = _mm256_mul_ps(half, _mm256_add_ps(si, ui));
        __m256 const ck = _mm256_loadu_ps(r2cCos + k), sk = _mm256_loadu_ps(r2cSin + k);
        __m256 const br = fmsub(dr, sk, _mm256_mul_ps(di, ck));
        __m256 const bi = fmadd(dr, ck, _mm256_mul_ps(di, sk));
        _mm256_storeu_ps(re + k, _mm256_add_ps(ar, br));
        _mm256_storeu_ps(im + k, _mm256_add_ps(ai, bi));
        _mm256_storeu_ps(re + mk, reverse8(_mm256_sub_ps(ar, br)));
        _mm256_storeu_ps(im + mk, reverse8(_mm256_sub_ps(bi, ai)));
    }
    for (; k < halfM; ++k) {
        size_t const mk = m - k;
        float const sr = inRe[k], si = inIm[k], ur = inRe[mk], ui = inIm[mk];
        float const ar = .5f * (sr + ur), ai = .5f * (si - ui);
        float const dr = .5f * (sr - ur), di = .5f * (si + ui);
        float const ck = r2cCos[k], sk = r2cSin[k];
        float const br = dr * sk - di * ck, bi = dr * ck + di * sk;
        re[k] = ar + br;
        im[k] = ai + bi;
        re[mk] = ar - br;
        im[mk] = bi - ai;
    }
    re[halfM] = inRe[halfM];
    im[halfM] = -inIm[halfM];

    bool const inA = stockhamFft<true>(re, im, tmpRe, tmpIm, m, r4Cos, r4InvSin);
    float const* yRe = inA ? re : tmpRe;
    float const* yIm = inA ? im : tmpIm;
    for (size_t i = 0; i < m; i += 8) {
        __m256 const yr = _mm256_loadu_ps(yRe + i), yi = _mm256_loadu_ps(yIm + i);
        __m256 const u0 = _mm256_unpacklo_ps(yr, yi);
        __m256 const u1 = _mm256_unpackhi_ps(yr, yi);
        __m256 const o0 = _mm256_permute2f128_ps(u0, u1, 0x20);
        __m256 const o1 = _mm256_permute2f128_ps(u0, u1, 0x31);
        __m256 const w0 = _mm256_loadu_ps(scaledWindow + 2 * i);
        __m256 const w1 = _mm256_loadu_ps(scaledWindow + 2 * i + 8);
        __m256 const acc0 = _mm256_loadu_ps(accumulator + 2 * i);
        __m256 const acc1 = _mm256_loadu_ps(accumulator + 2 * i + 8);
        _mm256_storeu_ps(accumulator + 2 * i, fmadd(o0, w0, acc0));
        _mm256_storeu_ps(accumulator + 2 * i + 8, fmadd(o1, w1, acc1));
    }
    _mm256_zeroupper();
}

PITCH_SIMD_ATTR void analyzeBins(
    float const* re, float const* im, float* lastPhase, float* magnitude, float* frequency,
    size_t magCount, size_t count
) {
    __m256 const kExp =
        _mm256_setr_ps(0.f, kHalfPi, kPi, kThreeHalfPi, 0.f, kHalfPi, kPi, kThreeHalfPi);
    __m256 const invTwoPi = _mm256_set1_ps(kInvTwoPi);
    __m256 const twoPi = _mm256_set1_ps(kTwoPi);
    __m256 const twoOverPi = _mm256_set1_ps(kTwoOverPi);
    __m256 const eight = _mm256_set1_ps(8.f);
    __m256 kv = _mm256_setr_ps(0.f, 1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f);
    size_t k = 0;
    for (; k + 8 <= count; k += 8) {
        __m256 const xr = _mm256_loadu_ps(re + k);
        __m256 const xi = _mm256_loadu_ps(im + k);
        if (k + 8 <= magCount) {
            _mm256_storeu_ps(magnitude + k, _mm256_sqrt_ps(fmadd(xr, xr, _mm256_mul_ps(xi, xi))));
        }
        else if (k < magCount) {
            alignas(32) float tmp[8];
            _mm256_storeu_ps(tmp, _mm256_sqrt_ps(fmadd(xr, xr, _mm256_mul_ps(xi, xi))));
            for (size_t j = 0; k + j < magCount; ++j)
                magnitude[k + j] = tmp[j];
        }
        __m256 const ph = fastAtan2Vec(xi, xr);
        __m256 const lp = _mm256_loadu_ps(lastPhase + k);
        _mm256_storeu_ps(lastPhase + k, ph);
        __m256 delta = _mm256_sub_ps(_mm256_sub_ps(ph, lp), kExp);
        __m256 const turns = roundHalfAwayVec(_mm256_mul_ps(delta, invTwoPi));
        delta = fnmadd(turns, twoPi, delta);
        _mm256_storeu_ps(frequency + k, fmadd(delta, twoOverPi, kv));
        kv = _mm256_add_ps(kv, eight);
    }
    static constexpr float kPhaseStep[4] = {0.f, kHalfPi, kPi, kThreeHalfPi};
    for (; k < count; ++k) {
        float const xr = re[k], xi = im[k];
        if (k < magCount) magnitude[k] = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(xr * xr + xi * xi)));
        float const ph = _mm_cvtss_f32(
            _mm256_castps256_ps128(fastAtan2Vec(_mm256_set1_ps(xi), _mm256_set1_ps(xr)))
        );
        float delta = (ph - lastPhase[k]) - kPhaseStep[k & 3u];
        lastPhase[k] = ph;
        float const scaled = delta * kInvTwoPi;
        float const whole = _mm_cvtss_f32(
            _mm_round_ss(_mm_setzero_ps(), _mm_set_ss(scaled), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC)
        );
        float const frac = scaled - whole;
        float const turns = whole +
            _mm_cvtss_f32(_mm_round_ss(
                _mm_setzero_ps(), _mm_set_ss(frac + frac), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC
            ));
        delta -= turns * kTwoPi;
        frequency[k] = float(k) + delta * kTwoOverPi;
    }
    _mm256_zeroupper();
}

PITCH_SIMD_ATTR void synthesizeBins(
    float const* shiftedMagnitude, float const* shiftedFrequency, float* phaseSum, float* outRe,
    float* outIm, size_t count
) {
    __m256 const quarter = _mm256_set1_ps(.25f);
    __m256 const four = _mm256_set1_ps(4.f);
    __m256 const halfPi = _mm256_set1_ps(kHalfPi);
    __m256 const invTwoPi = _mm256_set1_ps(kInvTwoPi);
    __m256 const twoPi = _mm256_set1_ps(kTwoPi);
    __m256 const zero = _mm256_setzero_ps();
    size_t k = 0;
    for (; k + 8 <= count; k += 8) {
        __m256 const sf = _mm256_loadu_ps(shiftedFrequency + k);
        __m256 const ps = _mm256_loadu_ps(phaseSum + k);
        __m256 const q4 =
            _mm256_round_ps(_mm256_mul_ps(sf, quarter), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
        __m256 const frac = fnmadd(q4, four, sf);
        __m256 p = fmadd(frac, halfPi, ps);
        __m256 const turns =
            _mm256_round_ps(_mm256_mul_ps(p, invTwoPi), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
        p = fnmadd(turns, twoPi, p);
        _mm256_storeu_ps(phaseSum + k, p);

        __m256 const mag = _mm256_loadu_ps(shiftedMagnitude + k);
        if (_mm256_movemask_ps(_mm256_cmp_ps(mag, zero, _CMP_EQ_OQ)) == 0xff) {
            _mm256_storeu_ps(outRe + k, zero);
            _mm256_storeu_ps(outIm + k, zero);
            continue;
        }
        __m256 sv, cv;
        fastSinCosVec(p, sv, cv);
        _mm256_storeu_ps(outRe + k, _mm256_mul_ps(mag, cv));
        _mm256_storeu_ps(outIm + k, _mm256_mul_ps(mag, sv));
    }
    for (; k < count; ++k) {
        float const sf = shiftedFrequency[k];
        float const q4 = _mm_cvtss_f32(_mm_round_ss(
            _mm_setzero_ps(), _mm_set_ss(sf * .25f), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC
        ));
        float const frac = sf - q4 * 4.f;
        float p = phaseSum[k] + frac * kHalfPi;
        float const turns = _mm_cvtss_f32(_mm_round_ss(
            _mm_setzero_ps(), _mm_set_ss(p * kInvTwoPi), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC
        ));
        p -= turns * kTwoPi;
        phaseSum[k] = p;
        float const mag = shiftedMagnitude[k];
        if (mag == 0.f) {
            outRe[k] = 0.f;
            outIm[k] = 0.f;
            continue;
        }
        __m256 sv, cv;
        fastSinCosVec(_mm256_set1_ps(p), sv, cv);
        outRe[k] = mag * _mm_cvtss_f32(_mm256_castps256_ps128(cv));
        outIm[k] = mag * _mm_cvtss_f32(_mm256_castps256_ps128(sv));
    }
    _mm256_zeroupper();
}

PITCH_SIMD_ATTR bool channelsIdentical(float const* stereo, size_t frames) {
    size_t i = 0;
    for (; i + 4 <= frames; i += 4) {
        __m256 const v = _mm256_loadu_ps(stereo + i * 2);
        __m256 const swapped = _mm256_permute_ps(v, _MM_SHUFFLE(2, 3, 0, 1));
        __m256 const diff = _mm256_xor_ps(v, swapped);
        __m256i const diffBits = _mm256_castps_si256(diff);
        if (!_mm256_testz_si256(diffBits, diffBits)) {
            _mm256_zeroupper();
            return false;
        }
    }
    _mm256_zeroupper();
    for (; i < frames; ++i) {
        int const l = _mm_cvtsi128_si32(_mm_castps_si128(_mm_load_ss(stereo + i * 2)));
        int const r = _mm_cvtsi128_si32(_mm_castps_si128(_mm_load_ss(stereo + i * 2 + 1)));
        if (l != r) return false;
    }
    return true;
}

PITCH_SIMD_ATTR double scrubAndAbsSum(float* stereo, size_t frames, size_t channel, bool) {
    __m256 const signBit = _mm256_set1_ps(-0.f);
    __m256 const limit = _mm256_set1_ps(1e6f);
    __m256d sumLo = _mm256_setzero_pd(), sumHi = _mm256_setzero_pd();
    size_t i = 0;
    for (; i + 8 <= frames; i += 8) {
        __m256 const v0 = _mm256_loadu_ps(stereo + i * 2);
        __m256 const v1 = _mm256_loadu_ps(stereo + i * 2 + 8);
        __m256 const lo = _mm256_permute2f128_ps(v0, v1, 0x20);
        __m256 const hi = _mm256_permute2f128_ps(v0, v1, 0x31);
        __m256 const x = channel == 0 ? _mm256_shuffle_ps(lo, hi, _MM_SHUFFLE(2, 0, 2, 0)) :
                                        _mm256_shuffle_ps(lo, hi, _MM_SHUFFLE(3, 1, 3, 1));
        __m256 absX = _mm256_andnot_ps(signBit, x);
        __m256 const ok = _mm256_cmp_ps(absX, limit, _CMP_LE_OQ);
        int const mask = _mm256_movemask_ps(ok);
        if (mask != 0xff) {
            for (size_t j = 0; j < 8; ++j)
                if (!(mask & (1 << j))) stereo[(i + j) * 2 + channel] = 0.f;
            absX = _mm256_and_ps(absX, ok);
        }
        sumLo = _mm256_add_pd(sumLo, _mm256_cvtps_pd(_mm256_castps256_ps128(absX)));
        sumHi = _mm256_add_pd(sumHi, _mm256_cvtps_pd(_mm256_extractf128_ps(absX, 1)));
    }
    alignas(32) double acc[4];
    _mm256_storeu_pd(acc, _mm256_add_pd(sumLo, sumHi));
    _mm256_zeroupper();
    double sum = (acc[0] + acc[1]) + (acc[2] + acc[3]);
    for (; i < frames; ++i) {
        float& sample = stereo[i * 2 + channel];
        float const absSample = _mm_cvtss_f32(_mm_andnot_ps(_mm_set_ss(-0.f), _mm_set_ss(sample)));
        if (!(absSample <= 1e6f)) sample = 0.f;
        else sum += double(absSample);
    }
    return sum;
}
} // namespace PITCH_SIMD_NS
} // namespace pitch_simd
