// H131 (native engine phase 5, NATIVE_ENGINE_PLAN.md "Phase 5"): the renderer on raw Vulkan, threaded. The C ABI is
// native/render_abi.h (abi.rs: generated). R1: the job system and a group's surface draws recorded by it
// (NFS_RENDERER=rust; gpu_renderer.cpp encode_group_pass hands the group over).

pub mod abi;
pub mod pool;
mod record;
pub mod scene;
pub mod stage;
pub mod upscale;
mod vk;

use abi::{NfsRDraw, NfsRInit, NfsRPart, NfsRPass, NFS_RENDER_ABI};
use pool::Pool;
use std::ffi::c_void;
use std::sync::atomic::{AtomicPtr, Ordering};
use std::sync::OnceLock;

static POOL: OnceLock<&'static Pool> = OnceLock::new();

#[no_mangle]
pub extern "C" fn nfs_r_init(init: *const NfsRInit) -> i32 {
    let init = unsafe { &*init };
    let sizes = [std::mem::size_of::<NfsRDraw>(), std::mem::size_of::<NfsRPart>(), std::mem::size_of::<NfsRPass>()];
    if init.abi != NFS_RENDER_ABI || [init.draw_size as usize, init.part_size as usize, init.pass_size as usize] != sizes {
        eprintln!(
            "[render] the Rust renderer: ABI {} (sizes {} {} {}) asked, built with {} ({} {} {}): refused",
            init.abi, init.draw_size, init.part_size, init.pass_size, NFS_RENDER_ABI, sizes[0], sizes[1], sizes[2]
        );
        return 0;
    }
    let pool = POOL.get_or_init(|| {
        // the default: 6 workers on this 8-core (the game, render, sound and presenter threads keep theirs), fewer on less
        let cores = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
        let threads = if init.threads != 0 { init.threads as usize } else { (cores / 2).saturating_sub(2).clamp(1, 6) };
        Pool::start(threads)
    });
    vk::vk();
    eprintln!("[render] the Rust renderer (H131, NFS_RENDERER=rust): ABI {}, {} worker threads", NFS_RENDER_ABI, pool.threads);
    1
}

#[no_mangle]
pub extern "C" fn nfs_r_pass(pass: *const NfsRPass) {
    let Some(pool) = POOL.get() else { return };
    let pass = unsafe { &*pass };
    let n = pass.draw_count as usize;
    if n == 0 {
        return;
    }
    // SAFETY: the caller's arrays, valid during the call (render_abi.h)
    let draws = unsafe { std::slice::from_raw_parts(pass.draws, n) };
    let parts = unsafe { std::slice::from_raw_parts(pass.parts, pass.part_count as usize) };
    let chunks = (n / (pass.min_chunk.max(1) as usize)).clamp(1, pool.threads + 1).min(MAX_CHUNKS);
    const MAX_CHUNKS: usize = 32;
    const NONE: AtomicPtr<c_void> = AtomicPtr::new(std::ptr::null_mut());
    let made = [NONE; MAX_CHUNKS];
    // SAFETY: raw pointers inside NfsRPass / NfsRDraw are only handed to the backend, which takes them from any thread
    struct Shared<'a>(&'a NfsRPass, &'a [NfsRDraw], &'a [NfsRPart]);
    unsafe impl Sync for Shared<'_> {}
    let shared = Shared(pass, draws, parts);
    pool.run(chunks, &|c| {
        let s = &shared;
        let chunk = unsafe { record::chunk(s.0, s.1, s.2, n * c / chunks, n * (c + 1) / chunks) };
        made[c].store(chunk, Ordering::Release);
    });
    let mut list = [std::ptr::null_mut::<c_void>(); MAX_CHUNKS];
    for c in 0..chunks {
        list[c] = made[c].load(Ordering::Acquire);
    }
    unsafe { vk::ps2vk_parallel_pass_execute(pass.main, list.as_ptr(), chunks as u32) };
}

#[no_mangle]
pub extern "C" fn nfs_r_jobs_wait_ns() -> u64 {
    POOL.get().map_or(0, |p| p.take_wait_ns())
}
