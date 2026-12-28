#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps2 {

inline constexpr std::uint64_t kEeClock = 294912000ull;
inline constexpr std::uint32_t kHandlerReturn = 0x00001000u;
inline constexpr std::uint32_t kIdle = 0x00001010u;

extern Cpu g_cpu;

struct Press {
    std::uint64_t frame;
    std::uint32_t frames;
    std::uint16_t buttons;
    std::uint8_t stick = 0;
    std::uint8_t port = 0;  // (H109) "p<n>/" before the frame: pad n (1..4), the first by default
};

struct Patch {
    std::uint8_t place;
    std::uint8_t bytes;
    std::uint32_t address;
    std::uint64_t value;
};

struct AxisPress {
    std::uint64_t frame;
    std::uint32_t frames;
    int axis;
    std::uint8_t value;
};

struct Options {
    bool trace_syscalls = false;
    bool trace_io = false;
    bool trace_threads = false;
    bool pal = true;
    bool widescreen = false;
    float aspect = 0.0f;  // the picture's width / height when set (NFS_ASPECT: 21:9, 32:9 ...); 0: 16:9 with widescreen, else 4:3
    bool rate_forced = false;
    std::uint64_t max_frames = 0;
    std::string misses_path;
    std::string disc_path;
    bool trace_iop_modules = false;
    bool trace_iop_hle = false;
    std::string frames_dir;
    std::uint32_t frame_every = 60;
    bool sync_pictures = false;  // render_pending reads each picture back at once instead of a picture or two later (headless runs with threads)
    std::vector<Press> presses;
    std::vector<AxisPress> axis_presses;
    std::vector<Patch> patches;
    std::function<void()> on_vblank;
    std::function<void()> before_pads;  // the emulation thread, just before a frame takes the pads (the host's fresh read of the sticks: PS2_PAD_FRESH)
    std::function<void(const std::string &name, const std::uint8_t *code, std::size_t size)> on_vu_program;
    std::string memcard_path;
    std::function<void()> on_memcard_saved;
    std::string save_state_path;
    std::uint64_t save_state_frame = 0;
    // for the keys of a window run (F5, F8, F9; docs/play-keys.md)
    std::string program_path;                                  // the game's program, set by the host
    std::string command_line;                                  // what the runner was started with, for reports
    std::string quick_dir;                                     // --quick-dir; default: the folder of the memory card, else of the program
    std::function<std::string(std::size_t lines)> recent_log;  // the host's copy of the log: its last lines ...
    std::function<std::string(std::size_t lines)> first_log;   // ... and its first lines
    std::function<void()> on_exit;                             // the window run is about to end the process
    // (2026-12-27) a window run that cannot go on (no graphics card it can use): the host shows the text in a message box and ends the
    // run; unset (headless runs) the runtime only logs it
    std::function<void(const std::string &title, const std::string &text)> fatal_message;
    // recording and replaying of the controller ports (docs/replay.md)
    bool auto_record = false;                                  // a window run records by itself (the host sets it; PS2_RECORD=0 or --no-record turns it off)
    std::string record_path;                                   // --record <file>: record from the start of this run into that file
    std::string replay_path;                                   // --replay <file>: play a recording headless and check it
    bool replay_continue = false;                              // --replay-continue: after a checkpoint that differs, play on to the end of the recording
    std::string load_state_path;                               // the state this run was started from (--load-state), for the recording's header
    // The console's clock as the game reads it (sceCdReadClock). 0: the host's clock. Otherwise: this many seconds (UTC) at emulated
    // time 0, and the clock then runs with the emulated time, so a recording and its replay show the game the same time
    std::uint64_t rtc_epoch = 0;                               // --rtc <seconds>; a recording writes it into its header and a replay takes it from there
};

extern Options g_options;
// (H171) a run that cannot go on, with words for the player (a disc image that cannot be read, a data file that is not there, the
// graphics device lost): the text goes into the log, a window run shows it in a message box (g_options.fatal_message), the run's
// report is finished (on_exit) and the process ends with code 3. Any thread; a second caller waits for the first one's end.
[[noreturn]] void fatal(const std::string &text);
// the shown picture's width / height: g_options.aspect, else 16:9 with widescreen, else 4:3
inline float screen_aspect() { return g_options.aspect > 0.0f ? g_options.aspect : g_options.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f; }

struct ThreadContext {
    Reg128 r[32];
    Reg128 hi, lo;
    std::uint32_t sa, pc;
    std::uint32_t f[32];
    std::uint32_t facc, fcr31;
};

void save_context(const Cpu &c, ThreadContext &t);
void load_context(Cpu &c, const ThreadContext &t);

std::uint64_t now();
std::uint64_t rtc_seconds();  // the clock the game reads, in seconds since 1970 (UTC), see Options::rtc_epoch
std::uint64_t hblank_cycles();
std::uint64_t iop_synced_ee_time();
std::uint64_t next_vblank_ee_time();
std::uint64_t field_ee_cycles();
unsigned field_hz();             // (H141) video fields a second: 60 (50 PAL) or what set_field_hz asked for
void set_field_hz(unsigned hz);  // 0: the machine's own
void set_budget(Cpu &c, std::int64_t cycles);
void schedule(int event, std::uint64_t at, std::function<void()> action);
std::uint64_t scheduled_at(int event);
bool preempt(Cpu &c);

bool has_code(std::uint32_t pc);
void raise_intc(unsigned cause);
void request_reschedule();
void request_iop_sync();
void sync_iop();

bool load_elf(const std::string &path, std::uint32_t &entry);
void boot(std::uint32_t entry, const std::vector<std::string> &args);
int run();
void halt(const std::string &reason);
bool save_state(const std::string &path);
bool load_state(const std::string &path);
bool load_state(const std::uint8_t *data, std::size_t size);
// Memory a port keeps beside the machine state (its own per-tick bookkeeping) that must start again at every save and load,
// so the run that goes on after a save does as a run that loads it (a state's recording and its replay alike, H20b):
// called on the emulation thread right after each state is saved or loaded.
void on_state(void (*hook)(bool loading));
bool halted();
const std::string &halt_reason();
std::uint64_t frame_count();

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);

struct WindowTarget {
    enum Kind { X11, Wayland, Canvas, Win32, Display, Metal } kind = X11;  // (Display: the PS5, the screen itself - no window system; Metal: macOS, surface = the CAMetalLayer)
    void *display = nullptr;
    std::uint64_t window = 0;
    void *surface = nullptr;
    const char *selector = nullptr;
    std::uint32_t width = 0, height = 0;
};

// Lets the WebGPU renderer present straight to a window or canvas instead of handing frames back.
bool attach_window(const WindowTarget &target);
void resize_window(std::uint32_t width, std::uint32_t height);
bool present_frame();
void init_graphics();
void start_render_thread();
void start_vu_thread();
// The emulation thread is about to read or write the memory of VU1 itself: wait until the vector unit thread has done what was posted
// to it (VIF1 packets, programs), as the console would have by then. Nothing happens without that thread or when it has nothing to do.
void drain_vu_thread();
void run_vu_thread();
double vu_thread_idle_ms();
std::uint64_t vu1_interpreted_calls();
void post_present();
// How many pictures the emulation may hand the window ahead of the screen before post_present waits (2 by default).
// A host that paces the game by the display's vsync sets 1: the least input lag.
void set_presents_in_flight(std::uint32_t n);
std::uint32_t picture_frame();  // the emulation frame of the picture render_pending is presenting now
enum class Rendered { idle, presented, busy };
Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height)> &copy,
                        const std::function<void()> &before_present, double budget_ms);
void wait_render_work(int timeout_ms);
void wake_render_thread();
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool parse_press(const std::string &spec, Press &press);
bool parse_axis(const std::string &spec, AxisPress &press);
bool load_patches(const std::string &path);
double gpu_busy_ms();
void browser_yield();
std::uint64_t frames_run();
std::uint64_t primitives_drawn();
// pad 0 is the first controller port, pad 1 the second, which starts unplugged; (H109) pads 2 and 3 are players 3 and 4,
// who have no PS2 port: the game port reads them with extra_pad
inline constexpr int kHostPads = 4;
void set_pad_buttons(std::uint16_t pressed, int pad = 0);
void pads_were_read();  // the host has just read every controller (PS2_PAD_LOG: the reads against the frames)
void set_pad_axis(int axis, std::uint8_t value, int pad = 0);
void set_pad_pressure(int button, std::uint8_t value, int pad = 0);
void set_pad_connected(int pad, bool connected);
std::uint16_t pad_rumble(int pad = 0);
// The pad lock (2026-12-18): the game's pad buffer (the EE RAM PADMAN DMAs each controller's answer into, e.g. libpad's
// PadDMABuf). Named, PADMAN's writes into it land at the next vblank, before the frame's first instruction, so the pads a
// frame reads no longer depend on how long the frame before took. Size 0: off (the writes land when the IOP makes them).
void set_pad_buffer(std::uint32_t ee_addr, std::uint32_t size);
// (H109) pad 2 / 3's state as latched at the last frame boundary (the same moment ports 1 / 2 reach the game), for native
// code on the emulation thread: buttons (pressed bits, the PS2's order), axes right x, right y, left x, left y (0x80 rest),
// L2 / R2 pressure, connected. Not in recordings yet.
struct ExtraPad {
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    bool connected = false;
};
ExtraPad extra_pad(int pad);
// (H109) pad 2 / 3's rumble motors (as pad_rumble's value), set by the game port: the host sends them
void set_extra_rumble(int pad, std::uint16_t motors);
ExtraPad lan_pad(int player);  // (lan_step's pads: every player's, 0 ..)
// (H109) the game port's player offset k: PS2 port / player p reads the controller of player (p + k) % kHostPads (the
// front end's second car select round: controllers 3 / 4 on the PS2's two ports); 0 normally
void set_player_offset(int k);
int player_offset();
// LAN play (lan_play.inc): this machine's player in the session (0 ..), -1 without a session; how many machines; whether machine n is lost
int lan_player();
int lan_players();        // the session's players (every machine's)
int lan_local_players();  // this machine's own: lan_player() .. lan_player() + n - 1
int lan_machines();
bool lan_lost(int player);
void lan_gameplay(std::uint64_t hash);  // the game's own state this game frame (the game thread): what the machines compare
// a race is on (said by the game thread each game frame): Start then switches a player's pause instead of reaching the game; that player is paused
void lan_racing(bool on);
bool lan_paused(int player);
void lan_tap_start();  // a short Start press from this machine (the pause panel's Resume)
void lan_leave();
// A session begun while the game runs (the same list as PS2_LAN's), its pads by the GAME's step: lan_step(key) where the game reads its pads (key: the
// step's number, the same on every machine; 0: no step yet), then lan_pad(player) is that step's pad of each player. lan_end: over (the others are told)
// Network play by streamed state (net_stream.inc): nothing waits. A device sends its newest state of a kind (0 .. 31) to every other device and reads
// the newest heard from each (its bytes; 0: none yet; age_ms: since it arrived), taken by a thread of its own. The list as lan_begin's, one a device.
bool net_begin(const char *spec);
void net_end();
bool net_on();
int net_device();   // this device in the list (0 ..), -1 without a session
int net_devices();
void net_send(int kind, const void *data, int bytes);
void net_flush();  // what was sent since the last flush goes out now, bundled (once a picture)
int net_get(int device, int kind, void *out, int max, double *age_ms = nullptr, std::uint32_t *seq = nullptr);
int net_get_back(int device, int kind, int back, void *out, int max);  // the record `back` before the newest (0 bytes: not held)
double net_quiet_ms(int device);  // since anything was heard from it (under 0: never)
double net_clock_ms(bool *sure = nullptr);  // the race clock: the host's steady clock as this device knows it, ms (sure: enough pings answered)
bool net_ping(int device, double *average, double *worst);  // the travel time there and back, ms (measured twice a second)
bool lan_begin(const char *spec);
void lan_end();
bool lan_by_steps();
void lan_step(std::uint64_t key);  // this machine leaves the race now: the others are told, and do not wait for it
void set_audio_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);
// (native audio, the speaker layouts in the game's menu) the same with each batch's channel count (2, or the device's wider
// bus): the layout can change while batches are on their way. Set: used in place of set_audio_sink's.
void set_audio_sink_layout(std::function<void(const std::int16_t *samples, std::size_t frames, unsigned channels)> sink);
// Native sound mixed into the SPU2's output (the game port's own voices, e.g. a car's engine from another game): called
// for every batch with the stereo sum (frames x L, R; the SPU2's 16-bit scale, not yet clamped) to add to; its thread is
// the one that ticks the SPU2. Null: none.
void set_audio_mix(std::function<void(std::int32_t *lr, std::size_t frames)> mix);
// (H125 step 7) A mixer outside the chip: called for every batch with the chip's voices kept apart (ps2/voice_frame.hpp);
// it writes the batch's stereo (kFrameSamples x L, R) to `out`, which then goes to the sound device and PS2_DUMP_AUDIO in
// place of the chip's own mix. Its thread is the one that mixes the chip (the sound thread). Null: the chip's mix.
struct VoiceFrame;
// (H160) the voices that mixer gets resampled by a windowed sinc instead of the chip's line between two samples. The chip's own sums, reverb and rings (what the
// IOP can read) keep the chip's: only what is heard changes
void set_audio_voice_quality(bool high);
void set_audio_voice_mixer(std::function<void(const VoiceFrame &frame, std::int16_t *out)> mixer);
// (native audio S2a, NATIVE_AUDIO/core.md 5.2 [M]) a read-only copy of every register write the chip takes (offset 0..0x7FE in
// the chip's register space, the 16-bit value), on the thread that runs the chip at that moment (never at once with the mixer
// above; the writes before a batch come before its mixer call). off 0xFFFFFFFF: the chip was reset; 0xFFFFFFFE: a saved state
// was loaded (what the chip plays is unknown from there). Null: none.
void set_audio_register_tap(std::function<void(std::uint32_t off, std::uint32_t value)> tap);
// (H125 step 7) the sound device's channel count, told by the host once the device opens (2 until then): a mixer outside the
// chip mixes onto a bus of that layout, which the sound pipe carries
void set_audio_layout(unsigned channels);
unsigned audio_layout();
// (native audio S5, surround) the channel count the game port asks the sound device to open with (2, 6 = 5.1, 8 = 7.1; set
// before the device opens; 2 by default: the stereo of today). The device's own count then comes back through
// set_audio_layout.
inline constexpr unsigned kMaxAudioChannels = 14;
void request_audio_channels(unsigned channels);  // (also later: the host reopens its device with the new count, the next frame)
unsigned requested_audio_channels();
// (S5) inside the voice mixer's call: the batch's whole output bus (kFrameSamples x audio_layout() channels, 16 bit, in the
// device's order) when the device is wider than stereo, else null. A mixer that takes it fills all of it; the bus (not the
// stereo `out`) then goes to the sound device. Not taken: the stereo goes to the front left / right, the rest silent.
std::int16_t *audio_bus_claim();
// Writes the memory card file if the game changed the card since the last write; call it wherever the game can end. hurry: do not wait
// long for the card (Ctrl+C, a crash).
void flush_memory_card(bool hurry = false);
// A copy of the memory card as the game sees it now (the file may be up to 50 frames behind). false when no card is in use. With
// wait false the card is given up after a moment if a card command holds it.
bool memory_card_image(std::vector<std::uint8_t> &out, bool wait);
// (H161) for a game port that keeps the saves itself (native/save_file.cpp); plain pointers, so a static initialiser can set them.
// on_program_end: the run has ended and the game stands still, the program is about to end (the host, after run()). on_card_flush: called
// with flush_memory_card (not when it hurries): what is being written is finished. on_card_copy: a copy of the card was asked for beside a
// recording or a quick save (<its path>): the port's own save is copied beside that
inline void (*on_program_end)() = nullptr;
inline void (*on_card_flush)() = nullptr;
inline void (*on_card_copy)(const char *path) = nullptr;

// --- Keys of a window run (docs/play-keys.md): F5 quick save, F8 quick load, F9 problem report ---
enum class QuickKey { save, load, report, screenshot };  // screenshot: the picture alone, as a PNG (D-pad up in a race, F12)
// Asks for it; any thread may call this. The emulation does the work at the next frame boundary.
void quick_request(QuickKey key, bool quiet = false);  // quiet: no note on the screen (screenshot_as)
// a screenshot saved as `path` (a PNG, its folder made), not under the usual name (the game port's car tester, H119)
void screenshot_as(const std::string &path, bool quiet = false);  // quiet: no note on the screen, no line (the problem report's pictures)
// What the player should be told. kind: 0 working on it, 1 saved, 2 loaded, 3 report written, 4 trouble. Returns the newest message
// that was not taken yet.
struct QuickNotice {
    std::string text;
    int kind = 0;
};
bool quick_notice(QuickNotice &notice);
// The window thread calls this in its loop: a request the emulation does not answer (the game hangs inside the runner) is given up
// after a few seconds, and an F9 is then answered from the window thread, without a save state.
void quick_watchdog();
// The folder for "states", "reports" or "logs": next to the memory card file (else next to the program), or --quick-dir.
std::string quick_folder(const char *kind);
// The newest quick save, "" when there is none (--load-state newest).
std::string quick_newest_state();
// More in an F9 report (H62). A game port can give lines for info.txt (its build, mode, what the game is doing): called on the
// emulation thread at the report, at its safe point (game memory may be read).
void set_report_lines(std::string (*game_lines)());
// True while a report records its pad (PS2_REPORT_SECONDS after F9); any thread. report_note appends text to a file of that
// report (frames.txt, passes.txt, ...), written when the recording ends; any thread, ignored when not recording.
bool report_capturing();
void report_note(const char *file, const std::string &text);
// The stutter log (H68, runtime/src/stutter.inc): every frame of the emulation thread over PS2_STUTTER_LOG ms (25 by
// default) and every visible hitch of the presenter writes a block to states/hitches.log saying why (the parts of the
// frame, the hooks, the game's state, what ran beside it), and the run's end a summary line. A window host calls this
// once before the emulation starts: on unless PS2_STUTTER_LOG=0 or PS2_HITCH_FILE is 0 or another file (the benchmark;
// PS2_STUTTER_LOG=<ms> switches it on there, and in any other run).
void stutter_log_window();

// --- Recording and replaying of the controller ports (docs/replay.md) ---
// Pads: the host (window, web, tests) tells the pad state through the set_pad_* functions above; the emulation takes it over at the
// next frame boundary, the same for every run. The recording notes what was taken over, so a replay can give the game the same.
// replay_begin reads the file named by --replay (false and a message when it cannot); replay_active is true during such a run.
bool replay_begin();
bool replay_active();
// 0 = same to the end, 3 = the game went another way, 4 = the game ended before the recording did, 5 = the file could not be used
int replay_status();
// A recording of this run from its start (after --load-state, else from power-on); main calls it once before run().
void record_begin_run();

}
