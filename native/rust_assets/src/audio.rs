//! Native in-game audio, step S2a (NATIVE_AUDIO/core.md 5.2 / 5.5 / 6): our engine's core beside the sound chip.
//!
//! - The assets: the sample banks the game loaded, read by us from the disc (native/audio/native_audio.cpp: SOUND\<region>
//!   .MSH / .MSB, placed at the SPU address the game's m_aPatch table gives them) - a fixed map from an SPU address to the
//!   bank and patch there, swapped in whole when the game's regions change (`nfs_audio_bank_*`, the game thread).
//! - The register tap: every register write the chip takes, a read-only copy at the same point between two batches
//!   (`nfs_audio_reg`, ps2::set_audio_register_tap), mirrored per voice: key on / off, start address, loop address, pitch,
//!   volume (fixed or sweep), ADSR, the routing bits and the master volumes. No SPU RAM is read: a voice's samples come
//!   from our own copy of the bank on the disc.
//! - Our voices: each keyed-on voice whose start address is in a bank plays that bank's ADPCM, decoded by us, with the
//!   mirrored parameters. "Chip mode" (the only one so far): the chip's own steps (runtime iop/spu2.cpp: the ADPCM filters,
//!   the line between two samples, the envelope's rates, the integer volumes), so each voice's 32 samples a batch can be
//!   compared with the chip's copy in the VoiceFrame.
//! - Check mode (NFS_AUDIO_VERIFY=1): that comparison for every voice of every batch; a mismatch is logged (voice, asset,
//!   batch, sample) and counted, and so is every voice the chip plays that we do not (by reason: a stream buffer, an address
//!   in no bank, a voice keyed on before a saved state was loaded).
//! - Files (NFS_AUDIO_DUMP=<dir>): native.wav (our voices alone, mixed as the chip mixes them: routing, master volume),
//!   chip_voices.wav (the chip's copy of the same voices: the pair to compare), voices.log (each key-on: time, voice,
//!   asset, native / passed through).
//! - Nothing reaches the game: nothing here writes game, IOP or chip state. NFS_AUDIO_REPLACE=1 lets the mixer (mixer.rs)
//!   take our samples in place of the chip's copy for the voices we play: in Original the chip's own steps (the same bits),
//!   in Modern (S2b) our 32-tap sinc between the samples (voices.rs's kernel; the check then compares the volumes only).
//! - S2b: the emitters (`nfs_audio_emitters`: each chip voice's sound object's place in the world and its player, read from
//!   the game once a frame); NFS_AUDIO_3D=1 re-pans the voices the mixer takes from them (voices.rs's placement).

use crate::mixer::{VoiceFrame, FRAME_SAMPLES, FRAME_VOICES};
use std::collections::HashMap;
use std::ffi::{c_char, CStr};
use std::io::{Seek, SeekFrom, Write};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

const RAM_MASK: u32 = (1 << 20) - 1;
/// STREAM's silent loop block (sceSdSetAddr(SD_VA_LSAX, 0x5000): bytes, so word 0x2800), the loop-stop of a looped SFX
const SILENT_BLOCK: u32 = 0x2800;
/// the stream buffers (bytes 0x5010 .. 0x35010: the stereo stream's two, the mono one; core.md 1.6), in words
const STREAM_FIRST: u32 = 0x2808;
const STREAM_END: u32 = 0x1A808;
/// (S3) the mono stream's buffer (bytes 0x25010, STREAM's slot 2: the speech), in words
const SPEECH_SSA: u32 = 0x12808;

// ---- the assets ----

pub struct Bank {
    name: String,
    base: u32,      // its first word in SPU RAM (the game's m_aPatch Offset of its first patch - the MSH's offset, / 2)
    words: Vec<u16>, // the .msb as the chip would hold it (little-endian 16-bit words)
    patches: Vec<(u32, Arc<str>)>, // each patch's first word in SPU RAM and its name, by address
}

impl Bank {
    fn contains(&self, at: u32) -> bool { at >= self.base && ((at - self.base) as usize) < self.words.len() }
    fn word(&self, at: u32) -> u16 { self.words[(at - self.base) as usize] }
    fn asset(&self, at: u32) -> Arc<str> {
        match self.patches.binary_search_by_key(&at, |p| p.0) {
            Ok(i) => Arc::from(format!("{}/{}", self.name, self.patches[i].1)),
            Err(_) => Arc::from(format!("{}+0x{:X}", self.name, (at - self.base) * 2)),
        }
    }
}

static BANKS: Mutex<Vec<Arc<Bank>>> = Mutex::new(Vec::new());
static PENDING: Mutex<Vec<Arc<Bank>>> = Mutex::new(Vec::new());
static BANKS_GEN: AtomicU64 = AtomicU64::new(0);
/// blocks read from STREAM's silent loop block (our stand-in for it: the check shows whether it is right)
static SILENT_READS: AtomicU64 = AtomicU64::new(0);

/// The game's regions changed: a new list follows (`nfs_audio_bank_add` for each, then `nfs_audio_bank_end`). Game thread.
#[no_mangle]
pub extern "C" fn nfs_audio_bank_begin() {
    PENDING.lock().unwrap().clear();
}

/// One bank: its region name, the SPU byte address of the .msb's start, the .msb's bytes, its patches (count, byte offsets in
/// the .msb, names 32 bytes each).
#[no_mangle]
pub extern "C" fn nfs_audio_bank_add(name: *const c_char, base_byte: u32, msb: *const u8, len: usize, count: u32, offsets: *const u32, names: *const u8) {
    if name.is_null() || msb.is_null() || (count > 0 && (offsets.is_null() || names.is_null())) {
        return;
    }
    let name = unsafe { CStr::from_ptr(name) }.to_string_lossy().into_owned();
    let bytes = unsafe { std::slice::from_raw_parts(msb, len) };
    let words = bytes.chunks(2).map(|c| u16::from_le_bytes([c[0], *c.get(1).unwrap_or(&0)])).collect();
    let base = (base_byte / 2) & RAM_MASK;
    let mut patches = Vec::with_capacity(count as usize);
    for i in 0..count as usize {
        let off = unsafe { *offsets.add(i) };
        let raw = unsafe { std::slice::from_raw_parts(names.add(i * 32), 32) };
        let end = raw.iter().position(|&c| c == 0).unwrap_or(32);
        patches.push(((base + off / 2) & RAM_MASK, Arc::from(String::from_utf8_lossy(&raw[..end]).as_ref())));
    }
    patches.sort_by_key(|p: &(u32, Arc<str>)| p.0);
    PENDING.lock().unwrap().push(Arc::new(Bank { name, base, words, patches }));
}

#[no_mangle]
pub extern "C" fn nfs_audio_bank_end() {
    let list = std::mem::take(&mut *PENDING.lock().unwrap());
    *BANKS.lock().unwrap() = list;
    BANKS_GEN.fetch_add(1, Ordering::Release);
}

// ---- the mirror: the chip's control, per voice (spu2.cpp's Voice, its steps ported one for one) ----

#[derive(Clone, Copy, Default)]
struct Envelope {
    counter: i32,
    level: i32,
}

impl Envelope {
    fn step(&mut self, rate: i32, decrease: bool, exponential: bool) {
        let shift = rate >> 2;
        let mut cycles = 1i32 << (shift - 11).max(0);
        if exponential && !decrease && self.level > 0x6000 {
            cycles *= 4;
        }
        self.counter += 1;
        if self.counter < cycles {
            return;
        }
        self.counter = 0;
        let mut delta = (if decrease { -8 + (rate & 3) } else { 7 - (rate & 3) }) << (11 - shift).max(0);
        if exponential && decrease {
            delta = delta * self.level / 0x8000;
        }
        self.level = (self.level + delta).clamp(0, 0x7FFF);
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Default)]
enum Phase {
    #[default]
    Off,
    Attack,
    Decay,
    Sustain,
    Release,
}

/// why a voice the chip plays is not ours
#[derive(Clone, Copy, PartialEq, Eq)]
enum Miss {
    None,
    Stream,   // its start address is in a stream buffer (S3)
    NoBank,   // in no bank we know
    Unknown,  // keyed on before a saved state was loaded (or before the tap)
    Lost,     // it went on to an address we have no data for
}

#[derive(Clone)]
struct Voice {
    voll: u16,
    volr: u16,
    pitch: u16,
    adsr1: u16,
    adsr2: u16,
    vol: [Envelope; 2],
    ssa: u32,
    lsax: u32,
    next: u32,
    lsax_written: bool,
    key_on: bool,
    phase: Phase,
    env: Envelope,
    buffer: [i16; 56],
    wide: [f32; 84], // (S2b, Modern's sinc) the block before buffer[0..28], then buffer's 56, as floats: the taps' window in one piece
    s1: i32,
    s2: i32,
    position: u32,
    // ours
    known: bool,            // its state followed since the chip's reset or its last key-on
    miss: Miss,             // Miss::None: we play it
    bank: Option<Arc<Bank>>, // where its current block is
    asset: Option<Arc<str>>,
    speech: Option<(Arc<[u16]>, usize, usize)>, // (S3) a sentence played on the speech's stream voice, the next word of it, its last segment's first word
    music: Option<crate::audio_world::Cursor>, // (S4) the jukebox's stream voice: its blocks from our copy of the tune
}

impl Default for Voice {
    fn default() -> Self {
        Voice { voll: 0, volr: 0, pitch: 0, adsr1: 0, adsr2: 0, vol: [Envelope::default(); 2], ssa: 0, lsax: 0, next: 0, lsax_written: false,
                key_on: false, phase: Phase::Off, env: Envelope::default(), buffer: [0; 56], wide: [0.0; 84], s1: 0, s2: 0, position: 0, known: true,
                miss: Miss::None, bank: None, asset: None, music: None, speech: None }
    }
}

fn set_hi(address: u32, v: u32) -> u32 { ((v & 0xF) << 16) | (address & 0xFFFF) }
fn set_lo(address: u32, v: u32) -> u32 { (address & 0xF0000) | (v & 0xFFFF) }
fn fixed(reg: u16) -> i32 { ((reg as u32) << 1) as u16 as i16 as i32 }
fn master(reg: u16) -> i32 { if reg & 0x8000 != 0 { 0x7FFF } else { fixed(reg) } }

fn volume(reg: u16, e: &mut Envelope) -> i32 {
    if reg & 0x8000 == 0 {
        return fixed(reg);
    }
    e.step((reg & 0x7F) as i32, reg & 0x2000 != 0, reg & 0x4000 != 0);
    e.level
}

impl Voice {
    /// one ADPCM block from `next` into the buffer's first (0) or second (28) half, from our copy of the bank
    fn decode_block(&mut self, half: usize, banks: &[Arc<Bank>]) {
        const FILTER: [[i32; 2]; 5] = [[0, 0], [60, 0], [115, -52], [98, -55], [122, -60]];
        let at = self.next & RAM_MASK;
        let mut words = [0u16; 8];
        if let Some((data, from, last_seg)) = &mut self.speech {
            // (S3) the stream's ring holds the sentence's blocks one after another: the next one, its flags left out but in the last
            // segment (the chip stops at its end flag: STREAM leaves that one in the ring, the check 2026-12-18); past the data: silence
            let ended = *from + 8 > data.len();
            let last = !ended && *from >= *last_seg;
            if !ended {
                words.copy_from_slice(&data[*from..*from + 8]);
                if !last {
                    words[0] &= 0x00FF;
                }
            }
            *from += 8;
            let flags = words[0] >> 8;
            if (flags & 1 != 0 && flags & 2 == 0) || *from + 8 >= data.len() {
                self.phase = Phase::Release;
                self.env.level = 0;
            }
            let (shift, filter) = ((words[0] & 0xF) as u32, (((words[0] >> 4) & 0xF) as usize).min(4));
            for i in 0..28 {
                let word = words[1 + i / 4] as u32;
                let mut sample = (((word >> ((i & 3) * 4)) & 0xF) << 12) as u16 as i16 as i32 >> shift;
                sample += (self.s1 * FILTER[filter][0] + self.s2 * FILTER[filter][1] + 32) >> 6;
                sample = sample.clamp(-32768, 32767);
                self.s2 = self.s1;
                self.s1 = sample;
                self.buffer[half + i] = sample as i16;
                self.wide[28 + half + i] = sample as f32;
            }
            self.next = (at + 8) & RAM_MASK;
            return;
        }
        if let Some(m) = self.music.as_mut() {
            // (S4) the music: the tune's next block of this channel; the ring's flags are STREAM's, so none here
            let (ok, _) = m.block(&mut words);
            if !ok && self.miss == Miss::None {
                self.miss = Miss::Lost;
            }
            words[0] &= 0x00FF;
        } else {
            if !self.bank.as_ref().is_some_and(|b| b.contains(at) && b.contains(at + 7)) {
                self.bank = banks.iter().find(|b| b.contains(at) && b.contains(at + 7)).cloned();
            }
            match &self.bank {
                Some(b) => (0..8).for_each(|i| words[i] = b.word(at + i as u32)),
                None if at == SILENT_BLOCK => {
                    words[0] = 0x0700; // silence, looping on itself (the check: identical through every loop-stop, 2026-12-18)
                    SILENT_READS.fetch_add(1, Ordering::Relaxed);
                }
                None => {
                    if self.miss == Miss::None {
                        self.miss = Miss::Lost;
                    }
                }
            }
        }
        let header = words[0];
        let shift = (header & 0xF) as u32;
        let filter = (((header >> 4) & 0xF) as usize).min(4);
        let flags = header >> 8;
        for i in 0..28 {
            let word = words[1 + i / 4] as u32;
            let mut sample = (((word >> ((i & 3) * 4)) & 0xF) << 12) as u16 as i16 as i32 >> shift;
            sample += (self.s1 * FILTER[filter][0] + self.s2 * FILTER[filter][1] + 32) >> 6;
            sample = sample.clamp(-32768, 32767);
            self.s2 = self.s1;
            self.s1 = sample;
            self.buffer[half + i] = sample as i16;
            self.wide[28 + half + i] = sample as f32;
        }
        if let Some(m) = &self.music {
            self.next = m.next_address();
            return;
        }
        if flags & 4 != 0 && !self.lsax_written {
            self.lsax = at;
        }
        self.next = (at + 8) & RAM_MASK;
        if flags & 1 != 0 {
            self.next = self.lsax;
            if flags & 2 == 0 {
                self.phase = Phase::Release;
                self.env.level = 0;
            }
        }
    }

    fn key_on(&mut self, banks: &[Arc<Bank>]) {
        self.key_on = false;
        self.lsax_written = false;
        self.next = self.ssa;
        self.s1 = 0;
        self.s2 = 0;
        self.position = 0;
        self.wide = [0.0; 84];
        self.phase = Phase::Attack;
        self.env = Envelope::default();
        self.known = true;
        let at = self.ssa & RAM_MASK;
        self.bank = banks.iter().find(|b| b.contains(at)).cloned();
        self.asset = self.bank.as_ref().map(|b| b.asset(at));
        if self.bank.is_none() && at == SILENT_BLOCK {
            // (sceSdInit keys every voice on it at boot, at volume 0, before STREAM has written it: then it is not silence yet
            // - the check saw 98s, 2026-12-18 - so these stay the chip's)
            self.asset = Some(Arc::from("<silent block, boot>"));
        }
        if let Some(m) = &self.music {
            self.asset = Some(m.name());
        }
        self.miss = if self.bank.is_some() || self.music.is_some() {
            Miss::None
        } else if (STREAM_FIRST..STREAM_END).contains(&at) {
            Miss::Stream
        } else {
            Miss::NoBank
        };
        self.speech = None;
        if self.miss == Miss::Stream && at == SPEECH_SSA {
            if let Some((data, last_seg, tag)) = crate::audio_police::take_sentence() {
                self.speech = Some((data, 0, last_seg));
                self.miss = Miss::None;
                self.asset = Some(Arc::from(format!("speech/DAT.PCK+0x{tag:X}")));
            }
        }
        self.decode_block(0, banks);
        self.decode_block(28, banks);
    }

    fn update_envelope(&mut self) {
        let e = &mut self.env;
        match self.phase {
            Phase::Attack => {
                e.step(((self.adsr1 >> 8) & 0x7F) as i32, false, self.adsr1 & 0x8000 != 0);
                if e.level >= 0x7FFF {
                    self.phase = Phase::Decay;
                }
            }
            Phase::Decay => {
                e.step((((self.adsr1 >> 4) & 0xF) << 2) as i32, true, true);
                if e.level <= (((self.adsr1 & 0xF) as i32) + 1) * 0x800 {
                    self.phase = Phase::Sustain;
                }
            }
            Phase::Sustain => e.step(((self.adsr2 >> 6) & 0x7F) as i32, self.adsr2 & 0x4000 != 0, self.adsr2 & 0x8000 != 0),
            Phase::Release => {
                e.step(((self.adsr2 & 0x1F) << 2) as i32, true, self.adsr2 & 0x20 != 0);
                if e.level <= 0 {
                    self.phase = Phase::Off;
                }
            }
            Phase::Off => {}
        }
    }

    /// (S2b, Modern) the sample at buffer[index] + frac / 0x1000 through the 32-tap Kaiser sinc (voices.rs, carsound's), band-limited
    /// when pitched up (wider, at most 28 samples a side: the blocks in hand), in place of the chip's line between two samples
    fn sinc(&self, index: usize, frac: i32, step: u32) -> i32 {
        let cutoff = if step > 0x1000 { 4096.0 / step as f32 } else { 1.0 };
        let half = ((16.0 / cutoff).ceil() as i32).min(28);
        let f = frac as f32 / 4096.0;
        let k = crate::voices::kernel();
        let at = |j: i32| self.wide[(28 + j) as usize];
        if half == 16 {
            return k.dot(f, self.wide[index + 13..index + 45].try_into().unwrap()).round().clamp(-32768.0, 32767.0) as i32;
        }
        let mut acc = 0.0f32;
        for t in (-half + 1)..=half {
            acc += at(index as i32 + t) * k.at((t as f32 - f) * cutoff);
        }
        (acc * cutoff).round().clamp(-32768.0, 32767.0) as i32
    }

    /// the batch (spu2.cpp render_voice in chip mode): `out` after the envelope, `vol` the volume used; the samples made.
    /// hq (Modern): the samples through our sinc, the rest the chip's steps
    fn render(&mut self, banks: &[Arc<Bank>], out: &mut [i32; FRAME_SAMPLES], vol: &mut [[i32; 2]; FRAME_SAMPLES], hq: bool) -> u8 {
        if self.key_on {
            self.key_on(banks);
        }
        let step = (self.pitch as u32).min(0x3FFF);
        let (sweep_l, sweep_r) = (self.voll & 0x8000 != 0, self.volr & 0x8000 != 0);
        let (fixed_l, fixed_r) = (fixed(self.voll), fixed(self.volr));
        let mut position = self.position;
        let mut made = 0u8;
        for n in 0..FRAME_SAMPLES {
            if self.phase == Phase::Off {
                break;
            }
            let index = (position >> 12) as usize;
            let frac = (position & 0xFFF) as i32;
            let sample = if hq { self.sinc(index, frac, step) } else { (self.buffer[index] as i32 * (0x1000 - frac) + self.buffer[index + 1] as i32 * frac) >> 12 };
            position += step;
            while (position >> 12) >= 28 {
                position -= 28 << 12;
                self.wide.copy_within(28..84, 0);
                self.buffer.copy_within(28..56, 0);
                self.decode_block(28, banks);
            }
            self.update_envelope();
            out[n] = sample * self.env.level >> 15;
            let vl = if sweep_l { volume(self.voll, &mut self.vol[0]) } else { fixed_l };
            let vr = if sweep_r { volume(self.volr, &mut self.vol[1]) } else { fixed_r };
            vol[n] = [vl, vr];
            made = n as u8 + 1;
        }
        self.position = position;
        made
    }
}

struct Core {
    voices: [Voice; 24],
    regs: [u16; 0x200],
    mvol: [u16; 2],
}

impl Default for Core {
    fn default() -> Self {
        Core { voices: std::array::from_fn(|_| Voice::default()), regs: [0; 0x200], mvol: [0x3FFF, 0x3FFF] }
    }
}

impl Core {
    fn pair(&self, off: usize) -> u32 { self.regs[off >> 1] as u32 | ((self.regs[(off + 2) >> 1] & 0xFF) as u32) << 16 }
    /// route bits as the VoiceFrame has them: dry left / right, reverb left / right (spu2.cpp routing())
    fn route(&self, i: usize, reverb_off: bool) -> u8 {
        let bit = 1u32 << i;
        let mmix = self.regs[0x198 >> 1];
        let reverb = self.regs[0x19A >> 1] & 0x80 != 0 && !reverb_off;
        let mut r = 0u8;
        if self.pair(0x188) & bit != 0 { r |= 1; }
        if self.pair(0x190) & bit != 0 { r |= 2; }
        if reverb && mmix & 0x200 != 0 && self.pair(0x18C) & bit != 0 { r |= 4; }
        if reverb && mmix & 0x100 != 0 && self.pair(0x194) & bit != 0 { r |= 8; }
        r
    }
}

// ---- the files ----

/// A 48 kHz 16-bit stereo WAV, its header brought up to date about once a second (a run cut short still plays)
pub(crate) struct Wav {
    file: std::io::BufWriter<std::fs::File>,
    frames: u64,
    synced: u64,
}

impl Wav {
    pub(crate) fn create(path: &str) -> Option<Wav> {
        let file = std::fs::File::create(path).map_err(|e| eprintln!("[audio] cannot write {path}: {e}")).ok()?;
        let mut w = Wav { file: std::io::BufWriter::with_capacity(1 << 16, file), frames: 0, synced: 0 };
        w.header();
        Some(w)
    }
    fn header(&mut self) {
        let bytes = (self.frames * 4).min(0xFFFF_FFF0) as u32;
        let words: [u32; 11] = [0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 0x00020001, 48000, 48000 * 4, 0x00100004, 0x61746164, bytes];
        let mut raw = [0u8; 44];
        for (i, w) in words.iter().enumerate() {
            raw[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        // (BufWriter's seek writes out what it holds first)
        let _ = self.file.seek(SeekFrom::Start(0)).and_then(|_| self.file.write_all(&raw)).and_then(|_| self.file.seek(SeekFrom::End(0)).map(|_| ()));
        self.synced = self.frames;
    }
    pub(crate) fn write(&mut self, lr: &[[i32; 2]; FRAME_SAMPLES]) {
        let mut raw = [0u8; FRAME_SAMPLES * 4];
        for (n, s) in lr.iter().enumerate() {
            raw[n * 4..n * 4 + 2].copy_from_slice(&(s[0].clamp(-32768, 32767) as i16).to_le_bytes());
            raw[n * 4 + 2..n * 4 + 4].copy_from_slice(&(s[1].clamp(-32768, 32767) as i16).to_le_bytes());
        }
        let _ = self.file.write_all(&raw);
        self.frames += FRAME_SAMPLES as u64;
        if self.frames - self.synced >= 48000 {
            self.header();
        }
    }
}

impl Drop for Wav {
    fn drop(&mut self) { self.header(); }
}

// ---- the engine ----

#[derive(Default)]
struct Stats {
    batches: u64,
    voice_batches: u64,   // chip voices a batch, summed
    native: u64,          // of those, ours
    compared: u64,        // compared sample for sample (check mode)
    mismatched: u64,      // voice-batches that differed
    missed: [u64; 5],     // chip voice-batches not ours, by Miss
    ours_alone: u64,      // voice-batches we played and the chip did not
    repanned: u64,        // voice-batches placed by us from their emitter (NFS_AUDIO_3D)
    starts_native: u64,
    starts_missed: [u64; 5],
    assets: HashMap<Arc<str>, [u64; 2]>, // key-ons: native / passed through (by asset name or class)
}

struct Engine {
    cores: [Core; 2],
    banks: Vec<Arc<Bank>>,
    banks_gen: u64,
    verify: bool,
    reverb_off: bool,
    speech_log: bool,
    stats: Stats,
    native_wav: Option<Wav>,
    chip_wav: Option<Wav>,
    log: Option<std::io::BufWriter<std::fs::File>>,
    reported: u64,
    // the batch's voices for the mixer (NFS_AUDIO_REPLACE): ours, by core * 24 + index
    play: [bool; FRAME_VOICES],
    out: [[i32; FRAME_SAMPLES]; FRAME_VOICES],
    vol: [[[i32; 2]; FRAME_SAMPLES]; FRAME_VOICES],
    made: [u8; FRAME_VOICES],
    route: [u8; FRAME_VOICES],
    // (S3, audio_police.rs) the chip's voices the mixer leaves out (the sirens, when audio_police.cpp plays them all)
    silence: [bool; FRAME_VOICES],
    world: crate::audio_world::World, // (S4) the reverb, the music's counts
    emitters: [Emitter; FRAME_VOICES],
}

/// (S2b) a chip voice's emitter, by voice number (core * 24 + index): the world position of the sound object its sample
/// belongs to and the player it is heard by (native_audio.cpp, once a frame from the game's bVoiceMgr and the cars' sound objects)
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Emitter {
    pub has: u32,
    pub owner: i32,
    pub position: [f32; 3],
}

static ENGINE: Mutex<Option<Box<Engine>>> = Mutex::new(None);
static REPLACE: AtomicBool = AtomicBool::new(false);

const MISS_NAME: [&str; 5] = ["-", "stream", "no bank", "unknown (before the tap / a loaded state)", "lost (left the bank)"];

fn miss_index(m: Miss) -> usize {
    match m {
        Miss::None => 0,
        Miss::Stream => 1,
        Miss::NoBank => 2,
        Miss::Unknown => 3,
        Miss::Lost => 4,
    }
}

impl Engine {
    fn write(&mut self, off: u32, value: u32) {
        self.world.reg(off, value);
        if off == 0xFFFF_FFFF {
            // the chip reset: everything off and known
            self.cores = [Core::default(), Core::default()];
            return;
        }
        if off == 0xFFFF_FFFE {
            // a state loaded: the voices' state is not ours to know until they are keyed on again
            for c in &mut self.cores {
                for v in &mut c.voices {
                    v.known = false;
                    v.miss = Miss::Unknown;
                }
            }
            return;
        }
        let v = value & 0xFFFF;
        if self.speech_log && off < 0x760 {
            // (S3, NFS_POLICE_SPEECH_LOG=1) every write to a voice playing a sentence, and the key masks
            let k = &self.cores[((off & 0x400) != 0) as usize];
            let o = (off & 0x3FE) as usize;
            let voice = if o < 0x180 { Some(o >> 4) } else if (0x1C0..0x2E0).contains(&o) { Some((o - 0x1C0) / 12) } else { None };
            if voice.is_some_and(|i| k.voices[i].speech.is_some()) || (k.voices.iter().any(|x| x.speech.is_some()) && (0x1A0..0x1A8).contains(&o)) {
                eprintln!("[police] speech reg {:.4} s c{} off 0x{:03X} = 0x{:04X} (voice {:?}, phase {})", self.stats.batches as f64 * FRAME_SAMPLES as f64 / 48000.0,
                          ((off & 0x400) != 0) as u8, o, v, voice, voice.map(|i| k.voices[i].phase as u8).unwrap_or(9));
            }
        }
        if off < 0x760 {
            let k = &mut self.cores[((off & 0x400) != 0) as usize];
            let o = (off & 0x3FE) as usize;
            if o < 0x180 {
                let voice = &mut k.voices[o >> 4];
                match o & 0xF {
                    0x0 => {
                        voice.voll = v as u16;
                        if v & 0x8000 == 0 {
                            voice.vol[0].level = fixed(v as u16);
                        }
                    }
                    0x2 => {
                        voice.volr = v as u16;
                        if v & 0x8000 == 0 {
                            voice.vol[1].level = fixed(v as u16);
                        }
                    }
                    0x4 => voice.pitch = v as u16,
                    0x6 => voice.adsr1 = v as u16,
                    0x8 => voice.adsr2 = v as u16,
                    0xA => voice.env.level = v as u16 as i16 as i32,
                    _ => {}
                }
                return;
            }
            if (0x1C0..0x2E0).contains(&o) {
                let voice = &mut k.voices[(o - 0x1C0) / 12];
                match (o - 0x1C0) % 12 {
                    0 => voice.ssa = set_hi(voice.ssa, v),
                    2 => voice.ssa = set_lo(voice.ssa, v),
                    4 => {
                        voice.lsax = set_hi(voice.lsax, v);
                        voice.lsax_written = true;
                    }
                    6 => {
                        voice.lsax = set_lo(voice.lsax, v);
                        voice.lsax_written = true;
                    }
                    8 => voice.next = set_hi(voice.next, v),
                    _ => voice.next = set_lo(voice.next, v),
                }
                return;
            }
            k.regs[o >> 1] = v as u16;
            let key = |k: &mut Core, mask: u32, on: bool| {
                for (i, voice) in k.voices.iter_mut().enumerate() {
                    if mask & (1 << i) == 0 {
                        continue;
                    }
                    if on {
                        voice.key_on = true;
                    } else if voice.key_on {
                        voice.key_on = false;
                    } else if voice.phase != Phase::Off {
                        voice.phase = Phase::Release;
                    }
                }
            };
            match o {
                0x1A0 => key(k, v, true),
                0x1A2 => key(k, v << 16, true),
                0x1A4 => key(k, v, false),
                0x1A6 => key(k, v << 16, false),
                _ => {}
            }
        } else if off < 0x7B0 {
            let (c, r) = (((off - 0x760) / 0x28) as usize, (off - 0x760) % 0x28);
            if r < 4 {
                self.cores[c].mvol[(r / 2) as usize] = v as u16;
            }
        }
    }

    fn batch(&mut self, f: &VoiceFrame, hq: bool) {
        if BANKS_GEN.load(Ordering::Acquire) != self.banks_gen {
            self.banks_gen = BANKS_GEN.load(Ordering::Acquire);
            self.banks = BANKS.lock().unwrap().clone();
        }
        self.stats.batches += 1;
        let banks = std::mem::take(&mut self.banks);
        // the chip's voices, by core * 24 + index
        let mut chip: [Option<usize>; FRAME_VOICES] = [None; FRAME_VOICES];
        for (k, v) in f.voice[..(f.voices as usize).min(FRAME_VOICES)].iter().enumerate() {
            chip[(v.core as usize & 1) * 24 + (v.index as usize).min(23)] = Some(k);
        }
        let time = self.stats.batches as f64 * FRAME_SAMPLES as f64 / 48000.0;
        self.play = [false; FRAME_VOICES];
        let (mut keyed_at, mut bad_at) = ([false; FRAME_VOICES], [false; FRAME_VOICES]);
        for c in 0..2 {
            for i in 0..24 {
                let slot = c * 24 + i;
                let route = self.cores[c].route(i, self.reverb_off);
                let voice = &mut self.cores[c].voices[i];
                let keyed = voice.key_on;
                if keyed {
                    voice.music = crate::audio_world::music_key_on(slot, voice.ssa & RAM_MASK, voice.pitch);
                }
                let active = keyed || voice.phase != Phase::Off;
                self.made[slot] = 0;
                if active {
                    let (mut out, mut vol) = ([0i32; FRAME_SAMPLES], [[0i32; 2]; FRAME_SAMPLES]);
                    self.made[slot] = voice.render(&banks, &mut out, &mut vol, hq);
                    self.out[slot] = out;
                    self.vol[slot] = vol;
                    self.route[slot] = route;
                }
                let ours = active && voice.known && voice.miss == Miss::None;
                keyed_at[slot] = keyed;
                if keyed {
                    let name: Arc<str> = voice.asset.clone().unwrap_or_else(|| Arc::from(format!("<{}>", MISS_NAME[miss_index(voice.miss)])));
                    let e = self.stats.assets.entry(name.clone()).or_insert([0, 0]);
                    if ours {
                        e[0] += 1;
                        self.stats.starts_native += 1;
                    } else {
                        e[1] += 1;
                        self.stats.starts_missed[miss_index(voice.miss)] += 1;
                    }
                    if let Some(log) = &mut self.log {
                        let _ = writeln!(log, "{time:10.4} c{c} v{i:2} ssa 0x{:05X} pitch 0x{:04X} adsr {:04X} {:04X} {} {}", voice.ssa, voice.pitch, voice.adsr1,
                                         voice.adsr2, if ours { "native" } else { "chip" }, name);
                    }
                }
                match (ours, chip[slot]) {
                    (true, Some(k)) => {
                        self.stats.native += 1;
                        self.play[slot] = true;
                        if self.verify {
                            self.stats.compared += 1;
                            let fv = &f.voice[k];
                            let n = self.made[slot] as usize;
                            let mut bad = None;
                            if fv.samples as usize != n || fv.route != self.route[slot] {
                                bad = Some(0usize);
                            } else {
                                for s in 0..n {
                                    if (!hq && fv.out[s] != self.out[slot][s]) || fv.vol[s] != self.vol[slot][s] {
                                        bad = Some(s);
                                        break;
                                    }
                                }
                            }
                            if let Some(s) = bad {
                                bad_at[slot] = true;
                                self.stats.mismatched += 1;
                                if self.stats.mismatched <= 40 {
                                    eprintln!("[audio] MISMATCH at {time:.4} s voice c{c} v{i} ({}) sample {s}: ours made {} out {} vol {:?} route {}, the chip made {} out {} vol {:?} route {}",
                                              voice.asset.as_deref().unwrap_or("?"), n, self.out[slot][s], self.vol[slot][s], self.route[slot], fv.samples, fv.out[s], fv.vol[s], fv.route);
                                }
                            }
                        }
                    }
                    (true, None) => {
                        if self.made[slot] > 0 {
                            self.stats.ours_alone += 1;
                            if self.verify && self.stats.ours_alone <= 20 {
                                eprintln!("[audio] MISMATCH at {time:.4} s voice c{c} v{i} ({}): ours plays, the chip's is silent", voice.asset.as_deref().unwrap_or("?"));
                            }
                        }
                    }
                    (false, Some(_)) => {
                        let m = if voice.known { voice.miss } else { Miss::Unknown };
                        if m == Miss::None {
                            // followed and in a bank, yet silent here: the mirror missed a command
                            self.stats.mismatched += 1;
                            if self.verify && self.stats.mismatched <= 40 {
                                eprintln!("[audio] MISMATCH at {time:.4} s voice c{c} v{i} ({}): the chip plays, ours is silent", voice.asset.as_deref().unwrap_or("?"));
                            }
                        } else {
                            self.stats.missed[miss_index(m)] += 1;
                        }
                    }
                    (false, None) => {}
                }
                if chip[slot].is_some() {
                    self.stats.voice_batches += 1;
                }
            }
        }
        self.banks = banks;
        // (S4) our reverb, from the wet sends of the voices (ours where we play them)
        {
            let (play, made, out, vol) = (&self.play, &self.made, &self.out, &self.vol);
            // (in Modern our samples are the sinc copy, the chip's reverb takes its linear ones: the chip's then)
            let ours = |slot: usize| (!hq && play[slot]).then(|| (made[slot], out[slot], vol[slot]));
            let cores = &self.cores;
            let is_music = |slot: usize| cores[slot / 24].voices[slot % 24].music.is_some();
            self.world.batch(f, &ours, &is_music, self.verify);
        }
        // (S3) the police's class: counts, the chip's sirens to a file, the voices left out of the mix
        {
            let slots: Vec<crate::audio_police::Slot> = (0..FRAME_VOICES)
                .map(|slot| {
                    let v = &self.cores[slot / 24].voices[slot % 24];
                    crate::audio_police::Slot { asset: v.asset.as_deref(), stream: v.miss == Miss::Stream, keyed: keyed_at[slot],
                                                ours: v.known && v.miss == Miss::None && (keyed_at[slot] || v.phase != Phase::Off), chip: chip[slot], bad: bad_at[slot] }
                })
                .collect();
            self.silence = [false; FRAME_VOICES];
            crate::audio_police::batch(f, &slots, &mut self.silence);
        }
        // (S2b) NFS_AUDIO_3D: the voices we play that have an emitter (a car's sound object: emitters()) re-panned from its place
        // as heard from its player's camera - the chip's level kept (the game's distance envelope, its envelope, its sweeps),
        // its pan ours. Only what the mixer takes (NFS_AUDIO_REPLACE); after the check, which compares the chip's own pan
        if crate::voices::three_d() && REPLACE.load(Ordering::Relaxed) {
            let listeners = crate::voices::listeners();
            for slot in 0..FRAME_VOICES {
                let e = &self.emitters[slot];
                if !self.play[slot] || e.has == 0 {
                    continue;
                }
                let Some(pan) = crate::voices::emitter_pan(&listeners, &e.position, e.owner) else { continue };
                let g = crate::voices::pan_gains(pan);
                let norm = (g[0] * g[0] + g[1] * g[1]).sqrt().max(1e-6);
                for n in 0..self.made[slot] as usize {
                    let [l, r] = self.vol[slot][n];
                    let a = ((l as f32) * (l as f32) + (r as f32) * (r as f32)).sqrt() / norm;
                    self.vol[slot][n] = [(a * g[0]).round().min(32767.0) as i32, (a * g[1]).round().min(32767.0) as i32];
                }
                self.stats.repanned += 1;
            }
        }
        // the files: our voices alone, and the chip's copy of the same voices, each mixed as the chip mixes
        if self.native_wav.is_some() || self.chip_wav.is_some() {
            let mut ours = [[[0i32; 2]; FRAME_SAMPLES]; 2];
            let mut theirs = [[[0i32; 2]; FRAME_SAMPLES]; 2];
            for slot in 0..FRAME_VOICES {
                let (Some(k), true) = (chip[slot], self.made[slot] > 0 && self.cores[slot / 24].voices[slot % 24].known && self.cores[slot / 24].voices[slot % 24].miss == Miss::None) else { continue };
                let c = slot / 24;
                let fv = &f.voice[k];
                for side in 0..2 {
                    if self.route[slot] & (1 << side) != 0 {
                        for n in 0..self.made[slot] as usize {
                            ours[c][n][side] = ours[c][n][side].wrapping_add(self.out[slot][n].wrapping_mul(self.vol[slot][n][side]) >> 15);
                        }
                    }
                    if fv.route & (1 << side) != 0 {
                        for n in 0..(fv.samples as usize).min(FRAME_SAMPLES) {
                            theirs[c][n][side] = theirs[c][n][side].wrapping_add(fv.out[n].wrapping_mul(fv.vol[n][side]) >> 15);
                        }
                    }
                }
            }
            let mix = |sum: &[[[i32; 2]; FRAME_SAMPLES]; 2], masters: [[i32; 2]; 2]| {
                let mut lr = [[0i32; 2]; FRAME_SAMPLES];
                for n in 0..FRAME_SAMPLES {
                    for side in 0..2 {
                        lr[n][side] = (sum[0][n][side].wrapping_mul(masters[0][side]) >> 15).wrapping_add(sum[1][n][side].wrapping_mul(masters[1][side]) >> 15);
                    }
                }
                lr
            };
            let our_masters = [[master(self.cores[0].mvol[0]), master(self.cores[0].mvol[1])], [master(self.cores[1].mvol[0]), master(self.cores[1].mvol[1])]];
            let a = mix(&ours, our_masters);
            let b = mix(&theirs, f.master);
            if let Some(w) = &mut self.native_wav {
                w.write(&a);
            }
            if let Some(w) = &mut self.chip_wav {
                w.write(&b);
            }
        }
        if self.stats.batches - self.reported >= 75000 {
            self.reported = self.stats.batches;
            self.report();
        }
    }

    fn report(&self) {
        let s = &self.stats;
        let pct = |a: u64, b: u64| if b > 0 { 100.0 * a as f64 / b as f64 } else { 0.0 };
        eprintln!("[audio] {:.1} s: the chip's voices {} a batch avg; native {} of {} voice-batches ({:.1} %); passed through: stream {}, no bank {}, unknown {}, lost {}; ours alone {}",
                  s.batches as f64 * FRAME_SAMPLES as f64 / 48000.0, if s.batches > 0 { format!("{:.1}", s.voice_batches as f64 / s.batches as f64) } else { "0".into() },
                  s.native, s.voice_batches, pct(s.native, s.voice_batches), s.missed[1], s.missed[2], s.missed[3], s.missed[4], s.ours_alone);
        eprintln!("[audio] key-ons: native {}, passed through: stream {}, no bank {}, unknown {}; banks known {}; blocks from the silent loop block {}", s.starts_native,
                  s.starts_missed[1], s.starts_missed[2], s.starts_missed[3], self.banks.len(), SILENT_READS.load(Ordering::Relaxed));
        if s.repanned > 0 {
            eprintln!("[audio] placed from their emitters (NFS_AUDIO_3D): {} voice-batches", s.repanned);
        }
        if self.verify {
            eprintln!("[audio] check: {} voice-batches compared sample for sample with the chip, {} mismatched{}", s.compared, s.mismatched,
                      if s.mismatched == 0 && s.ours_alone == 0 { " (identical)" } else { "" });
        }
        crate::audio_police::report(false);
    }

    fn final_report(&mut self) {
        self.report();
        self.world.report(self.verify);
        self.world.finish();
        crate::audio_world::report_classes(&self.stats.assets);
        let mut list: Vec<_> = self.stats.assets.iter().collect();
        list.sort_by(|a, b| (b.1[0] + b.1[1]).cmp(&(a.1[0] + a.1[1])).then(a.0.cmp(b.0)));
        let line: Vec<String> = list.iter().take(60).map(|(n, c)| format!("{n} {}/{}", c[0], c[1])).collect();
        eprintln!("[audio] key-ons by asset (native / passed through), {} assets: {}", list.len(), line.join(", "));
        if let Some(log) = &mut self.log {
            let _ = writeln!(log, "# key-ons by asset (native / passed through)");
            for (n, c) in &list {
                let _ = writeln!(log, "# {n} {} {}", c[0], c[1]);
            }
            let _ = log.flush();
        }
        self.native_wav = None;
        self.chip_wav = None;
        crate::audio_police::report(true);
    }
}

/// Switches the engine on: verify (check mode), replace (the mixer takes our voices in place of the chip's copy), dump: a
/// folder for the files or null. Before the chip's first write (a static initialiser).
#[no_mangle]
pub extern "C" fn nfs_audio_configure(verify: bool, replace: bool, dump: *const c_char) {
    let dir = if dump.is_null() { None } else { Some(unsafe { CStr::from_ptr(dump) }.to_string_lossy().into_owned()).filter(|d| !d.is_empty()) };
    if let Some(d) = &dir {
        let _ = std::fs::create_dir_all(d);
    }
    let file = |name: &str| dir.as_ref().map(|d| format!("{d}/{name}"));
    let engine = Engine {
        cores: [Core::default(), Core::default()],
        banks: Vec::new(),
        banks_gen: u64::MAX,
        verify,
        speech_log: std::env::var("NFS_POLICE_SPEECH_LOG").is_ok_and(|v| v == "1"),
        reverb_off: std::env::var("PS2_SPU2_REVERB").is_ok_and(|v| v == "0"),
        stats: Stats::default(),
        native_wav: file("native.wav").and_then(|p| Wav::create(&p)),
        chip_wav: file("chip_voices.wav").and_then(|p| Wav::create(&p)),
        log: file("voices.log").and_then(|p| std::fs::File::create(p).ok()).map(std::io::BufWriter::new),
        reported: 0,
        play: [false; FRAME_VOICES],
        out: [[0; FRAME_SAMPLES]; FRAME_VOICES],
        vol: [[[0; 2]; FRAME_SAMPLES]; FRAME_VOICES],
        made: [0; FRAME_VOICES],
        route: [0; FRAME_VOICES],
        silence: [false; FRAME_VOICES],
        world: crate::audio_world::World::new(),
        emitters: [Emitter::default(); FRAME_VOICES],
    };
    *ENGINE.lock().unwrap() = Some(Box::new(engine));
    REPLACE.store(replace, Ordering::Relaxed);
}

/// (S2b) the chip voices' emitters, 48 of them (the game thread, once a frame)
#[no_mangle]
pub extern "C" fn nfs_audio_emitters(emitters: *const Emitter) {
    if emitters.is_null() {
        return;
    }
    if let Some(e) = ENGINE.lock().unwrap().as_mut() {
        e.emitters.copy_from_slice(unsafe { std::slice::from_raw_parts(emitters, FRAME_VOICES) });
    }
}

/// One register write the chip took (ps2::set_audio_register_tap): its offset, its value
#[no_mangle]
pub extern "C" fn nfs_audio_reg(off: u32, value: u32) {
    if let Some(e) = ENGINE.lock().unwrap().as_mut() {
        e.write(off, value);
    }
}

/// One batch of the chip (before the mixer's): our voices made, compared (check mode), the files written. hq: the frame's
/// `out` is Modern's sinc copy (then only the volumes are compared)
#[no_mangle]
pub extern "C" fn nfs_audio_batch(frame: *const VoiceFrame, hq: bool) {
    if frame.is_null() {
        return;
    }
    if let Some(e) = ENGINE.lock().unwrap().as_mut() {
        e.batch(unsafe { &*frame }, hq);
    }
}

/// The run's end: the counts and the files closed
#[no_mangle]
pub extern "C" fn nfs_audio_finish() {
    if let Some(e) = ENGINE.lock().unwrap().as_mut() {
        e.final_report();
    }
}

/// For the mixer (NFS_AUDIO_REPLACE): our samples for each voice of the batch we play; the mixer leaves the chip's copy of
/// those out
pub struct Ours<'a>(&'a Engine);

impl<'a> Ours<'a> {
    /// (samples made, out, vol) of the voice at core / index, when it is ours
    pub fn get(&self, core: u8, index: u8) -> Option<(u8, &'a [i32; FRAME_SAMPLES], &'a [[i32; 2]; FRAME_SAMPLES])> {
        let e = self.0;
        if crate::mp3::owns(core, index) {
            return None; // (the MP3 player: the song in the batch's copy plays there)
        }
        let slot = (core as usize & 1) * 24 + (index as usize).min(23);
        if e.silence[slot] {
            return Some((0, &e.out[slot], &e.vol[slot])); // (S3) left out: no samples
        }
        (e.play[slot] && REPLACE.load(Ordering::Relaxed)).then(|| (e.made[slot], &e.out[slot], &e.vol[slot]))
    }
    /// (S4) the bed of core `c` at sample `n`, side `s` with our reverb's return in place of the chip's
    pub fn bed(&self, f: &VoiceFrame, c: usize, n: usize, s: usize) -> i32 { self.0.world.bed(f, c, n, s) }
}

/// calls `f` with our voices when the mixer is to take them (NFS_AUDIO_REPLACE=1); false: not replacing
pub fn with_ours(f: impl FnOnce(&Ours)) -> bool {
    if !REPLACE.load(Ordering::Relaxed) && !crate::audio_police::silencing() {
        return false;
    }
    let guard = ENGINE.lock().unwrap();
    let Some(e) = guard.as_ref() else { return false };
    f(&Ours(e));
    true
}
