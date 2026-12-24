//! Native audio S5 (NATIVE_AUDIO_PLAN.md "The lead's design guide for S5", NATIVE_AUDIO/core.md section 8): the speaker
//! layouts, the object panner, the fold-down and the "surround from stereo" decoder. Pure maths, no game and no device: the
//! mixer's surround (surround.rs) and the test-signal tool (tools/surround_test.rs, built alone with rustc) both use it.
//!
//! Angles in degrees: azimuth 0 straight ahead, positive to the RIGHT (clockwise seen from above: the game's own sense,
//! SetChannelAzimuth's 0..0x4000 pans right), -180..180; elevation 0 at ear height, 90 overhead.
//!
//! - Layouts: the speakers in the order of WAVE_FORMAT_EXTENSIBLE's channel mask (= SDL's order for 5.1 / 7.1), at the
//!   lead's angles (5.1 surrounds 110; 7.1 sides 100, rears 145; 9.1 wides 60; heights at +-45 / +-135, 45 up).
//! - The panner: VBAP (Pulkki 1997) between the two neighbouring speakers of the ear-height ring, constant power; a layout
//!   with heights splits a raised source between its ear ring and its height ring (layered VBAP: cos / sin of the
//!   elevation over 0..45 degrees, the height ring alone above 45, all four heights alike at 90). The centre speaker joins
//!   the ring only for centre-allowed sources (speech, UI: the lead's rule "centre = speech / UI only"); the LFE never
//!   (it gets sends, not panning).
//! - The lead's speaker zones (NATIVE_AUDIO_PLAN.md "The lead's speaker profiles", the workbench's Speakers tab,
//!   workbench_code/scripts/speakers_page.py zoneLevel / levels / speakers): for the voices placed in the world, in place of
//!   VBAP on the ear ring. Per layout, per speaker pair (mirrored): a zone (start, peak, end in degrees from straight ahead,
//!   0..180, and an edge level in %); silent outside it, linear from the edge level at start to 1 at peak and back to the
//!   edge level at end. The speaker on the source's side takes it (both at exactly 0 / 180). The lead's decision on overlaps
//!   (2026-12-19): the zones set the DIRECTION, the loudness stays even all round - the gains scaled by 1 / sqrt(sum g^2)
//!   (constant power: anywhere as loud as one speaker at 100 %); a gap between zones takes the nearest zone's speaker at its
//!   edge level (the game only; the tab gives silence there). "even": false in the file (state.even, one for all), or NFS_AUDIO_ZONES_RAW=1 for all, keeps the raw levels (for
//!   comparing). Built in: his numbers of 2026-12-18 23:50; a speaker_rules.json saved by the tab overrides them.
//! - The fold-down: any layout onto a smaller one by panning each of its speakers, as a source at the speaker's own
//!   direction, onto the smaller one (heights fold to the ear ring at their azimuth, the LFE to the LFE or nowhere).
//! - The decoder: stereo -> surround for sources with no position (the music, the reverb's return, the port's stereo
//!   voices, or the whole game in "upmix" mode): a passive matrix steered by the L / R correlation; the surrounds delayed
//!   10 ms and low-passed so front images stay in front.

use std::f32::consts::PI;

pub const MAX_CHANNELS: usize = 14;

#[derive(Clone, Copy)]
pub struct Speaker {
    pub name: &'static str,
    pub az: f32,
    pub el: f32,
    pub lfe: bool,
}

const fn sp(name: &'static str, az: f32, el: f32) -> Speaker {
    Speaker { name, az, el, lfe: false }
}
const LFE: Speaker = Speaker { name: "LFE", az: 0.0, el: 0.0, lfe: true };

pub struct Layout {
    /// the setting's value (NFS_AUDIO_LAYOUT)
    pub name: &'static str,
    pub speakers: &'static [Speaker],
    /// WAVE_FORMAT_EXTENSIBLE dwChannelMask
    pub mask: u32,
    /// the channel count asked of the sound device for it: 2, 6 (3.1's four in 5.1's first four places) or 8 through SDL2;
    /// 14 for every layout with ceiling speakers or wides: the whole 9.1.4 with each channel labelled (the host's ALSA path),
    /// when the device has them, else 8 and the layout folded down to 7.1
    pub device: u32,
}

impl Layout {
    pub fn channels(&self) -> usize {
        self.speakers.len()
    }
    pub fn has_centre(&self) -> bool {
        self.speakers.iter().any(|s| s.name == "FC")
    }
    /// the ear-height part of the name: "3.1", "5.1", "7.1", "9.1" ("stereo" for stereo)
    pub fn base(&self) -> &'static str {
        if self.name.len() > 3 && self.name.as_bytes()[1] == b'.' { &self.name[..3] } else { self.name }
    }
}

// The full layout is 9.1.4 (the lead, 2026-12-19: "a proper 9.1.4 implementation ... then it is just taking out speakers"):
// every other one is a shorter list of the same speakers, each panned for itself, so what a missing speaker would have
// played goes to its neighbours. The order is WAVE_FORMAT_EXTENSIBLE's. It has no "wide" bit: the wides sit in the front-left /
// right-of-centre slots (0x40 / 0x80), the usual stand-in; nor one for the two ceiling speakers of a ".2" (straight above the
// sides): they use the front ceiling pair's bits.
const FL: Speaker = sp("FL", -30.0, 0.0);
const FR: Speaker = sp("FR", 30.0, 0.0);
const FC: Speaker = sp("FC", 0.0, 0.0);
const BL: Speaker = sp("BL", -145.0, 0.0);
const BR: Speaker = sp("BR", 145.0, 0.0);
const FWL: Speaker = sp("FWL", -60.0, 0.0);
const FWR: Speaker = sp("FWR", 60.0, 0.0);
const SL: Speaker = sp("SL", -100.0, 0.0);
const SR: Speaker = sp("SR", 100.0, 0.0);
/// 5.1's only surround pair
const SL5: Speaker = sp("SL", -110.0, 0.0);
const SR5: Speaker = sp("SR", 110.0, 0.0);
const TSL: Speaker = sp("TSL", -90.0, 45.0);
const TSR: Speaker = sp("TSR", 90.0, 45.0);
const TFL: Speaker = sp("TFL", -45.0, 45.0);
const TFR: Speaker = sp("TFR", 45.0, 45.0);
const TBL: Speaker = sp("TBL", -135.0, 45.0);
const TBR: Speaker = sp("TBR", 135.0, 45.0);
const TOP2: u32 = 0x5000;
const TOP4: u32 = 0x2D000;

pub static STEREO: Layout = Layout { name: "stereo", speakers: &[FL, FR], mask: 0x3, device: 2 };
pub static L31: Layout = Layout { name: "3.1", speakers: &[FL, FR, FC, LFE], mask: 0xF, device: 6 };
pub static L312: Layout = Layout { name: "3.1.2", speakers: &[FL, FR, FC, LFE, TSL, TSR], mask: 0xF | TOP2, device: 14 };
pub static L314: Layout = Layout { name: "3.1.4", speakers: &[FL, FR, FC, LFE, TFL, TFR, TBL, TBR], mask: 0xF | TOP4, device: 14 };
pub static L51: Layout = Layout { name: "5.1", speakers: &[FL, FR, FC, LFE, SL5, SR5], mask: 0x60F, device: 6 };
pub static L512: Layout = Layout { name: "5.1.2", speakers: &[FL, FR, FC, LFE, SL5, SR5, TSL, TSR], mask: 0x60F | TOP2, device: 14 };
pub static L514: Layout = Layout { name: "5.1.4", speakers: &[FL, FR, FC, LFE, SL5, SR5, TFL, TFR, TBL, TBR], mask: 0x60F | TOP4, device: 14 };
pub static L71: Layout = Layout { name: "7.1", speakers: &[FL, FR, FC, LFE, BL, BR, SL, SR], mask: 0x63F, device: 8 };
pub static L712: Layout = Layout { name: "7.1.2", speakers: &[FL, FR, FC, LFE, BL, BR, SL, SR, TSL, TSR], mask: 0x63F | TOP2, device: 14 };
pub static L714: Layout = Layout { name: "7.1.4", speakers: &[FL, FR, FC, LFE, BL, BR, SL, SR, TFL, TFR, TBL, TBR], mask: 0x63F | TOP4, device: 14 };
pub static L91: Layout = Layout { name: "9.1", speakers: &[FL, FR, FC, LFE, BL, BR, FWL, FWR, SL, SR], mask: 0x6FF, device: 14 };
pub static L912: Layout = Layout { name: "9.1.2", speakers: &[FL, FR, FC, LFE, BL, BR, FWL, FWR, SL, SR, TSL, TSR], mask: 0x6FF | TOP2, device: 14 };
pub static L914: Layout = Layout { name: "9.1.4", speakers: &[FL, FR, FC, LFE, BL, BR, FWL, FWR, SL, SR, TFL, TFR, TBL, TBR], mask: 0x6FF | TOP4, device: 14 };

pub static ALL: [&Layout; 13] = [&STEREO, &L31, &L312, &L314, &L51, &L512, &L514, &L71, &L712, &L714, &L91, &L912, &L914];

pub fn by_name(name: &str) -> Option<&'static Layout> {
    let n = name.trim().to_ascii_lowercase();
    let n = match n.as_str() {
        "2" | "2.0" => "stereo",
        "6" | "5.1" => "5.1",
        "8" | "7.1" => "7.1",
        "12" | "7.1.4" => "7.1.4",
        "10" | "9.1" | "9.1w" => "9.1",
        "14" => "9.1.4",
        other => other,
    };
    ALL.iter().copied().find(|l| l.name == n)
}

/// the device layout for a channel count (what a device opened with)
pub fn for_device(channels: usize) -> &'static Layout {
    match channels {
        6 => &L51,
        8 => &L71,
        12 => &L714,
        14 => &L914,
        _ => &STEREO,
    }
}

fn wrap(a: f32) -> f32 {
    let mut a = a % 360.0;
    if a < -180.0 {
        a += 360.0;
    }
    if a >= 180.0 {
        a -= 360.0;
    }
    a
}

/// one ring of speakers (ear height or the heights): (channel, azimuth) sorted by azimuth
struct Ring(Vec<(usize, f32)>);

impl Ring {
    fn new(mut v: Vec<(usize, f32)>) -> Self {
        v.sort_by(|a, b| a.1.partial_cmp(&b.1).unwrap());
        Ring(v)
    }

    /// constant-power gains for a source at `az`, scaled by `scale`, added into `out`
    fn add(&self, az: f32, scale: f32, out: &mut [f32]) {
        let r = &self.0;
        match r.len() {
            0 => return,
            1 => {
                out[r[0].0] += scale;
                return;
            }
            _ => {}
        }
        let az = wrap(az);
        // the pair around az: the last speaker at or left of it, and the next one (wrapping past the back)
        let mut i = r.len() - 1;
        for (k, s) in r.iter().enumerate() {
            if s.1 <= az {
                i = k;
            }
        }
        let j = (i + 1) % r.len();
        let (a1, a2) = (r[i].1, r[j].1);
        let span = (a2 - a1).rem_euclid(360.0);
        let t = (az - a1).rem_euclid(360.0);
        let span = if span == 0.0 { 360.0 } else { span };
        let (g1, g2) = if span < 170.0 {
            // VBAP: p = g1 l1 + g2 l2, solved in the plane
            let (c1, s1) = (a1.to_radians().cos(), a1.to_radians().sin());
            let (c2, s2) = (a2.to_radians().cos(), a2.to_radians().sin());
            let (pc, ps) = (az.to_radians().cos(), az.to_radians().sin());
            let det = c1 * s2 - c2 * s1;
            let g1 = (pc * s2 - c2 * ps) / det;
            let g2 = (c1 * ps - pc * s1) / det;
            (g1.max(0.0), g2.max(0.0))
        } else {
            // a gap wider than VBAP can span (the stereo pair seen from behind): a constant-power crossfade over the angle
            let x = (t / span).clamp(0.0, 1.0) * PI / 2.0;
            (x.cos(), x.sin())
        };
        let norm = (g1 * g1 + g2 * g2).sqrt().max(1e-9);
        out[r[i].0] += scale * g1 / norm;
        out[r[j].0] += scale * g2 / norm;
    }
}

/// one speaker pair's zone (the Speakers tab's: degrees from straight ahead at the car's centre, edge level in %)
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Zone {
    pub start: f32,
    pub peak: f32,
    pub end: f32,
    pub edge: f32,
}

const fn zn(start: f32, peak: f32, end: f32, edge: f32) -> Zone {
    Zone { start, peak, end, edge }
}

impl Zone {
    /// the level at `a` (0..180): speakers_page.py's zoneLevel, line for line
    pub fn level(&self, a: f32) -> f32 {
        if a < self.start || a > self.end {
            return 0.0;
        }
        let e = self.edge / 100.0;
        if a <= self.peak {
            let w = self.peak - self.start;
            return if w <= 0.0 { 1.0 } else { e + (1.0 - e) * (a - self.start) / w };
        }
        let w = self.end - self.peak;
        if w <= 0.0 { 1.0 } else { 1.0 - (1.0 - e) * (a - self.peak) / w }
    }
}

/// A pair's share for its speaker on side `sd`: the source's side takes it all, but across straight ahead (the pair whose zone
/// starts there) and straight behind (the one whose zone ends there) the two speakers blend, constant power, from one to the
/// other (the lead 2026-12-19: a car crossing ahead jumped from right to left). `blend`: how far from each, in degrees.
fn share(z: &Zone, blend: (f32, f32), sa: f32, a: f32, sd: i8) -> f32 {
    let s = sa * sd as f32; // (positive: the source is on this speaker's side)
    let x = if z.start <= 0.0 && a < blend.0 {
        s / blend.0
    } else if z.end >= 180.0 && 180.0 - a < blend.1 {
        s.signum() * (180.0 - a) / blend.1
    } else {
        s.signum()
    };
    ((x + 1.0) * PI / 4.0).sin()
}

/// The lead's speaker profiles: (the tab's profile name, its zones in the tab's order: (zone name, zone))
#[derive(Clone, Debug, PartialEq)]
pub struct Profiles {
    pub p51: [(&'static str, Zone); 2],
    pub p71: [(&'static str, Zone); 3],
    pub p91: [(&'static str, Zone); 4],
    /// the four ceiling speakers of every ".4" layout (a ".2" has one a side: nothing to share between)
    pub ceiling: [(&'static str, Zone); 2],
    /// constant power (the tab's state.even, the default); false = the raw levels
    pub even: bool,
}

/// the built-in default: the lead's numbers from the Speakers tab, 2026-12-18 23:50
pub const DEFAULT_PROFILES: Profiles = Profiles {
    p51: [("front", zn(0.0, 0.0, 70.0, 40.0)), ("surround", zn(60.0, 110.0, 180.0, 40.0))],
    p71: [("front", zn(0.0, 0.0, 55.0, 40.0)), ("side", zn(30.0, 85.0, 140.0, 40.0)), ("rear", zn(112.5, 180.0, 180.0, 40.0))],
    p91: [("front", zn(0.0, 0.0, 49.0, 45.0)), ("wide", zn(45.0, 60.0, 80.0, 45.0)), ("side", zn(70.0, 100.0, 130.0, 40.0)), ("rear", zn(112.5, 180.0, 180.0, 40.0))],
    ceiling: [("front", zn(0.0, 45.0, 135.0, 10.0)), ("rear", zn(45.0, 135.0, 180.0, 10.0))],
    even: true,
};

static RAW: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// NFS_AUDIO_ZONES_RAW=1: every profile's raw levels (no evening), for comparing
pub fn set_raw(raw: bool) {
    RAW.store(raw, std::sync::atomic::Ordering::Relaxed);
}

static PROFILES: std::sync::Mutex<Option<Profiles>> = std::sync::Mutex::new(None);

/// the profiles in use (an override from load_profiles / set_profiles, else the built-in ones)
pub fn profiles() -> Profiles {
    PROFILES.lock().unwrap().clone().unwrap_or(DEFAULT_PROFILES)
}

pub fn set_profiles(p: Profiles) {
    *PROFILES.lock().unwrap() = Some(p);
}

impl Profiles {
    /// whether a layout's profile is evened (constant power)
    pub fn even_for(&self, _layout: &Layout) -> bool {
        self.even && !RAW.load(std::sync::atomic::Ordering::Relaxed)
    }

    /// a layout's zones by its ear-height part: the ceiling versions use the same ones; stereo and 3.1 none
    pub fn for_layout(&self, layout: &Layout) -> &[(&'static str, Zone)] {
        match layout.base() {
            "5.1" => &self.p51,
            "7.1" => &self.p71,
            "9.1" => &self.p91,
            _ => &[],
        }
    }

    /// From the tab's saved file ({"state": {"profiles": {"5.1": {"front": {"start", "peak", "end", "edge"}, ...}}}}): every
    /// zone it has replaces the built-in one; a missing profile / zone / field keeps the built-in value (as the tab does).
    /// Returns the profiles and what was taken from the file.
    pub fn from_json(text: &str) -> Result<(Profiles, usize), String> {
        let v = Json::parse(text)?;
        let state = v.get("state").unwrap_or(&v);
        let profs = state.get("profiles").ok_or("no \"profiles\" in it")?;
        let mut p = DEFAULT_PROFILES;
        let mut taken = 0;
        if let Some(Json::Bool(b)) = state.get("even") {
            p.even = *b;
        }
        let mut take = |name: &str, zones: &mut [(&'static str, Zone)]| {
            if let Some(pr) = profs.get(name) {
                for (zname, z) in zones.iter_mut() {
                    if let Some(j) = pr.get(zname) {
                        for (f, slot) in [("start", &mut z.start), ("peak", &mut z.peak), ("end", &mut z.end), ("edge", &mut z.edge)] {
                            if let Some(x) = j.get(f).and_then(|x| x.num()) {
                                *slot = x as f32;
                                taken += 1;
                            }
                        }
                    }
                }
            }
        };
        take("5.1", &mut p.p51);
        take("7.1", &mut p.p71);
        take("9.1", &mut p.p91);
        take("ceiling", &mut p.ceiling);
        Ok((p, taken))
    }
}

/// Reads the tab's speaker_rules.json at `path` and makes it the profiles in use. Err: unreadable / not the format (the
/// built-in profiles stay).
pub fn load_profiles(path: &str) -> Result<Profiles, String> {
    let text = std::fs::read_to_string(path).map_err(|e| e.to_string())?;
    let (p, taken) = Profiles::from_json(&text)?;
    if taken == 0 {
        return Err("no zone values in it".into());
    }
    set_profiles(p.clone());
    Ok(p)
}

/// a minimal JSON reader (no crates: the test tool is built alone with rustc) - enough for the tab's file
enum Json {
    Null,
    Bool(bool),
    Num(f64),
    Str(String),
    Arr(Vec<Json>),
    Obj(Vec<(String, Json)>),
}

impl Json {
    fn parse(s: &str) -> Result<Json, String> {
        let b = s.as_bytes();
        let mut i = 0;
        let v = Self::value(b, &mut i)?;
        Self::ws(b, &mut i);
        if i != b.len() {
            return Err(format!("text after the JSON at byte {}", i));
        }
        Ok(v)
    }
    fn get(&self, k: &str) -> Option<&Json> {
        match self {
            Json::Obj(v) => v.iter().find(|(n, _)| n == k).map(|(_, x)| x),
            _ => None,
        }
    }
    fn num(&self) -> Option<f64> {
        match self {
            Json::Num(x) => Some(*x),
            _ => None,
        }
    }
    fn ws(b: &[u8], i: &mut usize) {
        while *i < b.len() && b[*i].is_ascii_whitespace() {
            *i += 1;
        }
    }
    fn string(b: &[u8], i: &mut usize) -> Result<String, String> {
        *i += 1; // the opening quote
        let mut out = Vec::new();
        while *i < b.len() {
            match b[*i] {
                b'"' => {
                    *i += 1;
                    return String::from_utf8(out).map_err(|e| e.to_string());
                }
                b'\\' if *i + 1 < b.len() => {
                    *i += 1;
                    match b[*i] {
                        b'n' => out.push(b'\n'),
                        b't' => out.push(b'\t'),
                        b'r' => out.push(b'\r'),
                        b'b' | b'f' => {}
                        b'u' if *i + 4 < b.len() => {
                            let h = std::str::from_utf8(&b[*i + 1..*i + 5]).ok().and_then(|h| u32::from_str_radix(h, 16).ok());
                            let c = h.and_then(char::from_u32).unwrap_or('?');
                            let mut t = [0u8; 4];
                            out.extend_from_slice(c.encode_utf8(&mut t).as_bytes());
                            *i += 4;
                        }
                        c => out.push(c),
                    }
                    *i += 1;
                }
                c => {
                    out.push(c);
                    *i += 1;
                }
            }
        }
        Err("an unclosed string".into())
    }
    fn value(b: &[u8], i: &mut usize) -> Result<Json, String> {
        Self::ws(b, i);
        let Some(&c) = b.get(*i) else { return Err("the JSON ends early".into()) };
        match c {
            b'{' => {
                *i += 1;
                let mut v = Vec::new();
                loop {
                    Self::ws(b, i);
                    if b.get(*i) == Some(&b'}') {
                        *i += 1;
                        return Ok(Json::Obj(v));
                    }
                    if b.get(*i) != Some(&b'"') {
                        return Err(format!("a key expected at byte {}", i));
                    }
                    let k = Self::string(b, i)?;
                    Self::ws(b, i);
                    if b.get(*i) != Some(&b':') {
                        return Err(format!("':' expected at byte {}", i));
                    }
                    *i += 1;
                    v.push((k, Self::value(b, i)?));
                    Self::ws(b, i);
                    if b.get(*i) == Some(&b',') {
                        *i += 1;
                    }
                }
            }
            b'[' => {
                *i += 1;
                let mut v = Vec::new();
                loop {
                    Self::ws(b, i);
                    if b.get(*i) == Some(&b']') {
                        *i += 1;
                        return Ok(Json::Arr(v));
                    }
                    v.push(Self::value(b, i)?);
                    Self::ws(b, i);
                    if b.get(*i) == Some(&b',') {
                        *i += 1;
                    }
                }
            }
            b'"' => Ok(Json::Str(Self::string(b, i)?)),
            b't' if b[*i..].starts_with(b"true") => {
                *i += 4;
                Ok(Json::Bool(true))
            }
            b'f' if b[*i..].starts_with(b"false") => {
                *i += 5;
                Ok(Json::Bool(false))
            }
            b'n' if b[*i..].starts_with(b"null") => {
                *i += 4;
                Ok(Json::Null)
            }
            _ => {
                let st = *i;
                while *i < b.len() && matches!(b[*i], b'-' | b'+' | b'.' | b'e' | b'E' | b'0'..=b'9') {
                    *i += 1;
                }
                std::str::from_utf8(&b[st..*i]).ok().and_then(|t| t.parse::<f64>().ok()).map(Json::Num).ok_or_else(|| format!("a bad value at byte {}", st))
            }
        }
    }
}

/// the speaker pair a zone drives on a layout (the tab's speakers(): front FL / FR, wide FWL / FWR, side and surround SL /
/// SR, rear the layout's BL / BR = the tab's RL / RR)
fn zone_pair(zone: &str) -> (&'static str, &'static str) {
    match zone {
        "front" => ("FL", "FR"),
        "wide" => ("FWL", "FWR"),
        "side" | "surround" => ("SL", "SR"),
        _ => ("BL", "BR"),
    }
}

/// VBAP onto one layout's speakers (and the lead's zones for the world's voices)
pub struct Panner {
    pub channels: usize,
    /// the lead's zones on this layout: (channel, zone, side: -1 left / 1 right); empty for stereo
    pub zones: Vec<(usize, Zone, i8)>,
    /// the ceiling's (".4" layouts), the same way
    top_zones: Vec<(usize, Zone, i8)>,
    /// how far from straight ahead / straight behind the front / rear pair blends left into right: up to its own speakers
    blend: (f32, f32),
    /// the zones' gains scaled to constant power (the lead's "even"); false: the raw levels
    pub even: bool,
    ear: Ring,
    ear_centre: Ring,
    top: Ring,
    pub lfe: Option<usize>,
    pub centre: Option<usize>,
}

impl Panner {
    pub fn new(layout: &Layout) -> Self {
        let mut ear = Vec::new();
        let mut ear_centre = Vec::new();
        let mut top = Vec::new();
        let (mut lfe, mut centre) = (None, None);
        for (k, s) in layout.speakers.iter().enumerate() {
            if s.lfe {
                lfe = Some(k);
            } else if s.el > 20.0 {
                top.push((k, s.az));
            } else {
                ear_centre.push((k, s.az));
                if s.name == "FC" {
                    centre = Some(k);
                } else {
                    ear.push((k, s.az));
                }
            }
        }
        let mut zones = Vec::new();
        let prof = profiles();
        let even = prof.even_for(layout);
        for &(name, z) in prof.for_layout(layout) {
            let (l, r) = zone_pair(name);
            for (side, sn) in [(-1i8, l), (1, r)] {
                if let Some(k) = layout.speakers.iter().position(|s| s.name == sn) {
                    zones.push((k, z, side));
                }
            }
        }
        let mut top_zones = Vec::new();
        for (&(_, z), pair) in prof.ceiling.iter().zip([["TFL", "TFR"], ["TBL", "TBR"]]) {
            for (side, sn) in [(-1i8, pair[0]), (1, pair[1])] {
                if let Some(k) = layout.speakers.iter().position(|s| s.name == sn) {
                    top_zones.push((k, z, side));
                }
            }
        }
        // (the front pair's angle; what is left to straight behind from the rearmost pair)
        let front = ear.iter().map(|s| s.1.abs()).fold(180.0f32, f32::min);
        let rear = 180.0 - ear.iter().map(|s| s.1.abs()).fold(0.0f32, f32::max);
        Panner { channels: layout.channels(), zones, top_zones, blend: (front, rear), even, ear: Ring::new(ear), ear_centre: Ring::new(ear_centre), top: Ring::new(top), lfe, centre }
    }

    /// The lead's zones for a source in the world at (az, el) (az from the camera -> car line at the car's centre, right
    /// positive): speakers_page.py's levels(), then (even, the default) scaled by 1 / sqrt(sum g^2) so a source is as loud
    /// everywhere as on one speaker at 100 %; in a gap between zones the nearest zone's speaker (the source's side) at its
    /// edge level, scaled the same. Raw (not even): the levels as they are. A layout with heights splits a raised source as gains() does (cos / sin over 0..45 degrees; the zones take the ear share). False
    /// (and `out` untouched): no zones on this layout (stereo) - use gains().
    pub fn zone_gains(&self, az: f32, el: f32, out: &mut [f32]) -> bool {
        if self.zones.is_empty() && self.top_zones.is_empty() {
            return false;
        }
        out[..self.channels].iter_mut().for_each(|g| *g = 0.0);
        let sa = wrap(az);
        let a = sa.abs();
        let side: i8 = if sa >= 0.0 { 1 } else { -1 };
        let el = el.clamp(0.0, 90.0);
        let (e, t) = if self.has_heights() {
            let x = (el / 45.0).min(1.0) * PI / 2.0;
            (x.cos(), x.sin())
        } else {
            (1.0, 0.0)
        };
        let mut ring = [0.0f32; MAX_CHANNELS];
        for &(k, z, sd) in &self.zones {
            ring[k] += z.level(a) * share(&z, self.blend, sa, a, sd);
        }
        if self.zones.is_empty() {
            self.ear.add(sa, 1.0, &mut ring); // (3.1.4: its ear speakers by direction)
        }
        let p: f32 = ring.iter().map(|g| g * g).sum::<f32>().sqrt();
        if self.even {
            if p <= 1e-9 {
                // a gap between zones: the nearest zone's speaker at its edge level
                let mut best = (f32::MAX, 0usize, 0.0f32);
                for &(k, z, sd) in &self.zones {
                    if sd == side || a == 0.0 || a == 180.0 {
                        let d = if a < z.start { z.start - a } else { a - z.end };
                        if d < best.0 {
                            best = (d, k, z.edge / 100.0);
                        }
                    }
                }
                ring[best.1] = best.2.max(1e-3);
            }
            let p: f32 = ring.iter().map(|g| g * g).sum::<f32>().sqrt();
            ring.iter_mut().for_each(|g| *g /= p);
        }
        for k in 0..self.channels {
            out[k] += e * ring[k];
        }
        if t > 1e-6 {
            let over = ((el - 45.0) / 45.0).clamp(0.0, 1.0);
            if over < 1.0 {
                self.ceiling(sa, t * (1.0 - over * over).sqrt(), out);
            }
            if over > 0.0 {
                let n = self.top.0.len() as f32;
                for &(k, _) in &self.top.0 {
                    out[k] += t * over / n.sqrt();
                }
            }
        }
        true
    }

    /// a raised source over the ceiling speakers: the ceiling's zones, always constant power; without them by direction
    fn ceiling(&self, sa: f32, level: f32, out: &mut [f32]) {
        let mut ring = [0.0f32; MAX_CHANNELS];
        for &(k, z, sd) in &self.top_zones {
            ring[k] += z.level(sa.abs()) * share(&z, (45.0, 45.0), sa, sa.abs(), sd);
        }
        let p = ring.iter().map(|g| g * g).sum::<f32>().sqrt();
        if p <= 1e-6 {
            return self.top.add(sa, level, out);
        }
        for k in 0..self.channels {
            out[k] += ring[k] * level / p;
        }
    }

    pub fn has_heights(&self) -> bool {
        !self.top.0.is_empty()
    }

    /// Gains (constant power: their squares add to 1) for a source at (az, el), `spread` degrees wide (0 = a point; the
    /// player's car in Modern: wide across the front), `centre`: the centre speaker may take it. `out` is overwritten.
    pub fn gains(&self, az: f32, el: f32, spread: f32, centre: bool, out: &mut [f32]) {
        out[..self.channels].iter_mut().for_each(|g| *g = 0.0);
        let ear = if centre { &self.ear_centre } else { &self.ear };
        let el = el.clamp(0.0, 90.0);
        let (e, t) = if self.has_heights() {
            let x = (el / 45.0).min(1.0) * PI / 2.0;
            (x.cos(), x.sin())
        } else {
            (1.0, 0.0)
        };
        let dirs: &[f32] = if spread > 0.5 { &[-0.5, 0.0, 0.5] } else { &[0.0] };
        let w = 1.0 / (dirs.len() as f32).sqrt();
        for &d in dirs {
            let a = az + d * spread;
            if e > 1e-6 {
                ear.add(a, e * w, out);
            }
            if t > 1e-6 {
                // above 45 degrees: towards all heights alike (overhead has no direction)
                let over = ((el - 45.0) / 45.0).clamp(0.0, 1.0);
                if over < 1.0 {
                    self.top.add(a, t * w * (1.0 - over * over).sqrt(), out);
                }
                if over > 0.0 {
                    let n = self.top.0.len() as f32;
                    for &(k, _) in &self.top.0 {
                        out[k] += t * w * over / n.sqrt();
                    }
                }
            }
        }
        let p: f32 = out[..self.channels].iter().map(|g| g * g).sum::<f32>().sqrt();
        if p > 1e-9 {
            out[..self.channels].iter_mut().for_each(|g| *g /= p);
        }
    }
}

/// from[i] -> to[j]: m[i * to.channels() + j]
pub fn fold_matrix(from: &Layout, to: &Layout) -> Vec<f32> {
    let p = Panner::new(to);
    let (n, m) = (from.channels(), to.channels());
    let mut mat = vec![0.0; n * m];
    let mut g = [0.0f32; MAX_CHANNELS];
    for (i, s) in from.speakers.iter().enumerate() {
        if s.lfe {
            if let Some(l) = p.lfe {
                mat[i * m + l] = 1.0;
            }
            continue;
        }
        // the same speaker in both: straight across (also keeps the stereo pair exact)
        if let Some(j) = to.speakers.iter().position(|t| t.name == s.name) {
            mat[i * m + j] = 1.0;
            continue;
        }
        p.gains(s.az, s.el, 0.0, true, &mut g);
        for j in 0..m {
            mat[i * m + j] = g[j];
        }
    }
    mat
}

/// "Surround from stereo": a passive matrix decoder steered by the correlation of left and right
pub struct Decoder {
    pm: f32,
    ps: f32,
    alpha: f32,
    delay: Vec<[f32; 2]>,
    at: usize,
    lp: [f32; 2],
    lp_a: f32,
    /// the centre speaker may take what is common to left and right ("upmix" mode; off for the objects' bed: the lead's
    /// rule "centre = speech / UI only")
    pub centre: bool,
    /// virtual sources the decoder's channels are panned to on the layout: front L / R, centre, surround L / R (none to the
    /// ceiling: the lead keeps it for the helicopter, the tunnels and the rain)
    gains: [[f32; MAX_CHANNELS]; 5],
    channels: usize,
}

impl Decoder {
    pub fn new(layout: &Layout, centre: bool) -> Self {
        let p = Panner::new(layout);
        let mut gains = [[0.0f32; MAX_CHANNELS]; 5];
        let dirs = [(-30.0, 0.0, false), (30.0, 0.0, false), (0.0, 0.0, true), (-115.0, 0.0, false), (115.0, 0.0, false)];
        for (k, &(az, el, c)) in dirs.iter().enumerate() {
            p.gains(az, el, 0.0, c, &mut gains[k]);
        }
        let rate = 48000.0f32;
        Decoder {
            pm: 0.0,
            ps: 0.0,
            alpha: 1.0 - (-1.0 / (0.05 * rate)).exp(),
            delay: vec![[0.0; 2]; 480],
            at: 0,
            lp: [0.0; 2],
            lp_a: 1.0 - (-2.0 * PI * 7000.0 / rate).exp(),
            centre: centre && p.centre.is_some(),
            gains,
            channels: layout.channels(),
        }
    }

    /// one stereo sample in, added onto `out` (the layout's channels)
    pub fn add(&mut self, l: f32, r: f32, out: &mut [f32]) {
        let m = 0.5 * (l + r);
        let s = 0.5 * (l - r);
        self.pm += self.alpha * (m * m - self.pm);
        self.ps += self.alpha * (s * s - self.ps);
        let corr = (self.pm - self.ps) / (self.pm + self.ps + 1e-3);
        // common to both -> the centre (constant power for a common signal: what L / R lose, C gets)
        let gc = if self.centre { 0.7 * corr.max(0.0) } else { 0.0 };
        // opposite phase (the game's own old surround matrix puts the rear there) -> out of the fronts
        let gb = 0.7 * (-corr).max(0.0);
        let fl = l - gc * m - gb * s;
        let fr = r - gc * m + gb * s;
        let c = std::f32::consts::SQRT_2 * gc * m;
        // the ambience: what is not common, to the surrounds (delayed, softened)
        let gs = 0.35 * (1.0 - corr).clamp(0.0, 2.0);
        let (sl, sr) = (0.866 * l - 0.5 * r, 0.866 * r - 0.5 * l);
        let d = self.delay[self.at];
        self.delay[self.at] = [sl, sr];
        self.at = (self.at + 1) % self.delay.len();
        self.lp[0] += self.lp_a * (d[0] - self.lp[0]);
        self.lp[1] += self.lp_a * (d[1] - self.lp[1]);
        let (sl, sr) = (gs * self.lp[0], gs * self.lp[1]);
        let v = [fl, fr, c, sl, sr];
        for (k, x) in v.iter().enumerate() {
            if *x == 0.0 {
                continue;
            }
            let g = &self.gains[k];
            for ch in 0..self.channels {
                out[ch] += g[ch] * x;
            }
        }
    }
}

/// A two-pole low-pass for the LFE channel (120 Hz)
pub struct LowPass {
    a: f32,
    z: [f32; 2],
}

impl LowPass {
    pub fn new(hz: f32) -> Self {
        LowPass { a: 1.0 - (-2.0 * PI * hz / 48000.0).exp(), z: [0.0; 2] }
    }
    pub fn run(&mut self, x: f32) -> f32 {
        self.z[0] += self.a * (x - self.z[0]);
        self.z[1] += self.a * (self.z[0] - self.z[1]);
        self.z[1]
    }
}

/// A 48 kHz 16-bit WAV of a layout (WAVE_FORMAT_EXTENSIBLE with the layout's channel mask; plain PCM for stereo). The
/// header is brought up to date every second, so a run cut short leaves a file that plays up to there.
pub struct WavFile {
    file: std::io::BufWriter<std::fs::File>,
    channels: u32,
    mask: u32,
    frames: u64,
    synced: u64,
    pub path: String,
}

impl WavFile {
    pub fn create(path: &str, layout: &Layout) -> std::io::Result<Self> {
        let file = std::io::BufWriter::with_capacity(1 << 18, std::fs::File::create(path)?);
        let mut w = WavFile { file, channels: layout.channels() as u32, mask: layout.mask, frames: 0, synced: 0, path: path.to_string() };
        w.header()?;
        Ok(w)
    }

    fn header(&mut self) -> std::io::Result<()> {
        use std::io::{Seek, SeekFrom, Write};
        let align = 2 * self.channels;
        let bytes = (self.frames * align as u64).min(0xFFFF_0000) as u32;
        let mut h: Vec<u8> = Vec::with_capacity(80);
        let ext = self.channels > 2;
        h.extend_from_slice(b"RIFF");
        h.extend_from_slice(&((if ext { 60 } else { 36 }) + bytes).to_le_bytes());
        h.extend_from_slice(b"WAVEfmt ");
        h.extend_from_slice(&(if ext { 40u32 } else { 16 }).to_le_bytes());
        h.extend_from_slice(&(if ext { 0xFFFEu16 } else { 1 }).to_le_bytes());
        h.extend_from_slice(&(self.channels as u16).to_le_bytes());
        h.extend_from_slice(&48000u32.to_le_bytes());
        h.extend_from_slice(&(48000 * align).to_le_bytes());
        h.extend_from_slice(&(align as u16).to_le_bytes());
        h.extend_from_slice(&16u16.to_le_bytes());
        if ext {
            h.extend_from_slice(&22u16.to_le_bytes());
            h.extend_from_slice(&16u16.to_le_bytes());
            h.extend_from_slice(&self.mask.to_le_bytes());
            // KSDATAFORMAT_SUBTYPE_PCM
            h.extend_from_slice(&[0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71]);
        }
        h.extend_from_slice(b"data");
        h.extend_from_slice(&bytes.to_le_bytes());
        self.file.seek(SeekFrom::Start(0))?;
        self.file.write_all(&h)?;
        self.file.seek(SeekFrom::End(0))?;
        self.file.flush()?;
        self.synced = self.frames;
        Ok(())
    }

    /// interleaved frames of the layout's channels
    pub fn write(&mut self, samples: &[i16]) {
        use std::io::Write;
        let mut b = Vec::with_capacity(samples.len() * 2);
        for s in samples {
            b.extend_from_slice(&s.to_le_bytes());
        }
        if self.file.write_all(&b).is_ok() {
            self.frames += (samples.len() / self.channels as usize) as u64;
        }
        if self.frames - self.synced >= 48000 {
            let _ = self.header();
        }
    }

    pub fn seconds(&self) -> f64 {
        self.frames as f64 / 48000.0
    }
}

impl Drop for WavFile {
    fn drop(&mut self) {
        let _ = self.header();
    }
}

pub fn to_i16(x: f32) -> i16 {
    x.round().clamp(-32768.0, 32767.0) as i16
}

/// (rustc --test --edition 2021 src/audio_layout.rs)
#[cfg(test)]
mod tests {
    use super::*;

    fn at(p: &Panner, az: f32, el: f32) -> [f32; MAX_CHANNELS] {
        let mut g = [0.0; MAX_CHANNELS];
        if !p.zone_gains(az, el, &mut g) {
            p.gains(az, el, 0.0, false, &mut g);
        }
        g
    }
    fn power(g: &[f32]) -> f32 {
        g.iter().map(|x| x * x).sum::<f32>().sqrt()
    }

    #[test]
    fn as_loud_everywhere() {
        for l in ALL {
            let p = Panner::new(l);
            for el in [0.0, 20.0, 45.0, 70.0, 90.0] {
                for d in -180..180 {
                    let g = at(&p, d as f32, el);
                    assert!((power(&g) - 1.0).abs() < 0.02 || (el > 0.0 && el < 90.0 && power(&g) > 0.95 && power(&g) < 1.42), "{} {} {}: {}", l.name, d, el, power(&g));
                }
            }
        }
    }

    /// across straight ahead, straight behind: no speaker jumps (the lead's zones have steps of their own at their edges)
    #[test]
    fn no_jump_ahead_or_behind() {
        for l in ALL {
            let p = Panner::new(l);
            for c in [0.0f32, 180.0] {
                for k in -60..60 {
                    let (a, b) = (at(&p, c + k as f32 * 0.1, 0.0), at(&p, c + (k + 1) as f32 * 0.1, 0.0));
                    for ch in 0..l.channels() {
                        assert!((a[ch] - b[ch]).abs() < 0.02, "{} at {}: {} {} -> {}", l.name, c + k as f32 * 0.1, l.speakers[ch].name, a[ch], b[ch]);
                    }
                }
            }
        }
    }

    /// the ceiling all the way round (its zones' ends are 10 %): no step over 0.15
    #[test]
    fn ceiling_is_smooth() {
        for l in ALL.iter().filter(|l| l.name.ends_with(".4")) {
            let p = Panner::new(l);
            for k in -1800..1800 {
                let (a, b) = (at(&p, k as f32 * 0.1, 60.0), at(&p, (k + 1) as f32 * 0.1, 60.0));
                for ch in 0..l.channels() {
                    assert!(l.speakers[ch].el < 20.0 || (a[ch] - b[ch]).abs() < 0.15, "{} at {}: {} {} -> {}", l.name, k as f32 * 0.1, l.speakers[ch].name, a[ch], b[ch]);
                }
            }
        }
    }

    #[test]
    fn left_mirrors_right() {
        for l in ALL {
            let p = Panner::new(l);
            let mirror: Vec<usize> = l.speakers.iter().map(|s| l.speakers.iter().position(|t| t.az == -s.az && t.el == s.el && t.lfe == s.lfe).unwrap()).collect();
            for d in 1..180 {
                for el in [0.0, 30.0] {
                    let (a, b) = (at(&p, d as f32, el), at(&p, -d as f32, el));
                    for ch in 0..l.channels() {
                        assert!((a[ch] - b[mirror[ch]]).abs() < 1e-4, "{} {} {}", l.name, d, l.speakers[ch].name);
                    }
                }
            }
        }
    }

    /// nothing is lost in any fold: every speaker of every layout reaches every other one
    #[test]
    fn folds_keep_everything() {
        for a in ALL {
            for b in ALL {
                let m = fold_matrix(a, b);
                for (i, s) in a.speakers.iter().enumerate() {
                    if s.lfe {
                        continue;
                    }
                    let q = power(&m[i * b.channels()..(i + 1) * b.channels()]);
                    assert!((q - 1.0).abs() < 0.01, "{} -> {}: {} {}", a.name, b.name, s.name, q);
                }
            }
        }
    }

    #[test]
    fn ceiling_only_when_raised() {
        for l in ALL {
            let p = Panner::new(l);
            for d in 0..360 {
                let (low, high) = (at(&p, d as f32, 0.0), at(&p, d as f32, 60.0));
                let top = |g: &[f32]| power(&l.speakers.iter().zip(g).filter(|(s, _)| s.el > 20.0).map(|(_, x)| *x).collect::<Vec<_>>());
                assert!(top(&low) == 0.0);
                assert!(!p.has_heights() || top(&high) > 0.9, "{} {}: {}", l.name, d, top(&high));
            }
        }
    }
}
