#include "PitchShifter.hpp"
#include <cerrno>
#include <cfenv>
#include <complex>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
    #include <immintrin.h>
    #ifdef _MSC_VER
        #include <intrin.h>
    #else
        #include <cpuid.h>
    #endif

namespace pitch_simd {
namespace detail {
float scalarMagnitude(float re, float im) {
    return std::abs(std::complex<float>(re, im));
}

float scalarArg(float re, float im) {
    return std::arg(std::complex<float>(re, im));
}

void scalarPolar(float magnitude, float phase, float& re, float& im) {
    if (magnitude == 0.f) {
        re = 0.f;
        im = 0.f;
        return;
    }
    auto const value = std::polar(magnitude, phase);
    re = value.real();
    im = value.imag();
}
} // namespace detail

// AVX in the CPU (CPUID 1, ECX bit 28) and its 256-bit registers saved by the OS: OSXSAVE (bit 27)
// plus the SSE and AVX state bits (1 and 2) of XCR0.
bool available() {
    static bool const supported = [] {
    #ifdef _MSC_VER
        int info[4];
        __cpuid(info, 1);
        unsigned const features = unsigned(info[2]);
    #else
        unsigned a = 0, b = 0, features = 0, d = 0;
        if (!__get_cpuid(1, &a, &b, &features, &d)) return false;
    #endif
        if (!(features & (1u << 27)) || !(features & (1u << 28))) return false;
    #ifdef _MSC_VER
        unsigned long long const enabled = _xgetbv(0);
    #else
        unsigned low = 0, high = 0;
        __asm__("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        unsigned long long const enabled = low | (static_cast<unsigned long long>(high) << 32);
    #endif
        return (enabled & 6) == 6;
    }();
    return supported;
}

bool exactFloatMath() {
    #ifdef _MSC_VER
    static bool const exact = [] {
        if (!available()) return false;
        struct Restore {
            std::fenv_t environment;
            int const error = errno;
            Restore() {
                std::feholdexcept(&environment);
            }
            ~Restore() {
                std::fesetenv(&environment);
                errno = error;
            }
        } const restore;
        constexpr size_t count = 1 << 16;
        std::vector<float> re(count), im(count), angle(count), magnitude(count);
        float const corners[][2] = {
            {0.f, 0.f},
            {-0.f, 0.f},
            {0.f, -0.f},
            {-0.f, -0.f},
            {1.f, 0.f},
            {-1.f, 0.f},
            {0.f, 1.f},
            {0.f, -1.f},
            {1.f, 1.f},
            {-1.f, -1.f},
            {1.f, 0x1p-13f},
            {1.f, 0x1.fffffep-14f},
            {-1.f, 0x1p-13f},
            {1.f, .0625f},
            {1.f, 0x1.000002p-4f},
            {1.f, 0x1.fffffep-5f},
            {0x1p-149f, 1.f},
            {1.f, 0x1p-149f},
            {0x1p-126f, 0x1p-126f},
            {3.4e38f, -3.4e38f},
        };
        uint64_t state = 0x9e3779b97f4a7c15u;
        auto next = [&] {
            for (;;) {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                uint32_t const bits = uint32_t(state >> 32);
                float value;
                std::memcpy(&value, &bits, sizeof(value));
                if (std::isfinite(value)) return value;
            }
        };
        for (size_t k = 0; k < count; ++k) {
            bool const corner = k < std::size(corners);
            re[k] = corner ? corners[k][0] : next();
            im[k] = corner ? corners[k][1] : k % 7 == 0 ? re[k] * float(int(k % 3) - 1) : next();
        }
        arguments(re.data(), im.data(), angle.data(), count);
        magnitudes(re.data(), im.data(), magnitude.data(), count);
        for (size_t k = 0; k < count; ++k) {
            std::complex<float> const bin(re[k], im[k]);
            if (angle[k] != std::arg(bin) || magnitude[k] != std::abs(bin)) return false;
        }
        std::vector<float> phase(count), polarRe(count), polarIm(count);
        float const turns[] = {
            6.2831855f,
            -6.2831855f,
            .785398185f,
            .785398245f,
            1.57079637f,
            3.14159274f,
            4.71238899f,
            .0078125f,
            .00781249953f,
            1.52587891e-05f,
            1.52587882e-05f,
            -.0078125f,
            0.f,
            -0.f,
        };
        for (size_t k = 0; k < count; ++k)
            phase[k] = k < std::size(turns) ?
                turns[k] :
                float(std::fmod(double(angle[k]) * double(k % 5), 6.283185307179586));
        for (size_t k = 0; k < std::size(turns); ++k)
            magnitude[k] = 1.f;
        polar(magnitude.data(), phase.data(), polarRe.data(), polarIm.data(), count);
        for (size_t k = 0; k < count; ++k) {
            auto const bin =
                magnitude[k] == 0 ? std::complex<float>() : std::polar(magnitude[k], phase[k]);
            if (polarRe[k] != bin.real() || polarIm[k] != bin.imag()) return false;
        }
        return true;
    }();
    return exact;
    #else
    return false;
    #endif
}
} // namespace pitch_simd
#else
namespace pitch_simd {
bool available() {
    return false;
}

bool exactFloatMath() {
    return false;
}
}
#endif
