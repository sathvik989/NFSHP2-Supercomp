// H26 #2 stage C in Rust (the lead's call): a render pass's surface draws recorded on several threads. The renderer
// (gpu_renderer.cpp encode_surface_group) hands over the group as flat data (each draw's pipeline, scissor, bind groups,
// buffers and parts: everything made on the render thread first) and the recording calls as function pointers (the
// Vulkan backend's webgpu.h calls and its ps2vk_parallel_pass_* chunks, so the crate links to nothing of the renderer);
// nfs_record_pass splits the draws into chunks, records them on its own threads and the calling one, and runs them in
// chunk order: the same commands in the same order as the one-thread recording (each chunk sets the pass state it needs
// again). The recording threads wait on a channel for good (statics are never dropped: a clean exit in every mode).

use std::ffi::c_void;
use std::sync::mpsc;
use std::sync::{Mutex, OnceLock};

pub type Handle = *mut c_void;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsRecordPart {
    pub texture: Handle, // its bind group (group 1)
    pub first_index: u32,
    pub index_count: u32,
    pub base_vertex: i32,
    pub first_instance: u32, // the draw's first Part record + the part's index
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsRecordDraw {
    pub pipeline: Handle,
    pub scissor: [u32; 4],
    pub sample: Handle, // group 3
    pub slot: u32,      // group 0's dynamic offset
    pub vertices: Handle,
    pub indices: Handle,
    pub first_part: u32, // into the parts array
    pub part_count: u32,
}

// the calls the recording makes (gpu_renderer.cpp fills them in from the backend)
#[repr(C)]
#[derive(Clone, Copy)]
pub struct NfsRecordApi {
    pub chunk_begin: extern "C" fn(main: Handle) -> Handle,
    pub chunk_end: extern "C" fn(chunk: Handle),
    pub execute: extern "C" fn(main: Handle, chunks: *const Handle, count: u32),
    pub set_pipeline: extern "C" fn(pass: Handle, pipeline: Handle),
    pub set_bind_group: extern "C" fn(pass: Handle, index: u32, group: Handle, count: usize, offsets: *const u32),
    pub set_scissor: extern "C" fn(pass: Handle, x: u32, y: u32, w: u32, h: u32),
    pub set_vertex_buffer: extern "C" fn(pass: Handle, slot: u32, buffer: Handle, offset: u64, size: u64),
    pub set_index_buffer: extern "C" fn(pass: Handle, buffer: Handle, format: u32, offset: u64, size: u64),
    pub draw_indexed: extern "C" fn(pass: Handle, indices: u32, instances: u32, first_index: u32, base_vertex: i32, first_instance: u32),
    pub index_format: u32, // WGPUIndexFormat_Uint16
    pub whole_size: u64,   // WGPU_WHOLE_SIZE
}

#[repr(C)]
pub struct NfsRecordPass {
    pub main: Handle, // ps2vk_parallel_pass_begin's pass
    pub draws: *const NfsRecordDraw,
    pub draw_count: u32,
    pub parts: *const NfsRecordPart,
    pub part_count: u32,
    pub empty_group: Handle,   // group 2
    pub compose_group: Handle, // group 0
}

// one chunk's work (the pointers stay valid until nfs_record_pass returns: it waits for every chunk)
struct Chunk {
    api: NfsRecordApi,
    main: Handle,
    draws: *const NfsRecordDraw,
    parts: *const NfsRecordPart,
    part_count: u32,
    empty_group: Handle,
    compose_group: Handle,
    from: u32,
    to: u32,
    done: mpsc::Sender<(usize, usize)>, // (chunk index, its pass as usize)
    index: usize,
}
unsafe impl Send for Chunk {}

// SAFETY (record): the arrays are the caller's, valid and unchanged while nfs_record_pass runs; the calls are the
// backend's, which records into this chunk's own command buffer only
fn record(c: &Chunk) -> Handle {
    let a = &c.api;
    let pass = (a.chunk_begin)(c.main);
    (a.set_bind_group)(pass, 2, c.empty_group, 0, std::ptr::null());
    let mut pipeline: Handle = std::ptr::null_mut();
    for k in c.from..c.to {
        let d = unsafe { &*c.draws.add(k as usize) };
        if d.pipeline != pipeline || pipeline.is_null() {
            (a.set_pipeline)(pass, d.pipeline);
            pipeline = d.pipeline;
        }
        (a.set_scissor)(pass, d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3]);
        (a.set_bind_group)(pass, 3, d.sample, 0, std::ptr::null());
        (a.set_bind_group)(pass, 0, c.compose_group, 1, &d.slot);
        (a.set_vertex_buffer)(pass, 0, d.vertices, 0, a.whole_size);
        (a.set_index_buffer)(pass, d.indices, a.index_format, 0, a.whole_size);
        for i in d.first_part..d.first_part + d.part_count {
            if i >= c.part_count {
                break;
            }
            let p = unsafe { &*c.parts.add(i as usize) };
            (a.set_bind_group)(pass, 1, p.texture, 0, std::ptr::null());
            (a.draw_indexed)(pass, p.index_count, 1, p.first_index, p.base_vertex, p.first_instance);
        }
    }
    (a.chunk_end)(pass);
    pass
}

struct Pool {
    jobs: Mutex<mpsc::Sender<Chunk>>,
    threads: usize,
}

fn pool(threads: usize) -> &'static Pool {
    static POOL: OnceLock<Pool> = OnceLock::new();
    POOL.get_or_init(|| {
        let (tx, rx) = mpsc::channel::<Chunk>();
        let rx = std::sync::Arc::new(Mutex::new(rx));
        for i in 0..threads {
            let rx = rx.clone();
            std::thread::Builder::new()
                .name(format!("nfs-record-{i}"))
                .spawn(move || loop {
                    let job = match rx.lock().unwrap().recv() {
                        Ok(j) => j,
                        Err(_) => return,
                    };
                    let pass = record(&job);
                    let _ = job.done.send((job.index, pass as usize));
                })
                .expect("spawn");
        }
        Pool { jobs: Mutex::new(tx), threads }
    })
}

/// Records pass->draws into pass->main in chunks of at least `chunk` draws, on up to `threads` recording threads and this
/// one, and runs them in order (api.execute). The caller then ends the pass as usual.
#[no_mangle]
pub extern "C" fn nfs_record_pass(api: *const NfsRecordApi, pass: *const NfsRecordPass, threads: u32, chunk: u32) {
    if api.is_null() || pass.is_null() {
        return;
    }
    // SAFETY: the caller passes valid descriptions, unchanged until this returns
    let (a, p) = unsafe { (*api, &*pass) };
    let count = p.draw_count;
    if count == 0 {
        return;
    }
    let pool = pool(std::cmp::max(threads as usize, 1));
    let chunks = std::cmp::max(1, std::cmp::min(pool.threads as u32 + 1, count / std::cmp::max(chunk, 1))) as usize;
    let (tx, rx) = mpsc::channel::<(usize, usize)>();
    let make = |i: usize| Chunk {
        api: a,
        main: p.main,
        draws: p.draws,
        parts: p.parts,
        part_count: p.part_count,
        empty_group: p.empty_group,
        compose_group: p.compose_group,
        from: (count as u64 * i as u64 / chunks as u64) as u32,
        to: (count as u64 * (i as u64 + 1) / chunks as u64) as u32,
        done: tx.clone(),
        index: i,
    };
    {
        let jobs = pool.jobs.lock().unwrap();
        for i in 1..chunks {
            let _ = jobs.send(make(i));
        }
    }
    let first = make(0);
    let mut passes: Vec<Handle> = vec![std::ptr::null_mut(); chunks];
    passes[0] = record(&first);
    drop(first);
    drop(tx);
    for _ in 1..chunks {
        match rx.recv() {
            Ok((i, pass)) => passes[i] = pass as Handle,
            Err(_) => break,
        }
    }
    (a.execute)(p.main, passes.as_ptr(), chunks as u32);
}
