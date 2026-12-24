// The scene stage's workers (H132, NATIVE_ENGINE_PLAN.md "Phase 4"): the jobs that turn a tick's snapshot into its
// picture's list - the list's ordering, the scenery's draws - posted by the game thread, which never waits for them.
// A queue of C jobs and a few threads that take them in the order posted (a job may post others). The threads wait on a
// condition variable for good (never joined: a clean exit in every mode, as the pool's and the encode stage's).

use std::collections::VecDeque;
use std::ffi::c_void;
use std::sync::{Condvar, Mutex, OnceLock};

#[derive(Clone, Copy)]
struct Job(extern "C" fn(*mut c_void), *mut c_void);
// SAFETY: the poster hands the context over to the job (the job frees it or its owner outlives it)
unsafe impl Send for Job {}

struct Scene {
    queue: Mutex<VecDeque<Job>>,
    posted: Condvar,
}

static SCENE: OnceLock<&'static Scene> = OnceLock::new();

fn scene() -> &'static Scene {
    SCENE.get_or_init(|| {
        let scene: &'static Scene = Box::leak(Box::new(Scene { queue: Mutex::new(VecDeque::new()), posted: Condvar::new() }));
        // NFS_SCENE_THREADS: the workers (default 3: beside the game, render, sound, encode and recorder threads on 8 cores)
        let threads = std::env::var("NFS_SCENE_THREADS").ok().and_then(|v| v.parse::<usize>().ok()).unwrap_or(3).clamp(1, 16);
        for i in 0..threads {
            std::thread::Builder::new()
                .name(format!("nfs-scene-{i}"))
                .spawn(move || loop {
                    let job = {
                        let mut q = scene.queue.lock().unwrap();
                        loop {
                            if let Some(job) = q.pop_front() {
                                break job;
                            }
                            q = scene.posted.wait(q).unwrap();
                        }
                    };
                    (job.0)(job.1);
                })
                .expect("a scene worker thread");
        }
        scene
    })
}

// posts a job to the scene workers (run once, on one of them, soon)
#[no_mangle]
pub extern "C" fn nfs_r_scene_post(job: extern "C" fn(*mut c_void), context: *mut c_void) {
    let scene = scene();
    scene.queue.lock().unwrap().push_back(Job(job, context));
    scene.posted.notify_one();
}
