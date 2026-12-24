// The renderer's job system: a fixed set of worker threads; a picture's jobs are an indexed batch (`run(count, f)` calls
// f(0) .. f(count - 1), each once, on the workers and the calling thread, and returns when all are done). No queue, no
// allocation per batch: a batch is a pointer to the caller's closure, valid because run() does not return before every
// index has finished. The workers wait on a condition variable for good (statics are never dropped: a clean exit in
// every mode - the H23 / H25 rule).

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Condvar, Mutex};
use std::time::Instant;

#[derive(Clone, Copy)]
struct Job(*const (dyn Fn(usize) + Sync));
// SAFETY: the closure is Sync and outlives the batch (run() blocks until the batch is done)
unsafe impl Send for Job {}

struct State {
    job: Option<Job>,
    next: usize,   // the next index to hand out
    count: usize,
    active: usize, // indices handed out and not finished
}

pub struct Pool {
    state: Mutex<State>,
    wake: Condvar, // a batch has indices to take
    done: Condvar, // a batch's last index finished
    pub threads: usize,
    wait_ns: AtomicU64, // the callers' time waiting for the workers' part of their batches
}

impl Pool {
    pub fn start(threads: usize) -> &'static Pool {
        let pool: &'static Pool = Box::leak(Box::new(Pool {
            state: Mutex::new(State { job: None, next: 0, count: 0, active: 0 }),
            wake: Condvar::new(),
            done: Condvar::new(),
            threads,
            wait_ns: AtomicU64::new(0),
        }));
        for i in 0..threads {
            std::thread::Builder::new().name(format!("nfs-render-{i}")).spawn(move || pool.worker()).expect("render worker thread");
        }
        pool
    }

    fn worker(&self) {
        let mut s = self.state.lock().unwrap();
        loop {
            while s.job.is_none() || s.next >= s.count {
                s = self.wake.wait(s).unwrap();
            }
            let (job, i) = (s.job.unwrap(), s.next);
            s.next += 1;
            s.active += 1;
            drop(s);
            // SAFETY: see Job
            unsafe { (*job.0)(i) };
            s = self.state.lock().unwrap();
            s.active -= 1;
            if s.active == 0 && s.next >= s.count {
                self.done.notify_all();
            }
        }
    }

    // f(0) .. f(count - 1), each once, in any order, on the workers and this thread; returns when all are done
    pub fn run(&self, count: usize, f: &(dyn Fn(usize) + Sync)) {
        if count == 0 {
            return;
        }
        if count == 1 || self.threads == 0 {
            (0..count).for_each(f);
            return;
        }
        // SAFETY: the lifetime is erased for the workers; this call returns only when no worker runs or can take the job
        let job = Job(unsafe { std::mem::transmute::<*const (dyn Fn(usize) + Sync + '_), *const (dyn Fn(usize) + Sync + 'static)>(f) });
        let mut s = self.state.lock().unwrap();
        s.job = Some(job);
        s.next = 0;
        s.count = count;
        self.wake.notify_all();
        loop {
            if s.next >= s.count {
                break;
            }
            let i = s.next;
            s.next += 1;
            s.active += 1;
            drop(s);
            f(i);
            s = self.state.lock().unwrap();
            s.active -= 1;
        }
        if s.active != 0 {
            let t = Instant::now();
            while s.active != 0 {
                s = self.done.wait(s).unwrap();
            }
            self.wait_ns.fetch_add(t.elapsed().as_nanos() as u64, Ordering::Relaxed);
        }
        s.job = None;
        s.count = 0;
    }

    pub fn take_wait_ns(&self) -> u64 {
        self.wait_ns.swap(0, Ordering::Relaxed)
    }
}
