//! The MP3 player (the lead, 2026-12-22: "make an MP3 player which will play user's own songs placed in an MP3 folder"):
//! the player's own songs in place of the game's music, Modern mode only.
//!
//! The game keeps choosing and streaming its own tune exactly as before (cJukeboxPlayer, STREAM, the chip or our streamer);
//! while a song of ours plays, the mixer takes the samples of the jukebox's two stereo stream voices (left = the jukebox's
//! voice, right = the next one) from the song instead (`frame`), so everything the game does with its music - its volume
//! (the voices' own), its pause, the race's delayed start, the surround's music tag - happens to the song too. The song is
//! decoded and resampled to the output's 48 kHz by native/audio/mp3_player.cpp (minimp3) and handed over whole.
//!
//! Nothing here writes game, IOP or chip state.

use crate::mixer::{VoiceFrame, FRAME_SAMPLES, FRAME_VOICES};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

struct Song {
    gen: u64,
    pcm: Arc<[i16]>, // stereo, interleaved, 48 kHz
}

static SONG: Mutex<Option<Song>> = Mutex::new(None);
/// the song's frame played next; its generation; past its end
static POS: AtomicUsize = AtomicUsize::new(0);
static GEN: AtomicU64 = AtomicU64::new(0);
static ENDED: AtomicBool = AtomicBool::new(false);
/// a song of ours replaces the music now
static ACTIVE: AtomicBool = AtomicBool::new(false);
/// the game's music is paused (its bSample's m_Paused): the song holds, silent
static HOLD: AtomicBool = AtomicBool::new(false);
/// the jukebox's stream voice (core * 24 + index; the right channel is the next one), u32::MAX: none
static VOICE: AtomicU32 = AtomicU32::new(u32::MAX);

/// A song (generation `gen`): `frames` stereo frames of 16-bit samples at 48 kHz, copied. Played from its start.
#[no_mangle]
pub extern "C" fn nfs_mp3_song(gen: u64, pcm: *const i16, frames: usize) {
    let pcm: Arc<[i16]> = if pcm.is_null() || frames == 0 { Arc::from(Vec::new()) } else { Arc::from(unsafe { std::slice::from_raw_parts(pcm, frames * 2) }) };
    *SONG.lock().unwrap() = Some(Song { gen, pcm });
    POS.store(0, Ordering::Release);
    ENDED.store(false, Ordering::Release);
    GEN.store(gen, Ordering::Release);
}

/// On: the song replaces the jukebox's voices; off: the game's music is heard
#[no_mangle]
pub extern "C" fn nfs_mp3_active(on: bool) { ACTIVE.store(on, Ordering::Release); }

/// The game's music paused (the pause menu: cJukeboxPlayer::Pause freezes its voices, which still hand over samples)
#[no_mangle]
pub extern "C" fn nfs_mp3_hold(on: bool) { HOLD.store(on, Ordering::Release); }

/// The jukebox's stream voice now (each game frame; u32::MAX: none)
#[no_mangle]
pub extern "C" fn nfs_mp3_voice(voice: u32) { VOICE.store(voice, Ordering::Release); }

/// out[0] the song's generation, [1] the frame played next, [2] its length in frames, [3] 1 when it has ended
#[no_mangle]
pub extern "C" fn nfs_mp3_status(out: *mut u64) {
    if out.is_null() {
        return;
    }
    let len = SONG.lock().unwrap().as_ref().map_or(0, |s| s.pcm.len() / 2) as u64;
    let o = unsafe { std::slice::from_raw_parts_mut(out, 4) };
    o[0] = GEN.load(Ordering::Acquire);
    o[1] = POS.load(Ordering::Acquire) as u64;
    o[2] = len;
    o[3] = ENDED.load(Ordering::Acquire) as u64;
}

fn slot(core: u8, index: u8) -> u32 { (core as u32 & 1) * 24 + (index as u32).min(23) }

/// the voice is one of the jukebox's two and a song plays in its place (the native engine's copy of it steps aside)
pub fn owns(core: u8, index: u8) -> bool {
    if !ACTIVE.load(Ordering::Relaxed) {
        return false;
    }
    let v = VOICE.load(Ordering::Relaxed);
    let s = slot(core, index);
    v != u32::MAX && (s == v || s == v + 1)
}

/// The batch with the song's samples in the jukebox's two voices (after the envelope, before the volume, as the chip's
/// `out`; their volumes kept), or None when no song plays now. The song moves on by the samples the voices made: none
/// while the game's music is stopped or paused.
pub fn frame(f: &VoiceFrame) -> Option<Box<VoiceFrame>> {
    if !ACTIVE.load(Ordering::Acquire) {
        return None;
    }
    let v = VOICE.load(Ordering::Acquire);
    if v == u32::MAX {
        return None;
    }
    let count = (f.voices as usize).min(FRAME_VOICES);
    let left = f.voice[..count].iter().position(|x| slot(x.core, x.index) == v);
    let right = f.voice[..count].iter().position(|x| slot(x.core, x.index) == v + 1);
    {
        static CALLS: AtomicU64 = AtomicU64::new(0);
        if std::env::var_os("NFS_MP3_DEBUG").is_some() && CALLS.fetch_add(1, Ordering::Relaxed) % 3000 == 0 {
            let slots: Vec<u32> = f.voice[..count].iter().map(|x| slot(x.core, x.index)).collect();
            eprintln!("[mp3] batch: voice {} left {:?} right {:?} slots {:?}", v, left, right, slots);
        }
    }
    if left.is_none() && right.is_none() {
        return None;
    }
    let n = left.iter().chain(right.iter()).map(|&i| f.voice[i].samples as usize).max().unwrap_or(0).min(FRAME_SAMPLES);
    let guard = SONG.lock().unwrap();
    let song = guard.as_ref()?;
    if song.gen != GEN.load(Ordering::Acquire) {
        return None;
    }
    // (a copy of the batch: it is plain data, ~19 KB)
    let mut copy: Box<VoiceFrame> = Box::new(unsafe { std::ptr::read(f) });
    if HOLD.load(Ordering::Acquire) {
        for i in [left, right].into_iter().flatten() {
            copy.voice[i].out = [0; FRAME_SAMPLES];
        }
        return Some(copy);
    }
    let at = POS.load(Ordering::Acquire);
    let frames = song.pcm.len() / 2;
    for (ch, which) in [left, right].into_iter().enumerate() {
        let Some(i) = which else { continue };
        let voice = &mut copy.voice[i];
        for k in 0..FRAME_SAMPLES {
            voice.out[k] = if k < n && at + k < frames { song.pcm[(at + k) * 2 + ch] as i32 } else { 0 };
        }
    }
    let next = at + n;
    POS.store(next.min(frames), Ordering::Release);
    if next >= frames {
        ENDED.store(true, Ordering::Release);
    }
    Some(copy)
}
