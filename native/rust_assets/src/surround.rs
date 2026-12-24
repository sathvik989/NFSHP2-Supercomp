//! Native audio S5: the surround output (NATIVE_AUDIO/core.md section 8). The mixer (mixer.rs) makes today's stereo as
//! ever - that stays what PS2_DUMP_AUDIO, the checks and a stereo device get, to the bit - and, when a surround layout is
//! set, this fills the device's wider bus from the same batch:
//!
//! - "objects" (the default): every chip voice the game placed in the world (m_aVoice[slot].Type 4 = played with an
//!   azimuth, or an azimuth set since: SetChannelAzimuth, read once a frame by native/audio/surround.cpp; later S2b's
//!   world positions through `nfs_surround_voice_place`) is taken out of the stereo and panned on its own by its direction
//!   (audio_layout.rs: the lead's speaker zones from the Speakers tab, evened to constant power; heights by elevation; the
//!   tagged voices - speech, L C R, the own engine - keep VBAP at the lead's speaker angles); its loudness is the chip's (envelope x
//!   volume x master), without the stereo pan. What is left of the stereo (the music, the streams, the reverb's return,
//!   the menus, the port's own stereo voices) goes through the "surround from stereo" decoder with the centre kept out
//!   (centre = speech only: voices tagged so). Voices tagged as impacts also feed the LFE (low-passed at 120 Hz). The tags
//!   and the world places come from native/audio/surround.cpp (the lead's speaker rules, NATIVE_AUDIO_PLAN.md).
//! - "upmix": the whole stereo through the decoder, centre included (needs nothing from the game).
//!
//! Output only: nothing here is read back by the game, the IOP or the chip.

use crate::audio::Ours;
use crate::audio_layout::{fold_matrix, for_device, to_i16, Decoder, Layout, LowPass, Panner, WavFile, ALL, MAX_CHANNELS};
use crate::mixer::{VoiceFrame, FRAME_SAMPLES, FRAME_VOICES};
use crate::voices::Object;
use std::collections::HashMap;
use std::ffi::{c_char, CStr};
use std::sync::atomic::{AtomicBool, AtomicU8, Ordering};
use std::sync::Mutex;

/// voice tags (bus tags; S3 / S4 set them for their voices): what a voice is besides its position
pub const TAG_NONE: u8 = 0;
/// speech, the radio, countdowns, UI: the centre speaker may take it
pub const TAG_CENTRE: u8 = 1;
/// crashes, kerbs, landings: a send to the LFE as well
pub const TAG_IMPACT: u8 = 2;
/// the player's own engine in the chase cams: across the front left / right
pub const TAG_PLAYER: u8 = 3;
/// the player's own engine in the hood and bumper cams: from the back and the sides
pub const TAG_PLAYER_REAR: u8 = 4;
/// menu and HUD sounds (not speech): spread over left, centre, right
pub const TAG_LCR: u8 = 5;
/// the songs (the jukebox's stream): through the decoder like the rest of the stereo, or plain front left / right when
/// Music Surround is off (the Audio Mode row's advanced option, native/advanced_options.cpp)
pub const TAG_MUSIC: u8 = 6;

static MUSIC_SPREAD: AtomicBool = AtomicBool::new(true);

/// the own engine in the chase cams on a layout with wides: each wide's level against its front speaker's (the lead,
/// 2026-12-19: "a little tiny bit into the wides as well"); the whole keeps its loudness
const ENGINE_WIDE: f32 = 0.25;
/// the tunnels' echo on a layout with ceiling speakers: their share (the ear-height speakers keep sqrt(1 - x^2))
const ECHO_CEILING: f32 = 0.6;

/// the own engine's tag this frame (TAG_PLAYER / TAG_PLAYER_REAR, 0: none) for the port's own engine voices (voices.rs)
static ENGINE_TAG: AtomicU8 = AtomicU8::new(TAG_NONE);
/// in a race: the chip's bed is the reverb's return alone, which the game opens only under a roof (tunnels, bridges: SoundScape::
/// UpdateReverbAreas) - the tunnel sound, for the ceiling. Out of a race the bed may be a movie's sound: left alone.
static RACING: AtomicBool = AtomicBool::new(false);

/// (native/audio/surround.cpp, once a frame) the two above
#[no_mangle]
pub extern "C" fn nfs_surround_scene(engine_tag: u8, racing: bool) {
    ENGINE_TAG.store(engine_tag, Ordering::Relaxed);
    RACING.store(racing, Ordering::Relaxed);
}

/// a surround layout (or a dump) is on
pub fn active() -> bool {
    ACTIVE.load(Ordering::Relaxed)
}

/// Music Surround: the songs spread into the surrounds by the decoder (true, the default) or kept in the front left / right
#[no_mangle]
pub extern "C" fn nfs_surround_music_spread(on: bool) {
    MUSIC_SPREAD.store(on, Ordering::Relaxed);
}

#[derive(Clone, Copy, Default)]
struct VoiceInfo {
    /// the game's azimuth (m_aVoice[slot].Azimuth, u16 full circle) and whether the game placed the voice
    game_az: u16,
    game_placed: bool,
    /// a position from our own emitters (S2b): degrees
    placed: bool,
    az: f32,
    el: f32,
    tag: u8,
}

static VOICES: Mutex<[VoiceInfo; FRAME_VOICES]> = Mutex::new([VoiceInfo { game_az: 0, game_placed: false, placed: false, az: 0.0, el: 0.0, tag: 0 }; FRAME_VOICES]);

#[derive(Clone, Copy, PartialEq)]
enum Mode {
    Objects,
    Upmix,
}

/// one layout's render of the batches (its own smoothing and decoder state)
struct Renderer {
    layout: &'static Layout,
    mode: Mode,
    panner: Panner,
    decoder: Decoder,
    lfe: LowPass,
    cur: Vec<[f32; MAX_CHANNELS]>,
    seen: [bool; FRAME_VOICES],
    /// the port's own voices' gains, by their ids
    own: HashMap<u32, [f32; MAX_CHANNELS]>,
    buf: Vec<f32>,
    placed: u64,
    /// 3.1 and its ceiling versions: the stereo mix on the front pair, the speech alone taken out to the centre (the lead)
    plain: bool,
    /// the left / right ceiling channels, the wides next to the front pair
    tops: [Vec<usize>; 2],
    wides: Option<(usize, usize)>,
}

/// where a voice goes
struct Place {
    az: f32,
    el: f32,
    spread: f32,
    centre: bool,
    /// in the world, not speech: the lead's zones
    world: bool,
    wide: bool,
}

/// a voice by its tag and its stereo balance (-1 left .. 1 right); `place`: its direction when it has one
fn place_of(tag: u8, bal: f32, place: Option<(f32, f32)>) -> Place {
    let p = |az, el, spread, centre| Place { az, el, spread, centre, world: false, wide: false };
    match tag {
        // chase cams: front left / right as the game's stereo has it (and a little of the wides)
        TAG_PLAYER => Place { wide: true, ..p(bal * 30.0, 0.0, 0.0, false) },
        // hood / bumper: behind, a centred voice 180 +- 80 (the sides +-100 and both rears +-145 on 7.1, the
        // surrounds on 5.1), a left / right one towards its own side and back
        TAG_PLAYER_REAR => p(if bal < 0.0 { -180.0 - 60.0 * bal } else { 180.0 - 60.0 * bal }, 0.0, 160.0 - 120.0 * bal.abs(), false),
        TAG_LCR => p(bal * 30.0, 0.0, 60.0, true),
        // all speech: the centre, wherever the game had it
        TAG_CENTRE => p(0.0, 0.0, 0.0, true),
        _ => {
            // (no place: across the front, a centre pan straight ahead)
            let (az, el) = place.unwrap_or((bal * 30.0, 0.0));
            Place { world: place.is_some() && matches!(tag, TAG_NONE | TAG_IMPACT), ..p(az, el, 0.0, false) }
        }
    }
}

impl Renderer {
    fn new(layout: &'static Layout, mode: Mode) -> Self {
        Renderer {
            layout,
            mode,
            panner: Panner::new(layout),
            decoder: Decoder::new(layout, mode == Mode::Upmix),
            lfe: LowPass::new(120.0),
            cur: vec![[0.0; MAX_CHANNELS]; FRAME_VOICES],
            seen: [false; FRAME_VOICES],
            own: HashMap::new(),
            plain: layout.base() == "3.1",
            tops: [-1.0f32, 1.0].map(|side| (0..layout.channels()).filter(|&k| layout.speakers[k].el > 20.0 && layout.speakers[k].az * side > 0.0).collect()),
            wides: {
                let at = |n: &str| layout.speakers.iter().position(|s| s.name == n);
                at("FWL").zip(at("FWR"))
            },
            buf: vec![0.0; FRAME_SAMPLES * layout.channels()],
            placed: 0,
        }
    }

    fn target(&self, p: &Place, out: &mut [f32; MAX_CHANNELS]) {
        if !(p.world && self.panner.zone_gains(p.az, p.el, out)) {
            self.panner.gains(p.az, p.el, p.spread, p.centre, out);
        }
        if let (true, Some((l, r))) = (p.wide, self.wides) {
            let k = 1.0 / (1.0 + ENGINE_WIDE * ENGINE_WIDE).sqrt();
            out[l] += out[0] * ENGINE_WIDE;
            out[r] += out[1] * ENGINE_WIDE;
            out.iter_mut().for_each(|g| *g *= k);
        }
    }

    /// `stereo`: today's mix (the mixer's bus, `stride` channels a frame, front left / right first), the port's own voices
    /// (`objects`) in it
    fn batch(&mut self, f: &VoiceFrame, ours: Option<&Ours>, objects: &[Object], stereo: &[i32], stride: usize, voices: &[VoiceInfo; FRAME_VOICES]) {
        let ch = self.layout.channels();
        self.buf.iter_mut().for_each(|x| *x = 0.0);
        let mut rest = [[0.0f32; 2]; FRAME_SAMPLES];
        for n in 0..FRAME_SAMPLES {
            rest[n] = [stereo[n * stride] as f32, stereo[n * stride + 1] as f32];
        }
        let mut lfe_in = [0.0f32; FRAME_SAMPLES];
        let mut seen = [false; FRAME_VOICES];
        let spread = MUSIC_SPREAD.load(Ordering::Relaxed);
        if self.mode == Mode::Objects {
            let mut target = [0.0f32; MAX_CHANNELS];
            for v in &f.voice[..(f.voices as usize).min(FRAME_VOICES)] {
                let c = (v.core & 1) as usize;
                let slot = c * 24 + (v.index as usize).min(23);
                let info = &voices[slot];
                if !(info.placed || info.game_placed || info.tag != TAG_NONE) || v.route & 3 == 0 {
                    continue;
                }
                let up = info.placed && info.el > 0.0 && self.panner.has_heights();
                if self.plain && !(info.tag == TAG_CENTRE || info.tag == TAG_IMPACT || up) {
                    continue; // (3.1: left in the stereo)
                }
                if info.tag == TAG_MUSIC && spread {
                    continue; // (left in the stereo the decoder gets)
                }
                // its share of today's stereo
                let (samples, out, vol) = ours.and_then(|o| o.get(v.core, v.index)).unwrap_or((v.samples, &v.out, &v.vol));
                let samples = (samples as usize).min(FRAME_SAMPLES);
                let m = [f.master[c][0] as f32 / 32768.0, f.master[c][1] as f32 / 32768.0];
                let mut lr = [[0.0f32; 2]; FRAME_SAMPLES];
                let mut mono = [0.0f32; FRAME_SAMPLES];
                let (mut l, mut r) = (0.0f32, 0.0f32);
                for n in 0..samples {
                    let x = out[n] as f32;
                    for side in 0..2 {
                        if v.route & (1 << side) != 0 {
                            lr[n][side] = x * vol[n][side] as f32 / 32768.0 * m[side];
                        }
                    }
                    mono[n] = (lr[n][0] * lr[n][0] + lr[n][1] * lr[n][1]).sqrt().copysign(x);
                    l += (vol[n][0] as f32 * m[0]).abs();
                    r += (vol[n][1] as f32 * m[1]).abs();
                }
                if info.tag == TAG_IMPACT {
                    for n in 0..samples {
                        lfe_in[n] += 0.7 * mono[n];
                    }
                    if self.plain {
                        continue;
                    }
                }
                for n in 0..samples {
                    rest[n][0] -= lr[n][0];
                    rest[n][1] -= lr[n][1];
                }
                if info.tag == TAG_MUSIC {
                    // Music Surround off: out of the decoder's stereo, straight to the front left / right
                    for n in 0..samples {
                        self.buf[n * ch] += lr[n][0];
                        self.buf[n * ch + 1] += lr[n][1];
                    }
                    continue;
                }
                // the voice's own stereo balance (for voices the game played by pan: speech, the radio, 2D one-shots, the
                // player's engine pairs)
                let bal = if l + r > 0.0 { r.atan2(l) / std::f32::consts::FRAC_PI_4 - 1.0 } else { 0.0 };
                let place = if info.placed {
                    Some((info.az, info.el))
                } else {
                    info.game_placed.then(|| (info.game_az as f32 * (360.0 / 65536.0), 0.0))
                };
                self.target(&place_of(info.tag, bal, place), &mut target);
                if !self.seen[slot] {
                    self.cur[slot] = target;
                }
                pan(&mut self.buf, ch, &mono[..samples], &self.cur[slot], &target);
                self.cur[slot] = target;
                seen[slot] = true;
                self.placed += 1;
            }
            // the port's own voices: the player's native engine as the game's own, the others where their pan has them (split
            // screen: their player's side, as the game's own voices there); 3.1: left in the stereo
            if !self.plain {
                let tag = ENGINE_TAG.load(Ordering::Relaxed);
                self.own.retain(|id, _| objects.iter().any(|o| o.id == *id));
                for o in objects {
                    let mut mono = [0.0f32; FRAME_SAMPLES];
                    for n in 0..FRAME_SAMPLES {
                        let [l, r] = o.lr[n];
                        rest[n][0] -= l;
                        rest[n][1] -= r;
                        mono[n] = (l * l + r * r).sqrt().copysign(l + r);
                    }
                    let own_engine = o.class == 0 && o.owner == 0 && tag != TAG_NONE;
                    let place = if own_engine { place_of(tag, o.pan, None) } else { place_of(TAG_NONE, o.pan, Some((o.pan * 90.0, 0.0))) };
                    self.target(&place, &mut target);
                    let cur = *self.own.get(&o.id).unwrap_or(&target);
                    pan(&mut self.buf, ch, &mono, &cur, &target);
                    self.own.insert(o.id, target);
                }
            }
            // the tunnels' echo: part of it to the ceiling, each side its own
            if RACING.load(Ordering::Relaxed) && !self.tops[0].is_empty() {
                let ear = (1.0 - ECHO_CEILING * ECHO_CEILING).sqrt();
                for n in 0..FRAME_SAMPLES {
                    for side in 0..2 {
                        let mut echo = 0.0f32;
                        for c in 0..2 {
                            let bed = ours.map_or(f.bed[c][n][side], |o| o.bed(f, c, n, side));
                            echo += bed as f32 * f.master[c][side] as f32 / 32768.0;
                        }
                        if echo != 0.0 {
                            rest[n][side] -= echo * (1.0 - ear);
                            let g = ECHO_CEILING / (self.tops[side].len() as f32).sqrt();
                            for &k in &self.tops[side] {
                                self.buf[n * ch + k] += echo * g;
                            }
                        }
                    }
                }
            }
        }
        self.seen = seen;
        for n in 0..FRAME_SAMPLES {
            if self.plain {
                self.buf[n * ch] += rest[n][0];
                self.buf[n * ch + 1] += rest[n][1];
            } else {
                self.decoder.add(rest[n][0], rest[n][1], &mut self.buf[n * ch..(n + 1) * ch]);
            }
        }
        if let Some(l) = self.panner.lfe {
            for n in 0..FRAME_SAMPLES {
                let x = self.buf[n * ch + l] + lfe_in[n];
                self.buf[n * ch + l] = self.lfe.run(x);
            }
        }
    }
}

/// `mono` onto the `ch` channels of `buf`, its gains eased from `from` to `to` over a batch
fn pan(buf: &mut [f32], ch: usize, mono: &[f32], from: &[f32; MAX_CHANNELS], to: &[f32; MAX_CHANNELS]) {
    for (n, &x) in mono.iter().enumerate() {
        let t = (n + 1) as f32 / FRAME_SAMPLES as f32;
        for k in 0..ch {
            buf[n * ch + k] += x * (from[k] + (to[k] - from[k]) * t);
        }
    }
}

struct Dump {
    r: Renderer,
    wav: WavFile,
    out: Vec<i16>,
}

struct Surround {
    /// the chosen layout's render (for the device; made with no device too, so its cost shows in every run)
    main: Option<Renderer>,
    /// main's layout folded onto the device's, when the device has fewer channels (or another order: 14 is always the whole 9.1.4)
    fold: Option<(Vec<f32>, usize)>,
    dumps: Vec<Dump>,
    stereo: Option<WavFile>,
    ns: u64,
    batches: u64,
    /// voice-batches panned as objects / all voice-batches (main's)
    placed: u64,
    voices: u64,
    mode: Mode,
}

static SURROUND: Mutex<Option<Surround>> = Mutex::new(None);
static ACTIVE: AtomicBool = AtomicBool::new(false);

fn cstr(p: *const c_char) -> Option<String> {
    if p.is_null() {
        return None;
    }
    let s = unsafe { CStr::from_ptr(p) }.to_string_lossy().trim().to_string();
    (!s.is_empty()).then_some(s)
}

/// The lead's speaker profiles: the Speakers tab's saved file when there is one (NFS_SPEAKER_RULES=<file>, else the tab's
/// own place: data/tuning/speakers/speaker_rules.json), else the built-in ones; evened to
/// constant power unless the file says "even": false or NFS_AUDIO_ZONES_RAW=1. Once a run.
fn load_speaker_rules() {
    static DONE: AtomicBool = AtomicBool::new(false);
    if DONE.swap(true, Ordering::Relaxed) {
        return;
    }
    let raw = std::env::var("NFS_AUDIO_ZONES_RAW").map(|v| v == "1").unwrap_or(false);
    crate::audio_layout::set_raw(raw);
    let path = std::env::var("NFS_SPEAKER_RULES").ok().filter(|p| !p.trim().is_empty()).or_else(|| {
        let p = String::from("data/tuning/speakers/speaker_rules.json");
        std::path::Path::new(&p).exists().then_some(p)
    });
    let show = |p: &crate::audio_layout::Profiles| {
        let f = |zs: &[(&str, crate::audio_layout::Zone)]| zs.iter().map(|(n, z)| format!("{} {}-{}-{} ({} %)", n, z.start, z.peak, z.end, z.edge)).collect::<Vec<_>>().join(", ");
        format!("5.1: {}; 7.1: {}; 9.1: {}; {}", f(&p.p51), f(&p.p71), f(&p.p91), if p.even && !raw { "even (constant power)" } else { "raw levels" })
    };
    match path {
        Some(path) => match crate::audio_layout::load_profiles(&path) {
            Ok(p) => eprintln!("[surround] speaker profiles from {} ({})", path, show(&p)),
            Err(e) => eprintln!("[surround] {}: {} - the built-in speaker profiles ({})", path, e, show(&crate::audio_layout::DEFAULT_PROFILES)),
        },
        None => eprintln!("[surround] the built-in speaker profiles ({})", show(&crate::audio_layout::DEFAULT_PROFILES)),
    }
}

/// The setting: `layout` (NFS_AUDIO_LAYOUT: stereo, 3.1 .. 9.1.4: audio_layout.rs ALL; null / "stereo": today's stereo, nothing
/// changes), `mode` (NFS_AUDIO_SURROUND: objects | upmix), `dump` (NFS_AUDIO_SURROUND_DUMP=<dir>: every layout of the same
/// batches into <dir>/<layout>.wav, plus stereo.wav = today's mix). Returns the channel count to open the device with.
#[no_mangle]
pub extern "C" fn nfs_surround_configure(layout: *const c_char, mode: *const c_char, dump: *const c_char) -> u32 {
    load_speaker_rules();
    let mode = match cstr(mode).as_deref() {
        Some("upmix") | Some("stereo") => Mode::Upmix,
        _ => Mode::Objects,
    };
    let layout = cstr(layout).and_then(|n| {
        let l = crate::audio_layout::by_name(&n);
        if l.is_none() {
            eprintln!("[surround] NFS_AUDIO_LAYOUT={} is not a layout ({}): stereo", n, ALL.map(|l| l.name).join(", "));
        }
        l
    });
    let main = layout.filter(|l| l.channels() > 2);
    let mut dumps = Vec::new();
    let mut stereo = None;
    if let Some(dir) = cstr(dump) {
        let _ = std::fs::create_dir_all(&dir);
        for l in ALL.iter().copied().filter(|l| l.channels() > 2) {
            let path = format!("{}/{}.wav", dir, l.name);
            match WavFile::create(&path, l) {
                Ok(wav) => dumps.push(Dump { r: Renderer::new(l, mode), wav, out: vec![0; FRAME_SAMPLES * l.channels()] }),
                Err(e) => eprintln!("[surround] cannot write {}: {}", path, e),
            }
        }
        stereo = WavFile::create(&format!("{}/stereo.wav", dir), &crate::audio_layout::STEREO).ok();
        eprintln!("[surround] writing every layout of the same sound to {}/ ({}; {})", dir, ALL.map(|l| l.name).join(", "), if mode == Mode::Upmix { "upmix" } else { "objects" });
    }
    let active = main.is_some() || !dumps.is_empty();
    let device = main.map(|l| l.device).unwrap_or(2);
    if let Some(l) = main {
        eprintln!(
            "[surround] layout {} ({} channels), {}",
            l.name,
            l.channels(),
            if mode == Mode::Upmix { "surround from the game's stereo" } else { "placed voices panned by their direction, the rest from the stereo" }
        );
    }
    *SURROUND.lock().unwrap() = Some(Surround { main: main.map(|l| Renderer::new(l, mode)), fold: None, dumps, stereo, ns: 0, batches: 0, placed: 0, voices: 0, mode });
    ACTIVE.store(active, Ordering::Relaxed);
    device
}

/// The layout changed while running (the game's Audio Mode row, audio/audio_menu.cpp): `layout` as NFS_AUDIO_LAYOUT's
/// values ("stereo": no surround render, today's stereo). Returns the channel count for the device (2 / 6 / 8 / 14).
#[no_mangle]
pub extern "C" fn nfs_surround_set_layout(layout: *const c_char) -> u32 {
    let l = cstr(layout).and_then(|n| crate::audio_layout::by_name(&n)).filter(|l| l.channels() > 2);
    if l.is_some() {
        load_speaker_rules();
    }
    let mut guard = SURROUND.lock().unwrap();
    let s = guard.get_or_insert_with(|| Surround {
        main: None,
        fold: None,
        dumps: Vec::new(),
        stereo: None,
        ns: 0,
        batches: 0,
        placed: 0,
        voices: 0,
        mode: match std::env::var("NFS_AUDIO_SURROUND").as_deref() {
            Ok("upmix") => Mode::Upmix,
            _ => Mode::Objects,
        },
    });
    if s.main.as_ref().map(|r| r.layout.name) != l.map(|l| l.name) {
        s.main = l.map(|l| Renderer::new(l, s.mode));
        s.fold = None;
        eprintln!("[surround] layout {} from now on", l.map(|l| l.name).unwrap_or("stereo"));
    }
    ACTIVE.store(s.main.is_some() || !s.dumps.is_empty(), Ordering::Relaxed);
    l.map(|l| l.device).unwrap_or(2)
}

/// Once a frame (the game thread): the game's own placement of its 48 voices (m_aVoice: Azimuth, and whether it placed
/// the voice). Read-only copies.
#[no_mangle]
pub extern "C" fn nfs_surround_voices(azimuth: *const u16, placed: *const u8, count: u32) {
    if !ACTIVE.load(Ordering::Relaxed) || azimuth.is_null() || placed.is_null() {
        return;
    }
    let n = (count as usize).min(FRAME_VOICES);
    let (az, pl) = unsafe { (std::slice::from_raw_parts(azimuth, n), std::slice::from_raw_parts(placed, n)) };
    let mut v = VOICES.lock().unwrap();
    for i in 0..n {
        v[i].game_az = az[i];
        v[i].game_placed = pl[i] != 0;
    }
}

/// (for S2b's emitters) a voice's direction from the listener, degrees (azimuth right-positive, elevation up); `on` false
/// gives the voice back to the game's azimuth
#[no_mangle]
pub extern "C" fn nfs_surround_voice_place(slot: u32, on: bool, azimuth: f32, elevation: f32) {
    if let Some(v) = VOICES.lock().unwrap().get_mut(slot as usize) {
        v.placed = on;
        v.az = azimuth;
        v.el = elevation;
    }
}

/// (native/audio/surround.cpp, once a frame) a voice's tag: TAG_NONE 0, TAG_CENTRE 1 (speech / radio), TAG_IMPACT 2 (LFE
/// send), TAG_PLAYER 3 (own engine, chase: front L / R), TAG_PLAYER_REAR 4 (own engine, hood / bumper: back + sides), TAG_LCR 5
/// (menu / HUD sounds over L C R)
#[no_mangle]
pub extern "C" fn nfs_surround_voice_tag(slot: u32, tag: u8) {
    if let Some(v) = VOICES.lock().unwrap().get_mut(slot as usize) {
        v.tag = tag;
    }
}

/// One batch (the mixer, the sound thread): today's stereo in `stereo` (the mixer's bus, `stride` channels a frame); fills
/// `device` (FRAME_SAMPLES x `device_channels`, may be null) and the dumps. False: not active, the caller fills the device
/// bus as before.
pub fn batch(f: &VoiceFrame, ours: Option<&Ours>, objects: &[Object], stereo: &[i32], stride: usize, device: *mut i16, device_channels: usize) -> bool {
    if !ACTIVE.load(Ordering::Relaxed) {
        return false;
    }
    let t0 = std::time::Instant::now();
    let voices = *VOICES.lock().unwrap();
    let mut guard = SURROUND.lock().unwrap();
    let Some(s) = guard.as_mut() else { return false };
    let mut wrote = false;
    s.voices += f.voices.min(FRAME_VOICES as u32) as u64;
    if let Some(r) = s.main.as_mut() {
        r.batch(f, ours, objects, stereo, stride, &voices);
        if !device.is_null() && device_channels > 2 {
            let out = unsafe { std::slice::from_raw_parts_mut(device, FRAME_SAMPLES * device_channels) };
            let ch = r.layout.channels();
            if std::ptr::eq(r.layout, for_device(device_channels)) {
                for (o, x) in out.iter_mut().zip(r.buf.iter()) {
                    *o = to_i16(*x);
                }
            } else {
                if s.fold.as_ref().map(|f| f.1) != Some(device_channels) {
                    eprintln!("[surround] {} onto the device's {} channels ({})", r.layout.name, device_channels, for_device(device_channels).name);
                    s.fold = Some((fold_matrix(r.layout, for_device(device_channels)), device_channels));
                }
                let (m, _) = s.fold.as_ref().unwrap();
                let dc = for_device(device_channels).channels().min(device_channels);
                for n in 0..FRAME_SAMPLES {
                    for j in 0..device_channels {
                        let mut x = 0.0;
                        if j < dc {
                            for i in 0..ch {
                                x += r.buf[n * ch + i] * m[i * dc + j];
                            }
                        }
                        out[n * device_channels + j] = to_i16(x);
                    }
                }
            }
            wrote = true;
        }
    }
    for d in s.dumps.iter_mut() {
        d.r.batch(f, ours, objects, stereo, stride, &voices);
        for (o, x) in d.out.iter_mut().zip(d.r.buf.iter()) {
            *o = to_i16(*x);
        }
        d.wav.write(&d.out);
    }
    if let Some(w) = s.stereo.as_mut() {
        let mut o = [0i16; FRAME_SAMPLES * 2];
        for n in 0..FRAME_SAMPLES {
            o[n * 2] = stereo[n * stride].clamp(-32768, 32767) as i16;
            o[n * 2 + 1] = stereo[n * stride + 1].clamp(-32768, 32767) as i16;
        }
        w.write(&o);
    }
    s.ns += t0.elapsed().as_nanos() as u64;
    s.batches += 1;
    wrote
}

/// at the end of the run: what it cost, the files
#[no_mangle]
pub extern "C" fn nfs_surround_finish() {
    let mut guard = SURROUND.lock().unwrap();
    let Some(s) = guard.as_mut() else { return };
    let placed = s.main.as_ref().or(s.dumps.first().map(|d| &d.r)).map(|r| r.placed).unwrap_or(0);
    if s.voices > 0 {
        eprintln!("[surround] {:.1} % of the chip's voice-batches panned as placed objects ({} of {})", placed as f64 * 100.0 / s.voices as f64, placed, s.voices);
    }
    if s.batches > 0 {
        eprintln!(
            "[surround] {} batches, {:.2} us a batch on the sound thread ({}{} dump layouts)",
            s.batches,
            s.ns as f64 / s.batches as f64 / 1000.0,
            s.main.as_ref().map(|r| format!("{} + ", r.layout.name)).unwrap_or_default(),
            s.dumps.len()
        );
    }
    for d in s.dumps.drain(..) {
        eprintln!("[surround] wrote {} ({:.2} s, {} channels)", d.wav.path, d.wav.seconds(), d.r.layout.channels());
    }
    if let Some(w) = s.stereo.take() {
        eprintln!("[surround] wrote {} ({:.2} s)", w.path, w.seconds());
    }
}
