// The small state of a car on the wire (lan_state.hpp; lan_redesign/SMALL_STATE.md has the layout and what each dropped field was).
//
// CarState (0x410, Car +0x40; debuginfo/types.h, the same offsets in the release): what is sent, what is rebuilt, what is left alone.
//   sent     Position +0x20, the turn of BodyMatrix +0x50 (a quaternion), Velocity +0x30, AngularVelocity +0x90, a wheel x 4: WheelAngle +0x2C0,
//            WheelAngularVelocity +0x2B0, WheelSuspensionHeight +0x300, WheelTerrain +0x314, WheelSlip +0x334, WheelTractionUsage +0x354,
//            WheelBottomOutMagnitude +0x2F0, WheelTouchingGround +0x310; SteeringAngle +0x366, RPM +0x390, BoostFactor +0x3A0, CurrentGear
//            +0x388, Throttle +0x38C, BurnOutState +0x3A4, ClutchEngaged +0x398
//   rebuilt  BodyMatrix (row 3 is 0 0 0 1 in every state recorded: the place is Position, not the matrix), GeometryPosition +0x10 (Position -
//            CenterOfGravity x BodyMatrix: CarState::CalculateGeometryPosition, beta 001BE008 / release 001C0F40; CarTypeInfo +0x110), Angle +0x364
//            (bATan(BodyMatrix.v0.x, .y)), ForwardSpeed +0x380 (Velocity . v0), VelocityMagnitude +0x384, nWheelsTouchingGround +0x37C,
//            CrossedWheelTerrain +0x324 (TERRAIN_TYPE_ROAD, as the game's replay restores it), MatrixValid +0x400 = 0, WheelMatrix[4] +0xB0 and
//            BrakeMatrix[4] +0x1B0 (CarState::CalculateWheelMatrices, beta 001BDFB8 / release 001C0EF0: their only writer, whatever moves the car)
//   left     Acceleration +0x40, AngularAcceleration +0xA0, Odometer, DistanceTraveled (Car::FinishMovement writes them here every step),
//            WheelZForce +0x2D0, WheelRoadNoise +0x2E0, TractionUsage, SkidLeft / SkidRight, RedLineSyncRPM, DriverMode, BurnOutTime / Traction /
//            Allow (the owner's physics only), RelCoordMatrix (made again from MatrixValid 0)
#include "lan_state.hpp"

#include "game/game.hpp"
#include "modern_memory.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace native::lan_state {

namespace {
// (free in the port's reserve: lan_stream.cpp's block ends at +0x4A800, ghost.cpp's begins at +0x60000 - to be named in modern_memory.hpp)
constexpr std::uint32_t kCheckState = native::modern_memory::kReserve + 0x4C000u, kStateSize = 0x410u;
constexpr std::uint32_t kGeometry = 0x10u, kPosition = 0x20u, kVelocity = 0x30u, kBody = 0x50u, kAngular = 0x90u, kWheelMatrix = 0xB0u, kBrakeMatrix = 0x1B0u;
constexpr std::uint32_t kSpin = 0x2B0u, kWheelAngle = 0x2C0u, kBottomOut = 0x2F0u, kHeight = 0x300u, kTouching = 0x310u, kTerrain = 0x314u, kCrossed = 0x324u;
constexpr std::uint32_t kSlip = 0x334u, kTraction = 0x354u, kAngle = 0x364u, kSteering = 0x366u, kOnGround = 0x37Cu, kForward = 0x380u, kSpeed = 0x384u;
constexpr std::uint32_t kGear = 0x388u, kThrottle = 0x38Cu, kRPM = 0x390u, kClutch = 0x398u, kBoost = 0x3A0u, kBurnOut = 0x3A4u, kMatrixValid = 0x400u;
constexpr std::uint32_t kInfoCenterOfGravity = 0x110u;  // CarTypeInfo::CenterOfGravity (release 001C0F60: addiu a2,a2,272)
constexpr float kTurn = 10430.378f;  // a radian in bAngle units (65536 / 2 pi: the game's own factor in CalculateWheelMatrices, beta 00325920)
// the steps of the packed numbers
constexpr float kVelocityStep = 0.01f, kAngularStep = 0.001f, kSpinStep = 0.02f, kHeightStep = 0.002f, kTractionStep = 1.0f / 128.0f, kBottomStep = 1.0f / 32.0f;

float rdf(std::uint32_t at) {
    const std::uint32_t v = ps2::ld32(at);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
void wrf(std::uint32_t at, float f) {
    std::uint32_t v;
    std::memcpy(&v, &f, 4);
    ps2::st32(at, v);
}
// (as lan_stream.cpp's: a float in 16 bits)
std::uint16_t half_of(float f) {
    if (!(f == f)) f = 0.0f;
    f = std::clamp(f, -60000.0f, 60000.0f);
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const int e = static_cast<int>((x >> 23) & 0xFFu) - 127 + 15;
    std::uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) {
        if (e < -10) return static_cast<std::uint16_t>(sign);
        m = (m | 0x800000u) >> (1 - e);
        return static_cast<std::uint16_t>(sign | ((m + 0x1000u) >> 13));
    }
    if (e >= 31) return static_cast<std::uint16_t>(sign | 0x7BFFu);
    return static_cast<std::uint16_t>((sign | (static_cast<std::uint32_t>(e) << 10) | (m >> 13)) + ((m & 0x1000u) ? 1u : 0u));
}
float float_of(std::uint16_t h) {
    const std::uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    std::uint32_t x;
    if (e == 0) {
        if (m == 0) x = sign;
        else {
            int k = 0;
            std::uint32_t mm = m;
            while (!(mm & 0x400u)) mm <<= 1, ++k;
            x = sign | (static_cast<std::uint32_t>(127 - 15 + 1 - k) << 23) | ((mm & 0x3FFu) << 13);
        }
    } else x = sign | ((e + 127 - 15) << 23) | (m << 13);
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}
// a number in steps, kept inside the integer's range (a state that is not a number - a police car not in use has such velocities - is 0)
std::int16_t steps16(float f, float step) {
    if (!(f == f)) return 0;
    return static_cast<std::int16_t>(std::lround(std::clamp(f / step, -32767.0f, 32767.0f)));
}
std::uint8_t steps8(float f, float step) {
    if (!(f == f)) return 0;
    return static_cast<std::uint8_t>(std::lround(std::clamp(f / step, 0.0f, 255.0f)));
}
// the turn of a matrix whose rows are the car's axes (m[row][column]) as a quaternion x y z w, and back
void to_turn(const float (&m)[3][3], float (&q)[4]) {
    const float trace = m[0][0] + m[1][1] + m[2][2];
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q[3] = 0.25f * s, q[0] = (m[2][1] - m[1][2]) / s, q[1] = (m[0][2] - m[2][0]) / s, q[2] = (m[1][0] - m[0][1]) / s;
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        const float s = std::sqrt(std::max(1.0f + m[0][0] - m[1][1] - m[2][2], 1e-12f)) * 2.0f;
        q[3] = (m[2][1] - m[1][2]) / s, q[0] = 0.25f * s, q[1] = (m[0][1] + m[1][0]) / s, q[2] = (m[0][2] + m[2][0]) / s;
    } else if (m[1][1] > m[2][2]) {
        const float s = std::sqrt(std::max(1.0f + m[1][1] - m[0][0] - m[2][2], 1e-12f)) * 2.0f;
        q[3] = (m[0][2] - m[2][0]) / s, q[0] = (m[0][1] + m[1][0]) / s, q[1] = 0.25f * s, q[2] = (m[1][2] + m[2][1]) / s;
    } else {
        const float s = std::sqrt(std::max(1.0f + m[2][2] - m[0][0] - m[1][1], 1e-12f)) * 2.0f;
        q[3] = (m[1][0] - m[0][1]) / s, q[0] = (m[0][2] + m[2][0]) / s, q[1] = (m[1][2] + m[2][1]) / s, q[2] = 0.25f * s;
    }
}
void from_turn(const float (&q)[4], float (&m)[3][3]) {
    float x = q[0], y = q[1], z = q[2], w = q[3];
    const float n = std::sqrt(x * x + y * y + z * z + w * w);
    if (n > 1e-6f) x /= n, y /= n, z /= n, w /= n;
    else x = y = z = 0.0f, w = 1.0f;
    m[0][0] = 1.0f - 2.0f * (y * y + z * z), m[0][1] = 2.0f * (x * y - z * w), m[0][2] = 2.0f * (x * z + y * w);
    m[1][0] = 2.0f * (x * y + z * w), m[1][1] = 1.0f - 2.0f * (x * x + z * z), m[1][2] = 2.0f * (y * z - x * w);
    m[2][0] = 2.0f * (x * z - y * w), m[2][1] = 2.0f * (y * z + x * w), m[2][2] = 1.0f - 2.0f * (x * x + y * y);
}
template <typename T> void put(std::uint8_t *&q, T v) { std::memcpy(q, &v, sizeof v), q += sizeof v; }
template <typename T> T take(const std::uint8_t *&q) {
    T v;
    std::memcpy(&v, q, sizeof v), q += sizeof v;
    return v;
}
}  // namespace

// The record, 92 bytes (little-endian):
//    0  Position, 3 floats                                    56  WheelSlip[4], x and y as 16-bit floats
//   12  the body's turn: a quaternion, 4 x int16 / 32767      72  WheelTractionUsage[4], a byte, 1/128
//   20  Velocity, 3 x int16, 1 cm/s                           76  WheelBottomOutMagnitude[4], a byte, 1/32
//   26  AngularVelocity, 3 x int16, 0.001 rad/s               80  SteeringAngle (a bAngle)
//   32  WheelAngle[4], a bAngle each (within one turn)        82  RPM, uint16
//   40  WheelAngularVelocity[4], int16, 0.02 rad/s            84  BoostFactor, a 16-bit float
//   48  WheelSuspensionHeight[4], int8, 2 mm                  86  CurrentGear (int8), Throttle (a byte, 1/255), BurnOutState (a byte)
//   52  WheelTerrain[4], a byte                               89  bits 0 .. 3 WheelTouchingGround, bit 4 ClutchEngaged
//                                                             90  two bytes for the sender (0)
int pack_small(std::uint32_t state, std::uint8_t *out) {
    std::uint8_t *q = out;
    for (std::uint32_t k = 0; k < 3u; ++k) put<std::uint32_t>(q, ps2::ld32(state + kPosition + 4u * k));
    float m[3][3], turn[4];
    for (std::uint32_t r = 0; r < 3u; ++r)
        for (std::uint32_t k = 0; k < 3u; ++k) m[r][k] = rdf(state + kBody + 16u * r + 4u * k);
    to_turn(m, turn);
    for (const float t : turn) put<std::int16_t>(q, steps16(t, 1.0f / 32767.0f));
    for (std::uint32_t k = 0; k < 3u; ++k) put<std::int16_t>(q, steps16(rdf(state + kVelocity + 4u * k), kVelocityStep));
    for (std::uint32_t k = 0; k < 3u; ++k) put<std::int16_t>(q, steps16(rdf(state + kAngular + 4u * k), kAngularStep));
    for (std::uint32_t i = 0; i < 4u; ++i) {
        // (the game's own way to an angle: (bAngle)(int)(WheelAngle x 10430.378); kept inside a turn before the cast)
        const float a = rdf(state + kWheelAngle + 4u * i);
        put<std::uint16_t>(q, a == a ? static_cast<std::uint16_t>(static_cast<std::int32_t>(std::fmod(a, 6.2831853f) * kTurn) & 0xFFFF) : std::uint16_t{0});
    }
    for (std::uint32_t i = 0; i < 4u; ++i) put<std::int16_t>(q, steps16(rdf(state + kSpin + 4u * i), kSpinStep));
    for (std::uint32_t i = 0; i < 4u; ++i) {
        const float h = rdf(state + kHeight + 4u * i);
        put<std::int8_t>(q, h == h ? static_cast<std::int8_t>(std::lround(std::clamp(h / kHeightStep, -127.0f, 127.0f))) : std::int8_t{0});
    }
    for (std::uint32_t i = 0; i < 4u; ++i) put<std::uint8_t>(q, static_cast<std::uint8_t>(std::min(ps2::ld32(state + kTerrain + 4u * i), 255u)));
    for (std::uint32_t i = 0; i < 8u; ++i) put<std::uint16_t>(q, half_of(rdf(state + kSlip + 4u * i)));
    for (std::uint32_t i = 0; i < 4u; ++i) put<std::uint8_t>(q, steps8(rdf(state + kTraction + 4u * i), kTractionStep));
    for (std::uint32_t i = 0; i < 4u; ++i) put<std::uint8_t>(q, steps8(rdf(state + kBottomOut + 4u * i), kBottomStep));
    put<std::uint16_t>(q, static_cast<std::uint16_t>(ps2::ld32(state + kAngle) >> 16));  // (SteeringAngle: the word's upper half)
    const float rpm = rdf(state + kRPM);
    put<std::uint16_t>(q, rpm == rpm ? static_cast<std::uint16_t>(std::lround(std::clamp(rpm, 0.0f, 65535.0f))) : std::uint16_t{0});
    put<std::uint16_t>(q, half_of(rdf(state + kBoost)));
    put<std::int8_t>(q, static_cast<std::int8_t>(std::clamp(static_cast<std::int32_t>(ps2::ld32(state + kGear)), -128, 127)));
    put<std::uint8_t>(q, steps8(rdf(state + kThrottle), 1.0f / 255.0f));
    put<std::uint8_t>(q, static_cast<std::uint8_t>(std::min(ps2::ld32(state + kBurnOut), 255u)));
    std::uint8_t bits = 0;
    for (std::uint32_t i = 0; i < 4u; ++i) bits |= static_cast<std::uint8_t>(ps2::ld8(state + kTouching + i) ? 1u << i : 0u);
    if (ps2::ld32(state + kClutch)) bits |= 0x10u;
    put<std::uint8_t>(q, bits);
    put<std::uint8_t>(q, 0), put<std::uint8_t>(q, 0);
    return static_cast<int>(q - out);
}

bool unpack_small(ps2::Cpu &c, [[maybe_unused]] std::uint32_t car, std::uint32_t state, const std::uint8_t *in, int bytes) {
    if (bytes != kSmall) return false;
    const std::uint8_t *q = in;
    float position[3], velocity[3], turn[4], m[3][3];
    for (std::uint32_t k = 0; k < 3u; ++k) {
        const std::uint32_t v = take<std::uint32_t>(q);
        ps2::st32(state + kPosition + 4u * k, v);
        std::memcpy(&position[k], &v, 4);
    }
    for (float &t : turn) t = static_cast<float>(take<std::int16_t>(q)) / 32767.0f;
    from_turn(turn, m);
    for (std::uint32_t r = 0; r < 3u; ++r) {
        for (std::uint32_t k = 0; k < 3u; ++k) wrf(state + kBody + 16u * r + 4u * k, m[r][k]);
        ps2::st32(state + kBody + 16u * r + 0xCu, 0u);
    }
    ps2::st32(state + kBody + 0x30u, 0u), ps2::st32(state + kBody + 0x34u, 0u), ps2::st32(state + kBody + 0x38u, 0u), ps2::st32(state + kBody + 0x3Cu, 0x3F800000u);
    for (std::uint32_t k = 0; k < 3u; ++k) wrf(state + kVelocity + 4u * k, velocity[k] = static_cast<float>(take<std::int16_t>(q)) * kVelocityStep);
    for (std::uint32_t k = 0; k < 3u; ++k) wrf(state + kAngular + 4u * k, static_cast<float>(take<std::int16_t>(q)) * kAngularStep);
    for (std::uint32_t i = 0; i < 4u; ++i) wrf(state + kWheelAngle + 4u * i, static_cast<float>(take<std::uint16_t>(q)) / kTurn);
    for (std::uint32_t i = 0; i < 4u; ++i) wrf(state + kSpin + 4u * i, static_cast<float>(take<std::int16_t>(q)) * kSpinStep);
    for (std::uint32_t i = 0; i < 4u; ++i) wrf(state + kHeight + 4u * i, static_cast<float>(take<std::int8_t>(q)) * kHeightStep);
    for (std::uint32_t i = 0; i < 4u; ++i) {
        ps2::st32(state + kTerrain + 4u * i, take<std::uint8_t>(q));
        ps2::st32(state + kCrossed + 4u * i, 1u);  // (TERRAIN_TYPE_ROAD: what CarState::DoSnapshot leaves after a restore)
    }
    for (std::uint32_t i = 0; i < 8u; ++i) wrf(state + kSlip + 4u * i, float_of(take<std::uint16_t>(q)));
    for (std::uint32_t i = 0; i < 4u; ++i) wrf(state + kTraction + 4u * i, static_cast<float>(take<std::uint8_t>(q)) * kTractionStep);
    for (std::uint32_t i = 0; i < 4u; ++i) wrf(state + kBottomOut + 4u * i, static_cast<float>(take<std::uint8_t>(q)) * kBottomStep);
    ps2::st16(state + kSteering, take<std::uint16_t>(q));
    wrf(state + kRPM, static_cast<float>(take<std::uint16_t>(q)));
    wrf(state + kBoost, float_of(take<std::uint16_t>(q)));
    ps2::st32(state + kGear, static_cast<std::uint32_t>(static_cast<std::int32_t>(take<std::int8_t>(q))));
    wrf(state + kThrottle, static_cast<float>(take<std::uint8_t>(q)) / 255.0f);
    ps2::st32(state + kBurnOut, take<std::uint8_t>(q));
    const std::uint8_t bits = take<std::uint8_t>(q);
    std::uint32_t touching = 0;
    for (std::uint32_t i = 0; i < 4u; ++i) ps2::st8(state + kTouching + i, bits >> i & 1u), touching += bits >> i & 1u;
    ps2::st32(state + kClutch, bits >> 4 & 1u);
    // the rest, in the order of PhysicsCar::UpdateCar (and of the replay's restore): the body's place for the picture, the heading, the speeds,
    // the wheels on the ground, the wheels' and brakes' matrices
    if (const std::uint32_t info = ps2::ld32(state)) {
        const float cg[3] = {rdf(info + kInfoCenterOfGravity), rdf(info + kInfoCenterOfGravity + 4u), rdf(info + kInfoCenterOfGravity + 8u)};
        for (std::uint32_t k = 0; k < 3u; ++k) wrf(state + kGeometry + 4u * k, position[k] - (cg[0] * m[0][k] + cg[1] * m[1][k] + cg[2] * m[2][k]));
    }
    ps2::st16(state + kAngle, static_cast<std::uint16_t>(static_cast<std::int32_t>(std::lround(std::atan2(m[0][1], m[0][0]) * kTurn)) & 0xFFFF));
    const float forward = velocity[0] * m[0][0] + velocity[1] * m[0][1] + velocity[2] * m[0][2];
    wrf(state + kForward, forward);
    wrf(state + kSpeed, std::sqrt(velocity[0] * velocity[0] + velocity[1] * velocity[1] + velocity[2] * velocity[2]));
    ps2::st32(state + kOnGround, touching);
    ps2::st32(state + kMatrixValid, 0u);
    if (ps2::ld32(state)) {  // (CalculateWheelMatrices reads pCarInfo->Wheels)
        const ps2::Cpu saved = c;
        {
            ps2::NoUnwind hold;
            c.r[29].sd[0] = static_cast<std::int32_t>((saved.r[29].w[0] - 0x1000u) & ~15u);
            c.r[4].sd[0] = static_cast<std::int32_t>(state);
            ps2::call(c, game::CarState_CalculateWheelMatrices, 32);
        }
        c = saved;
    }
    return true;
}

void self_check(ps2::Cpu &c, std::uint32_t car) {
    static const bool on = [] { const char *e = std::getenv("NFS_LAN_SMALL_CHECK"); return e && *e == '1'; }();
    if (!on || !car) return;
    struct Worst {
        std::uint32_t car = 0, calls = 0;
        double place = 0, geometry = 0, turn = 0, velocity = 0, angular = 0;           // cm, cm, degrees, cm/s, rad/s
        double wheel_place = 0, wheel_turn = 0, brake_place = 0, brake_turn = 0;        // cm, degrees
        double heading = 0, forward = 0, speed = 0, on_ground = 0;                      // bAngle units, m/s, m/s, wheels
        double spin = 0, height = 0, slip = 0, traction = 0, bottom = 0, rpm = 0, throttle = 0, boost = 0, other = 0;
        double top_slip = 0, top_traction = 0, top_bottom = 0, top_boost = 0, top_height = 0, top_spin = 0;  // the largest values met (the packing's ranges)
    };
    static Worst table[40];
    Worst *w = nullptr;
    for (Worst &t : table)
        if (t.car == car || !t.car) {
            w = &t;
            break;
        }
    if (!w) return;
    w->car = car;
    const std::uint32_t real = car + 0x40u, copy = kCheckState;
    for (std::uint32_t b = 0; b < kStateSize; b += 4u) ps2::st32(copy + b, ps2::ld32(real + b));
    std::uint8_t record[kSmall];
    if (pack_small(real, record) != kSmall || !unpack_small(c, car, copy, record, kSmall)) return;
    const auto up = [](double &worst, double v) { if (v == v && v > worst) worst = v; };
    const auto apart = [&](std::uint32_t at, std::uint32_t n) {  // the largest difference of n floats
        double d = 0;
        for (std::uint32_t k = 0; k < n; ++k) d = std::max(d, static_cast<double>(std::fabs(rdf(real + at + 4u * k) - rdf(copy + at + 4u * k))));
        return d;
    };
    const auto top = [&](std::uint32_t at, std::uint32_t n) {
        double d = 0;
        for (std::uint32_t k = 0; k < n; ++k) d = std::max(d, static_cast<double>(std::fabs(rdf(real + at + 4u * k))));
        return d;
    };
    // the angle between the same axis of two matrices (their rows), the largest of the three, degrees; their places apart (row 3), cm
    const auto turned = [&](std::uint32_t at) {
        double worst = 0;
        for (std::uint32_t r = 0; r < 3u; ++r) {
            double dot = 0, la = 0, lb = 0;
            for (std::uint32_t k = 0; k < 3u; ++k) {
                const double a = rdf(real + at + 16u * r + 4u * k), b = rdf(copy + at + 16u * r + 4u * k);
                dot += a * b, la += a * a, lb += b * b;
            }
            if (la > 0 && lb > 0) worst = std::max(worst, std::acos(std::clamp(dot / std::sqrt(la * lb), -1.0, 1.0)) * 57.29578);
        }
        return worst;
    };
    up(w->place, apart(kPosition, 3) * 100.0), up(w->geometry, apart(kGeometry, 3) * 100.0), up(w->turn, turned(kBody));
    up(w->velocity, apart(kVelocity, 3) * 100.0), up(w->angular, apart(kAngular, 3));
    for (std::uint32_t i = 0; i < 4u; ++i) {
        up(w->wheel_place, apart(kWheelMatrix + 0x40u * i + 0x30u, 3) * 100.0), up(w->wheel_turn, turned(kWheelMatrix + 0x40u * i));
        up(w->brake_place, apart(kBrakeMatrix + 0x40u * i + 0x30u, 3) * 100.0), up(w->brake_turn, turned(kBrakeMatrix + 0x40u * i));
    }
    up(w->heading, std::abs(static_cast<std::int16_t>(static_cast<std::uint16_t>(ps2::ld32(real + kAngle)) - static_cast<std::uint16_t>(ps2::ld32(copy + kAngle)))));
    up(w->forward, apart(kForward, 1)), up(w->speed, apart(kSpeed, 1));
    up(w->on_ground, std::abs(static_cast<double>(static_cast<std::int32_t>(ps2::ld32(real + kOnGround))) - static_cast<double>(static_cast<std::int32_t>(ps2::ld32(copy + kOnGround)))));
    up(w->spin, apart(kSpin, 4)), up(w->height, apart(kHeight, 4) * 1000.0), up(w->slip, apart(kSlip, 8)), up(w->traction, apart(kTraction, 4));
    up(w->bottom, apart(kBottomOut, 4)), up(w->rpm, apart(kRPM, 1)), up(w->throttle, apart(kThrottle, 1)), up(w->boost, apart(kBoost, 1));
    // (what must come back as it was: the gear, the terrain, the touching bits, the clutch, the steering, the burn-out state)
    double other = ps2::ld32(real + kGear) != ps2::ld32(copy + kGear) || ps2::ld32(real + kTouching) != ps2::ld32(copy + kTouching) ||
                           (ps2::ld32(real + kAngle) >> 16) != (ps2::ld32(copy + kAngle) >> 16) || ps2::ld32(real + kBurnOut) != ps2::ld32(copy + kBurnOut) ||
                           (ps2::ld32(real + kClutch) != 0u) != (ps2::ld32(copy + kClutch) != 0u) ? 1.0 : 0.0;
    for (std::uint32_t i = 0; i < 4u; ++i) other += ps2::ld32(real + kTerrain + 4u * i) != ps2::ld32(copy + kTerrain + 4u * i) ? 1.0 : 0.0;
    w->other += other;
    up(w->top_slip, top(kSlip, 8)), up(w->top_traction, top(kTraction, 4)), up(w->top_bottom, top(kBottomOut, 4)), up(w->top_boost, top(kBoost, 1));
    up(w->top_height, top(kHeight, 4) * 1000.0), up(w->top_spin, top(kSpin, 4));
    if (++w->calls % 600u) return;
    std::fprintf(stderr, "[small] car %08X, %u states of %d bytes, the largest differences after the rebuild:\n"
                         "[small]   body: place %.3f cm, picture's place %.3f cm, turn %.4f degrees, velocity %.2f cm/s, turn rate %.4f rad/s\n"
                         "[small]   wheels: place %.3f cm, turn %.3f degrees; brakes: place %.3f cm, turn %.3f degrees\n"
                         "[small]   worked out here: heading %.0f units (of 65536 a turn), forward speed %.3f m/s, speed %.3f m/s, wheels on the ground %.0f\n"
                         "[small]   wheel spin %.3f rad/s (largest met %.0f; the room 655), suspension %.2f mm (largest %.0f; room 254), slip %.4f (largest %.1f), "
                         "traction %.4f (largest %.2f; room 1.99), bottom-out %.4f (largest %.2f; room 7.97)\n"
                         "[small]   rpm %.2f, throttle %.4f, boost %.4f (largest %.2f); gear / terrain / touching / clutch / steering / burn-out not as sent: %.0f times\n",
                 car, w->calls, kSmall, w->place, w->geometry, w->turn, w->velocity, w->angular, w->wheel_place, w->wheel_turn, w->brake_place, w->brake_turn,
                 w->heading, w->forward, w->speed, w->on_ground, w->spin, w->top_spin, w->height, w->top_height, w->slip, w->top_slip, w->traction, w->top_traction,
                 w->bottom, w->top_bottom, w->rpm, w->throttle, w->boost, w->top_boost, w->other);
    const std::uint32_t kept_car = w->car, kept_calls = w->calls;
    *w = Worst{};
    w->car = kept_car, w->calls = kept_calls;
}

}  // namespace native::lan_state
