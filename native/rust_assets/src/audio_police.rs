//! Native in-game audio, step S3 (NATIVE_AUDIO/police_events.md): the police class of the core's voices.
//!
//! The core (audio.rs) already plays every chip voice whose sample it can name - the sirens (InGame/CopSiren01-03), the
//! helicopter (ChopperEngine), the crashes / scrapes / glass / bomb / tyre pops, the radio crackle, the countdown and HUD
//! beeps - and checks each against the chip. This file, called once a batch by the core:
//! - counts them by class (key-ons, voice-batches ours / the chip's, compared and mismatched in check mode), so a run says how
//!   much of the police's sound is ours (`[police]` lines at the core's reports and at the end);
//! - writes the chip's sirens alone to sirens_chip.wav (NFS_AUDIO_DUMP; mixed as the chip mixes, master volumes included) - the
//!   pair to native/audio/audio_police.cpp's sirens_model.wav / sirens_native.wav;
//! - takes the chip's siren voices out of the mix when audio_police.cpp plays every siren itself (Modern, NFS_SIREN_FIX):
//!   `silence` - the mixer (with_ours) then hears nothing of those voices. The chip itself is untouched.
//! - the speech (playing side only): audio_police.cpp hands over the sentence STREAM is about to play on its mono stream (its
//!   ADPCM read from the disc); the core plays it on the chip's stream voice from that voice's key-on (`take_sentence`), block
//!   for block as the chip reads its ring buffer. STREAM keeps streaming and answering: "done" (msg 8) stays its.
//! Nothing here writes game, IOP or chip state.

use crate::mixer::{VoiceFrame, FRAME_SAMPLES, FRAME_VOICES};
use std::ffi::{c_char, CStr};
use std::io::{Seek, SeekFrom, Write};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

pub const CLASSES: usize = 6;
const CLASS_NAME: [&str; CLASSES] = ["sirens", "helicopter", "crashes / impacts", "radio noise", "HUD / race", "speech (stream)"];
const SIREN: usize = 0;
const STREAM: usize = 5;

/// the class of a sample by its name (bank/patch, audio.rs Bank::asset), None: not the police's
pub fn class(asset: &str) -> Option<usize> {
    let patch = asset.rsplit('/').next().unwrap_or(asset);
    if patch.starts_with("CopSiren") {
        Some(0)
    } else if patch.starts_with("ChopperEngine") {
        Some(1)
    } else if patch.starts_with("Crash") || patch == "Bomb" || patch.starts_with("TirePop") || patch == "FinishLine" || patch == "PreviewZone" {
        Some(2)
    } else if patch.starts_with("RadioNoise") {
        Some(3)
    } else if asset.starts_with("speech/") {
        Some(5)
    } else if patch.starts_with("CountDown") || patch == "TimerCountdown" || patch == "ScorePoints" || patch == "RadarBeep" || patch == "SlomoZone" {
        Some(4)
    } else {
        None
    }
}

/// one voice of the batch as the core saw it
pub struct Slot<'a> {
    pub asset: Option<&'a str>,
    pub stream: bool,      // its start address is a stream buffer (the speech's, the music's: S3 / S4)
    pub keyed: bool,       // keyed on this batch
    pub ours: bool,        // the core plays it
    pub chip: Option<usize>, // its place in the chip's frame, when the chip plays it
    pub bad: bool,         // check mode: ours differed from the chip's this batch
}

#[derive(Default)]
struct Counts {
    keys: [[u64; 2]; CLASSES],    // key-ons: ours / the chip's alone
    batches: [[u64; 2]; CLASSES], // voice-batches the chip plays: ours too / the chip's alone
    mismatched: [u64; CLASSES],
    siren_vol_max: i32,           // the chip's siren volumes (a level check for the model)
    siren_vol_sum: f64,
    siren_vol_n: u64,
}

struct Wav {
    file: std::io::BufWriter<std::fs::File>,
    frames: u64,
    synced: u64,
}

impl Wav {
    fn create(path: &str) -> Option<Wav> {
        let file = std::fs::File::create(path).map_err(|e| eprintln!("[police] cannot write {path}: {e}")).ok()?;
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
        let _ = self.file.seek(SeekFrom::Start(0)).and_then(|_| self.file.write_all(&raw)).and_then(|_| self.file.seek(SeekFrom::End(0)).map(|_| ()));
        self.synced = self.frames;
    }
    fn write(&mut self, lr: &[[i32; 2]; FRAME_SAMPLES]) {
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

struct Police {
    counts: Counts,
    sirens_wav: Option<Wav>,
}

static POLICE: Mutex<Option<Police>> = Mutex::new(None);
static SILENCE_SIRENS: AtomicBool = AtomicBool::new(false);
/// the sentence STREAM plays next (its ADPCM as 16-bit words, the first segment's DAT.PCK offset), until a stream key-on takes it
static SENTENCE: Mutex<Option<(std::sync::Arc<[u16]>, usize, u32)>> = Mutex::new(None);
static SPEECH_ON: AtomicBool = AtomicBool::new(false);

/// audio_police.cpp: the next sentence's data (ADPCM blocks, the segments one after the other), tag: its first offset
#[no_mangle]
pub extern "C" fn nfs_police_sentence(adpcm: *const u8, len: usize, last: usize, tag: u32) {
    if adpcm.is_null() || len < 16 {
        return;
    }
    let bytes = unsafe { std::slice::from_raw_parts(adpcm, len) };
    let words: Vec<u16> = bytes.chunks(2).map(|c| u16::from_le_bytes([c[0], *c.get(1).unwrap_or(&0)])).collect();
    *SENTENCE.lock().unwrap() = Some((std::sync::Arc::from(words), last / 2, tag));
    SPEECH_ON.store(true, Ordering::Relaxed);
}

/// the core, at a key-on on the speech's stream buffer: the sentence to play there (taken: once)
pub fn take_sentence() -> Option<(std::sync::Arc<[u16]>, usize, u32)> {
    if !SPEECH_ON.load(Ordering::Relaxed) {
        return None;
    }
    SENTENCE.lock().unwrap().take()
}

/// audio_police.cpp starts: the folder for the files (or null)
#[no_mangle]
pub extern "C" fn nfs_police_configure(dump: *const c_char) {
    let dir = if dump.is_null() { None } else { Some(unsafe { CStr::from_ptr(dump) }.to_string_lossy().into_owned()).filter(|d| !d.is_empty()) };
    let wav = dir.and_then(|d| {
        let _ = std::fs::create_dir_all(&d);
        Wav::create(&format!("{d}/sirens_chip.wav"))
    });
    *POLICE.lock().unwrap() = Some(Police { counts: Counts::default(), sirens_wav: wav });
}

/// audio_police.cpp plays every siren itself (Modern, NFS_SIREN_FIX): the chip's siren voices are left out of the mix
#[no_mangle]
pub extern "C" fn nfs_police_silence_sirens(on: bool) {
    SILENCE_SIRENS.store(on, Ordering::Relaxed);
    eprintln!("[police] the chip's siren voices {} the mix", if on { "are left out of" } else { "are back in" });
}

/// whether the mixer must ask the core about voices it leaves out
pub fn silencing() -> bool { SILENCE_SIRENS.load(Ordering::Relaxed) }

/// once a batch, from the core (audio.rs Engine::batch): the counts, the sirens' file, the voices to leave out of the mix
pub fn batch(f: &VoiceFrame, slots: &[Slot], silence: &mut [bool; FRAME_VOICES]) {
    let mut guard = POLICE.lock().unwrap();
    let Some(p) = guard.as_mut() else { return };
    let silencing = SILENCE_SIRENS.load(Ordering::Relaxed);
    let mut sum = [[[0i32; 2]; FRAME_SAMPLES]; 2];
    let mut any = false;
    for (slot, s) in slots.iter().enumerate().take(FRAME_VOICES) {
        let cls = if s.stream { Some(STREAM) } else { s.asset.and_then(class) };
        let Some(c) = cls else { continue };
        if s.keyed {
            p.counts.keys[c][if s.ours { 0 } else { 1 }] += 1;
        }
        let Some(k) = s.chip else { continue };
        p.counts.batches[c][if s.ours { 0 } else { 1 }] += 1;
        if s.bad {
            p.counts.mismatched[c] += 1;
        }
        if c != SIREN {
            continue;
        }
        silence[slot] = silencing;
        let fv = &f.voice[k];
        let core = (fv.core & 1) as usize;
        for n in 0..(fv.samples as usize).min(FRAME_SAMPLES) {
            let v = fv.vol[n][0].abs().max(fv.vol[n][1].abs());
            p.counts.siren_vol_max = p.counts.siren_vol_max.max(v);
            p.counts.siren_vol_sum += v as f64;
            p.counts.siren_vol_n += 1;
            for side in 0..2 {
                if fv.route & (1 << side) != 0 {
                    sum[core][n][side] = sum[core][n][side].wrapping_add(fv.out[n].wrapping_mul(fv.vol[n][side]) >> 15);
                }
            }
        }
        any = true;
    }
    if let Some(w) = &mut p.sirens_wav {
        let mut lr = [[0i32; 2]; FRAME_SAMPLES];
        if any {
            for n in 0..FRAME_SAMPLES {
                for side in 0..2 {
                    lr[n][side] = (sum[0][n][side].wrapping_mul(f.master[0][side]) >> 15).wrapping_add(sum[1][n][side].wrapping_mul(f.master[1][side]) >> 15);
                }
            }
        }
        w.write(&lr);
    }
}

/// the counts (the core's reports)
pub fn report(end: bool) {
    let mut guard = POLICE.lock().unwrap();
    let Some(p) = guard.as_mut() else { return };
    let c = &p.counts;
    let line: Vec<String> = (0..CLASSES)
        .filter(|&i| c.keys[i][0] + c.keys[i][1] + c.batches[i][0] + c.batches[i][1] > 0)
        .map(|i| format!("{} {}/{} key-ons, {}/{} voice-batches ours, {} mismatched", CLASS_NAME[i], c.keys[i][0], c.keys[i][0] + c.keys[i][1], c.batches[i][0],
                         c.batches[i][0] + c.batches[i][1], c.mismatched[i]))
        .collect();
    eprintln!("[police] {}", if line.is_empty() { "no police sounds yet".to_string() } else { line.join("; ") });
    if c.siren_vol_n > 0 {
        eprintln!("[police] the chip's siren volumes: max {}, mean {:.0} (of 32767)", c.siren_vol_max, c.siren_vol_sum / c.siren_vol_n as f64);
    }
    if end {
        p.sirens_wav = None;
    }
}
