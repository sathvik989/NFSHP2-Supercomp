//! Native audio S2b (NATIVE_AUDIO/core.md 5.2 [T3], 8): the voices with no chip voice behind them, on the same bus.
//!
//! - Sources: what the port's own sound code plays (native/carsound: players' engines; native/audio/car_voices.cpp: players 3 /
//!   4's tyres, skids, surfaces, landings and horn, which the game never voices), published once a frame by the game thread
//!   (`nfs_audio_sources`): each a decoded sample (mono float, from the disc), looped or once, its rate, gain, the game's
//!   pan, its place in the world and whose screen it belongs to. Played here on the sound thread, each batch, after the
//!   chip's mix (mixer.rs), into the output bus: a 32-tap Kaiser-windowed sinc (band-limited when pitched up), gains eased
//!   across the batch.
//! - Listeners: every player's camera (position, facing, the side of the screen its view takes), published with the sources.
//! - Placement: the game's stereo by default - its pan (the azimuth its code would give: a split-screen player's side), its
//!   pan law. NFS_AUDIO_3D=1: our own direction from the owner's camera (the game's ComputeAzimuth made for every player,
//!   folded front / back in stereo as the game folds it; positions kept for the surround layouts, S5), inside the owner's
//!   side of the screen in split screen. The same placement re-pans the chip voices the mirror plays (audio.rs) from the
//!   game's emitters.
//! - The resampler (`kernel`) is shared with the mirror's voices in Modern (audio.rs: NFS_AUDIO_REPLACE in Modern).
//! - Files (NFS_AUDIO_DUMP=<dir>): bus_p1.wav .. bus_p4.wav (each player's native sources; player 1's also the port's mixer
//!   clients: the add-on cars' engines), native_voices.log (each start: time, id, class, owner, sample length, rate, gain).
//! - Nothing here reaches the game: the sources are made from read-only taps; the game's own sound runs as before.

use crate::mixer::FRAME_SAMPLES;
use std::collections::HashMap;
use std::io::Write;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};

pub const MAX_LISTENERS: usize = 4;
const OUT_RATE: f64 = 48000.0;

/// One source (native/audio/native_audio.hpp audio::Voice, field for field)
#[repr(C)]
#[derive(Clone, Copy)]
pub struct NativeSource {
    pub id: u32,       // stable while it plays (its position in the sample is kept under it)
    pub serial: u32,   // a new value starts it again from `start` (a one-shot played again)
    pub pcm: *const f32,
    pub length: u32,
    pub loop_start: u32,
    pub looping: u32,  // 0: once, then silent until `serial` changes
    pub start: u32,    // where a start begins (frames)
    pub rate: f32,     // Hz
    pub gain: f32,     // linear, 1 = a full-scale chip voice
    pub pan: f32,      // the game's stereo pan, -1 .. 1
    pub position: [f32; 3],
    pub positioned: u32,
    pub owner: i32,    // the player whose screen it belongs to, -1: the nearest camera's
    pub class: u32,    // 0 engine, 1 tyres / surfaces, 2 horn, 3 other (the log)
}

// (the samples are the C++ side's, decoded once and never freed while the port runs)
unsafe impl Send for NativeSource {}

/// One listener (audio::Listener)
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct NativeListener {
    pub on: u32,
    pub position: [f32; 3],
    pub forward: [f32; 3],
    pub side: f32, // the centre of its view's side of the screen in stereo pan (-0.66 left column, 0.66 right, 0: the whole width)
}

// ---- the resampler (carsound/mixer.cpp's, ported: Kaiser beta 9, 32 taps, 512 phases a tap, linear between them) ----

pub const TAPS: usize = 32;
const PHASES: usize = 512;
const POLY_PHASES: usize = 128; // (the phase table's rows: 16 KB, in the first-level cache; blended between two rows)

pub struct Kernel {
    k: Vec<f32>,
    poly: Vec<[f32; TAPS]>, // (not band-limited) the TAPS weights of each phase, rows of TAPS: taps -15 .. 16 at frac = phase / PHASES
}

impl Kernel {
    fn new() -> Kernel {
        let bessel0 = |x: f64| {
            let (mut s, mut t) = (1.0f64, 1.0f64);
            for i in 1..30 {
                t *= (x / (2 * i) as f64) * (x / (2 * i) as f64);
                s += t;
            }
            s
        };
        let (half, beta) = (TAPS as f64 / 2.0, 9.0f64);
        let norm = bessel0(beta);
        let k = (0..TAPS / 2 * PHASES + 2)
            .map(|i| {
                let x = i as f64 / PHASES as f64;
                let r = x / half;
                let sinc = if x == 0.0 { 1.0 } else { (std::f64::consts::PI * x).sin() / (std::f64::consts::PI * x) };
                if r >= 1.0 { 0.0 } else { (sinc * bessel0(beta * (1.0 - r * r).sqrt()) / norm) as f32 }
            })
            .collect();
        let mut kernel = Kernel { k, poly: Vec::new() };
        let mut poly = Vec::with_capacity(POLY_PHASES + 1);
        for p in 0..=POLY_PHASES {
            let frac = p as f32 / POLY_PHASES as f32;
            poly.push(std::array::from_fn(|t| kernel.at((t as f32 - (TAPS / 2 - 1) as f32) - frac)));
        }
        kernel.poly = poly;
        kernel
    }
    /// the sum of TAPS samples (the one at the position is the 16th) under the kernel at `frac` (0 .. 1): the weights blended
    /// between two neighbouring rows of the phase table (as `at` blends its finer table), then one dot product
    #[inline]
    pub fn dot(&self, frac: f32, v: &[f32; TAPS]) -> f32 {
        let x = frac * POLY_PHASES as f32;
        let p = (x as usize).min(POLY_PHASES - 1);
        let f = x - p as f32;
        let (r0, r1) = (&self.poly[p], &self.poly[p + 1]);
        let mut w = [0.0f32; TAPS];
        for i in 0..TAPS {
            w[i] = r0[i] + (r1[i] - r0[i]) * f;
        }
        // (eight lanes: float sums are not reordered by the compiler, so the lanes are spelled out)
        let mut a = [0.0f32; 8];
        for (x, y) in v.chunks_exact(8).zip(w.chunks_exact(8)) {
            for l in 0..8 {
                a[l] += x[l] * y[l];
            }
        }
        (a[0] + a[4]) + (a[1] + a[5]) + (a[2] + a[6]) + (a[3] + a[7])
    }
    /// x in taps of the (band-limited) kernel, either side
    #[inline]
    pub fn at(&self, x: f32) -> f32 {
        let x = x.abs() * PHASES as f32;
        let i = x as usize;
        if i >= TAPS / 2 * PHASES {
            return 0.0;
        }
        let f = x - i as f32;
        self.k[i] + (self.k[i + 1] - self.k[i]) * f
    }
}

pub fn kernel() -> &'static Kernel {
    static K: OnceLock<Kernel> = OnceLock::new();
    K.get_or_init(Kernel::new)
}

/// one sample of a source at `pos` (frames), band-limited to `cutoff` (1: the source's own Nyquist). Looped: past the end
/// wraps to the loop start, before the loop start (once round) to the end; once: silence outside the sample
fn sample_at(s: &NativeSource, pcm: &[f32], pos: f64, cutoff: f32, looped: bool) -> f32 {
    let n = pcm.len() as i64;
    let half = ((TAPS as f32 / 2.0 / cutoff).ceil() as i64).min(TAPS as i64);
    let base = pos.floor() as i64;
    let frac = (pos - base as f64) as f32;
    let k = kernel();
    let (lo, hi) = (base - half + 1, base + half);
    let mut acc = 0.0f32;
    if lo >= 0 && hi < n {
        // (inside the sample: no wrapping, the common case; not pitched above the output's rate: the phase table)
        if half == TAPS as i64 / 2 {
            return k.dot(frac, pcm[lo as usize..=hi as usize].try_into().unwrap());
        }
        let mut x = (-half + 1) as f32 - frac;
        for &v in &pcm[lo as usize..=hi as usize] {
            acc += v * k.at(x * cutoff);
            x += 1.0;
        }
        return acc * cutoff;
    }
    let lp = (s.loop_start as i64).min(n - 1);
    let span = n - lp;
    for t in (-half + 1)..=half {
        let mut i = base + t;
        if s.looping != 0 {
            if i >= n {
                i = lp + (i - lp) % span;
            } else if looped && i < lp {
                i = n - 1 - (lp - 1 - i) % span;
            }
        }
        if i < 0 || i >= n {
            continue;
        }
        acc += pcm[i as usize] * k.at((t as f32 - frac) * cutoff);
    }
    acc * cutoff
}

// ---- placement ----

/// the game's pan law (bSnd_nArraydBPanTable / 0x3FFF), once read; equal power until then
static PAN_LAW: OnceLock<[f32; 256]> = OnceLock::new();
static THREE_D: AtomicBool = AtomicBool::new(false);

pub fn three_d() -> bool { THREE_D.load(Ordering::Relaxed) }

/// stereo gains of a pan (-1 .. 1) by the game's pan law (GetVolumesFromPan: left table[pan + 127], right table[127 - pan])
pub fn pan_gains(pan: f32) -> [f32; 2] {
    let p = pan.clamp(-1.0, 1.0) * 127.0;
    match PAN_LAW.get() {
        Some(law) => {
            let at = |x: f32| {
                let i = (x as i32).clamp(0, 254) as usize;
                let f = (x - i as f32).clamp(0.0, 1.0);
                law[i] + (law[i + 1] - law[i]) * f
            };
            [at(127.0 + p), at(127.0 - p)]
        }
        None => {
            let a = (p / 127.0 + 1.0) * std::f32::consts::FRAC_PI_4;
            [a.cos(), a.sin()]
        }
    }
}

/// the listener a sound at `position` is heard from: its owner's when that one is on, else the nearest camera (the game's
/// GetDistToClosestCamera / ComputeAzimuth choice)
fn listener_for<'a>(listeners: &'a [NativeListener; MAX_LISTENERS], position: &[f32; 3], owner: i32) -> Option<&'a NativeListener> {
    if (0..MAX_LISTENERS as i32).contains(&owner) && listeners[owner as usize].on != 0 {
        return Some(&listeners[owner as usize]);
    }
    let mut best: Option<(&NativeListener, f32)> = None;
    for l in listeners.iter().filter(|l| l.on != 0) {
        let (dx, dy) = (position[0] - l.position[0], position[1] - l.position[1]);
        let d = dx * dx + dy * dy;
        if best.map_or(true, |b| d < b.1) {
            best = Some((l, d));
        }
    }
    best.map(|b| b.0)
}

/// our stereo pan of a sound at `position` heard from `l`: the game's one-player ComputeAzimuth (the angle against the
/// camera's facing on the ground, the right positive), folded front / back as GetPanFromAzimuth folds it, then placed inside
/// the listener's side of the screen
pub fn pan_3d(l: &NativeListener, position: &[f32; 3]) -> f32 {
    let (dx, dy) = (position[0] - l.position[0], position[1] - l.position[1]);
    let d = (dx * dx + dy * dy).sqrt();
    let f = (l.forward[0] * l.forward[0] + l.forward[1] * l.forward[1]).sqrt();
    let p = if d < 1e-3 || f < 1e-6 {
        0.0
    } else {
        let (nx, ny, fx, fy) = (dx / d, dy / d, l.forward[0] / f, l.forward[1] / f);
        let a = (nx * fx + ny * fy).clamp(-1.0, 1.0).acos();
        let folded = if a > std::f32::consts::FRAC_PI_2 { std::f32::consts::PI - a } else { a };
        let cross = nx * fy - ny * fx;
        folded / std::f32::consts::FRAC_PI_2 * if cross < 0.0 { -1.0 } else { 1.0 }
    };
    if l.side != 0.0 {
        (l.side + (1.0 - l.side.abs()) * p).clamp(-1.0, 1.0)
    } else {
        p
    }
}

/// every player's listener as last published
pub fn listeners() -> [NativeListener; MAX_LISTENERS] { PUBLISHED.lock().unwrap().listeners }

/// a chip voice's new pan from its emitter (audio.rs, NFS_AUDIO_3D with NFS_AUDIO_REPLACE): None when there is no listener
pub fn emitter_pan(listeners: &[NativeListener; MAX_LISTENERS], position: &[f32; 3], owner: i32) -> Option<f32> {
    listener_for(listeners, position, owner).map(|l| pan_3d(l, position))
}

// ---- the published frame (game thread) and the voices (sound thread) ----

struct Published {
    sources: Vec<NativeSource>,
    listeners: [NativeListener; MAX_LISTENERS],
}

static PUBLISHED: Mutex<Published> = Mutex::new(Published { sources: Vec::new(), listeners: [NativeListener { on: 0, position: [0.0; 3], forward: [0.0; 3], side: 0.0 }; MAX_LISTENERS] });
static ANY: AtomicBool = AtomicBool::new(false); // anything published at all (the mixer skips us until then)
static STARTS: AtomicU64 = AtomicU64::new(0);

#[derive(Default)]
struct Playing {
    pos: f64,
    gain: [f32; 2],
    seen: bool,
    looped: bool,
    serial: u32,
    done: bool,
    last: Option<NativeSource>,
}

/// One source's batch for a surround layout (surround.rs): its share of the stereo bus, as it was added there
pub struct Object {
    pub id: u32,
    pub owner: i32,
    pub class: u32,
    /// the stereo pan it was played with, -1 left .. 1 right
    pub pan: f32,
    pub lr: [[f32; 2]; FRAME_SAMPLES],
}

/// one batch of a source into its owner's sums, its gains eased from the last batch's to `g1`
fn render(s: &NativeSource, p: &mut Playing, g1: [f32; 2], acc: &mut [[[f32; 2]; FRAME_SAMPLES]; MAX_LISTENERS + 1], mut own: Option<&mut [[f32; 2]; FRAME_SAMPLES]>) {
    let pcm = unsafe { std::slice::from_raw_parts(s.pcm, s.length as usize) };
    let step = s.rate as f64 / OUT_RATE;
    let cutoff = if step > 1.0 { (1.0 / step) as f32 } else { 1.0 };
    let n = s.length as f64;
    let span = n - (s.loop_start.min(s.length - 1)) as f64;
    let owner = if (0..MAX_LISTENERS as i32).contains(&s.owner) { s.owner as usize } else { MAX_LISTENERS };
    let acc = &mut acc[owner];
    if p.gain.iter().chain(g1.iter()).all(|g| g.abs() < 1e-5) {
        // silent this batch (a loop held at volume 0, as the game holds its road noise): only its place in the sample moves on
        p.pos += step * FRAME_SAMPLES as f64;
        if p.pos >= n {
            if s.looping == 0 {
                p.done = true;
            } else {
                p.pos = n - span + (p.pos - n) % span;
                p.looped = true;
            }
        }
        p.gain = g1;
        return;
    }
    for i in 0..FRAME_SAMPLES {
        if p.pos >= n {
            if s.looping == 0 {
                p.done = true;
                break;
            }
            while p.pos >= n {
                p.pos -= span;
                p.looped = true;
            }
        }
        let t = (i + 1) as f32 / FRAME_SAMPLES as f32;
        let x = sample_at(s, pcm, p.pos, cutoff, p.looped);
        let lr = [x * (p.gain[0] + (g1[0] - p.gain[0]) * t), x * (p.gain[1] + (g1[1] - p.gain[1]) * t)];
        acc[i][0] += lr[0];
        acc[i][1] += lr[1];
        if let Some(o) = own.as_mut() {
            o[i] = [lr[0] * 32767.0, lr[1] * 32767.0];
        }
        p.pos += step;
    }
    p.gain = g1;
}

struct Voices {
    playing: HashMap<u32, Playing>,
    frame: Vec<NativeSource>,
    listeners: [NativeListener; MAX_LISTENERS],
    acc: [[[f32; 2]; FRAME_SAMPLES]; MAX_LISTENERS + 1], // per owner (the last: none)
    wavs: Vec<Option<crate::audio::Wav>>,
    log: Option<std::io::BufWriter<std::fs::File>>,
    batches: u64,
    voice_batches: u64,
    ns: u64,     // our time, summed (the report: avg a batch)
    ns_max: u64,
}

static VOICES: Mutex<Option<Voices>> = Mutex::new(None);

fn voices_new() -> Voices {
    let dir = std::env::var("NFS_AUDIO_DUMP").ok().filter(|d| !d.is_empty());
    if let Some(d) = &dir {
        let _ = std::fs::create_dir_all(d);
    }
    let wavs = (0..MAX_LISTENERS).map(|p| dir.as_ref().and_then(|d| crate::audio::Wav::create(&format!("{d}/bus_p{}.wav", p + 1)))).collect();
    let log = dir.as_ref().and_then(|d| std::fs::File::create(format!("{d}/native_voices.log")).ok()).map(std::io::BufWriter::new);
    Voices { playing: HashMap::new(), frame: Vec::new(), listeners: [NativeListener::default(); MAX_LISTENERS], acc: [[[0.0; 2]; FRAME_SAMPLES]; MAX_LISTENERS + 1], wavs, log, batches: 0, voice_batches: 0, ns: 0, ns_max: 0 }
}

/// The game thread, once a frame: what the port's own sound code plays from now on (replaces the last frame's; a source
/// missing from it stops) and every player's listener
#[no_mangle]
pub extern "C" fn nfs_audio_sources(sources: *const NativeSource, count: u32, listeners: *const NativeListener) {
    let mut p = PUBLISHED.lock().unwrap();
    p.sources.clear();
    if !sources.is_null() && count > 0 {
        p.sources.extend_from_slice(unsafe { std::slice::from_raw_parts(sources, count as usize) });
    }
    if !listeners.is_null() {
        p.listeners.copy_from_slice(unsafe { std::slice::from_raw_parts(listeners, MAX_LISTENERS) });
    }
    if count > 0 {
        ANY.store(true, Ordering::Release);
    }
}

/// The game's pan law (u16[256], 0x3FFF = 1), once; and the placement switch (NFS_AUDIO_3D)
#[no_mangle]
pub extern "C" fn nfs_audio_voices_configure(pan_law: *const u16, three_d: bool) {
    if !pan_law.is_null() {
        let t = unsafe { std::slice::from_raw_parts(pan_law, 256) };
        let mut law = [0f32; 256];
        for (o, &v) in law.iter_mut().zip(t) {
            *o = v as f32 / 16384.0;
        }
        let _ = PAN_LAW.set(law);
    }
    THREE_D.store(three_d, Ordering::Relaxed);
}

/// The sound thread, each batch after the chip's mix (mixer.rs): our sources added to the bus's front left / right
/// (`channels` interleaved, the chip's scale: 32767 = full); `extra` (the port's mixer clients, already in the bus) goes to
/// player 1's file
/// `objects`: each source's batch kept apart too (a surround layout is on), emptied first
pub fn mix(bus: &mut [i32], channels: usize, extra: &[[i32; 2]; FRAME_SAMPLES], mut objects: Option<&mut Vec<Object>>) {
    if let Some(o) = objects.as_mut() {
        o.clear();
    }
    if !ANY.load(Ordering::Acquire) {
        return;
    }
    let t0 = std::time::Instant::now();
    let mut guard = VOICES.lock().unwrap();
    let v = guard.get_or_insert_with(voices_new);
    {
        let p = PUBLISHED.lock().unwrap();
        v.frame.clone_from(&p.sources);
        v.listeners = p.listeners;
    }
    v.batches += 1;
    v.acc = [[[0.0; 2]; FRAME_SAMPLES]; MAX_LISTENERS + 1];
    for p in v.playing.values_mut() {
        p.seen = false;
    }
    let three = three_d();
    let time = v.batches as f64 * FRAME_SAMPLES as f64 / OUT_RATE;
    for s in &v.frame {
        if s.pcm.is_null() || s.length < 2 {
            continue;
        }
        let (fresh, restart) = match v.playing.get(&s.id) {
            None => (true, true),
            Some(p) => (false, p.serial != s.serial),
        };
        let p = v.playing.entry(s.id).or_default();
        p.seen = true;
        p.last = Some(*s);
        let l = if three && s.positioned != 0 { listener_for(&v.listeners, &s.position, s.owner) } else { None };
        let pan = l.map_or(s.pan, |l| pan_3d(l, &s.position));
        let g = pan_gains(pan);
        let g1 = [g[0] * s.gain, g[1] * s.gain];
        if restart {
            p.pos = s.start.min(s.length - 1) as f64;
            p.looped = false;
            p.done = false;
            p.serial = s.serial;
            // a loop fades in from silence; a one-shot starts at its volume (its attack is its own)
            p.gain = if s.looping != 0 && fresh { [0.0; 2] } else { g1 };
            STARTS.fetch_add(1, Ordering::Relaxed);
            if let Some(log) = &mut v.log {
                let _ = writeln!(log, "{time:10.4} id 0x{:05X} class {} owner {} {} frames from {} ({}), {:.0} Hz, gain {:.3}, pan {:.2}, at ({:.1} {:.1} {:.1})", s.id, s.class,
                                 s.owner + 1, s.length, s.start, if s.looping != 0 { "loop" } else { "once" }, s.rate, s.gain, pan, s.position[0], s.position[1], s.position[2]);
            }
        }
        if !p.done {
            v.voice_batches += 1;
            if let Some(o) = objects.as_mut() {
                o.push(Object { id: s.id, owner: s.owner, class: s.class, pan, lr: [[0.0; 2]; FRAME_SAMPLES] });
            }
            render(s, p, g1, &mut v.acc, objects.as_mut().and_then(|o| o.last_mut()).map(|o| &mut o.lr));
        }
    }
    // gone from the frame: stopped, faded out over one batch (no click: the chip's own release is as short)
    for p in v.playing.values_mut() {
        if !p.seen && !p.done {
            if let Some(s) = p.last {
                render(&s, p, [0.0; 2], &mut v.acc, None); // (its last batch: left in the stereo, the decoder takes it)
            }
        }
    }
    v.playing.retain(|_, p| p.seen); // gone from the frame: stopped
    for n in 0..FRAME_SAMPLES {
        for side in 0..2 {
            let sum: f32 = v.acc.iter().map(|a| a[n][side]).sum();
            let o = &mut bus[n * channels + side];
            *o = o.wrapping_add((sum * 32767.0).round() as i32);
        }
    }
    let Voices { wavs, acc, .. } = v;
    for (p, w) in wavs.iter_mut().enumerate() {
        if let Some(w) = w {
            let mut lr = [[0i32; 2]; FRAME_SAMPLES];
            for n in 0..FRAME_SAMPLES {
                for side in 0..2 {
                    lr[n][side] = (acc[p][n][side] * 32767.0).round() as i32 + if p == 0 { extra[n][side] } else { 0 };
                }
            }
            w.write(&lr);
        }
    }
    let ns = t0.elapsed().as_nanos() as u64;
    v.ns += ns;
    v.ns_max = v.ns_max.max(ns);
}

/// The run's end: the counts, the files closed
#[no_mangle]
pub extern "C" fn nfs_audio_voices_finish() {
    if let Some(v) = VOICES.lock().unwrap().as_mut() {
        let per = |x: u64| if v.batches > 0 { x as f64 / v.batches as f64 } else { 0.0 };
        eprintln!("[audio] native-only voices: {} starts, {:.1} playing a batch avg over {} batches{}; their time a batch avg {:.2} us, max {:.1} us",
                  STARTS.load(Ordering::Relaxed), per(v.voice_batches), v.batches, if three_d() { "; our 3D placement" } else { "" }, per(v.ns) / 1000.0,
                  v.ns_max as f64 / 1000.0);
        v.wavs.iter_mut().for_each(|w| *w = None);
        if let Some(l) = &mut v.log {
            let _ = l.flush();
        }
    }
}
