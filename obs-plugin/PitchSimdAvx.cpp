#if defined(__x86_64__) || defined(_M_X64)
    #ifdef _MSC_VER
        #define PITCH_SIMD_ATTR
    #else
        #define PITCH_SIMD_ATTR __attribute__((target("avx,sse4.2")))
    #endif
    #define PITCH_SIMD_NS avx
    #define PITCH_USE_AVX2_FMA 0
    #include "PitchSimdKernels.inl"
#endif
