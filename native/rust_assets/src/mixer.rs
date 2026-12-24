//! The sound mixer (H125 step 7, NATIVE_ENGINE_PLAN.md "Surround"): the sound chip's voices, kept apart until the very end,
//! mixed onto an output bus of any channel count. The chip (runtime iop/spu2.cpp) still runs all it runs - its voices, its
//! reverb in SPU RAM, the rings the IOP can read - and hands each batch over with the voices apart (ps2/voice_frame.hpp,
//! mirrored below field for field). In "stereo" (the only fill so far, and the one every check runs with) the bus's front
//! left / right are the chip's own stereo, made with the chip's integer steps: the same 16-bit output to the bit.
//! Later fills (Pro Logic IIz, discrete per voice, heights) are settings on the same bus.

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;

/// batches mixed, voices mixed, batches with a bed (the DMA input or the reverb's return), with the port's voices
static STATS: [AtomicU64; 4] = [AtomicU64::new(0), AtomicU64::new(0), AtomicU64::new(0), AtomicU64::new(0)];

pub const FRAME_SAMPLES: usize = 32;
pub const FRAME_VOICES: usize = 48;

/// ps2::FrameVoice
#[repr(C)]
pub struct FrameVoice {
    pub core: u8,
    pub index: u8,
    /// bit 0 dry left, 1 dry right, 2 reverb left, 3 reverb right
    pub route: u8,
    /// how many of the batch's samples the voice made
    pub samples: u8,
    /// after the envelope, before the volume
    pub out: [i32; FRAME_SAMPLES],
    /// the volume left / right the chip used for each sample
    pub vol: [[i32; 2]; FRAME_SAMPLES],
}

/// ps2::VoiceFrame
#[repr(C)]
pub struct VoiceFrame {
    pub voices: u32,
    pub voice: [FrameVoice; FRAME_VOICES],
    /// per core, added to its dry sum after the voices: the DMA input + the reverb's return
    pub bed: [[[i32; 2]; FRAME_SAMPLES]; 2],
    /// per core, the master volume left / right as the chip multiplies
    pub master: [[i32; 2]; 2],
    /// the game port's own voices, added after the cores
    pub extra: [[i32; 2]; FRAME_SAMPLES],
    pub tick: u64,
}

/// The output bus: `channels` interleaved, in the order of the device's layout (front left, front right, then the rest)
struct Mixer {
    channels: usize,
    bus: Vec<i32>,
}

static MIXER: Mutex<Option<Mixer>> = Mutex::new(None);
static OBJECTS: Mutex<Vec<crate::voices::Object>> = Mutex::new(Vec::new());


fn clamp16(v: i32) -> i16 {
    v.clamp(-32768, 32767) as i16
}

impl Mixer {
    fn new(channels: usize) -> Self {
        let channels = channels.max(2);
        Mixer { channels, bus: vec![0; channels * FRAME_SAMPLES] }
    }

    /// "stereo": the chip's own mix. Per core: the voices sent dry (sample x volume >> 15 each), + the bed, x the master
    /// volume >> 15; the two cores added, + the port's voices. The chip's int32 arithmetic wraps where it overflows (a loud
    /// core times its master volume), so it does here: the same bits.
    /// ours: the native engine's samples for the voices it plays (audio.rs, NFS_AUDIO_REPLACE), taken in place of the chip's copy
    fn mix_stereo(&mut self, f: &VoiceFrame, ours: Option<&crate::audio::Ours>) {
        let mut core_sum = [[[0i32; 2]; FRAME_SAMPLES]; 2];
        for v in &f.voice[..(f.voices as usize).min(FRAME_VOICES)] {
            let c = (v.core & 1) as usize;
            let (samples, out, vol) = ours.and_then(|o| o.get(v.core, v.index)).unwrap_or((v.samples, &v.out, &v.vol));
            for side in 0..2 {
                if v.route & (1 << side) == 0 {
                    continue;
                }
                for n in 0..(samples as usize).min(FRAME_SAMPLES) {
                    let s = &mut core_sum[c][n][side];
                    *s = s.wrapping_add(out[n].wrapping_mul(vol[n][side]) >> 15);
                }
            }
        }
        self.bus.iter_mut().for_each(|x| *x = 0);
        for n in 0..FRAME_SAMPLES {
            for side in 0..2 {
                let mut mix = 0i32;
                for c in 0..2 {
                    let bed = ours.map_or(f.bed[c][n][side], |o| o.bed(f, c, n, side));
                    let sum = core_sum[c][n][side].wrapping_add(bed);
                    mix = mix.wrapping_add(sum.wrapping_mul(f.master[c][side]) >> 15);
                }
                self.bus[n * self.channels + side] = mix.wrapping_add(f.extra[n][side]);
            }
        }
    }
}

/// The output bus's channel count (2 = stereo; more: the rest of the layout, silent in "stereo"). Called before the first
/// batch, or again when the device changes.
#[no_mangle]
pub extern "C" fn nfs_mixer_configure(channels: u32) {
    *MIXER.lock().unwrap() = Some(Mixer::new(channels as usize));
}

/// One batch: `frame` the chip's voices; writes the bus's front left / right to `stereo` (FRAME_SAMPLES x L, R, 16 bit) for
/// the device as it is today, and the whole bus to `bus` when not null (FRAME_SAMPLES x the configured channels, 16 bit).
#[no_mangle]
pub extern "C" fn nfs_mixer_mix(frame: *const VoiceFrame, stereo: *mut i16, bus: *mut i16) {
    if frame.is_null() || stereo.is_null() {
        return;
    }
    let f = unsafe { &*frame };
    // (the MP3 player, mp3.rs) a song of the player's in the jukebox's two voices
    let replaced = crate::mp3::frame(f);
    let f: &VoiceFrame = replaced.as_deref().unwrap_or(f);
    let mut guard = MIXER.lock().unwrap();
    let m = guard.get_or_insert_with(|| Mixer::new(2));
    // (S5) a surround layout fills the device's wider bus from the same batch (surround.rs); stereo stays as it is
    let mut surround = false;
    let channels = m.channels;
    // (native audio S2b) the port's own voices (voices.rs: carsound's engines, players 3 / 4's car sounds), on the same bus:
    // before the surround (until 2026-12-19 after it: they were silent in every surround layout), each kept apart for it
    let mut finish = |m: &mut Mixer, ours: Option<&crate::audio::Ours>| {
        let mut objects = OBJECTS.lock().unwrap();
        crate::voices::mix(&mut m.bus, channels, &f.extra, crate::surround::active().then_some(&mut *objects));
        surround = crate::surround::batch(f, ours, &objects, &m.bus, channels, bus, channels);
    };
    if !crate::audio::with_ours(|ours| {
        m.mix_stereo(f, Some(ours));
        finish(m, Some(ours));
    }) {
        m.mix_stereo(f, None);
        finish(m, None);
    }
    STATS[0].fetch_add(1, Ordering::Relaxed);
    STATS[1].fetch_add(f.voices as u64, Ordering::Relaxed);
    if f.bed.iter().flatten().flatten().any(|&x| x != 0) {
        STATS[2].fetch_add(1, Ordering::Relaxed);
    }
    if f.extra.iter().flatten().any(|&x| x != 0) {
        STATS[3].fetch_add(1, Ordering::Relaxed);
    }
    let out = unsafe { std::slice::from_raw_parts_mut(stereo, FRAME_SAMPLES * 2) };
    for n in 0..FRAME_SAMPLES {
        out[n * 2] = clamp16(m.bus[n * m.channels]);
        out[n * 2 + 1] = clamp16(m.bus[n * m.channels + 1]);
    }
    if !bus.is_null() && !surround {
        let all = unsafe { std::slice::from_raw_parts_mut(bus, FRAME_SAMPLES * m.channels) };
        for (o, &x) in all.iter_mut().zip(m.bus.iter()) {
            *o = clamp16(x);
        }
    }
}

/// The counts so far: batches, voices, batches with a bed, batches with the port's voices (out: 4 values)
#[no_mangle]
pub extern "C" fn nfs_mixer_stats(out: *mut u64) {
    if out.is_null() {
        return;
    }
    let o = unsafe { std::slice::from_raw_parts_mut(out, 4) };
    for (i, s) in STATS.iter().enumerate() {
        o[i] = s.load(Ordering::Relaxed);
    }
}
