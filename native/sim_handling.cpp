// Debug handling's simulation features (the lead 2026-11-24: "implement the other features in that list";
// HANDLING_FUNCTIONS.md section 16). Each acts only in Modern mode with Debug handling on and its sim.<name> line in the
// tuning file (modern_mode.cpp); otherwise every hook here lets the game's code run untouched (Original exact). They act
// on every car on PhysicsCar in the race (with sim_corvette.txt's nDefaultMovementMode line: the AI racers too).
// - sim.downforce = <m/s>: Aerodynamics::ResolveForces (0x001AB3F0; release 0x001ADD70, same code) makes the downforce
//   speed x AeroInfo.Front / RearDownforce (linear). The wrapper hands it the coefficients x (speed / the given speed) for
//   this one call, so the force grows with speed^2 and equals the game's at that speed; the game's code does the rest.
// - sim.tyre = 1: Wheel::GetLateralForce (0x001A2500; release 0x001A4D28, same code) is the gripping tyre's cornering
//   force from the load-sensitivity tables, held at its 12 deg end (and the slide test never fires: HANDLING_FUNCTIONS.md
//   section 3). Here: Pacejka's F = load x mu_static x ForceScale x sin(C atan(B a - E (B a - atan(B a)))), B 12 x
//   (12 / MaxSlipAngle), C 1.35, E 0 (1.65 until 2026-11-25: 83 % at 18 deg, where a pad's full lock put the fronts:
//   the lead's mid-corner understeer; 1.35 keeps ~97 % there, a street tyre's broad peak): the peak at ~9 deg, the start as steep as the game's tables (0.32 of the limit
//   per degree; B 8 was 30 % softer and peaked at 10 deg: the lead's understeer, 2026-11-25) (mu x load, the friction circle's own limit), 85 % at 20 deg, 76 %
//   at 30 deg (the game's static / dynamic friction ratio is 0.79). The friction circle (FinalizeGroundForce) still caps
//   drive and cornering together.
// - sim.centre = <gain>: DriveTrain::ApplyClutchTorque (0x00189870; release 0x0018B6C8, same code) splits the torque by
//   DriveTrainInfo.TorqueSplit, fixed (no centre differential). For the 4WD cars (split between 0.001 and 0.999) the
//   wrapper hands it split + gain x (front - rear) / (|front| + |rear| + 1), the axles' mean wheel spins, clamped 0.1..0.9
//   for this call: a viscous coupling sending torque to the slower axle.
// - sim.brake_fade = <strength> (1: up to 60 % lost, 0.5: 30 %, 1.5: 90 %): Wheel::GuessGroundForce (0x001A2108; release 0x001A4930, its body changed but not what this needs)
//   reads the global BrakingTorque (4) there and in its CheckForBrakeLock. Each wheel gets a brake temperature (game units):
//   + braking power (BrakingTorque x the wheel's Brake x ControlInfo.Brake x |spin|) x dt, - temperature x (0.005 + 0.0005
//   x speed) x dt (cooling, faster with air flow: a time constant of ~40 s at 40 m/s, 200 s standing); the brake keeps
//   1 - 0.6 x clamp((T - 1200) / 1800, 0, 1) of its torque, set for the call. Measured (the Corvette, the dyno): a full
//   stop from 58 m/s (130 mph) puts ~900 into a front brake; such stops every 25 s fade after the third. The handbrake
//   (EBrakingTorque) does not fade. Retuned after the lead's drive (2026-11-25: "I feel the brake fade but not much"):
//   up to 60 % from 1200. dt = the frame (WorldTimeElapsed) / PhysicsCar's substeps. NFS_SIM_LOG=1: the player's hottest
//   brake once a second.
// - sim.abs = 1 (in the same wrapper): each wheel's brake torque capped at 0.97 of what CheckForBrakeLock locks at
//   ((mu_dyn x ZForce x Radius + |spin| x 0.1) / 1.2): an on / off brake button brakes at the tyre's limit instead of
//   locking (a real C5 has ABS), and a fading brake shows as a longer stop.
// - sim.tc = 1: traction control by the throttle (DriveTrain::ComputeAuxiliaries 0x00189648, release 0x0018B4A0, same
//   code; each sub-step, before the engine reads the throttle). The engine's Throttle x a cut: the cut falls (25 / s) to
//   clamp(1 - (slip - allowed) / allowed, 0, 1), slip = the fastest driven wheel's |spin| x radius - |ForwardSpeed|,
//   allowed = 70 % of the tyre's slide threshold (sim.slip), and comes back at 4 / s. Cutting the clutch torque instead (the first
//   try) cannot work: ComputeAuxiliaries ties the drive wheels to the engine while the throttle is over 0.2 and they
//   slip (SetDifferentialAngularVelocity), so only a throttle under 0.2 frees them.

#include "sim_handling.hpp"
#include "exact_math.hpp"
#include "modern_mode.hpp"
#include "players.hpp"

#include "game/game.hpp"
#include "guest_types.hpp"

#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/native.hpp"
#include "ps2/rt_stats.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace native::sim_handling {

namespace {

float ldf(std::uint32_t at) { return std::bit_cast<float>(ps2::ld32(at)); }
void stf(std::uint32_t at, float v) { ps2::st32(at, std::bit_cast<std::uint32_t>(v)); }
float freg(const ps2::Cpu &c, int n) { float v; std::memcpy(&v, &c.f[n], 4); return v; }
void set_f0(ps2::Cpu &c, float v) { std::memcpy(&c.f[0], &v, 4); }

// the game's own function, called from its own entry's hook (the guard lets the translated code run)
void call_game(ps2::Cpu &c, std::uint32_t entry, bool &guard) {
    const ps2::Reg128 ra = c.r[31];
    {
        ps2::NoUnwind hold;
        guard = true;
        ps2::call(c, entry, 32);
        guard = false;
    }
    c.r[31] = ra;
}

void tell(const char *what) {
    std::fprintf(stderr, "[sim] %s\n", what);
}

// Aerodynamics: AeroInfo *AI +0 (Drag +0, FrontDownforce +4, RearDownforce +8), RigidBody *pBody +4 (Velocity +0x90),
// Boost +8 (the same in both builds)
std::unordered_map<std::uint32_t, float> g_last_slip;  // (NFS_SIM_LOG=2) each wheel's last cornering slip angle, rad
bool g_in_aero = false;
bool resolve_forces(ps2::Cpu &c) {
    if (g_in_aero) return false;
    const float ref = native::modern_mode::sim_value("downforce");
    if (ref <= 0.0f) return false;
    const std::uint32_t self = c.r[4].w[0], info = ps2::ld32(self), body = ps2::ld32(self + 4u);
    if (!info || !body) return false;
    const float vx = ldf(body + 0x90u), vy = ldf(body + 0x94u), vz = ldf(body + 0x98u), boost = ldf(self + 8u);
    const float speed = std::sqrt(vx * vx + vy * vy + vz * vz) / (boost > 0.0f ? boost : 1.0f);
    const float k = std::min(speed / ref, 6.0f);
    const float front = ldf(info + 4u), rear = ldf(info + 8u);
    stf(info + 4u, front * k), stf(info + 8u, rear * k);
    call_game(c, game::Aerodynamics_ResolveForces, g_in_aero);
    stf(info + 4u, front), stf(info + 8u, rear);  // (AeroInfo is the car type's, shared: back before anyone else reads it)
    static bool told = false;
    if (!told) told = true, tell("downforce ~ speed^2 (Debug handling, sim.downforce)");
    return true;
}

// Aerodynamics::GetDownforceAtSpeed(this, speed $f12) = (int)max(speed, 0) x (AeroInfo Front + Rear): PhysicsCar::Calibrate
// adds it x Aero.AutoBalanceDownforce to the springs' rest loads every frame (a preload for the downforce the car will
// feel). With sim.downforce the car feels only k = min(speed / ref, 6) of the game's (resolve_forces above), so the same
// k here: without it the springs pushed up for ~15 kN that was never there at 100 mph, the car rode at full extension
// with its tyres unloaded (the lead 2026-11-25: "why the hell is the ride height different", "so twitchy ... it wants
// to tip over")
bool downforce_at_speed(ps2::Cpu &c) {
    const float ref = native::modern_mode::sim_value("downforce");
    if (ref <= 0.0f) return false;
    const std::uint32_t info = ps2::ld32(c.r[4].w[0]);
    if (!info) return false;
    const float speed = freg(c, 12), whole = static_cast<float>(speed >= 0.0f ? static_cast<int>(speed) : 0);
    set_f0(c, whole * (ldf(info + 4u) + ldf(info + 8u)) * std::min(std::max(speed, 0.0f) / ref, 6.0f));
    return true;
}

// Wheel: TireInfo *TI +0x10 (MaxSlipAngle +0, ForceScale +8, StaticFrictionCoefficient +0xC); (load $f12, slip_angle $f13
// in radians, >= 0: GuessGroundForce passes |angle|) -> the force's size in $f0
float g_exit_grip = 1.0f;             // the exit grip boost: the cornering force's factor for the player's wheels (exit_drive)
std::uint32_t g_exit_wheels[4] = {};  // the player's wheels (PhysicsCar pWheel[4])
bool g_in_lateral = false;
bool lateral_force(ps2::Cpu &c) {
    if (g_in_lateral) return false;
    const std::uint32_t self = c.r[4].w[0];
    const bool player = g_exit_grip != 1.0f && std::find(std::begin(g_exit_wheels), std::end(g_exit_wheels), self) != std::end(g_exit_wheels);
    const float exit = player ? g_exit_grip : 1.0f;  // (the exit grip boost: exit_drive below)
    if (native::modern_mode::sim_value("tyre") == 0.0f) {
        // the game's own tyre tables with load sensitivity alone (sim.load without sim.tyre; the lead 2026-11-25: Extreme's
        // tyre feels right, the car should rotate on the brakes): the table's force x the same factor as below
        const float k = native::modern_mode::sim_value("load");
        if (k <= 0.0f && exit == 1.0f) return false;
        const float load = freg(c, 12);
        call_game(c, game::Wheel_GetLateralForce, g_in_lateral);
        set_f0(c, freg(c, 0) * exit * (k > 0.0f ? std::clamp(1.0f - k * (load / 3.6f - 1.0f), 0.75f, 1.15f) : 1.0f));
        return true;
    }
    const std::uint32_t ti = ps2::ld32(c.r[4].w[0] + 0x10u);
    if (!ti) return false;
    const float load = freg(c, 12), slip = std::fabs(freg(c, 13));
    const float max_slip = ldf(ti), scale = ldf(ti + 8u), mu = ldf(ti + 0xCu);
    const float B = 12.0f * (max_slip > 0.1f ? 12.0f / max_slip : 1.0f), C = 1.35f, E = 0.0f;
    const float x = B * slip;
    g_last_slip[c.r[4].w[0]] = slip;
    // sim.load = k: a real tyre's grip coefficient falls with its load: mu x (1 - k x (load / 3.6 - 1)), 0.75..1.15, 3.6 kN
    // = a 1.47 t car's wheel at rest (the game's TireInfo.MaxLoad is 1 for every car: no use as a reference)
    const float k = native::modern_mode::sim_value("load");
    const float sens = k > 0.0f ? std::clamp(1.0f - k * (load / 3.6f - 1.0f), 0.75f, 1.15f) : 1.0f;
    set_f0(c, load * mu * sens * exit * scale * native::exact::sin(C * native::exact::atan(x - E * (x - native::exact::atan(x)))));
    static bool told = false;
    if (!told) told = true, tell("Pacejka cornering force (Debug handling, sim.tyre)");
    return true;
}

// YawFrictionBoost (the slide catcher; HANDLING.md section 2, HANDLING_FUNCTIONS 16.8): 1 + |grade| + the yaw bonus, the
// rears' grip factor, grade = the body's R.v0.z (the nose's slope: + uphill, - downhill; its argument float &grade, $a1).
// The |grade| term gives the rears +10 % grip on a 10 % slope either way, outweighing the ~2 % load the real transfer
// takes off them downhill (the lead 2026-11-25: "a downhill race is more prone to braking oversteer"). sim.slope_grip /
// sim.slope_grip_up: the part of that term kept downhill / uphill (0 none, 1 the game's; absent: the game's)
bool g_in_yaw_boost = false;
bool yaw_friction_boost(ps2::Cpu &c) {
    if (g_in_yaw_boost) return false;
    const float down = native::modern_mode::sim_value_or("slope_grip", 1.0f), up = native::modern_mode::sim_value_or("slope_grip_up", 1.0f);
    if (!native::modern_mode::debug_handling() || (down == 1.0f && up == 1.0f)) return false;
    const std::uint32_t at = c.r[5].w[0];
    const float grade = ldf(at);
    call_game(c, game::YawFrictionBoost, g_in_yaw_boost);
    const float keep = grade > 0.0f ? up : down;
    set_f0(c, freg(c, 0) - std::fabs(grade) * (1.0f - keep));
    static bool told = false;
    if (!told) told = true, tell("slope grip of the rears (Debug handling, sim.slope_grip)");
    return true;
}

// RealDriver::DoSteering (the player's steering, HANDLING_FUNCTIONS section 8) reads where the wheels are back from
// Steering (+0x210) as SteeringCurveTable^-1(|angle| / range) but wrote it as curve(p) x range x Control.Steering
// (CarTypeInfo +0x300): with Control.Steering 1.25 (the Murcielago, M5, Holden, the Lambo cop - and the Nismos, the
// Murcielago's handling) near the speed's full lock the read-back is ~1 (clamped) every frame, the step back (0.173)
// never gets out: the wheels stay at the lock whatever the stick, ~155-190 mph (the lead 2026-11-26: "the steering ...
// just keeps going left, even if i steer to right, if i let go of the throttle only then does it let me steer"; measured
// in the lead's drive: +-4.1 deg for 0.35-0.95 s at 73-80 m/s, eight times). The angle is divided by Control.Steering
// for the game's read, so it reads its own position. Modern mode: the add-on cars (types 64 up) always; the game's own cars
// in Debug handling (Original: the game's own, bug and all)
bool g_in_steering = false;
bool do_steering(ps2::Cpu &c) {
    static const bool off = [] { const char *e = std::getenv("NFS_NO_STEER_FIX"); return e && *e == '1'; }();  // (tests: the game's)
    if (g_in_steering || off || !native::modern_mode::on()) return false;
    const std::uint32_t self = c.r[4].w[0], car = ps2::ld32(self + 0x230u), cti = car ? ps2::ld32(car + 0xCu) : 0u;
    const std::uint32_t array = ps2::ld32(game::CarTypeInfoArray);
    if (!cti || !array) return false;
    const bool added = cti >= array + 64u * 0x560u;
    if (!added && !native::modern_mode::debug_handling()) return false;
    const float k = ldf(cti + 0x300u);
    if (!(k > 0.0f) || k == 1.0f) return false;
    const std::uint16_t raw = ps2::ld16(self + 0x210u);
    const float deg = static_cast<float>(static_cast<std::int16_t>(raw)) * 360.0f / 65536.0f;
    ps2::st16(self + 0x210u, static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(deg / k * 65536.0f / 360.0f))));
    call_game(c, game::RealDriver_DoSteering, g_in_steering);  // (it writes Steering anew from the corrected position)
    static bool told = false;
    if (!told) told = true, tell("steering read-back without Control.Steering (the lock at speed fixed)");
    return true;
}

// DriveTrain: DriveTrainInfo *DTI +0x10 (FinalDrive[2] +8, TorqueSplit +0x10), Wheel *pDriveWheel[4] +0x18 (Wheel
// State.w +0x20); the same offsets in both builds (RELEASE_STRUCTS.md: only +0x4C on moved)
bool g_in_clutch = false;
bool apply_clutch_torque(ps2::Cpu &c) {
    if (g_in_clutch) return false;
    const float gain = native::modern_mode::sim_value("centre");
    if (gain <= 0.0f) return false;
    const std::uint32_t self = c.r[4].w[0], dti = ps2::ld32(self + 0x10u);
    if (!dti) return false;
    const float split = ldf(dti + 0x10u);
    if (!(split > 0.001f && split < 0.999f)) return false;
    float w[4];
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::uint32_t wheel = ps2::ld32(self + 0x18u + 4u * i);
        if (!wheel) return false;
        w[i] = ldf(wheel + 0x20u);
    }
    float now = split;
    {
        // the axles' wheel speeds, not their shafts': the game's final drives differ front / rear on its 4WD cars (they
        // carry part of the split: Murcielago 3.47 / 3.09), so equal wheel speeds would read as a slipping front
        const float front = 0.5f * (w[0] + w[1]), rear = 0.5f * (w[2] + w[3]);
        now = std::clamp(split + gain * (front - rear) / (std::fabs(front) + std::fabs(rear) + 1.0f), 0.1f, 0.9f);
    }
    if (now == split) return false;
    stf(dti + 0x10u, now);
    call_game(c, game::DriveTrain_ApplyClutchTorque, g_in_clutch);
    stf(dti + 0x10u, split);
    static bool told = false;
    if (!told) told = true, tell("4WD centre coupling (Debug handling, sim.centre)");
    return true;
}

// Traction control by the throttle (DriveTrain::ComputeAuxiliaries, each sub-step, before the engine's torque is read):
// DriveTrain: Engine *pEngine +0x14 (Throttle +0x44), Wheel *pDriveWheel[4] +0x18, CarState *pCarState +0x28; Wheel:
// WheelInfo *WI +0xC (Radius +0xC), State.w +0x20; DriveTrainInfo TorqueSplit +0x10 (the rear's share)
bool g_in_aux = false;
struct Traction { float asked = -1.0f, given = -1.0f, cut = 1.0f; };
std::unordered_map<std::uint32_t, Traction> g_traction;
bool compute_auxiliaries(ps2::Cpu &c) {
    if (g_in_aux || native::modern_mode::sim_value("tc") == 0.0f) return false;
    const std::uint32_t self = c.r[4].w[0], eng = ps2::ld32(self + 0x14u), cs = ps2::ld32(self + 0x28u), dti = ps2::ld32(self + 0x10u);
    if (!eng || !cs || !dti) return false;
    const float frame = ldf(game::WorldTimeElapsed), step = ldf(game::MaximumTimeStep);
    if (!(frame > 0.0f) || !(step > 0.0f)) return false;
    const float dt = frame / (std::floor(frame / step) + 1.0f), split = ldf(dti + 0x10u);
    Traction &t = g_traction[eng];
    const float now = ldf(eng + 0x44u);
    if (now != t.given) t.asked = now;  // the driver set a new throttle since our last write
    // allowed: 70 % of where the tyre starts sliding (sim.slip's threshold, the game's 0.5 m/s without it): a spinning
    // tyre past it slides on dynamic friction along its slip and loses its side grip (2026-11-25: allowed 2.5 m/s against
    // a 0.5 m/s slide made the car "on ice from 0-20" mph)
    const float ratio = native::modern_mode::sim_value("slip"), speed = std::fabs(ldf(cs + 0x380u));  // (CarState::ForwardSpeed)
    const float allowed = 0.7f * (ratio > 0.0f ? std::max({ldf(game::MaxStaticSlip), 1.0f, ratio * speed}) : ldf(game::MaxStaticSlip));
    float slip = 0.0f;
    for (std::uint32_t i = 0; i < 4; ++i) {
        const std::uint32_t wheel = ps2::ld32(self + 0x18u + 4u * i), wi = wheel ? ps2::ld32(wheel + 0xCu) : 0u;
        if (wi && (i >= 2 ? split : 1.0f - split) > 0.001f) slip = std::max(slip, std::fabs(ldf(wheel + 0x20u)) * ldf(wi + 0xCu) - speed);
    }
    // the cut falls fast while the driven wheels spin past the allowed slip, and comes back at 2 / s
    const float target = std::clamp(1.0f - (slip - allowed) / allowed, 0.0f, 1.0f);
    t.cut = target < t.cut ? std::max(target, t.cut - 25.0f * dt) : std::min(target, t.cut + 4.0f * dt);
    t.given = t.asked * t.cut;
    stf(eng + 0x44u, t.given);
    call_game(c, game::DriveTrain_ComputeAuxiliaries, g_in_aux);
    static bool told = false;
    if (!told) told = true, tell("traction control by the throttle (Debug handling, sim.tc)");
    return true;
}

// Wheel: ControlInfo *CI +0x14 (Brake +4), State.w +0x20, Brake +0x170, CarState *CS +0x18 (ForwardSpeed +0x380);
// the same in both builds
// NFS_SIM_LOG=2: the player's tyres every 15 frames (after GuessGroundForce: its force before the friction circle):
// wheel number, load (ZForce +0x158), longitudinal / lateral slip (Slip +0x100: m/s), the slide flag (Slipping +0x154),
// the force (GroundForce +0x114: along, across), the last sub-step's TractionUsage (+0x168), speed
void wheel_log(std::uint32_t wheel, std::uint32_t cs) {
    static const bool on = [] { const char *e = std::getenv("NFS_SIM_LOG"); return e && *e == '2'; }();
    if (!on) return;
    const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4u) : 0u;
    if (!car || cs != car + 0x40u) return;
    const std::uint32_t wi = ps2::ld32(wheel + 0xCu), num = wi ? ps2::ld32(wi + 0x14u) : 9u;
    static std::uint64_t last_frame[4] = {};
    const std::uint64_t f = ps2::frame_count();
    if (num > 3 || f % 15 != 0 || last_frame[num] == f) return;
    last_frame[num] = f;
    std::fprintf(stderr, "[tyre] f %llu w%u v %.1f load %.2f slip %.2f %.2f sliding %d F %.2f %.2f use %.2f angle %.1f\n",
                 static_cast<unsigned long long>(f), num, ldf(cs + 0x380u), ldf(wheel + 0x158u), ldf(wheel + 0x100u),
                 ldf(wheel + 0x104u), static_cast<int>(ps2::ld8(wheel + 0x154u)), ldf(wheel + 0x114u), ldf(wheel + 0x118u),
                 ldf(wheel + 0x168u), g_last_slip.count(wheel) ? g_last_slip[wheel] * 57.2958f : -1.0f);
}

bool g_in_ground = false;
struct BrakeHeat { float temp = 0.0f; };
std::unordered_map<std::uint32_t, BrakeHeat> g_brakes;
bool guess_ground_force(ps2::Cpu &c) {
    if (g_in_ground) return false;
    const bool fade = native::modern_mode::sim_value("brake_fade") != 0.0f;
    const float slip_ratio = native::modern_mode::sim_value("slip");
    if (!fade && slip_ratio <= 0.0f) return false;
    const std::uint32_t wheel = c.r[4].w[0], ci = ps2::ld32(wheel + 0x14u), cs = ps2::ld32(wheel + 0x18u);
    if (!ci || !cs) return false;
    // sim.slip = r: the tyre slides past a longitudinal slip of max(MaxStaticSlip 0.5 m/s, r x the speed) instead of the
    // fixed 0.5 m/s (1 % at 110 mph: a braked tyre went to sliding friction along its slip at once and stopped steering;
    // a real tyre peaks near 10-15 % slip)
    const float slide = ldf(game::MaxStaticSlip);
    if (slip_ratio > 0.0f) stf(game::MaxStaticSlip, std::max({slide, 1.0f, slip_ratio * std::fabs(ldf(cs + 0x380u))}));
    if (!fade) {
        call_game(c, game::Wheel_GuessGroundForce, g_in_ground);
        stf(game::MaxStaticSlip, slide);
        wheel_log(wheel, cs);
        return true;
    }
    const float base = ldf(game::BrakingTorque), frame = ldf(game::WorldTimeElapsed), step = ldf(game::MaximumTimeStep);
    if (!(frame > 0.0f) || !(step > 0.0f)) { stf(game::MaxStaticSlip, slide); return false; }
    const float dt = frame / (std::floor(frame / step) + 1.0f);
    BrakeHeat &h = g_brakes[wheel];
    const float power = base * ldf(wheel + 0x170u) * ldf(ci + 4u) * std::fabs(ldf(wheel + 0x20u));
    const float speed = std::fabs(ldf(cs + 0x380u));  // (CarState::ForwardSpeed)
    h.temp = std::max(0.0f, h.temp + (power - h.temp * (0.005f + 0.0005f * speed)) * dt);
    // sim.brake_fade = strength: the hottest brake keeps 1 - 0.6 x strength of its torque (1: up to 60 % lost; 0.5: 30 %;
    // 1.5: 90 %); the handling panel's slider
    const float strength = std::clamp(native::modern_mode::sim_value("brake_fade"), 0.0f, 1.6f);
    const float keep = 1.0f - 0.6f * strength * std::clamp((h.temp - 1200.0f) / 1800.0f, 0.0f, 1.0f);
    float scale = keep;
    if (native::modern_mode::sim_value("abs") != 0.0f) {
        // ABS: the brake torque just under CheckForBrakeLock's lock test, brake x 1.2 > mu_dyn x ZForce x Radius + |spin| x
        // 0.1 (HANDLING_FUNCTIONS.md section 3): the tyre keeps rolling at its limit (the handbrake still locks)
        const std::uint32_t ti = ps2::ld32(wheel + 0x10u), wi = ps2::ld32(wheel + 0xCu);
        const float pedal = base * ldf(wheel + 0x170u) * ldf(ci + 4u);
        if (ti && wi && pedal > 0.0f) {
            const float hold = ldf(ti + 0x10u) * ldf(wheel + 0x158u) * ldf(wi + 0xCu) + std::fabs(ldf(wheel + 0x20u)) * 0.1f;
            scale = std::min(scale, 0.97f * hold / (1.2f * pedal));
        }
    }
    stf(game::BrakingTorque, base * scale);
    call_game(c, game::Wheel_GuessGroundForce, g_in_ground);
    stf(game::BrakingTorque, base);
    stf(game::MaxStaticSlip, slide);
    wheel_log(wheel, cs);
    static const bool log = [] { const char *e = std::getenv("NFS_SIM_LOG"); return e && *e == '1'; }();
    if (log) {  // the player's car (Player::MyCar +4, its CarState at +0x40): the hottest of its brakes, once a second
        static float since = 0.0f, hottest = 0.0f, worst = 1.0f;
        const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4u) : 0u;
        if (car && cs == car + 0x40u) {
            hottest = std::max(hottest, h.temp), worst = std::min(worst, keep);
            if ((since += dt / 4.0f) >= 1.0f) {
                std::fprintf(stderr, "[sim] player's brakes: hottest %.0f, torque x %.2f, speed %.1f m/s\n", hottest, worst, speed);
                since = 0.0f, hottest = 0.0f, worst = 1.0f;
            }
        }
    }
    static bool told = false;
    if (!told) told = true, tell("brake fade (Debug handling, sim.brake_fade)");
    return true;
}

}  // namespace

// The exit grip boost (the lead 2026-11-25, replacing the exit drive that turned the velocity: "now the car just goes
// faster through the boost, i am trying to mimic the edge of grip effect that racecars have, the perfect rotation where
// the steering is neutral but the slip angle and the rotation of the car will turn the car ... So how about we give it
// a grip boost? Also make the criteria that it needs to be braking for 0.8 seconds minimum"):
// - armed by the brake pressure summed over time off the throttle (CarDriver Brake +0x218 x s >= sim.exit_brake, 0.4:
//   full brake for 0.4 s); started by the throttle touched (Throttle +0x214 over 5 %), which also resets the sum: the player's cornering force (GetLateralForce,
//   lateral_force below, the player's PhysicsCar pWheel[4] +0x30) x (1 + sim.exit_grip x fade); fade 1 for 0.18 s, then
//   linear to 0 at 0.5 s ("make it act for 0.18 seconds and gradually fall off and stop by 0.5");
// - cancelled by the steering moving over 3 deg from its value at the throttle (Steering +0x210; "make it cancel if the
//   steering is touched"); one boost per brake.
// Debug handling only, once a frame (render_window.cpp's tick); the boost is set here, read by lateral_force.
void exit_drive() {
    g_exit_grip = 1.0f;
    const float boost = native::modern_mode::sim_value("exit_grip");
    if (boost <= 0.0f) return;
    const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4u) : 0u;
    if (!car || ps2::ld32(car + 0x24u) != 1u) return;  // (Car::TheMovementMode: physics)
    const std::uint32_t mover = ps2::ld32(car + 0x30u), body = mover ? ps2::ld32(mover + 0x18u) : 0u, drv = ps2::ld32(car + 0x2Cu);
    if (!body || !drv) return;
    for (int k = 0; k < 4; ++k) g_exit_wheels[k] = ps2::ld32(mover + 0x30u + 4u * static_cast<std::uint32_t>(k));
    const float dt = ldf(game::WorldTimeElapsed);
    if (!(dt > 0.0f) || dt > 0.1f) return;
    const float throttle = ldf(drv + 0x214u), brake = ldf(drv + 0x218u);
    const float steer = static_cast<float>(static_cast<std::int16_t>(ps2::ld32(drv + 0x210u) & 0xFFFFu)) * 360.0f / 65536.0f;
    const float speed = native::exact::hypot(ldf(body + 0x90u), ldf(body + 0x94u));
    // the arming (the lead 2026-11-25: "instead of the 0.8 second criteria ... a total brake pressure check ... held at
    // full brake pressure for 0.4 seconds, that amount of total brake pressure should be the criteria ... as long as the
    // throttle is not touched, if the throttle is touched then the brake pressure counter is reset"): the brake pressure
    // summed over time (Brake 0..1 x seconds, above 8 m/s) while off the throttle; armed at 0.4 (sim.exit_brake); the
    // throttle touched (over 5 %): the boost starts if armed, and the sum starts again from 0
    static float pressure = 0.0f;  // brake x seconds since the throttle was last touched
    static float boosting = -1.0f; // seconds since the boost began (-1: none)
    static float steer0 = 0.0f;
    const float need = native::modern_mode::sim_value_or("exit_brake", 0.4f);
    if (throttle <= 0.05f) {
        if (speed > 8.0f) pressure += brake * dt;
        if (brake > 0.0f) boosting = -1.0f;  // (braking again ends a boost)
        if (boosting < 0.0f) return;
        boosting += dt;  // (a running boost runs on off the throttle)
    } else if (boosting < 0.0f) {
        const bool armed = pressure >= need;
        pressure = 0.0f;
        if (!armed) {
            boosting = 1e9f;  // (no boost until the throttle is let go and the brake used again)
            return;
        }
        boosting = 0.0f, steer0 = steer;
        static bool told = false;
        if (!told) told = true, tell("exit grip boost (Debug handling, sim.exit_grip)");
    } else {
        pressure = 0.0f, boosting += dt;
    }
    if (boosting >= 0.5f || std::fabs(steer - steer0) > 3.0f) {
        boosting = 1e9f;  // (over until the next brake)
        return;
    }
    const float fade = boosting <= 0.18f ? 1.0f : (0.5f - boosting) / (0.5f - 0.18f);
    g_exit_grip = 1.0f + boost * fade;
}

// sim.max_yaw = <deg/s> (the lead 2026-11-25: "add a max yaw setting, right now the car just rotates too much"): the
// player's yaw rate held to that, once a frame (render_window.cpp's tick): the angular momentum's z (RigidBody State.L
// +0x78) and the angular velocity's z (+0xA8) scaled down together when |w.z| is past it (the car level enough that
// w.z = I_inv_zz L.z). Debug handling only. (The game's own cap is on the yaw ACCELERATION: Control.MaxZMomentAccExtreme,
// 0 = none in Extreme for every car; the panel has it too.)
void yaw_cap() {
    const float cap = native::modern_mode::sim_value("max_yaw") * 0.0174533f;
    if (cap <= 0.0f) return;
    const std::uint32_t player = ps2::ld32(native::players::by_index()), car = player ? ps2::ld32(player + 4u) : 0u;
    if (!car || ps2::ld32(car + 0x24u) != 1u) return;  // (Car::TheMovementMode: physics)
    const std::uint32_t mover = ps2::ld32(car + 0x30u), body = mover ? ps2::ld32(mover + 0x18u) : 0u;
    if (!body) return;
    const float w = ldf(body + 0xA8u);
    if (std::fabs(w) <= cap) return;
    const float k = cap / std::fabs(w);
    stf(body + 0xA8u, w * k), stf(body + 0x78u, ldf(body + 0x78u) * k);
    static bool told = false;
    if (!told) told = true, tell("yaw rate cap (Debug handling, sim.max_yaw)");
}

namespace {

PS2_NATIVE(game::Wheel_GuessGroundForce_hook, "Wheel::GuessGroundForce", guess_ground_force);
PS2_NATIVE(game::Aerodynamics_GetDownforceAtSpeed_hook, "Aerodynamics::GetDownforceAtSpeed", downforce_at_speed);
PS2_NATIVE(game::Aerodynamics_ResolveForces_hook, "Aerodynamics::ResolveForces", resolve_forces);
PS2_NATIVE(game::Wheel_GetLateralForce_hook, "Wheel::GetLateralForce", lateral_force);
PS2_NATIVE(game::DriveTrain_ComputeAuxiliaries_hook, "DriveTrain::ComputeAuxiliaries", compute_auxiliaries);
PS2_NATIVE(game::RealDriver_DoSteering_hook, "RealDriver::DoSteering", do_steering);
PS2_NATIVE(game::YawFrictionBoost_hook, "YawFrictionBoost", yaw_friction_boost);
PS2_NATIVE(game::DriveTrain_ApplyClutchTorque_hook, "DriveTrain::ApplyClutchTorque", apply_clutch_torque);

}  // namespace

}  // namespace native::sim_handling
