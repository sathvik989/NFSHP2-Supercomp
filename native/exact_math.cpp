// exact_math.hpp's functions: IEEE double + - * / and sqrt, std::floor / frexp / ldexp (exact), nothing from the host's
// libm that may differ between machines. No fused multiply-add here (the builds pass -ffp-contract=off too; this file
// does not rely on it).

#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#include "exact_math.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace native::exact {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
// ln 2 in two parts (fdlibm's: the high part has its low 32 bits zero, so k x it is exact for the k used here)
constexpr double kLn2Hi = 6.93147180369123816490e-01, kLn2Lo = 1.90821492927058770002e-10, kInvLn2 = 1.44269504088896338700e+00;
// pi / 2 in three parts (fdlibm's: the first two have 33 bits each, so k x them is exact for |k| < 2^20)
constexpr double kPio2_1 = 1.57079632673412561417e+00, kPio2_2 = 6.07710050630396597660e-11, kPio2_3 = 2.02226624879595063154e-21;
constexpr double kTwoOverPi = 6.36619772367581382433e-01;
constexpr double kPi = 3.14159265358979311600e+00, kPiLo = 1.22464679914735317720e-16;
constexpr double kPio2 = 1.57079632679489655800e+00, kPio2Lo = 6.12323399573676588613e-17;
constexpr double kSqrtHalf = 7.07106781186547524401e-01;

// sin / cos of r, |r| <= pi / 4: Taylor series by Horner's rule (the rest below 1e-19)
double sin_poly(double r) {
    const double z = r * r;
    double p = 1.0 / 355687428096000.0;           // 1 / 17!
    p = -1.0 / 1307674368000.0 + z * p;           // 15!
    p = 1.0 / 6227020800.0 + z * p;               // 13!
    p = -1.0 / 39916800.0 + z * p;                // 11!
    p = 1.0 / 362880.0 + z * p;                   // 9!
    p = -1.0 / 5040.0 + z * p;                    // 7!
    p = 1.0 / 120.0 + z * p;                      // 5!
    p = -1.0 / 6.0 + z * p;                       // 3!
    return r + r * z * p;
}
double cos_poly(double r) {
    const double z = r * r;
    double p = -1.0 / 6402373705728000.0;         // -1 / 18!
    p = 1.0 / 20922789888000.0 + z * p;           // 16!
    p = -1.0 / 87178291200.0 + z * p;             // 14!
    p = 1.0 / 479001600.0 + z * p;                // 12!
    p = -1.0 / 3628800.0 + z * p;                 // 10!
    p = 1.0 / 40320.0 + z * p;                    // 8!
    p = -1.0 / 720.0 + z * p;                     // 6!
    p = 1.0 / 24.0 + z * p;                       // 4!
    p = -0.5 + z * p;                             // 2!
    return 1.0 + z * p;
}

// x = k pi / 2 + r, |r| <= ~pi / 4; the quadrant k mod 4
double reduce(double x, int &quadrant) {
    const double k = std::floor(x * kTwoOverPi + 0.5);
    const double r = ((x - k * kPio2_1) - k * kPio2_2) - k * kPio2_3;
    const double m = k - 4.0 * std::floor(k * 0.25);  // 0..3, exact
    quadrant = static_cast<int>(m);
    return r;
}

}  // namespace

double exp(double x) {
    if (x != x) return x;
    if (x > 709.78) return kInf;
    if (x < -745.2) return 0.0;
    const double k = std::floor(x * kInvLn2 + 0.5);
    const double r = (x - k * kLn2Hi) - k * kLn2Lo;  // |r| <= ~0.347
    // e^r: Taylor to r^13 / 13! (the rest below 4e-18)
    double p = 1.0 / 6227020800.0;
    p = 1.0 / 479001600.0 + r * p;
    p = 1.0 / 39916800.0 + r * p;
    p = 1.0 / 3628800.0 + r * p;
    p = 1.0 / 362880.0 + r * p;
    p = 1.0 / 40320.0 + r * p;
    p = 1.0 / 5040.0 + r * p;
    p = 1.0 / 720.0 + r * p;
    p = 1.0 / 120.0 + r * p;
    p = 1.0 / 24.0 + r * p;
    p = 1.0 / 6.0 + r * p;
    p = 0.5 + r * p;
    p = 1.0 + r * p;
    p = 1.0 + r * p;
    return std::ldexp(p, static_cast<int>(k));
}

double log(double x) {
    if (x != x) return x;
    if (x < 0.0) return kNaN;
    if (x == 0.0) return -kInf;
    if (x == kInf) return x;
    int e = 0;
    double m = std::frexp(x, &e);  // [0.5, 1)
    if (m < kSqrtHalf) m *= 2.0, --e;  // [0.707, 1.414)
    // log m = 2 atanh s, s = (m - 1) / (m + 1), |s| <= 0.1716: s + s^3 / 3 + ... + s^23 / 23 (the rest below 2e-18)
    const double s = (m - 1.0) / (m + 1.0), z = s * s;
    double p = 1.0 / 23.0;
    for (int n = 21; n >= 3; n -= 2) p = 1.0 / n + z * p;
    const double series = 2.0 * (s + s * z * p);
    const double de = static_cast<double>(e);
    return de * kLn2Hi + (series + de * kLn2Lo);
}

double pow(double x, double y) {
    if (y == 0.0) return 1.0;
    if (x == 1.0) return 1.0;
    if (x != x || y != y) return kNaN;
    if (x == 0.0) return y > 0.0 ? 0.0 : kInf;
    if (x < 0.0) {
        if (std::floor(y) != y) return kNaN;
        const double odd = y - 2.0 * std::floor(y * 0.5);
        const double v = exp(y * log(-x));
        return odd != 0.0 ? -v : v;
    }
    return exp(y * log(x));
}

double sin(double x) {
    if (x != x || x == kInf || x == -kInf) return kNaN;
    int q = 0;
    const double r = reduce(x, q);
    switch (q) {
    case 0: return sin_poly(r);
    case 1: return cos_poly(r);
    case 2: return -sin_poly(r);
    default: return -cos_poly(r);
    }
}

double cos(double x) {
    if (x != x || x == kInf || x == -kInf) return kNaN;
    int q = 0;
    const double r = reduce(x, q);
    switch (q) {
    case 0: return cos_poly(r);
    case 1: return -sin_poly(r);
    case 2: return -cos_poly(r);
    default: return sin_poly(r);
    }
}

double atan(double x) {
    if (x != x) return x;
    const bool negative = x < 0.0;
    double t = negative ? -x : x;
    if (t == kInf) return negative ? -kPio2 : kPio2;
    const bool inverted = t > 1.0;
    if (inverted) t = 1.0 / t;
    // atan t = 2 atan(t / (1 + sqrt(1 + t^2))), twice: t <= tan(pi / 16) = 0.199
    t = t / (1.0 + std::sqrt(1.0 + t * t));
    t = t / (1.0 + std::sqrt(1.0 + t * t));
    // t - t^3 / 3 + ... - t^23 / 23 (the rest below 1e-18)
    const double z = t * t;
    double p = -1.0 / 23.0;
    for (int n = 21; n >= 3; n -= 2) p = ((n & 2) ? -1.0 : 1.0) / n + z * p;
    double a = 4.0 * (t + t * z * p);
    if (inverted) a = (kPio2 - a) + kPio2Lo;
    return negative ? -a : a;
}

double atan2(double y, double x) {
    if (x != x || y != y) return kNaN;
    const bool yneg = std::signbit(y), xneg = std::signbit(x);
    if (y == 0.0) {
        if (!xneg) return y;  // +-0
        return yneg ? -(kPi + kPiLo) : kPi + kPiLo;
    }
    if (x == 0.0) return yneg ? -kPio2 : kPio2;
    if (x == kInf || x == -kInf) {
        if (y == kInf || y == -kInf) {
            const double a = xneg ? 1.5 * kPio2 : 0.5 * kPio2;  // 3pi/4 or pi/4
            return yneg ? -a : a;
        }
        if (!xneg) return yneg ? -0.0 : 0.0;
        return yneg ? -kPi : kPi;
    }
    if (y == kInf || y == -kInf) return yneg ? -kPio2 : kPio2;
    const double a = atan(y / x);
    if (!xneg) return a;
    return yneg ? (a - kPiLo) - kPi : (a + kPiLo) + kPi;
}

double hypot(double x, double y) {
    if (x == kInf || x == -kInf || y == kInf || y == -kInf) return kInf;
    return std::sqrt(x * x + y * y);
}

double hypot(double x, double y, double z) {
    if (x == kInf || x == -kInf || y == kInf || y == -kInf || z == kInf || z == -kInf) return kInf;
    return std::sqrt((x * x + y * y) + z * z);
}

void write_table(const char *path) {
    std::FILE *f = std::fopen(path, "w");
    if (!f) return;
    const auto bits = [](float v) { std::uint32_t b; std::memcpy(&b, &v, 4); return b; };
    // inputs: a fixed sweep (the game's ranges: angles to +-1000 rad, lengths to 1e6, ratios near 1) plus edge cases
    float in[4096];
    std::uint32_t seed = 12345u;
    for (int i = 0; i < 4096; ++i) {
        seed = seed * 1664525u + 1013904223u;
        const float u = static_cast<float>(seed >> 8) / 16777216.0f;  // [0, 1)
        in[i] = i < 1024 ? (u - 0.5f) * 8.0f : i < 2048 ? (u - 0.5f) * 2000.0f : i < 3072 ? u * 4.0f : (u - 0.5f) * 1e6f;
    }
    const float edge[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 1e-30f, 3.14159265f, 1.57079633f, 100.0f, -100.0f};
    for (int i = 0; i < 11; ++i) in[i] = edge[i];
    for (int i = 0; i < 4096; ++i) {
        const float a = in[i], b = in[(i * 7 + 3) & 4095];
        std::fprintf(f, "%08X sin %08X cos %08X tan %08X atan %08X exp %08X log %08X pow %08X atan2 %08X hypot %08X\n", bits(a),
                     bits(sin(a)), bits(cos(a)), bits(tan(a)), bits(atan(a)), bits(exp(a * 0.01f)), bits(log(a < 0 ? -a : a)),
                     bits(pow(a < 0 ? -a : a, b * 0.001f)), bits(atan2(a, b)), bits(hypot(a, b)));
    }
    std::fclose(f);
}

// NFS_EXACT_MATH_TABLE=<file>: the table written at start (the audit: the PC's and the console's files must be equal)
const bool g_table = [] {
    if (const char *p = std::getenv("NFS_EXACT_MATH_TABLE")) write_table(p);
    return true;
}();

}  // namespace native::exact
