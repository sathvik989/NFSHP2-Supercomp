// H42 step 3: the blend clock (H18, PRESENTER_DESIGN.md "Blending between ticks" / "Input lag") of the Rust presenter, a
// 1:1 port of webgpu_vk.cpp's BlendClock (blend_tick / blend_at / blend_alphas / blend_log_loop): which moment each screen
// refresh shows. A refresh displayed at time d shows the moment m = d - L (L: the latency target) and draws the newest tick
// N handed over at alpha = (m - t(N-1)) / (t(N) - t(N-1)), capped to [0, 1]. t(): the ticks' moments on the host clock
// (the deadlines clock_pace released them at; the hand-over time when there are none). L: the 95th percentile of the lead
// d - t(N) over the last 256 refreshes, followed at 5 % a refresh; PS2_BLEND_LATENCY=<ms> fixes it, =+<ms> adds to it. On
// a screen of a whole k refreshes per tick (within 0.5 %) alpha is snapped to multiples of 1/k (PS2_BLEND_SNAP=0: not).
// PS2_BLEND_LOG=1 / PS2_FAKE_REFRESH=<Hz>: every refresh evaluated on a thread of its own, a line a second (the same text
// as the C++ log). The arithmetic is the C++ one in the same order (f64, the same nth-element pick, round half away from
// zero), so alphas are the same numbers.

use std::sync::Mutex;
use std::time::{Duration, Instant};

extern "C" {
    fn ps2vk_now_ns() -> i64;
}

struct Clock {
    have: bool,
    tick: u64,  // the newest tick handed over
    tick_ns: i64,
    previous_ns: i64,  // its moment and its previous tick's (0: unknown)
    tick_period_ms: f64,  // smoothed, for the snap
    leads: [f64; 256],
    lead_count: usize,
    lead_next: usize,
    latency_ms: f64,  // L, negative until the first leads
    // the refresh the presenter is preparing (nfs_present_blend_target)
    target_tick: u64,
    target_alpha: f32,
    target_valid: bool,
    // PS2_BLEND_LOG
    last_refresh_tick: u64,
    histogram: [u32; 10],
    refreshes: u32,
    new_ticks: u32,
    no_new_tick: u32,
    above: u32,
    below: u32,
    cut: u32,
    predict_error_ms: f64,
    predictions: u32,
    presented: u32,
    inbetween: u32,
    inbetween_error: f64,
}

static CLOCK: Mutex<Clock> = Mutex::new(Clock {
    have: false,
    tick: 0,
    tick_ns: 0,
    previous_ns: 0,
    tick_period_ms: 1000.0 / 60.0,
    leads: [0.0; 256],
    lead_count: 0,
    lead_next: 0,
    latency_ms: -1.0,
    target_tick: 0,
    target_alpha: 1.0,
    target_valid: false,
    last_refresh_tick: !0,
    histogram: [0; 10],
    refreshes: 0,
    new_ticks: 0,
    no_new_tick: 0,
    above: 0,
    below: 0,
    cut: 0,
    predict_error_ms: 0.0,
    predictions: 0,
    presented: 0,
    inbetween: 0,
    inbetween_error: 0.0,
});

struct Settings {
    fixed_latency_ms: f64,  // PS2_BLEND_LATENCY=<ms>, negative: learned
    latency_offset_ms: f64,  // PS2_BLEND_LATENCY=+<ms>
    snap: bool,
    fake_refresh_hz: f64,
    log: bool,
}

// atof's reading of a number (leading digits; 0 when none), as the C++ settings read them
fn atof(v: &str) -> f64 {
    let v = v.trim_start();
    let end = v
        .char_indices()
        .take_while(|&(i, c)| c.is_ascii_digit() || c == '.' || ((c == '-' || c == '+') && i == 0) || c == 'e' || c == 'E')
        .map(|(i, c)| i + c.len_utf8())
        .last()
        .unwrap_or(0);
    (0..=end).rev().find_map(|e| v[..e].parse::<f64>().ok()).unwrap_or(0.0)
}

fn settings() -> &'static Settings {
    static S: std::sync::OnceLock<Settings> = std::sync::OnceLock::new();
    S.get_or_init(|| {
        let latency = std::env::var("PS2_BLEND_LATENCY").unwrap_or_default();
        let fake = std::env::var("PS2_FAKE_REFRESH").unwrap_or_default();
        let fake_refresh_hz = if fake.is_empty() { 0.0 } else { atof(&fake) };
        let log = std::env::var("PS2_BLEND_LOG").map(|v| !v.is_empty() && !v.starts_with('0')).unwrap_or(false) || fake_refresh_hz > 0.0;
        Settings {
            fixed_latency_ms: if !latency.is_empty() && !latency.starts_with('+') { atof(&latency) } else { -1.0 },
            latency_offset_ms: if let Some(rest) = latency.strip_prefix('+') { atof(rest) } else { 0.0 },
            snap: !std::env::var("PS2_BLEND_SNAP").map(|v| v.starts_with('0')).unwrap_or(false),
            fake_refresh_hz,
            log,
        }
    })
}

pub fn log_on() -> bool {
    settings().log
}

fn latency_target(learned: f64) -> f64 {
    let s = settings();
    if s.fixed_latency_ms >= 0.0 {
        s.fixed_latency_ms
    } else if learned < 0.0 {
        learned
    } else {
        learned + s.latency_offset_ms
    }
}

fn now_ns() -> i64 {
    unsafe { ps2vk_now_ns() }
}

/// A picture of tick `tick` was handed over; stamps 0: unknown.
pub fn tick(tick: u64, mut tick_ns: i64, mut previous_ns: i64, handed_ns: i64) {
    let mut b = CLOCK.lock().unwrap();
    if tick_ns == 0 {  // no tick clock: the hand-over times
        previous_ns = if b.have && b.tick + 1 == tick { b.tick_ns } else { 0 };
        tick_ns = handed_ns;
    }
    if previous_ns != 0 {
        let interval = (tick_ns - previous_ns) as f64 / 1e6;
        if interval > 0.0 && interval < 2.0 * b.tick_period_ms {
            b.tick_period_ms += (interval - b.tick_period_ms) * 0.05;
        }
    }
    b.have = true;
    b.tick = tick;
    b.tick_ns = tick_ns;
    b.previous_ns = previous_ns;
}

// The tick and alpha for a refresh displayed at display_ns, with refreshes of refresh_ms. learn: this is the one
// evaluation of this refresh (it feeds L and the log).
fn at(b: &mut Clock, display_ns: i64, refresh_ms: f64, learn: bool) -> Option<(u64, f32)> {
    if !b.have {
        return None;
    }
    let lead = (display_ns - b.tick_ns) as f64 / 1e6;
    if learn && lead >= 0.0 && lead < 4.0 * b.tick_period_ms {  // not across a pause or a load
        let next = b.lead_next;
        b.leads[next] = lead;
        b.lead_next = (b.lead_next + 1) % 256;
        b.lead_count = (b.lead_count + 1).min(256);
        if b.lead_count >= 16 {
            let mut sorted = [0.0f64; 256];
            let n = b.lead_count;
            sorted[..n].copy_from_slice(&b.leads[..n]);
            let k = n * 95 / 100;
            // std::nth_element: the k-th smallest (the leads are finite)
            let (_, kth, _) = sorted[..n].select_nth_unstable_by(k, |x, y| x.partial_cmp(y).unwrap());
            let kth = *kth;
            b.latency_ms = if b.latency_ms < 0.0 { kth } else { b.latency_ms + (kth - b.latency_ms) * 0.05 };
        }
    }
    let latency = latency_target(b.latency_ms);
    let tick = b.tick;
    let mut raw = 1.0f64;
    let interval = (b.tick_ns - b.previous_ns) as f64 / 1e6;
    let cut = b.previous_ns == 0 || interval <= 0.0 || interval > 4.0 * b.tick_period_ms || latency < 0.0;
    if !cut {
        raw = ((display_ns - b.previous_ns) as f64 / 1e6 - latency) / interval;
    }
    let mut a = raw.clamp(0.0, 1.0);
    let per_tick = b.tick_period_ms / refresh_ms;
    let k = per_tick.round();
    if settings().snap && k >= 1.0 && (per_tick / k - 1.0).abs() < 0.005 {
        a = (a * k).round() / k;  // whole refreshes a tick
    }
    if learn {
        b.refreshes += 1;
        if b.tick != b.last_refresh_tick {
            b.new_ticks += 1;
        } else {
            b.no_new_tick += 1;
        }
        b.last_refresh_tick = b.tick;
        if cut {
            b.cut += 1;
        } else if raw > 1.0 {
            b.above += 1;
        } else if raw < 0.0 {
            b.below += 1;
        }
        b.histogram[((a * 10.0) as i32).min(9) as usize] += 1;
    }
    Some((tick, a as f32))
}

/// The presenter's evaluation of the refresh it prepares (learns unless the log thread does it for every refresh); kept
/// as the native renderer's answer (nfs_present_blend_target).
pub fn prepare(display_ns: i64, refresh_ms: f64) -> Option<(u64, f32)> {
    let mut b = CLOCK.lock().unwrap();
    let r = at(&mut b, display_ns, refresh_ms, !settings().log);
    let (t, a) = r.unwrap_or((0, 1.0));
    b.target_valid = r.is_some();
    b.target_tick = t;
    b.target_alpha = a;
    r
}

pub fn target() -> Option<(u64, f32)> {
    let b = CLOCK.lock().unwrap();
    b.target_valid.then_some((b.target_tick, b.target_alpha))
}

pub fn presented(inbetween: bool, alpha_error: f32) {
    if !settings().log {
        return;
    }
    let mut b = CLOCK.lock().unwrap();
    b.presented += 1;
    if inbetween {
        b.inbetween += 1;
        b.inbetween_error += alpha_error as f64;
    }
}

pub fn predicted(shown_ns: i64, display_ns: i64) {
    if !settings().log {
        return;
    }
    let mut b = CLOCK.lock().unwrap();
    b.predict_error_ms += (shown_ns - display_ns).abs() as f64 / 1e6;
    b.predictions += 1;
}

/// The screen timing the alphas are laid on (the presenter's): samples, period, last vblank.
pub struct Screen {
    pub samples: u64,
    pub period_ms: f64,
    pub vblank_ns: i64,
}

/// The alphas below 1 that the refreshes showing a tick (moments tick_ns, previous_ns) are expected to draw, ascending and
/// distinct, at most `max`: refreshes on the presenter's grid whose moment (display time - L) falls between the two
/// ticks, for as long as the tick is the newest. None until the screen is timed and L is known.
pub fn alphas(screen: &Screen, tick_ns: i64, previous_ns: i64, out: &mut [f32]) -> usize {
    if screen.samples < 30 || screen.vblank_ns == 0 || tick_ns == 0 || previous_ns == 0 || tick_ns <= previous_ns {
        return 0;
    }
    let refresh_ms = screen.period_ms;
    let (latency, tick_period_ms) = {
        let b = CLOCK.lock().unwrap();
        (latency_target(b.latency_ms), b.tick_period_ms)
    };
    let interval = (tick_ns - previous_ns) as f64 / 1e6;
    if latency < 0.0 || refresh_ms <= 0.0 || interval > 4.0 * tick_period_ms {
        return 0;
    }
    let refresh_ns = (refresh_ms * 1e6) as i64;
    let vblank = screen.vblank_ns;
    let per_tick = tick_period_ms / refresh_ms;
    let k = per_tick.round();
    let snap = settings().snap && k >= 1.0 && (per_tick / k - 1.0).abs() < 0.005;
    // the refreshes from the one after now up to a tick period later (when the next tick takes over)
    let from = now_ns();
    let to = from + ((tick_period_ms + refresh_ms) * 1e6) as i64;
    let mut n = 0usize;
    let mut d = vblank + ((from - vblank) / refresh_ns + 1) * refresh_ns;
    while d <= to && n < out.len() {
        let mut a = (((d - previous_ns) as f64 / 1e6 - latency) / interval).clamp(0.0, 1.0);
        if snap {
            a = (a * k).round() / k;
        }
        if a < 1.0 {
            let f = a as f32;
            if !out[..n].contains(&f) {
                out[n] = f;
                n += 1;
            }
        }
        d += refresh_ns;
    }
    out[..n].sort_by(|x, y| x.partial_cmp(y).unwrap());
    n
}

/// PS2_BLEND_LOG=1: every refresh evaluated as the presenter would (at its vblank it prepares the picture for the next
/// one), on the presenter's measured grid or PS2_FAKE_REFRESH's; the line once a second.
pub fn log_loop(screen: fn() -> Screen) {
    let s = settings();
    let fake_ms = if s.fake_refresh_hz > 0.0 { 1000.0 / s.fake_refresh_hz } else { 0.0 };
    let mut fake_base = now_ns();
    let mut since = Instant::now();
    loop {
        let sc = screen();
        let vblank = sc.vblank_ns;
        let measured = fake_ms == 0.0 && vblank != 0 && sc.samples >= 30;
        let period_ms = if fake_ms != 0.0 { fake_ms } else if measured { sc.period_ms } else { 1000.0 / 60.0 };
        let base = if measured { vblank } else { fake_base };
        let period = (period_ms * 1e6) as i64;
        let now = now_ns();
        let next = base + ((now - base) / period + 1) * period;  // the next vblank
        if !measured {
            fake_base = next;
        }
        std::thread::sleep(Duration::from_nanos((next - now).max(0) as u64));
        {
            let mut b = CLOCK.lock().unwrap();
            at(&mut b, next + period, period_ms, true);
        }
        if since.elapsed() < Duration::from_secs(1) {
            continue;
        }
        let seconds = since.elapsed().as_secs_f64();
        since = Instant::now();
        let mut b = CLOCK.lock().unwrap();
        let bins = b.histogram.iter().map(|h| h.to_string()).collect::<Vec<_>>().join(" ");
        eprintln!(
            "[blend] {:.1} refreshes/s ({} {:.3} ms), {:.1} new ticks/s (tick period {:.3} ms): {:.2} refreshes per tick, {} with no new tick; latency target {:.2} ms{}; \
             alpha capped above 1: {}, below 0: {}, no previous tick: {}; alpha histogram 0.0-0.1 .. 0.9-1.0: {}; presenter display-time prediction off by {:.2} ms on average; \
             in-between pictures: {} of {} presents (alpha off by {:.3} on average)",
            b.refreshes as f64 / seconds,
            if fake_ms != 0.0 { "fake" } else if measured { "screen" } else { "assumed" },
            period_ms,
            b.new_ticks as f64 / seconds,
            b.tick_period_ms,
            if b.new_ticks != 0 { b.refreshes as f64 / b.new_ticks as f64 } else { 0.0 },
            b.no_new_tick,
            latency_target(b.latency_ms),
            if s.fixed_latency_ms >= 0.0 { " (fixed)" } else if s.latency_offset_ms != 0.0 { " (learned + offset)" } else { "" },
            b.above,
            b.below,
            b.cut,
            bins,
            if b.predictions != 0 { b.predict_error_ms / b.predictions as f64 } else { 0.0 },
            b.inbetween,
            b.presented,
            if b.inbetween != 0 { b.inbetween_error / b.inbetween as f64 } else { 0.0 },
        );
        b.histogram = [0; 10];
        b.refreshes = 0;
        b.new_ticks = 0;
        b.no_new_tick = 0;
        b.above = 0;
        b.below = 0;
        b.cut = 0;
        b.predictions = 0;
        b.predict_error_ms = 0.0;
        b.presented = 0;
        b.inbetween = 0;
        b.inbetween_error = 0.0;
    }
}
