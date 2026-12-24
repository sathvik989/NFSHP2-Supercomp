#pragma once

// Maths of our own for native code whose results reach the race (PS5_PORT.md "The audit", the lead 2026-12-15: "Yes, start
// it"). The host's library answers differently on the console (FreeBSD's libm under libc++) and the PC (glibc): boot 9's
// A2 found sinf, cosf, tanf, asinf, acosf, atanf, atan2f, powf and expf differ there (sqrt the same: IEEE requires it
// correctly rounded). These are fixed algorithms in IEEE double + - * / and sqrt only - each operation correctly rounded
// on every machine - with no fused multiply-add (exact_math.cpp: fp contract off), so they give the same bits on the PC
// and the console whatever their libraries do. Accuracy: within an ulp or two of float, not bit-equal to either library
// (Modern only: Original never calls them).

namespace native::exact {

double exp(double x);
double log(double x);          // x > 0
double pow(double x, double y);
double sin(double x);
double cos(double x);
double atan(double x);
double atan2(double y, double x);
double hypot(double x, double y);
double hypot(double x, double y, double z);

inline float exp(float x) { return static_cast<float>(exp(static_cast<double>(x))); }
inline float log(float x) { return static_cast<float>(log(static_cast<double>(x))); }
inline float pow(float x, float y) { return static_cast<float>(pow(static_cast<double>(x), static_cast<double>(y))); }
inline float sin(float x) { return static_cast<float>(sin(static_cast<double>(x))); }
inline float cos(float x) { return static_cast<float>(cos(static_cast<double>(x))); }
inline float tan(float x) { return static_cast<float>(sin(static_cast<double>(x)) / cos(static_cast<double>(x))); }
inline float atan(float x) { return static_cast<float>(atan(static_cast<double>(x))); }
inline float atan2(float y, float x) { return static_cast<float>(atan2(static_cast<double>(y), static_cast<double>(x))); }
inline float hypot(float x, float y) { return static_cast<float>(hypot(static_cast<double>(x), static_cast<double>(y))); }
inline float hypot(float x, float y, float z) {
    return static_cast<float>(hypot(static_cast<double>(x), static_cast<double>(y), static_cast<double>(z)));
}

// (the audit's check: each function against a fixed list of inputs, one line each - ps2run --exact-math-table writes it on
// both machines, the two files must be equal byte for byte)
void write_table(const char *path);

}
