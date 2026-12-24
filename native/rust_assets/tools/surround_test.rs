//! Native audio S5: test signals for the lead's speakers (NATIVE_AUDIO/core.md section 8). Built alone, no game needed:
//!
//!     rustc -O --edition 2021 native/rust_assets/tools/surround_test.rs -o /tmp/surround_test && /tmp/surround_test <dir>
//!
//! For every layout (3.1 .. 9.1.4) it writes, with the same panner and decoder the game's surround uses
//! (src/audio_layout.rs), 48 kHz 16-bit WAVE_FORMAT_EXTENSIBLE files at a quiet level (pink noise peaking near -12 dBFS):
//! - <layout>_walk.wav: each speaker alone in turn (1.5 s of pink noise, 0.5 s apart; the LFE gets low noise);
//! - <layout>_circle.wav: a voice going round the listener at ear height, clockwise from the front, two turns in 16 s;
//! - <layout>_height.wav: one turn while rising from ear height to overhead (12 s), then a fly-over from the front up over
//!   the head to the back (6 s) - the helicopter's path; on layouts without heights it folds to the ear ring;
//! - <layout>_upmix.wav: the "surround from stereo" decoder on three 4 s stereo signals: the same in both channels (stays
//!   front, with "upmix"'s centre), unrelated in each (spreads round), opposite in phase (goes back).
//! - <layout>_named.wav: each speaker in turn with its own call sign: a short sung "ah" at its own pitch (rising from FL)
//!   repeated as many times as its place in the list (FL once, FR twice, FC three times, ...; the LFE a low hum), so every
//!   speaker can be told apart without a voice; the order is printed and written to speakers.txt;
//! - <layout>_game.wav: the game's routing (the lead's speaker rules, NATIVE_AUDIO_PLAN.md) with stand-in sounds, 3 s each:
//!   speech / the cop radio (centre only), a menu blip (left, centre, right), the own engine in the chase cams (front left /
//!   right), the own engine in the hood / bumper cams (the back and the sides), a crash (where it happens + the LFE), a cop
//!   car's siren driving once round the listener, the helicopter passing over (heights where the layout has them);
//! - 7.1.4-as-7.1_*.wav: the 7.1.4 files folded to 7.1 the way the game folds them for an 8-channel device;
//! - <layout>_zones.csv (5.1, 7.1, 9.1): the lead's speaker zones from the real panner (Panner::zone_gains), each
//!   right-side speaker's level for a source at 0..180 degrees, raw and evened, and the total loudness (sqrt of the sum of
//!   squares over all speakers) - scripts/speaker_curves.py draws them like the Speakers tab's graph.
//! The circle, the siren, the crash and the helicopter are world sources: the lead's zones (evened unless
//! NFS_AUDIO_ZONES_RAW=1; his saved speaker_rules.json when NFS_SPEAKER_RULES=<file> is set, else the built-in profiles).
//! Nothing is played: the lead plays the files when and how he likes.

#[allow(dead_code)]
#[path = "../src/audio_layout.rs"]
mod audio_layout;

use audio_layout::{fold_matrix, set_raw, to_i16, Decoder, Layout, LowPass, Panner, WavFile, ALL, L71, L714, MAX_CHANNELS};

/// a world source: the lead's zones where the layout has them, else VBAP (what src/surround.rs does)
fn world_gains(p: &Panner, az: f32, el: f32, g: &mut [f32]) {
    if !p.zone_gains(az, el, g) {
        p.gains(az, el, 0.0, false, g);
    }
}

/// <layout>_zones.csv: the real panner's levels over 0..180 (the right side, as the tab's graph), raw and evened
fn zone_curves(dir: &str, l: &'static Layout) {
    set_raw(true);
    let raw = Panner::new(l);
    set_raw(false);
    let mut even = Panner::new(l);
    even.even = true;
    let right: Vec<usize> = (0..l.channels()).filter(|&k| raw.zones.iter().any(|z| z.0 == k && z.2 == 1)).collect();
    let mut t = String::from("angle");
    for m in ["raw", "even"] {
        for &k in &right {
            t += &format!(",{}_{}", l.speakers[k].name, m);
        }
        t += &format!(",total_{}", m);
    }
    t += "\n";
    let (mut a, mut b) = ([0.0f32; MAX_CHANNELS], [0.0f32; MAX_CHANNELS]);
    for i in 0..=360 {
        let ang = i as f32 * 0.5;
        raw.zone_gains(ang, 0.0, &mut a);
        even.zone_gains(ang, 0.0, &mut b);
        t += &format!("{}", ang);
        for g in [&a, &b] {
            for &k in &right {
                t += &format!(",{:.6}", g[k]);
            }
            t += &format!(",{:.6}", g[..l.channels()].iter().map(|x| x * x).sum::<f32>().sqrt());
        }
        t += "\n";
    }
    let path = format!("{}/{}_zones.csv", dir, l.name);
    std::fs::write(&path, t).expect("cannot write the curves");
    println!("{}", path);
}

const RATE: usize = 48000;
const LEVEL: f32 = 8000.0; // pink noise scaled so its peaks sit near -12 dBFS

struct Pink {
    seed: u32,
    b: [f32; 7],
}

impl Pink {
    fn new(seed: u32) -> Self {
        Pink { seed, b: [0.0; 7] }
    }
    fn white(&mut self) -> f32 {
        self.seed = self.seed.wrapping_mul(1664525).wrapping_add(1013904223);
        (self.seed >> 8) as f32 / (1u32 << 24) as f32 * 2.0 - 1.0
    }
    // Paul Kellet's pink filter
    fn next(&mut self) -> f32 {
        let w = self.white();
        let b = &mut self.b;
        b[0] = 0.99886 * b[0] + w * 0.0555179;
        b[1] = 0.99332 * b[1] + w * 0.0750759;
        b[2] = 0.96900 * b[2] + w * 0.1538520;
        b[3] = 0.86650 * b[3] + w * 0.3104856;
        b[4] = 0.55000 * b[4] + w * 0.5329522;
        b[5] = -0.7616 * b[5] - w * 0.0168980;
        let p = b[0] + b[1] + b[2] + b[3] + b[4] + b[5] + b[6] + w * 0.5362;
        b[6] = w * 0.115926;
        p * 0.11
    }
}

fn fade(i: usize, len: usize) -> f32 {
    let r = 480usize; // 10 ms in and out, no clicks
    (i.min(len - 1 - i) as f32 / r as f32).min(1.0)
}

fn write(dir: &str, name: &str, l: &Layout, data: &[f32]) {
    write_as(dir, &format!("{}_{}", l.name, name), l, data);
}

fn write_as(dir: &str, stem: &str, l: &Layout, data: &[f32]) {
    let path = format!("{}/{}.wav", dir, stem);
    let mut w = WavFile::create(&path, l).expect("cannot write the file");
    let s: Vec<i16> = data.iter().map(|x| to_i16(*x)).collect();
    w.write(&s);
    println!("{} ({:.1} s, {} channels)", path, w.seconds(), l.channels());
}

/// a moving point source: (azimuth, elevation) for each sample time in seconds
fn render_path(l: &Layout, seconds: f32, path: impl Fn(f32) -> (f32, f32)) -> Vec<f32> {
    let p = Panner::new(l);
    let ch = l.channels();
    let len = (seconds * RATE as f32) as usize;
    let mut noise = Pink::new(7);
    let mut out = vec![0.0f32; len * ch];
    let mut g = [0.0f32; MAX_CHANNELS];
    for i in 0..len {
        if i % 32 == 0 {
            let (az, el) = path(i as f32 / RATE as f32);
            world_gains(&p, az, el, &mut g);
        }
        // pulsed 8 times a second: easier to place by ear than steady noise
        let pulse = 0.6 + 0.4 * (2.0 * std::f32::consts::PI * 8.0 * i as f32 / RATE as f32).sin().max(0.0);
        let x = noise.next() * LEVEL * pulse * fade(i, len);
        for k in 0..ch {
            out[i * ch + k] = x * g[k];
        }
    }
    out
}

/// a voice-like "ah": a buzz at `f0` through two vowel formants (730 / 1090 Hz)
struct Ah {
    phase: f32,
    r: [[f32; 2]; 2],
}

impl Ah {
    fn new() -> Self {
        Ah { phase: 0.0, r: [[0.0; 2]; 2] }
    }
    fn next(&mut self, f0: f32) -> f32 {
        self.phase = (self.phase + f0 / RATE as f32) % 1.0;
        let buzz = 1.0 - 2.0 * self.phase;
        let mut y = 0.0;
        for (k, (fc, bw)) in [(730.0f32, 90.0f32), (1090.0, 110.0)].iter().enumerate() {
            let rad = (-std::f32::consts::PI * bw / RATE as f32).exp();
            let c = 2.0 * rad * (2.0 * std::f32::consts::PI * fc / RATE as f32).cos();
            let z = &mut self.r[k];
            let o = buzz * (1.0 - rad) + c * z[0] - rad * rad * z[1];
            z[1] = z[0];
            z[0] = o;
            y += o;
        }
        y * 0.9
    }
}

/// one speaker after another, each with its call sign (a sung "ah" at its own pitch, as many times as its number)
fn named(l: &Layout) -> (Vec<f32>, String) {
    let ch = l.channels();
    let (note, gap, pause) = (RATE * 22 / 100, RATE * 12 / 100, RATE);
    let mut parts = Vec::new();
    let mut list = String::new();
    for (k, s) in l.speakers.iter().enumerate() {
        let f0 = if s.lfe { 45.0 } else { 196.0 * 2f32.powf(k as f32 / 6.0) };
        let count = k + 1;
        list += &format!("{:>2}. {:<4} {} x {:.0} Hz{}\n", k + 1, s.name, count, f0, if s.lfe { " (low hum: the sub)" } else { "" });
        parts.push((k, f0, count, s.lfe));
    }
    let total: usize = parts.iter().map(|p| p.2 * (note + gap) + pause).sum::<usize>() + pause;
    let mut out = vec![0.0f32; total * ch];
    let mut at = pause;
    for (k, f0, count, lfe) in parts {
        let mut ah = Ah::new();
        for _ in 0..count {
            for i in 0..note {
                let x = if lfe { (2.0 * std::f32::consts::PI * f0 * i as f32 / RATE as f32).sin() * 1.4 } else { ah.next(f0 * (1.0 + 0.03 * (i as f32 / note as f32))) };
                out[(at + i) * ch + k] = x * LEVEL * 0.8 * fade(i, note);
            }
            at += note + gap;
        }
        at += pause;
    }
    (out, list)
}

/// the game's routing with stand-in sounds (the same panner calls as src/surround.rs's renderer)
fn game(l: &Layout) -> Vec<f32> {
    let p = Panner::new(l);
    let ch = l.channels();
    let seg = RATE * 3;
    let parts = 7;
    let mut out = vec![0.0f32; seg * parts * ch];
    let mut g = [0.0f32; MAX_CHANNELS];
    let mut noise = Pink::new(11);
    let mut ah = Ah::new();
    let mut lfe = LowPass::new(120.0);
    let lfe_k = l.speakers.iter().position(|s| s.lfe);
    let tau = 2.0 * std::f32::consts::PI;
    for i in 0..seg * parts {
        let part = i / seg;
        let j = i % seg;
        let t = j as f32 / RATE as f32;
        let f = fade(j, seg);
        // (az, el, spread, centre allowed, sound, LFE send); parts 4..6 are world sources (the lead's zones)
        let (az, el, spread, centre, x, send) = match part {
            // speech / the radio: syllables of "ah" -> the centre only
            0 => (0.0, 0.0, 0.0, true, ah.next(150.0 + 20.0 * (t * 3.0).sin()) * (0.5 + 0.5 * (tau * 4.0 * t).sin()).max(0.0), 0.0),
            // a menu blip every half second over L C R
            1 => (0.0, 0.0, 60.0, true, if t % 0.5 < 0.08 { (tau * 1200.0 * t).sin() } else { 0.0 }, 0.0),
            // the own engine, chase cams: a rumble across the front left / right
            2 => (0.0, 0.0, 0.0, false, ((tau * 55.0 * t).sin() + 0.5 * (tau * 110.0 * t).sin() + 0.3 * noise.next()) * 0.8, 0.0),
            // the own engine, hood / bumper cams: from the back and the sides
            3 => (180.0, 0.0, 160.0, false, ((tau * 55.0 * t).sin() + 0.5 * (tau * 110.0 * t).sin() + 0.3 * noise.next()) * 0.8, 0.0),
            // a crash at the front right, decaying, with the LFE send
            4 => {
                let d = (-(t % 1.5) * 6.0).exp();
                (40.0, 0.0, 0.0, false, noise.next() * 2.5 * d, 0.7)
            }
            // a siren driving once round the listener
            5 => ((t / 3.0 * 360.0) % 360.0, 0.0, 0.0, false, (tau * (700.0 + 250.0 * (tau * 0.8 * t).sin()) * t).sin() * 0.7, 0.0),
            // the helicopter over the head, front to back
            _ => {
                let u = t / 3.0;
                let (az, el) = if u < 0.5 { (0.0, u * 2.0 * 80.0) } else { (180.0, (1.0 - u) * 2.0 * 80.0) };
                (az, el, 0.0, false, noise.next() * (0.6 + 0.4 * (tau * 12.0 * t).sin().max(0.0)), 0.0)
            }
        };
        if j % 32 == 0 || part == 1 || part == 0 {
            if part >= 4 {
                world_gains(&p, az, el, &mut g);
            } else {
                p.gains(az, el, spread, centre, &mut g);
            }
        }
        let v = x * LEVEL * f;
        for k in 0..ch {
            out[i * ch + k] = v * g[k];
        }
        if let Some(k) = lfe_k {
            out[i * ch + k] = lfe.run(v * send);
        }
    }
    out
}

fn fold(from: &Layout, to: &Layout, data: &[f32]) -> Vec<f32> {
    let m = fold_matrix(from, to);
    let (a, b) = (from.channels(), to.channels());
    let frames = data.len() / a;
    let mut out = vec![0.0f32; frames * b];
    for n in 0..frames {
        for i in 0..a {
            let x = data[n * a + i];
            if x != 0.0 {
                for j in 0..b {
                    out[n * b + j] += x * m[i * b + j];
                }
            }
        }
    }
    out
}

fn main() {
    let dir = std::env::args().nth(1).unwrap_or_else(|| "surround_test".to_string());
    std::fs::create_dir_all(&dir).expect("cannot make the folder");
    let _ = std::fs::remove_file(format!("{}/speakers.txt", dir));
    let raw = std::env::var("NFS_AUDIO_ZONES_RAW").map(|v| v == "1").unwrap_or(false);
    if let Ok(rules) = std::env::var("NFS_SPEAKER_RULES") {
        match audio_layout::load_profiles(&rules) {
            Ok(_) => println!("speaker profiles from {}", rules),
            Err(e) => println!("{}: {} - the built-in speaker profiles", rules, e),
        }
    } else {
        println!("the built-in speaker profiles");
    }
    for l in [&audio_layout::L51, &audio_layout::L71, &audio_layout::L91] {
        zone_curves(&dir, l);
    }
    set_raw(raw);
    for l in ALL.iter().copied().filter(|l| l.channels() > 2) {
        let ch = l.channels();
        // the speaker walk
        let (on, gap) = (RATE * 3 / 2, RATE / 2);
        let mut walk = vec![0.0f32; (on + gap) * ch * ch + gap * ch];
        let mut noise = Pink::new(1);
        let mut low = 0.0f32;
        for (k, s) in l.speakers.iter().enumerate() {
            let start = gap + k * (on + gap);
            for i in 0..on {
                let mut x = noise.next();
                if s.lfe {
                    low += 0.006 * (x - low); // ~45 Hz one-pole: the sub's band
                    x = low * 12.0;
                }
                walk[(start + i) * ch + k] = x * LEVEL * fade(i, on);
            }
        }
        write(&dir, "walk", l, &walk);
        // each speaker with its call sign
        let (nm, list) = named(l);
        write(&dir, "named", l, &nm);
        print!("{} speakers, in the file's order:\n{}", l.name, list);
        let _ = std::fs::OpenOptions::new().create(true).append(true).open(format!("{}/speakers.txt", dir)).map(|mut f| {
            use std::io::Write;
            let _ = write!(f, "{}_named.wav (one sung \"ah\" per speaker number, the pitch rising):\n{}\n", l.name, list);
        });
        // the game's routing
        let gm = game(l);
        write(&dir, "game", l, &gm);
        // round the listener
        write(&dir, "circle", l, &render_path(l, 16.0, |t| ((t / 8.0 * 360.0) % 360.0, 0.0)));
        // rising, then over the head
        write(
            &dir,
            "height",
            l,
            &render_path(l, 18.0, |t| {
                if t < 12.0 {
                    (t / 12.0 * 360.0, t / 12.0 * 90.0)
                } else {
                    let u = (t - 12.0) / 6.0; // front (0, 0) -> overhead (., 90) -> back (180, 0)
                    if u < 0.5 { (0.0, u * 2.0 * 90.0) } else { (180.0, (1.0 - u) * 2.0 * 90.0) }
                }
            }),
        );
        // the decoder on stereo
        let seg = RATE * 4;
        let mut d = Decoder::new(l, true);
        let mut up = vec![0.0f32; seg * 3 * ch];
        let (mut a, mut b) = (Pink::new(3), Pink::new(5));
        for i in 0..seg * 3 {
            let part = i / seg;
            let f = fade(i % seg, seg) * LEVEL;
            let (x, y) = (a.next() * f, b.next() * f);
            let (lft, rgt) = match part {
                0 => (x, x),
                1 => (x, y),
                _ => (x, -x),
            };
            d.add(lft, rgt, &mut up[i * ch..(i + 1) * ch]);
        }
        write(&dir, "upmix", l, &up);
        if std::ptr::eq(l, &L714) {
            // what an 8-channel device gets of the 7.1.4 render
            for (name, data) in [("walk", &walk), ("named", &nm), ("game", &gm), ("upmix", &up)] {
                write_as(&dir, &format!("7.1.4-as-7.1_{}", name), &L71, &fold(&L714, &L71, data));
            }
        }
    }
}
