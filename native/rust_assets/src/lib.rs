// H24, the Rust trial (coord/TASKS.md): a stretch of track's meshes and textures decoded from guest memory on a pool of
// threads of their own and streamed to the GPU, behind a C ABI (native/rust_assets.hpp). The C++ renderer queues an
// object the moment the game thread first meets it (nfs_assets_mesh / nfs_assets_texture: a lock and a push), the pool
// decodes it (decode.rs: the C++ decoders' exact ports) and hands it to the renderer at once (mesh_done / texture_done,
// on the decode thread: a render thread waiting for it waits for the decode only), and one upload thread then calls the
// renderer's upload callback, which makes the GPU copy (the renderer's own Vulkan objects and bind groups), sending the queue's writes in
// batches of their own (an empty submit every 4 MB and when idle: H23's lesson, a full staging ring waits for the GPU
// under the queue lock). The render thread can take a job still queued back (nfs_assets_claim) and decode it itself
// through the same code (nfs_decode_*), so it never waits for the pool to get to it. nfs_assets_stop joins every thread
// (at exit, in every host mode: H23's other lesson).

// H131 (phase 5): the renderer crate's C entry points (native/render_abi.h), exported from this archive
pub use nfs_render::stage::{nfs_r_stage_post, nfs_r_stage_wait};
pub use nfs_render::{nfs_r_init, nfs_r_jobs_wait_ns, nfs_r_pass};

mod decode;
mod record;  // H26 #2 stage C: parallel command recording (nfs_record_pass)
mod pack;  // H26 #2 stage B: model draw data packed on the builder thread (nfs_pack_draw)
mod blend;  // H42 step 3: the blend clock (H18) of the Rust presenter
pub mod present;
pub mod audio_police;  // native audio S3: the police's class of the core's voices (NATIVE_AUDIO/police_events.md)
pub mod audio_world;  // native audio S4: the music, the reverb (NATIVE_AUDIO/world_music_frontend.md 9)
pub mod audio;  // native audio S2a: the assets, the register mirror, our voices, the check (NATIVE_AUDIO/core.md)
pub mod voices;  // native audio S2b: the voices with no chip voice behind them, the placement, the shared resampler
pub mod audio_layout;  // native audio S5: speaker layouts, the VBAP panner, the fold-down, the decoder, WAV files
pub mod surround;  // native audio S5: the surround output from the mixer's batches
pub mod mp3;  // the MP3 player: the player's songs in the jukebox's voices (native/audio/mp3_player.cpp)
pub mod mixer;  // H125 step 7: the sound mixer, the chip's voices apart, any channel count
pub mod render;  // H43: the Rust scene renderer (NFS_RENDERER=both)  // H42 (B2): the presenter on the runtime's Vulkan device (NFS_PRESENTER=rust)

use std::collections::{HashMap, VecDeque};
use std::ffi::c_void;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc;
use std::sync::{Condvar, Mutex, OnceLock};
use std::thread::JoinHandle;
use std::time::Instant;

// ---------------------------------------------------------------------------------------------------------------------
// guest memory, read as native/guest_types.hpp guest::rd does (the scratchpad at 0x7000_0000, else RAM, masked)

mod guest {
    use std::sync::atomic::{AtomicPtr, Ordering};
    pub static RAM: AtomicPtr<u8> = AtomicPtr::new(std::ptr::null_mut());
    pub static SPR: AtomicPtr<u8> = AtomicPtr::new(std::ptr::null_mut());
    // the runtime's kRamSize (ps2/memory.hpp): the host array's capacity, 128 MB (H48a: memory above the PS2's 32 MB in Modern
    // mode; with 32 MB the game never has data above it, so this reads the same as before)
    const RAM_MASK: u32 = (128 << 20) - 1;
    const SPR_MASK: u32 = (16 << 10) - 1;

    #[inline]
    fn at(a: u32) -> *const u8 {
        // SAFETY: the pointers are the runtime's g_ram / g_spr, which live for the whole program; the offsets are masked
        // into them as the C++ reader does (a read is a racy copy of guest memory there too: the decoded objects' data
        // stays where it is while the game draws them, and a change is caught by the renderer's cache keys)
        unsafe {
            if a & 0xF000_0000 == 0x7000_0000 {
                SPR.load(Ordering::Relaxed).add((a & SPR_MASK) as usize)
            } else {
                RAM.load(Ordering::Relaxed).add((a & RAM_MASK) as usize)
            }
        }
    }
    #[inline]
    pub fn rd_u8(a: u32) -> u8 {
        unsafe { at(a).read() }
    }
    #[inline]
    pub fn rd_i8(a: u32) -> i8 {
        rd_u8(a) as i8
    }
    #[inline]
    pub fn rd_u16(a: u32) -> u16 {
        unsafe { (at(a) as *const u16).read_unaligned() }
    }
    #[inline]
    pub fn rd_i16(a: u32) -> i16 {
        rd_u16(a) as i16
    }
    #[inline]
    pub fn rd_u32(a: u32) -> u32 {
        unsafe { (at(a) as *const u32).read_unaligned() }
    }
    #[inline]
    pub fn rd_i32(a: u32) -> i32 {
        rd_u32(a) as i32
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// the C ABI (native/rust_assets.hpp mirrors these)

#[repr(C)]
pub struct NfsStrip {
    pub texture_info: u32,
    pub texture_hash: u32,
    pub entry: i32,
    pub vertices: *const decode::Vertex,
    pub vertex_count: u32,
    pub indices: *const u16,
    pub index_count: u32,
}

#[repr(C)]
pub struct NfsMesh {
    pub solid: u32,
    pub name_hash: u32,
    pub strips: *const NfsStrip,
    pub strip_count: u32,
    pub triangles: u64,
    pub max_bone: i32,
    pub decode_ns: u64,
}

#[repr(C)]
pub struct NfsTexture {
    pub ok: u8,
    pub name_hash: u32,
    pub width: i32,
    pub height: i32,
    pub rgba: *const u8,
    pub rgba_bytes: u64,
    pub decode_ns: u64,
}

pub type MeshDone = extern "C" fn(user: *mut c_void, ticket: u64, mesh: *const NfsMesh);
pub type TextureDone = extern "C" fn(user: *mut c_void, ticket: u64, texture: *const NfsTexture);
pub type Upload = extern "C" fn(user: *mut c_void, ticket: u64);
pub type Submit = extern "C" fn(user: *mut c_void);

#[repr(C)]
pub struct NfsAssetsHost {
    pub ram: *mut u8,
    pub spr: *mut u8,
    pub user: *mut c_void,
    pub mesh_done: MeshDone,     // a decode thread: the decoded mesh (valid during the call), as soon as it is decoded
    pub texture_done: TextureDone,
    pub upload: Upload,          // the upload thread, after the decode's callback: make its GPU copy
    pub submit: Submit,          // send the queue's pending writes (an empty submit)
    pub threads: u32,            // decode threads (0: chosen here)
}

#[repr(C)]
#[derive(Default)]
pub struct NfsAssetsStats {
    pub meshes: u64,
    pub textures: u64,
    pub decode_ms: f64,  // all decode threads together
    pub upload_ms: f64,  // the upload thread, in the renderer's callbacks
    pub submits: u64,
    pub claimed: u64,    // taken back by the render thread before the pool got to them
    pub queued: u64,     // waiting now
}

// ---------------------------------------------------------------------------------------------------------------------
// the pool

enum Kind {
    Mesh { solid: u32 },
    Texture { info: u32, alpha: u8 },
}

struct Job {
    ticket: u64,
    kind: Kind,
}

enum Done {
    Mesh(decode::Mesh, u64),
    Texture(decode::DecodedTexture, u64),
}

// what the upload thread gets from a decode thread: the ticket, the bytes its GPU copy writes, which kind
struct Decoded {
    ticket: u64,
    bytes: u64,
    mesh: bool,
    decode_ns: u64,
}

#[derive(Clone, Copy, PartialEq)]
enum State {
    Queued,
    Taken, // being decoded (by the pool or the render thread)
}

struct Shared {
    jobs: Mutex<(VecDeque<Job>, HashMap<u64, State>, bool)>, // the queue, each pending ticket's state, stopping
    wake: Condvar,
    next_ticket: AtomicU64,
    stats: Mutex<NfsAssetsStats>,
}

struct Pool {
    shared: &'static Shared,
    threads: Vec<JoinHandle<()>>,
}

// the host pointer as passed (its callbacks are called from the upload thread)
struct Host(NfsAssetsHost);
unsafe impl Send for Host {}
unsafe impl Sync for Host {}

static SHARED: OnceLock<Shared> = OnceLock::new();
static POOL: Mutex<Option<Pool>> = Mutex::new(None);

fn shared() -> &'static Shared {
    SHARED.get_or_init(|| Shared {
        jobs: Mutex::new((VecDeque::new(), HashMap::new(), false)),
        wake: Condvar::new(),
        next_ticket: AtomicU64::new(1),
        stats: Mutex::new(NfsAssetsStats::default()),
    })
}

fn decode_job(kind: &Kind) -> Done {
    let t0 = Instant::now();
    match *kind {
        Kind::Mesh { solid } => {
            let m = decode::decode_solid(solid);
            Done::Mesh(m, t0.elapsed().as_nanos() as u64)
        }
        Kind::Texture { info, alpha } => {
            let t = decode::prepare_texture(info, alpha);
            Done::Texture(t, t0.elapsed().as_nanos() as u64)
        }
    }
}

fn decode_loop(s: &'static Shared, host: &'static Host, out: mpsc::Sender<Decoded>) {
    let h = &host.0;
    loop {
        let job = {
            let mut g = s.jobs.lock().unwrap();
            loop {
                if g.2 {
                    return;
                }
                if let Some(job) = g.0.pop_front() {
                    match g.1.get(&job.ticket) {
                        Some(State::Queued) => {
                            g.1.insert(job.ticket, State::Taken);
                            break job;
                        }
                        _ => continue, // claimed by the render thread
                    }
                }
                g = s.wake.wait(g).unwrap();
            }
        };
        // handed over at once on this thread (the render thread may be waiting for it), its GPU copy next on the upload thread
        let decoded = match decode_job(&job.kind) {
            Done::Mesh(m, ns) => {
                with_mesh(&m, ns, |view| (h.mesh_done)(h.user, job.ticket, view));
                let bytes = m.strips.iter().map(|s| (s.vertices.len() * std::mem::size_of::<decode::Vertex>() + s.indices.len() * 2) as u64).sum::<u64>();
                Decoded { ticket: job.ticket, bytes, mesh: true, decode_ns: ns }
            }
            Done::Texture(t, ns) => {
                with_texture(&t, ns, |view| (h.texture_done)(h.user, job.ticket, view));
                Decoded { ticket: job.ticket, bytes: t.rgba.len() as u64, mesh: false, decode_ns: ns }
            }
        };
        s.jobs.lock().unwrap().1.remove(&job.ticket);
        if out.send(decoded).is_err() {
            return;
        }
    }
}

// hands a decoded mesh to a callback: the arrays stay valid during the call
fn with_mesh(m: &decode::Mesh, decode_ns: u64, f: impl FnOnce(&NfsMesh)) {
    let strips: Vec<NfsStrip> = m
        .strips
        .iter()
        .map(|s| NfsStrip {
            texture_info: s.texture_info,
            texture_hash: s.texture_hash,
            entry: s.entry,
            vertices: s.vertices.as_ptr(),
            vertex_count: s.vertices.len() as u32,
            indices: s.indices.as_ptr(),
            index_count: s.indices.len() as u32,
        })
        .collect();
    let view = NfsMesh {
        solid: m.solid,
        name_hash: m.name_hash,
        strips: strips.as_ptr(),
        strip_count: strips.len() as u32,
        triangles: m.triangles,
        max_bone: m.max_bone,
        decode_ns,
    };
    f(&view);
}

fn with_texture(t: &decode::DecodedTexture, decode_ns: u64, f: impl FnOnce(&NfsTexture)) {
    let view = NfsTexture {
        ok: t.ok as u8,
        name_hash: t.name_hash,
        width: t.width,
        height: t.height,
        rgba: t.rgba.as_ptr(),
        rgba_bytes: t.rgba.len() as u64,
        decode_ns,
    };
    f(&view);
}

fn upload_loop(s: &'static Shared, host: &'static Host, results: mpsc::Receiver<Decoded>) {
    const BATCH: u64 = 4 << 20;
    let h = &host.0;
    let mut unsent = 0u64;
    loop {
        let d = match results.try_recv() {
            Ok(d) => d,
            Err(mpsc::TryRecvError::Empty) => {
                if unsent > 0 {
                    (h.submit)(h.user); // nothing more for now: what is written goes to the GPU
                    unsent = 0;
                    s.stats.lock().unwrap().submits += 1;
                }
                match results.recv() {
                    Ok(d) => d,
                    Err(_) => return,
                }
            }
            Err(mpsc::TryRecvError::Disconnected) => return,
        };
        let t0 = Instant::now();
        (h.upload)(h.user, d.ticket);
        unsent += d.bytes;
        {
            let mut st = s.stats.lock().unwrap();
            if d.mesh {
                st.meshes += 1;
            } else {
                st.textures += 1;
            }
            st.decode_ms += d.decode_ns as f64 / 1e6;
            st.upload_ms += t0.elapsed().as_secs_f64() * 1e3;
        }
        if unsent >= BATCH {
            (h.submit)(h.user);
            unsent = 0;
            s.stats.lock().unwrap().submits += 1;
        }
    }
}

/// Starts the pool (once; false when it runs already or host is null).
#[no_mangle]
pub extern "C" fn nfs_assets_start(host: *const NfsAssetsHost) -> bool {
    if host.is_null() {
        return false;
    }
    let mut pool = POOL.lock().unwrap();
    if pool.is_some() {
        return false;
    }
    // SAFETY: the caller passes a valid host description; it is copied
    let h = unsafe { std::ptr::read(host) };
    guest::RAM.store(h.ram, Ordering::Relaxed);
    guest::SPR.store(h.spr, Ordering::Relaxed);
    let s = shared();
    s.jobs.lock().unwrap().2 = false;
    let n = if h.threads > 0 {
        h.threads as usize
    } else {
        std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4).saturating_sub(4).clamp(1, 4)
    };
    let host: &'static Host = Box::leak(Box::new(Host(h)));  // (kept for the program's life: the callbacks' description)
    let (tx, rx) = mpsc::channel::<Decoded>();
    let mut threads = Vec::new();
    for i in 0..n {
        let tx = tx.clone();
        threads.push(std::thread::Builder::new().name(format!("nfs-decode-{i}")).spawn(move || decode_loop(s, host, tx)).expect("spawn"));
    }
    drop(tx); // the upload thread ends when every decode thread has
    threads.push(std::thread::Builder::new().name("nfs-upload".into()).spawn(move || upload_loop(s, host, rx)).expect("spawn"));
    *pool = Some(Pool { shared: s, threads });
    true
}

fn queue(kind: Kind) -> u64 {
    let s = shared();
    let ticket = s.next_ticket.fetch_add(1, Ordering::Relaxed);
    let mut g = s.jobs.lock().unwrap();
    g.1.insert(ticket, State::Queued);
    g.0.push_back(Job { ticket, kind });
    drop(g);
    s.wake.notify_one();
    ticket
}

/// Queues the decode of the eSolid at guest address solid; the ticket comes back with it (mesh_done).
#[no_mangle]
pub extern "C" fn nfs_assets_mesh(solid: u32) -> u64 {
    queue(Kind::Mesh { solid })
}

/// Queues the decode of the TextureInfo at guest address info (alpha: its AlphaBits, for the opaque rule).
#[no_mangle]
pub extern "C" fn nfs_assets_texture(info: u32, alpha: u8) -> u64 {
    queue(Kind::Texture { info, alpha })
}

/// The render thread takes a job back: true when it was still queued (the pool will skip it and its callback never
/// comes: the caller decodes it itself with nfs_decode_*); false when it is being decoded or done.
#[no_mangle]
pub extern "C" fn nfs_assets_claim(ticket: u64) -> bool {
    let s = shared();
    let mut g = s.jobs.lock().unwrap();
    if g.1.get(&ticket) == Some(&State::Queued) {
        g.1.remove(&ticket);
        drop(g);
        s.stats.lock().unwrap().claimed += 1;
        return true;
    }
    false
}

/// Decodes a mesh on the calling thread (a claimed job) and hands it to done(user, 0, mesh) there.
#[no_mangle]
pub extern "C" fn nfs_decode_mesh(solid: u32, done: MeshDone, user: *mut c_void) {
    if let Done::Mesh(m, ns) = decode_job(&Kind::Mesh { solid }) {
        with_mesh(&m, ns, |view| done(user, 0, view));
    }
}

/// Decodes a texture on the calling thread and hands it to done(user, 0, texture) there.
#[no_mangle]
pub extern "C" fn nfs_decode_texture(info: u32, alpha: u8, done: TextureDone, user: *mut c_void) {
    if let Done::Texture(t, ns) = decode_job(&Kind::Texture { info, alpha }) {
        with_texture(&t, ns, |view| done(user, 0, view));
    }
}

/// How many jobs wait now (H33: the section prefetch adds work only while this is small); the counts are left alone.
#[no_mangle]
pub extern "C" fn nfs_assets_waiting() -> u64 {
    shared().jobs.lock().unwrap().0.len() as u64
}

/// The counts since the last call (and how many wait now).
#[no_mangle]
pub extern "C" fn nfs_assets_stats(out: *mut NfsAssetsStats) {
    if out.is_null() {
        return;
    }
    let s = shared();
    let queued = s.jobs.lock().unwrap().0.len() as u64;
    let mut st = s.stats.lock().unwrap();
    let mut taken = std::mem::take(&mut *st);
    taken.queued = queued;
    // SAFETY: the caller passes a writable NfsAssetsStats
    unsafe { out.write(taken) };
}

/// Stops the pool: the queue is dropped, every thread finishes what it does and is joined. The callbacks of jobs still
/// queued never come.
#[no_mangle]
pub extern "C" fn nfs_assets_stop() {
    let Some(pool) = POOL.lock().unwrap().take() else { return };
    {
        let mut g = pool.shared.jobs.lock().unwrap();
        g.0.clear();
        g.1.clear();
        g.2 = true;
    }
    pool.shared.wake.notify_all();
    for t in pool.threads {
        let _ = t.join();
    }
}
