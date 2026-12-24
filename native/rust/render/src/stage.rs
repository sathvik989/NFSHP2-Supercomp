// The encode stage's thread (NATIVE_ENGINE_PLAN.md "The encode stage: the plan"): one job at a time - a picture's submit,
// posted by the GS thread (gs/gpu/gpu.cpp present()), which goes on decoding the next picture. nfs_r_stage_wait returns
// when the stage is empty (nothing posted, nothing running): before the next hand-over and before any other submit, so
// there is never a queue of pictures behind it. The thread waits on a condition variable for good (never joined: a
// clean exit in every mode).

use std::ffi::c_void;
use std::sync::{Condvar, Mutex, OnceLock};

#[derive(Clone, Copy)]
struct Job(extern "C" fn(*mut c_void), *mut c_void);
// SAFETY: the poster keeps the context alive and untouched until the stage is empty again
unsafe impl Send for Job {}

struct State {
    job: Option<Job>,
    running: bool,
}

struct Stage {
    state: Mutex<State>,
    posted: Condvar,
    empty: Condvar,
}

static STAGE: OnceLock<&'static Stage> = OnceLock::new();

fn stage() -> &'static Stage {
    STAGE.get_or_init(|| {
        let stage: &'static Stage = Box::leak(Box::new(Stage { state: Mutex::new(State { job: None, running: false }), posted: Condvar::new(), empty: Condvar::new() }));
        std::thread::Builder::new()
            .name("nfs-encode-stage".into())
            .spawn(move || {
                let mut s = stage.state.lock().unwrap();
                loop {
                    while s.job.is_none() {
                        s = stage.posted.wait(s).unwrap();
                    }
                    let job = s.job.take().unwrap();
                    s.running = true;
                    drop(s);
                    (job.0)(job.1);
                    s = stage.state.lock().unwrap();
                    s.running = false;
                    stage.empty.notify_all();
                }
            })
            .expect("the encode stage's thread");
        stage
    })
}

// posts a job; the caller has waited for the stage to be empty (nfs_r_stage_wait) - a job posted over another is refused (0)
#[no_mangle]
pub extern "C" fn nfs_r_stage_post(job: extern "C" fn(*mut c_void), context: *mut c_void) -> i32 {
    let stage = stage();
    let mut s = stage.state.lock().unwrap();
    if s.job.is_some() || s.running {
        return 0;
    }
    s.job = Some(Job(job, context));
    stage.posted.notify_one();
    1
}

#[no_mangle]
pub extern "C" fn nfs_r_stage_wait() {
    let Some(stage) = STAGE.get() else { return };
    let mut s = stage.state.lock().unwrap();
    while s.job.is_some() || s.running {
        s = stage.empty.wait(s).unwrap();
    }
}
