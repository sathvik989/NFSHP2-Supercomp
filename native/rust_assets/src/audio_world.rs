//! Native in-game audio, step S4 (NATIVE_AUDIO/world_music_frontend.md section 9): the music, the reverb, the classes.
//!
//! - The music: our own streamer for EA TRAX (SOUND\JUKEBOXM.JBC). The game keeps choosing (cJukeboxPlayer: which tune,
//!   start, stop, pause) and STREAM keeps streaming the tune into SPU RAM and answering the game's ready / finished
//!   questions; native/audio/audio_world.cpp reads the jukebox's choice each frame (read only) and loads the same tune from
//!   the disc on a thread of its own (`nfs_audio_music_*`). When the chip keys on the jukebox's stereo stream voices (start
//!   address = the stereo stream buffers, left 0x5010 / right 0x15010 bytes), our voice (audio.rs, its control mirrored as for
//!   every voice) takes its blocks from our copy of the tune instead: the tune's data is stereo PS-ADPCM interleaved in 0x8000
//!   byte halves (left, right, left, ...; measured 2026-12-18: L / R correlate 0.89 at 0x8000, ~0 at every other size), the
//!   chip's double buffer holds one such half per channel per buffer half, so the n-th block the voice reads is the n-th
//!   block of its channel. The ring's loop flags are STREAM's (in SPU RAM), not the file's (all 0): ours plays straight on.
//! - The reverb: the chip's (spu2.cpp run_reverb, the psx-spx algorithm) run by us on a ring of our own, fed with the
//!   voices' wet sends (route bits 2 / 3), its registers (work area, the 22 addresses, the 10 volumes) and the return volume
//!   (EVOL: the game's SoundScape ramp, 0 .. 0.85, set through PlatSetEffectVolume) from the register tap - read only.
//!   Check mode compares our return with the chip's bed (input x BVOL + return x EVOL; no input in a race).
//! - The classes: the key-ons by kind (menu, front end, race one-shots, ambients, cars, music, streams) for the report.
//!
//! Nothing here writes game, IOP or chip state.

use crate::mixer::{VoiceFrame, FRAME_SAMPLES, FRAME_VOICES};
use std::collections::HashMap;
use std::ffi::{c_char, CStr};
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};

// ---- the music ----

/// the stereo stream's two buffers (bytes 0x5010 / 0x15010, core.md 1.6), in words: one per channel, 0x10000 bytes each
const STEREO_LEFT: u32 = 0x2808;
const STEREO_RIGHT: u32 = 0xA808;
const RING_BLOCKS: u32 = 0x10000 / 16;
/// a stereo chunk of the tune: 0x8000 bytes of the left channel, then 0x8000 of the right
const CHUNK: usize = 0x10000;
const HALF_BLOCKS: u32 = 0x8000 / 16;

pub struct Tune {
    gen: u64,
    name: Arc<str>,
    size: usize,
    chunks: Vec<OnceLock<Box<[u8]>>>,
}

/// the two stereo streams we play: 0 the music (the jukebox: 32 kHz, the chip's pitch 0x0AAB), 1 a movie's sound (44.1 kHz,
/// 0x0EB2 / 0x0EB3; the movie's '01wb' chunks one after the other, the same 0x8000 interleave: L / R correlate 0.986, the
/// intro's EA logo) - the same chip voices, told apart by the pitch at the key-on
static TUNE: [Mutex<Option<Arc<Tune>>>; 2] = [Mutex::new(None), Mutex::new(None)];
/// each one's stream voice (its first: core * 24 + index; the second is the next), u32::MAX: none
static VOICE: [AtomicU32; 2] = [AtomicU32::new(u32::MAX), AtomicU32::new(u32::MAX)];
/// key-ons per kind: ours, not loaded yet, another voice
static KEYS: [[AtomicU64; 3]; 2] = [[AtomicU64::new(0), AtomicU64::new(0), AtomicU64::new(0)], [AtomicU64::new(0), AtomicU64::new(0), AtomicU64::new(0)]];
/// blocks played from our copy, missing (not loaded / past the end)
static BLOCKS: [[AtomicU64; 2]; 2] = [[AtomicU64::new(0), AtomicU64::new(0)], [AtomicU64::new(0), AtomicU64::new(0)]];
const KIND: [&str; 2] = ["music", "movie"];

/// A new stream chosen by the game (kind 0 the jukebox's tune, 1 a movie's sound): its generation, its data's size (for a
/// tune: from the jukebox's bSample m_Offset on), the stream's first voice, its name. Game thread.
#[no_mangle]
pub extern "C" fn nfs_audio_music_tune(kind: u32, gen: u64, size: u32, voice: u32, name: *const c_char) {
    let k = (kind as usize).min(1);
    let name: Arc<str> = if name.is_null() { Arc::from("?") } else { Arc::from(unsafe { CStr::from_ptr(name) }.to_string_lossy().as_ref()) };
    let n = (size as usize).div_ceil(CHUNK);
    *TUNE[k].lock().unwrap() = Some(Arc::new(Tune { gen, name, size: size as usize, chunks: (0..n).map(|_| OnceLock::new()).collect() }));
    VOICE[k].store(voice, Ordering::Release);
}

/// The stream voice of kind `kind` now (each frame; u32::MAX: none)
#[no_mangle]
pub extern "C" fn nfs_audio_music_voice(kind: u32, voice: u32) {
    VOICE[(kind as usize).min(1)].store(voice, Ordering::Release);
}

/// One chunk of stream `gen` of kind `kind` read from the disc (the loader thread): its index, its bytes (CHUNK, the last one
/// shorter)
#[no_mangle]
pub extern "C" fn nfs_audio_music_fill(kind: u32, gen: u64, chunk: u32, data: *const u8, len: usize) {
    if data.is_null() {
        return;
    }
    let Some(t) = TUNE[(kind as usize).min(1)].lock().unwrap().clone() else { return };
    if t.gen != gen || chunk as usize >= t.chunks.len() {
        return;
    }
    let mut b = vec![0u8; CHUNK].into_boxed_slice();
    let n = len.min(CHUNK);
    b[..n].copy_from_slice(unsafe { std::slice::from_raw_parts(data, n) });
    let _ = t.chunks[chunk as usize].set(b);
}

/// Where a music voice is in our copy of the tune
#[derive(Clone)]
pub struct Cursor {
    kind: usize,
    tune: Arc<Tune>,
    ch: u32,
    blocks: u32,
}

impl Cursor {
    pub fn name(&self) -> Arc<str> { Arc::from(format!("{}/{}", KIND[self.kind], self.tune.name)) }

    /// the next block's 8 words (false: not there - not loaded yet, or past the tune's end) and the SPU address the chip
    /// reads it from (its ring)
    pub fn block(&mut self, words: &mut [u16; 8]) -> (bool, u32) {
        let base = if self.ch == 0 { STEREO_LEFT } else { STEREO_RIGHT };
        let at = base + (self.blocks % RING_BLOCKS) * 8;
        let chunk = (self.blocks / HALF_BLOCKS) as usize;
        let off = self.ch as usize * 0x8000 + (self.blocks % HALF_BLOCKS) as usize * 16;
        self.blocks += 1;
        if chunk * CHUNK + off + 16 > self.tune.size {
            BLOCKS[self.kind][1].fetch_add(1, Ordering::Relaxed);
            return (false, at);
        }
        let Some(c) = self.tune.chunks.get(chunk).and_then(|c| c.get()) else {
            BLOCKS[self.kind][1].fetch_add(1, Ordering::Relaxed);
            return (false, at);
        };
        for (i, w) in words.iter_mut().enumerate() {
            *w = u16::from_le_bytes([c[off + i * 2], c[off + i * 2 + 1]]);
        }
        BLOCKS[self.kind][0].fetch_add(1, Ordering::Relaxed);
        (true, at)
    }
    /// the SPU address of the block after the one read last (the chip's NAX on its ring)
    pub fn next_address(&self) -> u32 { (if self.ch == 0 { STEREO_LEFT } else { STEREO_RIGHT }) + (self.blocks % RING_BLOCKS) * 8 }
}

/// A chip voice keyed on at `ssa` (words) with `pitch`: ours to play from our copy when it is the jukebox's (or the movie's)
/// stream voice starting its stereo buffer
pub fn music_key_on(slot: usize, ssa: u32, pitch: u16) -> Option<Cursor> {
    let ch = match ssa {
        STEREO_LEFT => 0,
        STEREO_RIGHT => 1,
        _ => return None,
    };
    let kind = if (0x0E80..0x0EE0).contains(&pitch) { 1 } else { 0 };
    let v = VOICE[kind].load(Ordering::Acquire);
    if v == u32::MAX || (slot as u32 != v && slot as u32 != v + 1) {
        KEYS[kind][2].fetch_add(1, Ordering::Relaxed);
        return None;
    }
    let tune = TUNE[kind].lock().unwrap().clone()?;
    if tune.chunks.first().and_then(|c| c.get()).is_none() {
        KEYS[kind][1].fetch_add(1, Ordering::Relaxed);
        return None;
    }
    KEYS[kind][0].fetch_add(1, Ordering::Relaxed);
    Some(Cursor { kind, tune, ch, blocks: 0 })
}

// ---- the reverb (spu2.cpp run_reverb, one for one) ----

const REV_ADDRESS: usize = 0x2E4;
const K_APF1_SIZE: usize = 0;
const K_APF2_SIZE: usize = 1;
const K_SAME_L_DST: usize = 2;
const K_SAME_R_DST: usize = 3;
const K_COMB1_L: usize = 4;
const K_COMB1_R: usize = 5;
const K_COMB2_L: usize = 6;
const K_COMB2_R: usize = 7;
const K_SAME_L_SRC: usize = 8;
const K_SAME_R_SRC: usize = 9;
const K_DIFF_L_DST: usize = 10;
const K_DIFF_R_DST: usize = 11;
const K_COMB3_L: usize = 12;
const K_COMB3_R: usize = 13;
const K_COMB4_L: usize = 14;
const K_COMB4_R: usize = 15;
const K_DIFF_L_SRC: usize = 16;
const K_DIFF_R_SRC: usize = 17;
const K_APF1_L_DST: usize = 18;
const K_APF1_R_DST: usize = 19;
const K_APF2_L_DST: usize = 20;
const K_APF2_R_DST: usize = 21;
// the volumes, master block 0x14..0x26 of each core
const V_IIR: usize = 0;
const V_COMB1: usize = 1;
const V_COMB2: usize = 2;
const V_COMB3: usize = 3;
const V_COMB4: usize = 4;
const V_WALL: usize = 5;
const V_APF1: usize = 6;
const V_APF2: usize = 7;
const V_IN_L: usize = 8;
const V_IN_R: usize = 9;
const CYCLES_PER_SAMPLE: u64 = 768;

fn clamp16(v: i32) -> i32 { v.clamp(-32768, 32767) }
fn mul15(sample: i32, volume: u16) -> i32 { sample * (volume as i16 as i32) >> 15 }
fn master(reg: u16) -> i32 { if reg & 0x8000 != 0 { 0x7FFF } else { ((reg as u32) << 1) as u16 as i16 as i32 } }

#[derive(Default)]
struct RevCore {
    regs: Vec<u16>,     // the core's registers 0x000..0x400 (words), as the tap wrote them
    mblock: [u16; 8],   // the master block 0x00..0x0E: MVOL, EVOL, AVOL, BVOL (its reverb volumes 0x10..0x26 sit in regs from 0x3E0, as the chip keeps them)
    ring: Vec<u16>,     // our work area (the chip's is SPU RAM ESA..EEA)
    ring_at: (u32, u64),
    last: [i32; 2],
    ret: [[i32; 2]; FRAME_SAMPLES], // the batch's return x EVOL (ours)
}

impl RevCore {
    fn new() -> Self { RevCore { regs: vec![0; 0x200], ..Default::default() } }
    fn reg32(&self, off: usize) -> u32 { (self.regs[off >> 1] as u32) << 16 | self.regs[(off + 2) >> 1] as u32 }

    fn run(&mut self, step_base: u64, input: &[[i32; 2]; FRAME_SAMPLES]) -> [[i32; 2]; FRAME_SAMPLES] {
        let mut out = [[0i32; 2]; FRAME_SAMPLES];
        let start = self.reg32(0x2E0) & 0xFFFFF;
        let end = (((self.regs[0x33C >> 1] as u32) << 16) | 0xFFFF) & 0xFFFFF;
        let size: u64 = if end >= start { (end - start + 1) as u64 } else { 0 };
        if size < 64 {
            return out;
        }
        if self.ring_at != (start, size) {
            // a new work area: the game clears it (libsd ClearEffectWorkArea) when it sets one
            self.ring_at = (start, size);
            self.ring = vec![0; size as usize];
        }
        // every address taken modulo the ring once a batch (the chip's `% size` at each cell, without a division per cell)
        let mut address = [0u64; 22];
        for (i, a) in address.iter_mut().enumerate() {
            *a = self.reg32(REV_ADDRESS + i * 4) as u64 % size;
        }
        let back = |apf: usize, len: usize| (address[apf] + size - address[len]) % size;
        let (apf1_l, apf1_r) = (back(K_APF1_L_DST, K_APF1_SIZE), back(K_APF1_R_DST, K_APF1_SIZE));
        let (apf2_l, apf2_r) = (back(K_APF2_L_DST, K_APF2_SIZE), back(K_APF2_R_DST, K_APF2_SIZE));
        let vol: [u16; 10] = std::array::from_fn(|i| self.regs[(0x3E4 >> 1) + i]);
        let ring = &mut self.ring;
        let mut at = step_base % size;
        for t in 0..FRAME_SAMPLES / 2 {
            // the cell `o` (< size) away from this step's place; `before`: one nearer
            let idx = |o: u64| -> usize {
                let x = at + o;
                (if x >= size { x - size } else { x }) as usize
            };
            let idx_before = |o: u64| -> usize {
                let x = at + o + size - 1;
                let x = if x >= size { x - size } else { x };
                (if x >= size { x - size } else { x }) as usize
            };
            let in_l = mul15((input[t * 2][0] + input[t * 2 + 1][0]) / 2, vol[V_IN_L]);
            let in_r = mul15((input[t * 2][1] + input[t * 2 + 1][1]) / 2, vol[V_IN_R]);
            let mut reflect = |input: i32, source: u64, target: u64| {
                let before = ring[idx_before(target)] as i16 as i32;
                let sum = input + mul15(ring[idx(source)] as i16 as i32, vol[V_WALL]) - before;
                ring[idx(target)] = clamp16(mul15(sum, vol[V_IIR]) + before) as u16;
            };
            reflect(in_l, address[K_SAME_L_SRC], address[K_SAME_L_DST]);
            reflect(in_r, address[K_SAME_R_SRC], address[K_SAME_R_DST]);
            reflect(in_l, address[K_DIFF_R_SRC], address[K_DIFF_L_DST]);
            reflect(in_r, address[K_DIFF_L_SRC], address[K_DIFF_R_DST]);
            let mut side = |c: [usize; 4], apf1: usize, apf2: usize, back1: u64, back2: u64| -> i32 {
                let cell = |ring: &Vec<u16>, o: u64| ring[idx(o)] as i16 as i32;
                let mut o = mul15(cell(ring, address[c[0]]), vol[V_COMB1]) + mul15(cell(ring, address[c[1]]), vol[V_COMB2]) + mul15(cell(ring, address[c[2]]), vol[V_COMB3])
                    + mul15(cell(ring, address[c[3]]), vol[V_COMB4]);
                o = clamp16(o);
                let d1 = cell(ring, back1);
                o = clamp16(o - mul15(d1, vol[V_APF1]));
                ring[idx(address[apf1])] = o as u16;
                o = clamp16(mul15(o, vol[V_APF1]) + d1);
                let d2 = cell(ring, back2);
                o = clamp16(o - mul15(d2, vol[V_APF2]));
                ring[idx(address[apf2])] = o as u16;
                clamp16(mul15(o, vol[V_APF2]) + d2)
            };
            let left = side([K_COMB1_L, K_COMB2_L, K_COMB3_L, K_COMB4_L], K_APF1_L_DST, K_APF2_L_DST, apf1_l, apf2_l);
            let right = side([K_COMB1_R, K_COMB2_R, K_COMB3_R, K_COMB4_R], K_APF1_R_DST, K_APF2_R_DST, apf1_r, apf2_r);
            out[t * 2] = [(self.last[0] + left) / 2, (self.last[1] + right) / 2];
            out[t * 2 + 1] = [left, right];
            self.last = [left, right];
            at = if at + 1 >= size { 0 } else { at + 1 };
        }
        out
    }
}

/// A 48 kHz 16-bit stereo WAV (the stems), its header brought up to date about once a second
struct Stem {
    file: std::io::BufWriter<std::fs::File>,
    frames: u64,
    synced: u64,
}

impl Stem {
    fn create(dir: &str, name: &str) -> Option<Stem> {
        let path = format!("{dir}/{name}");
        let file = std::fs::File::create(&path).map_err(|e| eprintln!("[audio] cannot write {path}: {e}")).ok()?;
        let mut w = Stem { file: std::io::BufWriter::with_capacity(1 << 16, file), frames: 0, synced: 0 };
        w.header();
        Some(w)
    }
    fn header(&mut self) {
        use std::io::{Seek, SeekFrom, Write};
        let bytes = (self.frames * 4).min(0xFFFF_FFF0) as u32;
        let words: [u32; 11] = [0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 0x00020001, 48000, 48000 * 4, 0x00100004, 0x61746164, bytes];
        let mut raw = [0u8; 44];
        for (i, w) in words.iter().enumerate() {
            raw[i * 4..i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        let _ = self.file.seek(SeekFrom::Start(0)).and_then(|_| self.file.write_all(&raw)).and_then(|_| self.file.seek(SeekFrom::End(0)).map(|_| ()));
        self.synced = self.frames;
    }
    fn write(&mut self, lr: &[[i32; 2]; FRAME_SAMPLES]) {
        use std::io::Write;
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

impl Drop for Stem {
    fn drop(&mut self) { self.header(); }
}

/// the stems (NFS_AUDIO_DUMP=<dir>): ours and the chip's copy of the same, each mixed as the chip mixes (routing, master volume)
struct Stems {
    music: Option<Stem>,      // music.wav: the stereo stream voices (music, movies) we play
    music_chip: Option<Stem>, // music_chip.wav: the chip's copy of them
    reverb: Option<Stem>,     // reverb.wav: our reverb's return
    reverb_chip: Option<Stem>, // reverb_chip.wav: the chip's (its bed)
}

pub struct World {
    stems: Option<Stems>,
    rev: [RevCore; 2],
    rev_known: bool, // false after a state load: the chip's work area came from the state, ours did not
    reverb_off: bool,
    pub rev_on: bool, // the batch's return is ours (the mixer may take it)
    // the check
    rev_batches: u64,
    rev_compared: u64,
    rev_mismatched: u64,
    rev_input: u64, // batches with the DMA input on (a movie): its part of the bed is not ours
    rev_loud: u64,  // batches with a return != 0
    rev_peak: i32,
}

impl World {
    pub fn new() -> Self {
        let stems = std::env::var("NFS_AUDIO_DUMP").ok().filter(|d| !d.is_empty()).map(|d| Stems {
            music: Stem::create(&d, "music.wav"),
            music_chip: Stem::create(&d, "music_chip.wav"),
            reverb: Stem::create(&d, "reverb.wav"),
            reverb_chip: Stem::create(&d, "reverb_chip.wav"),
        });
        World { stems, rev: [RevCore::new(), RevCore::new()], rev_known: true, reverb_off: std::env::var("PS2_SPU2_REVERB").is_ok_and(|v| v == "0"), rev_on: false, rev_batches: 0,
                rev_compared: 0, rev_mismatched: 0, rev_input: 0, rev_loud: 0, rev_peak: 0 }
    }

    /// a register write the chip took (the tap; 0xFFFFFFFF: the chip reset, 0xFFFFFFFE: a state loaded - its registers follow
    /// as writes)
    pub fn reg(&mut self, off: u32, value: u32) {
        if off == 0xFFFF_FFFF {
            self.rev = [RevCore::new(), RevCore::new()];
            self.rev_known = true;
            return;
        }
        if off == 0xFFFF_FFFE {
            self.rev_known = false;
            return;
        }
        let v = (value & 0xFFFF) as u16;
        if off < 0x760 {
            let k = &mut self.rev[((off & 0x400) != 0) as usize];
            k.regs[((off & 0x3FE) >> 1) as usize] = v;
        } else if off < 0x7B0 {
            let (c, r) = (((off - 0x760) / 0x28) as usize, ((off - 0x760) % 0x28) as usize);
            if r < 0x10 {
                self.rev[c].mblock[r / 2] = v;
            } else if r < 0x28 {
                self.rev[c].regs[(0x3E0 >> 1) + (r - 0x10) / 2] = v;
            }
        }
    }

    /// One batch: the wet sends of the voices (ours where we play them: `ours(slot)` = (samples, out, vol)), our reverb, the check
    /// against the chip's bed
    /// is_music(slot): the voice plays from our copy of a stereo stream (the stems)
    pub fn batch(&mut self, f: &VoiceFrame, ours: &dyn Fn(usize) -> Option<(u8, [i32; FRAME_SAMPLES], [[i32; 2]; FRAME_SAMPLES])>, is_music: &dyn Fn(usize) -> bool, verify: bool) {
        self.rev_batches += 1;
        let mut wet = [[[0i32; 2]; FRAME_SAMPLES]; 2];
        for v in &f.voice[..(f.voices as usize).min(FRAME_VOICES)] {
            if v.route & 12 == 0 {
                continue;
            }
            let c = (v.core & 1) as usize;
            let slot = c * 24 + (v.index as usize).min(23);
            let (n, out, vol) = ours(slot).unwrap_or((v.samples, v.out, v.vol));
            for s in 0..2 {
                if v.route & (4 << s) != 0 {
                    for i in 0..(n as usize).min(FRAME_SAMPLES) {
                        wet[c][i][s] += out[i] * vol[i][s] >> 15;
                    }
                }
            }
        }
        let step_base = f.tick / (2 * CYCLES_PER_SAMPLE);
        let mut input_on = false;
        for c in 0..2 {
            let k = &mut self.rev[c];
            let on = k.regs[0x19A >> 1] & 0x80 != 0 && !self.reverb_off;
            input_on |= k.regs[0x1B0 >> 1] != 0;
            k.ret = [[0; 2]; FRAME_SAMPLES];
            if on {
                let echo = k.run(step_base, &wet[c]);
                let evol = [master(k.mblock[2]), master(k.mblock[3])];
                for n in 0..FRAME_SAMPLES {
                    for s in 0..2 {
                        k.ret[n][s] = echo[n][s] * evol[s] >> 15;
                    }
                }
            }
        }
        let loud = self.rev.iter().any(|k| k.ret.iter().flatten().any(|&x| x != 0));
        if loud {
            self.rev_loud += 1;
            self.rev_peak = self.rev_peak.max(self.rev.iter().flat_map(|k| k.ret.iter().flatten()).map(|x| x.abs()).max().unwrap_or(0));
        }
        self.rev_on = self.rev_known && !input_on;
        if self.stems.is_some() {
            self.write_stems(f, ours, is_music);
        }
        if input_on {
            self.rev_input += 1;
        } else if verify && self.rev_known {
            self.rev_compared += 1;
            let mut bad = None;
            'all: for c in 0..2 {
                for n in 0..FRAME_SAMPLES {
                    for s in 0..2 {
                        if self.rev[c].ret[n][s] != f.bed[c][n][s] {
                            bad = Some((c, n, s));
                            break 'all;
                        }
                    }
                }
            }
            if let Some((c, n, s)) = bad {
                self.rev_mismatched += 1;
                if self.rev_mismatched <= 20 {
                    eprintln!("[audio] REVERB MISMATCH batch {} core {c} sample {n} side {s}: ours {}, the chip's bed {}", self.rev_batches, self.rev[c].ret[n][s], f.bed[c][n][s]);
                }
            }
        }
    }

    fn write_stems(&mut self, f: &VoiceFrame, ours: &dyn Fn(usize) -> Option<(u8, [i32; FRAME_SAMPLES], [[i32; 2]; FRAME_SAMPLES])>, is_music: &dyn Fn(usize) -> bool) {
        let masters = f.master;
        let mix = |sum: &[[[i32; 2]; FRAME_SAMPLES]; 2]| {
            let mut lr = [[0i32; 2]; FRAME_SAMPLES];
            for n in 0..FRAME_SAMPLES {
                for s in 0..2 {
                    lr[n][s] = (sum[0][n][s].wrapping_mul(masters[0][s]) >> 15).wrapping_add(sum[1][n][s].wrapping_mul(masters[1][s]) >> 15);
                }
            }
            lr
        };
        let (mut a, mut b) = ([[[0i32; 2]; FRAME_SAMPLES]; 2], [[[0i32; 2]; FRAME_SAMPLES]; 2]);
        for v in &f.voice[..(f.voices as usize).min(FRAME_VOICES)] {
            let c = (v.core & 1) as usize;
            let slot = c * 24 + (v.index as usize).min(23);
            if !is_music(slot) {
                continue;
            }
            let Some((n, out, vol)) = ours(slot) else { continue };
            for s in 0..2 {
                if v.route & (1 << s) != 0 {
                    for i in 0..(n as usize).min(FRAME_SAMPLES) {
                        a[c][i][s] = a[c][i][s].wrapping_add(out[i].wrapping_mul(vol[i][s]) >> 15);
                    }
                    for i in 0..(v.samples as usize).min(FRAME_SAMPLES) {
                        b[c][i][s] = b[c][i][s].wrapping_add(v.out[i].wrapping_mul(v.vol[i][s]) >> 15);
                    }
                }
            }
        }
        let (ra, rb) = (mix(&[self.rev[0].ret, self.rev[1].ret]), mix(&f.bed));
        let (ma, mb) = (mix(&a), mix(&b));
        let st = self.stems.as_mut().unwrap();
        for (w, x) in [(&mut st.music, &ma), (&mut st.music_chip, &mb), (&mut st.reverb, &ra), (&mut st.reverb_chip, &rb)] {
            if let Some(w) = w {
                w.write(x);
            }
        }
    }

    /// the run's end: the stems closed
    pub fn finish(&mut self) { self.stems = None; }

    /// the bed the mixer takes (NFS_AUDIO_REPLACE): the chip's minus its reverb's return plus ours (the same numbers while
    /// ours matches: Original's chip mode)
    pub fn bed(&self, f: &VoiceFrame, c: usize, n: usize, s: usize) -> i32 {
        if !self.rev_on {
            return f.bed[c][n][s];
        }
        self.rev[c].ret[n][s]
    }

    pub fn report(&self, verify: bool) {
        eprintln!("[audio] reverb: {} batches, {} with a return (peak {}), {} with the DMA input on (a movie){}", self.rev_batches, self.rev_loud, self.rev_peak, self.rev_input,
                  if verify {
                      format!("; check: {} compared with the chip's bed, {} mismatched{}", self.rev_compared, self.rev_mismatched, if self.rev_mismatched == 0 { " (identical)" } else { "" })
                  } else {
                      String::new()
                  });
        for kind in 0..2 {
            let k = |i: usize| KEYS[kind][i].load(Ordering::Relaxed);
            let b = |i: usize| BLOCKS[kind][i].load(Ordering::Relaxed);
            eprintln!("[audio] {}: stereo stream key-ons ours {}, not loaded yet {}, not its voice {}; blocks from our copy {}, missing (not loaded / past the end) {}", KIND[kind], k(0),
                      k(1), k(2), b(0), b(1));
        }
    }
}

/// The key-ons by class (from the asset names audio.rs counts: "<bank>/<patch>", "music/...", "<stream>" ...)
pub fn report_classes(assets: &HashMap<Arc<str>, [u64; 2]>) {
    let class = |n: &str| -> &'static str {
        let bank = n.split(['/', '+']).next().unwrap_or("");
        match bank {
            "common" => "menu (common)",
            "FrontEnd" => "front end",
            "InGame" => "race one-shots (InGame)",
            "Parkland" | "Desert" | "Greece" | "Alpine" | "Tropics" => "ambients (location bank)",
            "music" => "music",
            b if b.starts_with("NewE") || b.starts_with("newe") => "cars (engine bank)",
            b if b.starts_with('<') => "passed through (stream / unknown)",
            _ => "other",
        }
    };
    let mut by: HashMap<&'static str, [u64; 2]> = HashMap::new();
    for (n, c) in assets {
        let e = by.entry(class(n)).or_insert([0, 0]);
        e[0] += c[0];
        e[1] += c[1];
    }
    let mut list: Vec<_> = by.into_iter().collect();
    list.sort();
    let line: Vec<String> = list.iter().map(|(n, c)| format!("{n} {}/{}", c[0], c[1])).collect();
    eprintln!("[audio] key-ons by class (native / passed through): {}", line.join(", "));
}
